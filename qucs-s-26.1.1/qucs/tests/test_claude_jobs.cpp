/*
 * The Background Jobs window and what it reads (claudejobs.h): a job's status
 * from the program's own events, a real percentage against an unknown one,
 * Stop saying stopped only on evidence, Clear Finished, the dock's tabs, what
 * is kept across runs, and damaged input. A fake claude program stands in for
 * the real one; the Qucs-S tools' side is in test_mcp_server.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <QtTest>
#include <QApplication>
#include <QFile>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollBar>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QStyleHints>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>
#include <QToolButton>

#include <memory>
#include <tuple>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif

#include "claudecode.h"
#include "claudecodepanel.h"
#include "claudecodetabs.h"
#include "claudejobs.h"
#include "claudejobswindow.h"
#include "extsimkernels/ngspice.h"
#include "isolated_settings.h"
#include "settings.h"

using qucs_s::claude::Session;
using namespace qucs_s::claude::jobs;

// (After the class: moc reads this text as C++, and lost the class in it.)
extern const char* const kFake;

static QByteArray line(const QJsonObject& o)
{
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

static QJsonObject started(const QString& task, const QString& description, const char* type = "local_bash")
{
    return {{"type", "system"}, {"subtype", "task_started"}, {"task_id", task}, {"description", description},
            {"task_type", type}, {"is_backgrounded", true}, {"tool_use_id", "use-" + task}};
}

static QJsonObject patched(const QString& task, const QString& status)
{
    return {{"type", "system"}, {"subtype", "task_updated"}, {"task_id", task}, {"patch", QJsonObject{{"status", status}}}};
}

static QJsonObject ended(const QString& task, const QString& status, const QString& summary = {})
{
    return {{"type", "system"}, {"subtype", "task_notification"}, {"task_id", task}, {"status", status},
            {"output_file", "/tmp/" + task + ".output"}, {"summary", summary}};
}

// Seconds in a time as the window writes it - "5 s", "2 min 5 s",
// "1 h 2 min" - and -1 for anything else.
static qint64 secondsOf(const QString& text)
{
    static const QRegularExpression form(QStringLiteral("^(?:(\\d+) h (\\d+) min|(?:(\\d+) min )?(\\d+) s)$"));
    const QRegularExpressionMatch m = form.match(text);
    if (!m.hasMatch()) return -1;
    if (!m.captured(1).isEmpty()) return m.captured(1).toLongLong() * 3600 + m.captured(2).toLongLong() * 60;
    return m.captured(3).toLongLong() * 60 + m.captured(4).toLongLong();
}

static QString onlyJob()
{
    const QList<Job> jobs = Registry::instance().jobs();
    return jobs.size() == 1 ? jobs.first().id : QString();
}


class TestClaudeJobs : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;

    QString fake()
    {
        QFile f(dir.filePath("fake-claude"));
        if (!f.open(QIODevice::WriteOnly)) return {};
        f.write(kFake);
        f.close();
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        return f.fileName();
    }

    QString read(const QString& name)
    {
        QFile f(dir.filePath(name));
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }

    static QProgressBar* barOf(ClaudeJobsWindow* w, int row)
    {
        return w->table()->cellWidget(row, ClaudeJobsWindow::Progress)->findChild<QProgressBar*>("claudeJobProgress");
    }
    static QLabel* percentOf(ClaudeJobsWindow* w, int row)
    {
        return w->table()->cellWidget(row, ClaudeJobsWindow::Progress)->findChild<QLabel*>("claudeJobPercent");
    }
    static QToolButton* stopOf(ClaudeJobsWindow* w, int row)
    {
        return w->table()->cellWidget(row, ClaudeJobsWindow::Stop)->findChild<QToolButton*>("claudeJobStop");
    }

    // A running job of ours, with \a percent, and what stopping it does.
    QString aJob(const QString& name, int percent = -1, Registry::Stop stop = {})
    {
        Job job;
        job.source = "qucs-s";
        job.kind = "solve";
        job.name = name;
        job.status = Status::Running;
        job.percent = percent;
        job.whyNoPercent = "It says none.";
        job.canStop = bool(stop);
        job.whyNoStop = stop ? QString() : QStringLiteral("It has no way to stop.");
        return Registry::instance().add(job, stop);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        qputenv("QUCS_FAKE_DIR", dir.path().toUtf8());
        qputenv("QUCS_CLAUDE", "/nonexistent/claude");   // never the real one
    }

    void init()
    {
        // (The columns' widths the last test left: each starts as a user's
        // first time.)
        QucsSettingsFile().remove("ClaudeCode/backgroundJobsColumns");
        QucsSettingsFile().remove("ClaudeCode/backgroundJobsNameFills");
        Registry::instance().reset();
        QFile::remove(dir.filePath("jobs-in"));
    }

    void cleanup()
    {
        delete ClaudeJobsWindow::existing();
        Registry::instance().reset();
    }

    // Each status from the program's own events, and no other way.
    void aTasksStatusIsWhatTheProgramSays()
    {
        Session s;
        QJsonObject begin = started("k1", "Build it all");
        begin.insert("tool_use_id", "t1");
        // (Its command is what its tool use said.)
        s.handleLine(line({{"type", "assistant"},
                           {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_use"}, {"id", "t1"}, {"name", "Bash"},
                                                                                      {"input", QJsonObject{{"command", "make all -j8"}}}}}}}}}));
        s.handleLine(line(begin));
        const QString id = onlyJob();
        QVERIFY(!id.isEmpty());
        Job job = *Registry::instance().job(id);
        QCOMPARE(job.status, Status::Started);
        QCOMPARE(job.name, QStringLiteral("Build it all"));
        QCOMPARE(job.kind, QStringLiteral("command"));
        QCOMPARE(job.source, QStringLiteral("claude-code"));
        QCOMPARE(job.detail, QStringLiteral("make all -j8"));
        QCOMPARE(job.taskId, QStringLiteral("k1"));
        QVERIFY(job.background);
        QVERIFY(job.began.isValid());
        QVERIFY(!job.ended.isValid());

        // Told again: the same job.
        s.handleLine(line(begin));
        QCOMPARE(Registry::instance().count(), 1);

        // Waiting, then going, then what it says of itself.
        s.handleLine(line(patched("k1", "pending")));
        QCOMPARE(Registry::instance().job(id)->status, Status::Queued);
        QVERIFY(Registry::instance().job(id)->queued.isValid());
        s.handleLine(line(patched("k1", "running")));
        QCOMPARE(Registry::instance().job(id)->status, Status::Running);
        s.handleLine(line({{"type", "system"}, {"subtype", "task_progress"}, {"task_id", "k1"}, {"description", "Running the linker"},
                           {"usage", QJsonObject{{"total_tokens", 2000}, {"tool_uses", 3}, {"duration_ms", 900}}}, {"last_tool_name", "Bash"}}));
        job = *Registry::instance().job(id);
        QVERIFY2(job.said.contains("Running the linker") && job.said.contains("3 tool use") && job.said.contains("Bash"), qPrintable(job.said));
        QCOMPARE(job.percent, -1);   // (How much is said; how far is not.)

        // Its end: and nothing after it changes that.
        s.handleLine(line(ended("k1", "completed", "It built.")));
        job = *Registry::instance().job(id);
        QCOMPARE(job.status, Status::Finished);
        QCOMPARE(job.percent, 100);
        QCOMPARE(job.outcome, QStringLiteral("It built."));
        QCOMPARE(job.outputFile, QStringLiteral("/tmp/k1.output"));
        QVERIFY(job.ended.isValid());
        const QDateTime end = job.ended;
        s.handleLine(line(patched("k1", "failed")));
        s.handleLine(line(patched("k1", "running")));
        job = *Registry::instance().job(id);
        QCOMPARE(job.status, Status::Finished);
        QCOMPARE(job.ended, end);

        // Each way to end; an agent resumed is a run of its own, the first
        // as it ended.
        s.handleLine(line(started("k2", "Fail it", "local_agent")));
        s.handleLine(line(ended("k2", "failed", "exit 3")));
        const QString second = Registry::instance().taskJob(s.caller(), "k2");
        QCOMPARE(Registry::instance().job(second)->status, Status::Failed);
        QCOMPARE(Registry::instance().job(second)->kind, QStringLiteral("agent"));
        s.handleLine(line(started("k3", "Kill it")));
        s.handleLine(line(patched("k3", "killed")));
        QCOMPARE(Registry::instance().job(Registry::instance().taskJob(s.caller(), "k3"))->status, Status::Stopped);
        s.handleLine(line(started("k2", "Fail it again", "local_agent")));
        QVERIFY(Registry::instance().taskJob(s.caller(), "k2") != second);
        QCOMPARE(Registry::instance().job(second)->status, Status::Failed);

        // What the program says is no activity is left out; an end of what
        // it never named is shown, from its notification.
        QJsonObject watcher = started("w1", "Watching");
        watcher.insert("ambient", true);
        s.handleLine(line(watcher));
        QVERIFY(Registry::instance().taskJob(s.caller(), "w1").isEmpty());
        QJsonObject resumed = ended("old", "stopped", "From before");
        resumed.insert("reason", "worker_restart");
        s.handleLine(line(resumed));
        const auto old = Registry::instance().job(Registry::instance().taskJob(s.caller(), "old"));
        QVERIFY(old.has_value());
        QCOMPARE(old->status, Status::Stopped);
    }

    // What an end says, when it says something: not its name again, nor notes
    // meant for the model. And its time from the command's start, not its
    // task's, which comes seconds later.
    void whatATasksEndSaysIsItsOwn()
    {
        Session s;
        const auto job = [&s](const QString& task) { return *Registry::instance().job(Registry::instance().taskJob(s.caller(), task)); };
        s.handleLine(line(started("same", "Wait eight seconds")));
        s.handleLine(line(ended("same", "completed", "Wait eight seconds")));
        QCOMPARE(job("same").outcome, QString());
        s.handleLine(line(started("said", "Build")));
        s.handleLine(line(ended("said", "failed", "failed with exit code 3")));
        QCOMPARE(job("said").outcome, QStringLiteral("failed with exit code 3"));
        // (As Claude Code 2.1.311's schema has it: with 'handback', its summary
        // is "harness notes written for the model".)
        s.handleLine(line(started("agent", "Read it", "local_agent")));
        QJsonObject handed = ended("agent", "completed", "This agent's report was delivered to you as a message from \"a2e7\" (its SubagentHandback call).");
        handed.insert("handback", "delivered");
        s.handleLine(line(handed));
        QVERIFY2(!job("agent").outcome.contains("a2e7") && !job("agent").outcome.contains("SubagentHandback"), qPrintable(job("agent").outcome));
        QVERIFY(!job("agent").outcome.isEmpty());

        // A command that became a task later: from its tool use. (Before and
        // after, not how long: the clock is only asked which came first.)
        s.handleLine(line({{"type", "assistant"},
                           {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_use"}, {"id", "t9"}, {"name", "Bash"},
                                                                                      {"input", QJsonObject{{"command", "sleep 8"}}}}}}}}}));
        QTest::qWait(30);
        const QDateTime afterTheToolUse = QDateTime::currentDateTime().addMSecs(-10);
        QJsonObject late = started("late", "Sleep");
        late.insert("tool_use_id", "t9");
        s.handleLine(line(late));
        QVERIFY2(job("late").began < afterTheToolUse, qPrintable(job("late").began.toString(Qt::ISODateWithMs)));
        // One whose tool use is not known: from now.
        QJsonObject unknown = started("unknown", "Sleep");
        unknown.insert("tool_use_id", "t-never");
        s.handleLine(line(unknown));
        QVERIFY(job("unknown").began >= afterTheToolUse);
    }

    // What ngspice prints as it goes, by the bytes a real run wrote.
    void ngspicesPercentageIsRead()
    {
        // ngspice-46 of Ngspice_OpenVAF_Enhancements, a transient, as it was read.
        QCOMPARE(Ngspice::lastPercentIn(" Reference value :  2.64239e+01  [======                  ]  26%\r"), 26);
        // Several in one read, each ending in \r: the last.
        QCOMPARE(Ngspice::lastPercentIn(" Reference value :  5.26000e-01  [======                  ]  26%\r"
                                        " Reference value :  1.05032e+00  [=============           ]  53%\r"
                                        " Reference value :  1.58150e+00  [===================     ]  79%\r"),
                 79);
        QCOMPARE(Ngspice::lastPercentIn("Doing analysis at TEMP = 27\nInitial Transient Solution\n"
                                        " Reference value :  2.00000e+00  [========================] 100%\r\nNo. of Data Rows : 1000008\n"),
                 100);
        // An empty bar is a true nought.
        QCOMPARE(Ngspice::lastPercentIn(" Reference value :  0.00000e+00  [                        ]   0%\r"), 0);
        // A sweep's line: the bar's, of the whole, not the sample's in brackets.
        QCOMPARE(Ngspice::lastPercentIn(" montecarlo: sample  3/100  [===                     ]  12%   (tran  80%)     \r"), 12);
        // The form ngspice has had, at a line's start, not only a read's.
        QCOMPARE(Ngspice::lastPercentIn("%42.00%\r"), 42);
        QCOMPARE(Ngspice::lastPercentIn("Circuit: x\n%7.50%\r%42.60%\r"), 43);
        // What says none: no bar's length, a line of a circuit's, a part
        // of one; past the whole.
        QCOMPARE(Ngspice::lastPercentIn(" Reference value :  2.64239e+01\r"), -1);
        QCOMPARE(Ngspice::lastPercentIn("tolerance 5% of [v(out)] 50%\n"), -1);
        QCOMPARE(Ngspice::lastPercentIn("R1 a b 10k ; 5%\n"), -1);
        QCOMPARE(Ngspice::lastPercentIn(" Reference value :  2.6  [=====   ]  2"), -1);
        QCOMPARE(Ngspice::lastPercentIn("[===] 900%\r"), -1);
        QCOMPARE(Ngspice::lastPercentIn(QString()), -1);
    }

    // Started moves on to running only because it has not ended.
    void aTaskBegunAndNotEndedRuns()
    {
        Session s;
        s.handleLine(line(started("k1", "Build")));
        const QString id = onlyJob();
        QCOMPARE(Registry::instance().job(id)->status, Status::Started);
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(id)->status, Status::Running, 10000);
    }

    // The window shows a percentage only where there is one.
    void aRealPercentageAndAnUnknownOne()
    {
        const QString known = aJob("Counts", 42);
        const QString unknown = aJob("Cannot count");
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        const int k = w->rowOf(known), u = w->rowOf(unknown);
        QVERIFY(k >= 0 && u >= 0);
        QCOMPARE(barOf(w, k)->maximum(), 100);
        QCOMPARE(barOf(w, k)->value(), 42);
        QCOMPARE(percentOf(w, k)->text(), QStringLiteral("42 %"));
        // Busy, and says so.
        QCOMPARE(barOf(w, u)->minimum(), 0);
        QCOMPARE(barOf(w, u)->maximum(), 0);
        QCOMPARE(percentOf(w, u)->text(), QStringLiteral("unknown"));
        QCOMPARE(percentOf(w, u)->toolTip(), QStringLiteral("It says none."));

        // Live.
        Registry::instance().update(known, [](Job& job) { job.percent = 57; });
        QCOMPARE(barOf(w, k)->value(), 57);
        QCOMPARE(percentOf(w, k)->text(), QStringLiteral("57 %"));
        // Past the ends: held within them.
        Registry::instance().update(known, [](Job& job) { job.percent = 900; });
        QCOMPARE(Registry::instance().job(known)->percent, 100);
        Registry::instance().update(known, [](Job& job) { job.percent = -12; });
        QCOMPARE(Registry::instance().job(known)->percent, -1);

        // Ended without having said: neither a full bar nor an empty one.
        Registry::instance().update(unknown, [](Job& job) { job.status = Status::Stopped; });
        QVERIFY(!barOf(w, u)->isVisibleTo(w));
        QCOMPARE(percentOf(w, u)->text(), QStringLiteral("-"));
        // Stopped part way: as far as it got.
        const QString part = aJob("Part way", 30);
        Registry::instance().update(part, [](Job& job) { job.status = Status::Stopped; });
        QCOMPARE(percentOf(w, w->rowOf(part))->text(), QStringLiteral("30 %"));
        QCOMPARE(barOf(w, w->rowOf(part))->value(), 30);

        // Finished, percentage or not: all of it.
        const QString whole = aJob("Whole");
        Registry::instance().update(whole, [](Job& job) {
            job.status = Status::Finished;
            job.percent = 100;
        });
        QCOMPARE(percentOf(w, w->rowOf(whole))->text(), QStringLiteral("100 %"));

        // The tools say the same.
        const QJsonObject u2 = toJson(*Registry::instance().job(unknown), 0, false);
        QVERIFY(u2.value("percent").isNull());
        QCOMPARE(u2.value("status").toString(), QStringLiteral("stopped"));
        QCOMPARE(toJson(*Registry::instance().job(part), 0, false).value("percent").toInt(), 30);
    }

    // Stop asks the program, and says stopped once the program says so.
    void stopAsksAndWaitsForTheEnd()
    {
#ifdef Q_OS_WIN
        QSKIP("a shell script stands in for the program");
#endif
        Session s;
        s.setProgram(fake());
        s.setWorkingDirectory(dir.path());
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Build"));
        QVERIFY(turns.wait(10000));
        const QString id = onlyJob();
        QVERIFY(!id.isEmpty());
        QVERIFY(Registry::instance().job(id)->canStop);
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QToolButton* stop = stopOf(w, w->rowOf(id));
        QVERIFY(stop->isEnabled());
        QVERIFY(stop->isVisibleTo(w));
        QTest::mouseClick(stop, Qt::LeftButton);
        // Asked, by the task's own id...
        QCOMPARE(Registry::instance().job(id)->stopAsked, true);
        QTRY_VERIFY_WITH_TIMEOUT(read("jobs-in").contains("stop_task"), 10000);
        bool asked = false;
        for (const QString& each : read("jobs-in").split('\n', Qt::SkipEmptyParts)) {
            const QJsonObject request = QJsonDocument::fromJson(each.toUtf8()).object().value("request").toObject();
            if (request.value("subtype").toString() == "stop_task") {
                QCOMPARE(request.value("task_id").toString(), QStringLiteral("k1"));
                asked = true;
            }
        }
        QVERIFY(asked);
        // ... and stopped on the program's word.
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(id)->status, Status::Stopped, 10000);
        QCOMPARE(w->table()->item(w->rowOf(id), ClaudeJobsWindow::Status)->text(), QStringLiteral("stopped"));
        QVERIFY(!stopOf(w, w->rowOf(id))->isVisibleTo(w));
        QVERIFY(Registry::instance().job(id)->ended.isValid());
    }

    // Asked, and nothing says it ended: never called stopped.
    void aStopWithNoEndIsNotAStop()
    {
#ifdef Q_OS_WIN
        QSKIP("a shell script stands in for the program");
#endif
        Registry::instance().setPatience(300);
        Session s;
        s.setProgram(fake());
        s.setWorkingDirectory(dir.path());
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Stubborn"));
        QVERIFY(turns.wait(10000));
        const QString id = onlyJob();
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(Registry::instance().stop(id));
        QCOMPARE(Registry::instance().job(id)->status, Status::Stopping);
        QToolButton* stop = stopOf(w, w->rowOf(id));
        QVERIFY(!stop->isEnabled());
        QCOMPARE(stop->text(), QStringLiteral("Stopping"));
        // The program's "success" says only that it was asked (it says that of
        // a task over already). Past the patience: as it was, Stop on again.
        QTRY_VERIFY_WITH_TIMEOUT(Registry::instance().job(id)->status != Status::Stopping, 10000);
        const Job job = *Registry::instance().job(id);
        QVERIFY(!isOver(job.status));
        QVERIFY2(job.said.contains("has not stopped"), qPrintable(job.said));
        QVERIFY(!job.stopAsked);
        QVERIFY(stopOf(w, w->rowOf(id))->isEnabled());
    }

    // A job's kill, when it has one, is Kill's; its Stop its stop. A kill
    // that cannot be asked while it stops leaves it Stopping, and its
    // patience still runs out.
    void aKillOfItsOwn()
    {
        Registry::instance().setPatience(300);
        QStringList asked;
        Job job;
        job.source = "user";
        job.kind = "simulation";
        job.name = "Optimizing";
        job.status = Status::Running;
        job.canStop = true;
        bool killable = true;
        const QString id = Registry::instance().add(
            job,
            [&asked] {
                asked << "stop";
                return true;
            },
            [&asked, &killable] {
                asked << "kill";
                return killable;
            });
        QVERIFY(Registry::instance().stop(id));
        QCOMPARE(asked, QStringList({"stop"}));
        QVERIFY(Registry::instance().kill(id));
        QCOMPARE(asked, QStringList({"stop", "kill"}));
        killable = false;
        QString why;
        QVERIFY(!Registry::instance().kill(id, &why));
        QCOMPARE(why, QStringLiteral("It could not be killed."));
        QCOMPARE(Registry::instance().job(id)->status, Status::Stopping);
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(id)->status, Status::Running, 5000);
        QVERIFY2(Registry::instance().job(id)->said.contains("has not stopped"), qPrintable(Registry::instance().job(id)->said));
        // Killed first: its kill, not its stop.
        killable = true;
        asked.clear();
        QVERIFY(Registry::instance().kill(id));
        QCOMPARE(asked, QStringList({"kill"}));
        QCOMPARE(Registry::instance().job(id)->status, Status::Stopping);
        QVERIFY(Registry::instance().job(id)->stopAsked);
        // Killed while it stops: its patience from the kill, not the stop.
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(id)->status, Status::Running, 5000);
        Registry::instance().setPatience(2000);
        QVERIFY(Registry::instance().stop(id));
        QTest::qWait(1500);
        QVERIFY(Registry::instance().kill(id));
        QTest::qWait(1000);   // (2.5 s from the stop, 1 s from the kill)
        QCOMPARE(Registry::instance().job(id)->status, Status::Stopping);
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(id)->status, Status::Running, 5000);
        Registry::instance().setPatience(300);
        // Refused at once: said as a kill.
        killable = false;
        QVERIFY(!Registry::instance().kill(id, &why));
        QCOMPARE(why, QStringLiteral("It could not be killed."));
        QCOMPARE(Registry::instance().job(id)->status, Status::Running);
        killable = true;
        // With none of its own, Kill asks its stop.
        int stops = 0;
        const QString plain = aJob("Plain", -1, [&stops] {
            ++stops;
            return true;
        });
        QVERIFY(Registry::instance().kill(plain));
        QVERIFY(Registry::instance().kill(plain));
        QCOMPARE(stops, 2);
    }

    void aStopRefusedIsSaid()
    {
#ifdef Q_OS_WIN
        QSKIP("a shell script stands in for the program");
#endif
        Session s;
        s.setProgram(fake());
        s.setWorkingDirectory(dir.path());
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Refuse"));
        QVERIFY(turns.wait(10000));
        const QString id = onlyJob();
        QVERIFY(Registry::instance().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(Registry::instance().job(id)->status != Status::Stopping, 10000);
        const Job job = *Registry::instance().job(id);
        QVERIFY(!isOver(job.status));
        QVERIFY2(job.said.contains("No such task"), qPrintable(job.said));
        // (Refused, it restarts nothing: the session's own refusals do.)
        QVERIFY(s.isRunning());
    }

    // No program to ask: refused at once, nothing changed.
    void aStopThatCannotBeAskedGoesNowhere()
    {
        Session s;
        s.handleLine(line(started("k1", "Build")));   // (with no program running)
        const QString id = onlyJob();
        QString why;
        QVERIFY(!Registry::instance().stop(id, &why));
        QVERIFY(!why.isEmpty());
        QVERIFY(!isOver(Registry::instance().job(id)->status));

        // A job with no way to stop: its button off, and why.
        const QString stuck = aJob("Stuck");
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QToolButton* stop = stopOf(w, w->rowOf(stuck));
        QVERIFY(!stop->isEnabled());
        QCOMPARE(stop->toolTip(), QStringLiteral("It has no way to stop."));
        QVERIFY(!Registry::instance().stop(stuck, &why));
        QCOMPARE(why, QStringLiteral("It has no way to stop."));
        QVERIFY(toJson(*Registry::instance().job(stuck), 0, false).value("why_no_stop").toString().contains("no way"));
    }

    // Stops only the job asked for.
    void stopStopsThatJobAlone()
    {
        int first = 0, second = 0;
        const QString a = aJob("First", -1, [&first] {
            ++first;
            return true;
        });
        const QString b = aJob("Second", -1, [&second] {
            ++second;
            return true;
        });
        QVERIFY(Registry::instance().stop(b));
        QCOMPARE(first, 0);
        QCOMPARE(second, 1);
        QCOMPARE(Registry::instance().job(a)->status, Status::Running);
        QCOMPARE(Registry::instance().job(b)->status, Status::Stopping);
        // Asked again: asked once.
        QVERIFY(Registry::instance().stop(b));
        QCOMPARE(second, 1);
    }

    // The details of a job going, scrolled down: on the same line still as
    // its text changes (its time, each second; its percentage; its end),
    // with lines that wrap above it; what is selected on its words; another
    // job's from its top. (Written whole each second they went back up, and
    // with the bar's value set back they drifted down: the bar's value is
    // the same, the line under it not, so the line at the top is what is
    // compared.)
    void theDetailsStayWhereTheyAreScrolled()
    {
        QTest::failOnWarning(QRegularExpression("QTextCursor"));
        QStringList many;
        for (int i = 0; i < 200; ++i)
            many << (i % 5 == 0 ? QStringLiteral("line %1, long: %2").arg(i).arg(QStringLiteral("words that wrap ").repeated(40))
                                : QStringLiteral("line %1 of what it runs").arg(i));
        const QString going = aJob("Going", 10);   // (no way to stop: a line of why, gone at its end)
        Registry::instance().update(going, [&many](Job& job) {
            job.detail = many.join('\n');
            job.began = QDateTime::currentDateTime().addSecs(-5);
        });
        const QString other = aJob("Other", 20);
        Registry::instance().update(other, [&many](Job& job) { job.detail = many.join('\n'); });
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->table()->selectRow(w->rowOf(going));
        QPlainTextEdit* details = w->details();
        QVERIFY(!details->document()->isUndoRedoEnabled());   // (written over each second: no undo steps)
        QScrollBar* bar = details->verticalScrollBar();
        const auto topLine = [details, bar] { return details->document()->findBlockByLineNumber(bar->value()).text(); };
        QVERIFY(bar->maximum() > 40);
        bar->setValue(bar->maximum() / 2);
        const QString atTop = topLine();
        QVERIFY2(atTop.startsWith("line "), qPrintable(atTop));
        QTextCursor chosen(details->document());
        chosen.setPosition(details->toPlainText().indexOf("line 121 "));
        chosen.setPosition(details->toPlainText().indexOf("line 122 "), QTextCursor::KeepAnchor);
        details->setTextCursor(chosen);
        bar->setValue(bar->maximum() / 2);
        const QString line = topLine();
        const QString selected = details->textCursor().selectedText();
        QCOMPARE(selected, QStringLiteral("line 121 of what it runs") + QChar(0x2029));
        // Written again thirteen times, its time and its percentage changing
        // length: the same line at the top, the same words selected.
        const int seconds[] = {15, 115, 125, 5, 3600, 15, 59, 61, 7, 600, 3599, 3661, 20};
        int percent = 10;
        for (const int s : seconds) {
            percent = percent == 9 ? 11 : 9;
            Registry::instance().update(going, [s, percent](Job& job) {
                job.began = QDateTime::currentDateTime().addSecs(-s);
                job.percent = percent;
            });
            QVERIFY(details->toPlainText().contains(QStringLiteral("%1 %").arg(percent)));
            QCOMPARE(topLine(), line);
            QCOMPARE(details->textCursor().selectedText(), selected);
        }
        // A line come above it (what it last said), then one gone: the view
        // goes with its line.
        Registry::instance().update(going, [](Job& job) { job.said = QStringLiteral("Filling the matrix."); });
        QVERIFY(details->toPlainText().contains("Last said: Filling the matrix."));
        QCOMPARE(topLine(), line);
        QCOMPARE(details->textCursor().selectedText(), selected);
        // (One character of two halves changed for another sharing its first
        // half: the text right. Qt writes it right from the second half too;
        // the window writes whole characters.)
        Registry::instance().update(going, [](Job& job) { job.said = QString::fromUtf8("Filling \U0001F600 the matrix."); });
        Registry::instance().update(going, [](Job& job) { job.said = QString::fromUtf8("Filling \U0001F601 the matrix."); });
        QVERIFY(details->toPlainText().contains(QString::fromUtf8("Last said: Filling \U0001F601 the matrix.\n")));
        QCOMPARE(details->document()->findBlockByNumber(details->document()->find(QStringLiteral("Last said")).blockNumber()).text(),
                 QString::fromUtf8("Last said: Filling \U0001F601 the matrix."));
        QCOMPARE(topLine(), line);
        Registry::instance().update(going, [](Job& job) { job.said.clear(); });
        QVERIFY(!details->toPlainText().contains("Last said: "));
        QCOMPARE(topLine(), line);
        // Its end: an Ended line and its outcome come above, the line of why
        // no Stop gone; still the same line at the top, the same words.
        Registry::instance().update(going, [](Job& job) {
            job.status = Status::Finished;
            job.ended = QDateTime::currentDateTime();
            job.outcome = QStringLiteral("It converged.");
        });
        QVERIFY(details->toPlainText().contains("Ended: "));
        QVERIFY(details->toPlainText().contains("Outcome: It converged."));
        QCOMPARE(topLine(), line);
        QCOMPARE(details->textCursor().selectedText(), selected);
        // Shorter than where it was: what is left, and no cursor past it.
        Registry::instance().update(going, [](Job& job) { job.detail = QStringLiteral("short"); });
        QVERIFY(details->toPlainText().endsWith("\nshort"));
        QVERIFY(details->textCursor().position() <= details->toPlainText().size());
        // Another job: from its top.
        Registry::instance().update(going, [&many](Job& job) { job.detail = many.join('\n'); });
        bar->setValue(bar->maximum() / 2);
        w->table()->selectRow(w->rowOf(other));
        QVERIFY(details->toPlainText().startsWith("Other"));
        QCOMPARE(bar->value(), 0);
    }

    // Characters the document gives back other than written, near the end
    // of the details: the view and the selection stay as the time changes.
    // (Compared with what the document gave back, the text never matched:
    // the span written over ran from the time to them each second, and the
    // view and the selection went with it to the end.)
    void oddCharactersLeaveTheDetailsWhereTheyAre_data()
    {
        QTest::addColumn<QString>("odd");
        QTest::newRow("no-break space") << QString(QChar(0x00a0));
        QTest::newRow("return and line feed") << QStringLiteral("\r\n");
        QTest::newRow("line separator") << QString(QChar(0x2028));
        QTest::newRow("lone return") << QStringLiteral("\r");
    }
    void oddCharactersLeaveTheDetailsWhereTheyAre()
    {
        QFETCH(QString, odd);
        QTest::failOnWarning(QRegularExpression("QTextCursor"));
        QStringList many;
        for (int i = 0; i < 200; ++i)
            many << (i % 5 == 0 ? QStringLiteral("line %1, long: %2").arg(i).arg(QStringLiteral("words that wrap ").repeated(40))
                                : QStringLiteral("line %1 of what it runs").arg(i));
        many[195] = QStringLiteral("line 195 with") + odd + QStringLiteral("this in it");
        const QString going = aJob("Going", 10);
        // (Below what changes, and above it: in why it cannot be stopped,
        // a line before its time.)
        Registry::instance().update(going, [&many, &odd](Job& job) {
            job.detail = many.join('\n');
            job.began = QDateTime::currentDateTime().addSecs(-5);
            job.whyNoStop = QStringLiteral("It has") + odd + QStringLiteral("no way to stop.");
        });
        const QString other = aJob("Other");
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        // (Chosen after another: its details written whole, with them in.)
        w->table()->selectRow(w->rowOf(other));
        w->table()->selectRow(w->rowOf(going));
        QPlainTextEdit* details = w->details();
        QScrollBar* bar = details->verticalScrollBar();
        const auto topLine = [details, bar] { return details->document()->findBlockByLineNumber(bar->value()).text(); };
        bar->setValue(bar->maximum() / 2);
        QTextCursor chosen(details->document());
        chosen.setPosition(details->toPlainText().indexOf("line 121 "));
        chosen.setPosition(details->toPlainText().indexOf("line 122 "), QTextCursor::KeepAnchor);
        details->setTextCursor(chosen);
        bar->setValue(bar->maximum() / 2);
        const QString line = topLine();
        const QString selected = details->textCursor().selectedText();
        QCOMPARE(selected, QStringLiteral("line 121 of what it runs") + QChar(0x2029));
        for (const int seconds : {15, 115, 125}) {
            Registry::instance().update(going, [seconds](Job& job) { job.began = QDateTime::currentDateTime().addSecs(-seconds); });
            QCOMPARE(topLine(), line);
            QCOMPARE(details->textCursor().selectedText(), selected);
            QVERIFY(details->document()->find(QStringLiteral("Time: ")).block().text().startsWith(QStringLiteral("Time: ")));
        }
        QVERIFY(details->toPlainText().contains(QStringLiteral("Time: 2 min 5 s\n")));
        // What is shown: as written, a line's end of either kind one break.
        // (As the document gives it back: a no-break space a space, a line
        // separator a line's end.)
        const QString as = odd == QChar(0x00a0) ? QStringLiteral(" ") : QStringLiteral("\n");
        const QString shown = details->toPlainText();
        QVERIFY2(shown.contains(QStringLiteral("Why no Stop: It has") + as + QStringLiteral("no way to stop.\n")), qPrintable(shown.left(300)));
        QVERIFY(shown.contains(QStringLiteral("line 195 with") + as + QStringLiteral("this in it")));
        // And written again by its time: still so.
        Registry::instance().update(going, [](Job& job) { job.began = QDateTime::currentDateTime().addSecs(-3); });
        QVERIFY(details->toPlainText().contains(QStringLiteral("Time: 3 s\n")));
        QCOMPARE(topLine(), line);
    }

    // The chosen row hidden by the filter: nothing is chosen - no details of a
    // job the list does not show, Show and Kill off - until it is shown again.
    void aHiddenChosenRowShowsNoDetails()
    {
        Job job;
        job.source = "user";
        job.kind = "simulation";
        job.name = "Mine";
        job.status = Status::Running;
        job.canStop = true;
        const QString mine = Registry::instance().add(job, [] { return true; });
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        w->table()->setCurrentCell(w->rowOf(mine), ClaudeJobsWindow::Name);
        QVERIFY(w->details()->toPlainText().startsWith("Mine\n"));
        QVERIFY(w->killButton()->isEnabled());
        w->setFilter(ClaudeJobsWindow::Claudes);
        QVERIFY(w->table()->isRowHidden(w->rowOf(mine)));
        QCOMPARE(w->details()->toPlainText(), QString());
        QVERIFY(!w->killButton()->isEnabled());
        // Its time goes on: still nothing.
        Registry::instance().update(mine, [](Job& j) { j.percent = 40; });
        for (QTimer* clock : w->findChildren<QTimer*>())
            if (clock->interval() == 1000) QVERIFY(QMetaObject::invokeMethod(clock, "timeout"));
        QCOMPARE(w->details()->toPlainText(), QString());
        // Shown again: its details back.
        w->setFilter(ClaudeJobsWindow::AllJobs);
        QVERIFY(w->details()->toPlainText().startsWith("Mine\n"));
        QVERIFY2(w->details()->toPlainText().contains("40 %"), qPrintable(w->details()->toPlainText()));
        QVERIFY(w->killButton()->isEnabled());
        // Chosen still, though no longer selected (a click with Ctrl takes
        // the selection off); ended and cleared away: its details go with it.
        QTableWidget* t = w->table();
        QTest::mouseClick(t->viewport(), Qt::LeftButton, Qt::ControlModifier, t->visualItemRect(t->item(w->rowOf(mine), ClaudeJobsWindow::Name)).center());
        QCOMPARE(t->selectedItems().size(), 0);
        QCOMPARE(t->currentRow(), w->rowOf(mine));
        Registry::instance().update(mine, [](Job& j) { j.status = Status::Finished; });
        QTest::mouseClick(w->clearButton(), Qt::LeftButton);
        QCOMPARE(w->rowOf(mine), -1);
        QVERIFY2(!w->details()->toPlainText().startsWith("Mine\n"), qPrintable(w->details()->toPlainText()));
    }

    // Kill, below the table: the chosen row's job killed, there however
    // narrow the window (the row's Stop, the last column, was out of sight
    // where the table scrolled); on while a stop has not ended it, and asked
    // again.
    void killStopsTheChosenJob()
    {
        int first = 0, second = 0;
        const QString a = aJob("First", -1, [&first] {
            ++first;
            return true;
        });
        const QString b = aJob("Second", -1, [&second] {
            ++second;
            return true;
        });
        const QString stuck = aJob("Stuck");
        const QString refusing = aJob("Refusing", -1, [] { return false; });
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->resize(w->minimumSize());
        QPushButton* kill = w->killButton();
        QVERIFY(kill != nullptr);
        QVERIFY(kill->isVisible());
        QVERIFY(w->rect().contains(QRect(kill->mapTo(w, QPoint(0, 0)), kill->size())));
        // (In the row of buttons, beside Show.)
        QCOMPARE(kill->mapTo(w, kill->rect().center()).y(), w->showButton()->mapTo(w, w->showButton()->rect().center()).y());
        QVERIFY(kill->mapTo(w, QPoint(0, 0)).x() > w->showButton()->mapTo(w, QPoint(0, 0)).x());
        QCOMPARE(kill->text(), QStringLiteral("Kill"));
        // Nothing chosen: off.
        w->table()->setCurrentCell(-1, -1);
        QVERIFY(!kill->isEnabled());
        // The second chosen: on, named; clicked, that job alone asked.
        w->table()->selectRow(w->rowOf(b));
        QVERIFY(kill->isEnabled());
        QVERIFY2(kill->toolTip().contains("Second"), qPrintable(kill->toolTip()));
        QTest::mouseClick(kill, Qt::LeftButton);
        QCOMPARE(first, 0);
        QCOMPARE(second, 1);
        QCOMPARE(Registry::instance().job(a)->status, Status::Running);
        QCOMPARE(Registry::instance().job(b)->status, Status::Stopping);
        // Asked: the row's Stop off until its end is seen (or the patience
        // runs out); Kill on, and asks again.
        QCOMPARE(stopOf(w, w->rowOf(b))->text(), QStringLiteral("Stopping"));
        QVERIFY(!stopOf(w, w->rowOf(b))->isEnabled());
        QVERIFY(kill->isEnabled());
        QVERIFY2(kill->toolTip().contains("has not ended yet"), qPrintable(kill->toolTip()));
        QTest::mouseClick(kill, Qt::LeftButton);
        QCOMPARE(second, 2);
        QCOMPARE(Registry::instance().job(b)->status, Status::Stopping);
        // (The row's Stop does not ask again.)
        QVERIFY(Registry::instance().stop(b));
        QCOMPARE(second, 2);
        Registry::instance().update(b, [](Job& job) { job.status = Status::Stopped; });
        QVERIFY(!kill->isEnabled());
        QCOMPARE(kill->toolTip(), QStringLiteral("It has ended already."));
        // One with no way to stop: off, and why.
        w->table()->selectRow(w->rowOf(stuck));
        QVERIFY(!kill->isEnabled());
        QCOMPARE(kill->toolTip(), QStringLiteral("It has no way to stop."));
        // One that cannot be asked: said below, still going.
        w->table()->selectRow(w->rowOf(refusing));
        QVERIFY(kill->isEnabled());
        QVERIFY(!w->killChosen());
        QCOMPARE(w->summary()->text(), QStringLiteral("It could not be killed."));
        QCOMPARE(Registry::instance().job(refusing)->status, Status::Running);
        // The first, chosen and then hidden by the filter: off.
        w->table()->selectRow(w->rowOf(a));
        QVERIFY(kill->isEnabled());
        w->setFilter(ClaudeJobsWindow::Yours);   // (Claude's, these)
        QVERIFY(!kill->isEnabled());
        w->setFilter(ClaudeJobsWindow::AllJobs);
        QCOMPARE(first, 0);
    }

    // The program ending says nothing of how its tasks ended.
    void theProgramEndingLosesItsTasks()
    {
#ifdef Q_OS_WIN
        QSKIP("a shell script stands in for the program");
#endif
        {
            Session s;
            s.setProgram(fake());
            s.setWorkingDirectory(dir.path());
            QSignalSpy turns(&s, &Session::turnFinished);
            QVERIFY(s.send("Build"));
            QVERIFY(turns.wait(10000));
            const QString id = onlyJob();
            s.stop();
            const Job job = *Registry::instance().job(id);
            QCOMPARE(job.status, Status::Lost);
            QVERIFY(!job.canStop);
            QVERIFY2(job.said.contains("without saying"), qPrintable(job.said));
            QVERIFY(job.ended.isValid());
        }
        // A session gone (its tab closed) too.
        Registry::instance().reset();
        auto s = std::make_unique<Session>();
        s->handleLine(line(started("k1", "Build")));
        const QString id = onlyJob();
        s.reset();
        QCOMPARE(Registry::instance().job(id)->status, Status::Lost);
    }

    // Only those over.
    void clearFinishedLeavesWhatRuns()
    {
        const QString going = aJob("Going", 10);
        const QString queued = [] {
            Job job;
            job.name = "Waiting";
            job.status = Status::Queued;
            return Registry::instance().add(job);
        }();
        const QString stopping = aJob("Stopping", -1, [] { return true; });
        QVERIFY(Registry::instance().stop(stopping));
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(!w->clearButton()->isEnabled());   // (nothing over)
        QVERIFY2(w->summary()->text().contains("2 going") && w->summary()->text().contains("1 queued"), qPrintable(w->summary()->text()));
        for (const Status status : {Status::Finished, Status::Failed, Status::Stopped, Status::Lost}) {
            const QString over = aJob("Over");
            Registry::instance().update(over, [status](Job& job) { job.status = status; });
        }
        QVERIFY(w->clearButton()->isEnabled());
        QCOMPARE(w->table()->rowCount(), 7);
        QTest::mouseClick(w->clearButton(), Qt::LeftButton);
        QCOMPARE(w->table()->rowCount(), 3);
        QCOMPARE(Registry::instance().count(), 3);
        QVERIFY(w->rowOf(going) >= 0);
        QVERIFY(w->rowOf(queued) >= 0);
        QVERIFY(w->rowOf(stopping) >= 0);
        QVERIFY(!w->clearButton()->isEnabled());
        QCOMPARE(Registry::instance().clearFinished(), 0);
    }

    // The window: one, opened from the dock's menu, not modal, and a long name
    // does not widen it.
    void theMenuOpensOneWindow()
    {
        ClaudeCodePanel panel;
        panel.show();
        auto* menuButton = panel.findChild<QToolButton*>("claudeMenu");
        QMenu* menu = menuButton != nullptr ? menuButton->menu() : nullptr;
        if (menu == nullptr)
            for (QToolButton* b : panel.findChildren<QToolButton*>())
                if (b->menu() != nullptr && b->menu()->findChild<QAction*>("claudeShowBackgroundJobs") != nullptr) menu = b->menu();
        QVERIFY(menu != nullptr);
        auto* action = menu->findChild<QAction*>("claudeShowBackgroundJobs");
        QVERIFY(action != nullptr);
        QCOMPARE(action->text(), QStringLiteral("Show Background Jobs"));
        QVERIFY(ClaudeJobsWindow::existing() == nullptr);
        action->trigger();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        QVERIFY(w != nullptr);
        QVERIFY(w->isVisible());
        QVERIFY(w->isWindow());
        QVERIFY(!w->isModal());
        QCOMPARE(w->windowTitle(), QStringLiteral("Background Jobs"));
        QVERIFY(qobject_cast<QDialog*>(w) == nullptr);   // (no dialog that waits: QucsControl::openDialog())
        // Again: the same, brought back.
        w->hide();
        action->trigger();
        QCOMPARE(ClaudeJobsWindow::existing(), w);
        QVERIFY(w->isVisible());
        // Closed, it comes back the same way.
        w->close();
        QVERIFY(!w->isVisible());
        action->trigger();
        QCOMPARE(ClaudeJobsWindow::existing(), w);
        QVERIFY(w->isVisible());
        delete w;
    }

    // Every column's edge is dragged with the mouse; the Job column takes the
    // room the others leave until it is dragged itself; the widths come back.
    // (The Job column stretched, and its edge did not move.)
    void everyColumnCanBeResized()
    {
        aJob("A job", 40);
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        QTableWidget* table = w->table();
        QHeaderView* header = table->horizontalHeader();
        for (int c = 0; c < ClaudeJobsWindow::Columns; ++c)
            QVERIFY2(header->sectionResizeMode(c) == QHeaderView::Interactive, qPrintable(QString::number(c)));
        const auto total = [&w] {
            int sum = 0;
            for (int c = 0; c < ClaudeJobsWindow::Columns; ++c) sum += w->table()->columnWidth(c);
            return sum;
        };
        QVERIFY(w->nameFillsTheRoom());
        QTRY_COMPARE(total(), table->viewport()->width());
        // The window wider: the Job column with it.
        w->resize(w->width() + 200, w->height());
        QTRY_COMPARE(total(), table->viewport()->width());

        // A drag on an edge, as the user drags it: from the right edge of a
        // column, its width follows the mouse.
        const auto drag = [header](int column, int by) {
            const int edge = header->sectionViewportPosition(column) + header->sectionSize(column) - 1;
            const int y = header->height() / 2;
            QTest::mousePress(header->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(edge, y));
            for (int step = 1; step <= 4; ++step) QTest::mouseMove(header->viewport(), QPoint(edge + by * step / 4, y));
            QTest::mouseRelease(header->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(edge + by, y));
        };
        for (const int column : {int(ClaudeJobsWindow::Kind), int(ClaudeJobsWindow::StartedBy), int(ClaudeJobsWindow::Status),
                                 int(ClaudeJobsWindow::Progress), int(ClaudeJobsWindow::Began), int(ClaudeJobsWindow::Time),
                                 int(ClaudeJobsWindow::Stop)}) {
            const int before = table->columnWidth(column);
            const int name = table->columnWidth(ClaudeJobsWindow::Name);
            drag(column, 40);
            QVERIFY2(std::abs(table->columnWidth(column) - (before + 40)) <= 2,
                     qPrintable(QStringLiteral("column %1: %2 to %3").arg(column).arg(before).arg(table->columnWidth(column))));
            // The Job column gave it the room, and still fills what is left.
            QVERIFY(table->columnWidth(ClaudeJobsWindow::Name) < name);
            QCOMPARE(total(), table->viewport()->width());
            QVERIFY(w->nameFillsTheRoom());
        }
        // Narrower again.
        const int kind = table->columnWidth(ClaudeJobsWindow::Kind);
        drag(ClaudeJobsWindow::Kind, -30);
        QVERIFY(std::abs(table->columnWidth(ClaudeJobsWindow::Kind) - (kind - 30)) <= 2);

        // The Job column's own edge: it keeps the width it was given, and the
        // window no longer sizes it.
        const int name = table->columnWidth(ClaudeJobsWindow::Name);
        drag(ClaudeJobsWindow::Name, -60);
        QVERIFY2(std::abs(table->columnWidth(ClaudeJobsWindow::Name) - (name - 60)) <= 2,
                 qPrintable(QStringLiteral("%1 to %2").arg(name).arg(table->columnWidth(ClaudeJobsWindow::Name))));
        QVERIFY(!w->nameFillsTheRoom());
        const int sized = table->columnWidth(ClaudeJobsWindow::Name);
        w->resize(w->width() + 150, w->height());
        QApplication::processEvents();
        QCOMPARE(table->columnWidth(ClaudeJobsWindow::Name), sized);
        // Wider than the room: the table scrolls, the window stays as it is.
        const int windowWidth = w->width();
        drag(ClaudeJobsWindow::Name, 900);
        QApplication::processEvents();
        QVERIFY(total() > table->viewport()->width());
        QCOMPARE(w->width(), windowWidth);
        QVERIFY(w->minimumSizeHint().width() < 800);

        // Opened again: as the user left them.
        QList<int> widths;
        for (int c = 0; c < ClaudeJobsWindow::Columns; ++c) widths << table->columnWidth(c);
        delete w;
        w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        for (int c = 0; c < ClaudeJobsWindow::Columns; ++c) QCOMPARE(w->table()->columnWidth(c), widths.at(c));
        QVERIFY(!w->nameFillsTheRoom());
        QVERIFY(w->table()->horizontalHeader()->sectionResizeMode(ClaudeJobsWindow::Name) == QHeaderView::Interactive);
        // A kept state of no use (another set of columns): as the first time.
        delete w;
        QucsSettingsFile().setValue("ClaudeCode/backgroundJobsColumns", QByteArray("not a header's state"));
        w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        QVERIFY(w->nameFillsTheRoom());
        QTRY_COMPARE(total(), w->table()->viewport()->width());
    }

    void aLongNameDoesNotWidenTheWindow()
    {
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        const int before = w->minimumSizeHint().width();
        const int widthBefore = w->width();
        const QString name(290, QLatin1Char('x'));
        const QString id = aJob(name, 5);
        Registry::instance().update(id, [](Job& job) {
            job.conversation = QString(290, QLatin1Char('c'));
            job.said = QString(400, QLatin1Char('s'));
        });
        const QString words = QString("word ").repeated(1000);
        const QString later = aJob(words.left(300));
        Registry::instance().update(later, [&words](Job& job) { job.detail = words; });
        QApplication::processEvents();
        QCOMPARE(w->minimumSizeHint().width(), before);
        QCOMPARE(w->width(), widthBefore);
        QVERIFY(w->minimumWidth() < 500);
        // (Not only no wider than it was: a window of a few hundred pixels fits
        // a small screen.)
        QVERIFY2(before < 800, qPrintable(QString::number(before)));
        // What the window says below the list, whatever its length (why a
        // stop was refused), takes more lines, not more width.
        w->summary()->setText(words);
        QApplication::processEvents();
        QVERIFY2(w->minimumSizeHint().width() <= before, qPrintable(QString::number(w->minimumSizeHint().width())));
        QCOMPARE(w->width(), widthBefore);
        const QTableWidgetItem* item = w->table()->item(w->rowOf(id), ClaudeJobsWindow::Name);
        QCOMPARE(item->text(), name);   // (whole: the view cuts what it shows)
        QVERIFY(item->toolTip().startsWith(name));
        QVERIFY(!w->table()->wordWrap());

        // Its details, whole.
        w->table()->selectRow(w->rowOf(later));
        QVERIFY(w->details()->toPlainText().contains(words));
        // ...following the job.
        Registry::instance().update(later, [](Job& job) { job.outcome = "It said this."; });
        QVERIFY(w->details()->toPlainText().contains("It said this."));

        // Cut, a name without end from a damaged message.
        Session s;
        s.handleLine(line(started("long", QString(5000, QLatin1Char('n')))));
        const auto cut = Registry::instance().job(Registry::instance().taskJob(s.caller(), "long"));
        QVERIFY(cut->name.size() <= 300);
    }

    // Every conversation's jobs in one list, each named.
    void theTabsShareOneList()
    {
#ifdef Q_OS_WIN
        QSKIP("a shell script stands in for the program");
#endif
        ClaudeCodeTabs tabs;
        tabs.show();
        ClaudeCodePanel* first = tabs.current();
        QVERIFY(first != nullptr);
        ClaudeCodePanel* second = tabs.newConversation();
        QVERIFY(second != first);
        for (ClaudeCodePanel* p : {first, second}) {
            p->session()->setProgram(fake());
            p->session()->setWorkingDirectory(dir.path());
        }
        QSignalSpy turnsA(first->session(), &Session::turnFinished);
        QSignalSpy turnsB(second->session(), &Session::turnFinished);
        QVERIFY(first->session()->send("Build one"));
        QVERIFY(turnsA.wait(10000));
        QVERIFY(second->session()->send("Build two"));
        QVERIFY(turnsB.wait(10000));
        QCOMPARE(Registry::instance().count(), 2);   // (the same task id in each: two jobs)
        const QString a = Registry::instance().taskJob(first->session()->caller(), "k1");
        const QString b = Registry::instance().taskJob(second->session()->caller(), "k1");
        QVERIFY(!a.isEmpty() && !b.isEmpty() && a != b);

        // Named, as each tab is, and again when it is.
        Registry::instance().nameConversation(first->session()->caller(), "The first");
        Registry::instance().nameConversation(second->session()->caller(), "The second");
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(&tabs);
        QCOMPARE(w->table()->item(w->rowOf(a), ClaudeJobsWindow::Conversation)->text(), QStringLiteral("The first"));
        QCOMPARE(w->table()->item(w->rowOf(b), ClaudeJobsWindow::Conversation)->text(), QStringLiteral("The second"));
        QJsonObject o = toJson(*Registry::instance().job(b), second->session()->caller(), false);
        QVERIFY(o.value("yours").toBool());
        QVERIFY(!toJson(*Registry::instance().job(a), second->session()->caller(), false).contains("yours"));

        // Stopping one: the other runs on.
        QVERIFY(Registry::instance().stop(b));
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(b)->status, Status::Stopped, 10000);
        QVERIFY(!isOver(Registry::instance().job(a)->status));

        // Its tab closed: its row stays, and says it is lost.
        QVERIFY(tabs.closeConversation(first, false));
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(a)->status, Status::Lost, 10000);
        QVERIFY(w->rowOf(a) >= 0);
        QCOMPARE(w->table()->item(w->rowOf(a), ClaudeJobsWindow::Conversation)->text(), QStringLiteral("The first"));

        // One window, whichever tab asks.
        QCOMPARE(ClaudeJobsWindow::showWindow(second), w);
    }

    // Those that ended come back; what ran comes back lost.
    void whatEndedIsKept()
    {
        const QString file = dir.filePath("kept.json");
        QFile::remove(file);
        Registry::instance().setKept(file);
        const QString over = aJob("Solved", 100);
        Registry::instance().update(over, [](Job& job) {
            job.status = Status::Finished;
            job.outcome = "All solved.";
            job.detail = "the arguments";
        });
        const QString going = aJob("Still going", 12);
        Registry::instance().saveNow();
        Registry::instance().reset();
        QCOMPARE(Registry::instance().count(), 0);
        Registry::instance().setKept(file);
        QCOMPARE(Registry::instance().count(), 2);
        const QList<Job> jobs = Registry::instance().jobs();
        const Job newest = jobs.at(0), oldest = jobs.at(1);
        QCOMPARE(newest.name, QStringLiteral("Still going"));
        QCOMPARE(newest.status, Status::Lost);
        QCOMPARE(newest.percent, 12);
        QVERIFY(!newest.canStop);
        QVERIFY(newest.ended.isValid());
        QCOMPARE(oldest.name, QStringLiteral("Solved"));
        QCOMPARE(oldest.status, Status::Finished);
        QCOMPARE(oldest.outcome, QStringLiteral("All solved."));
        QCOMPARE(oldest.detail, QStringLiteral("the arguments"));
        QVERIFY(oldest.ended.isValid());
        // Cleared, it stays cleared.
        QCOMPARE(Registry::instance().clearFinished(), 2);
        Registry::instance().saveNow();
        Registry::instance().reset();
        Registry::instance().setKept(file);
        QCOMPARE(Registry::instance().count(), 0);
    }

    // What the file may hold that is no list of ours.
    void aDamagedFileIsNoList()
    {
        const QString file = dir.filePath("damaged.json");
        const auto holds = [&](const QByteArray& bytes) {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(bytes);
            f.close();
            Registry::instance().reset();
            Registry::instance().setKept(file);
        };
        for (const QByteArray& bad : {QByteArray("not json"), QByteArray("[1,2]"), QByteArray("{\"jobs\":7}"), QByteArray("{\"jobs\":[1,\"a\",null,{}]}"),
                                      QByteArray("{\"jobs\":[{\"status\":\"finished\"}]}")}) {
            holds(bad);
            QVERIFY(!QTest::currentTestFailed());
            QCOMPARE(Registry::instance().count(), 0);
        }
        // What a field holds that it should not: kept within bounds.
        holds(R"({"jobs":[{"name":"N","status":"no such","percent":999,"started":"never","ended":12}]})");
        QCOMPARE(Registry::instance().count(), 1);
        const Job job = Registry::instance().jobs().first();
        QCOMPARE(job.status, Status::Lost);
        QCOMPARE(job.percent, -1);
        QVERIFY(job.ended.isValid());
#ifndef Q_OS_WIN
        // A pipe where the file is: opening it would wait for ever (4a7186b).
        QFile::remove(file);
        QCOMPARE(mkfifo(QFile::encodeName(file).constData(), 0600), 0);
        Registry::instance().reset();
        Registry::instance().setKept(file);
        QCOMPARE(Registry::instance().count(), 0);
        Registry::instance().reset();
        QFile::remove(file);
#endif
    }

    // More than the list holds: the oldest over go first, none running before.
    void theListHasAnEnd()
    {
        const QString going = aJob("Oldest, going");
        for (int i = 0; i < Registry::kMost + 20; ++i) {
            const QString id = aJob(QStringLiteral("Over %1").arg(i));
            Registry::instance().update(id, [](Job& job) { job.status = Status::Finished; });
        }
        QCOMPARE(Registry::instance().count(), Registry::kMost);
        QVERIFY(Registry::instance().job(going).has_value());
        QVERIFY(Registry::instance().jobs().first().name.endsWith(QStringLiteral(" %1").arg(Registry::kMost + 19)));

        // A window open through it stays with the list.
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QCOMPARE(w->table()->rowCount(), Registry::kMost);
        aJob("One more");
        QCOMPARE(w->table()->rowCount(), Registry::kMost);
    }

    // Opt in (QUCS_JOBS_PICTURES=<folder>): the window in each theme, every
    // status in it, as pictures to look at - on a real display when run with
    // the platform's own plugin, not the offscreen one.
    void pictures()
    {
        const QString folder = qEnvironmentVariable("QUCS_JOBS_PICTURES");
        if (folder.isEmpty()) QSKIP("QUCS_JOBS_PICTURES names a folder for the pictures");
        const QString known = aJob("fem_solve: heater_transient.qfem", 42);
        Registry::instance().update(known, [](Job& job) {
            job.said = "42 % - time step 840 of 2000";
            job.conversation = "The heater's transient";
        });
        aJob("rf25_solve: an_rf_stack_with_a_very_long_name_that_goes_on_and_on_and_on_and_on_and_on_and_on_and_on_and_on_and_on_and_on_and_on_and_on.qrf25", 7);
        aJob("Build it all and run every test there is");
        const QString stuck = aJob("tune: amp.sch");
        Registry::instance().update(stuck, [](Job& job) { job.kind = "tune"; });
        Job queued;
        queued.kind = "simulation";
        queued.name = "simulate: amp.sch";
        queued.status = Status::Queued;
        queued.conversation = "The amplifier";
        Registry::instance().add(queued);
        const QString stopping = aJob("Agent: read the whole of the manual", -1, [] { return true; });
        Registry::instance().update(stopping, [](Job& job) { job.kind = "agent"; });
        Registry::instance().stop(stopping);
        for (const auto& [name, status, percent] : {std::tuple{"simulate: filter.sch", Status::Finished, 100}, std::tuple{"Make the docs", Status::Failed, -1},
                                                    std::tuple{"fem_solve: bent.qfem", Status::Stopped, 63}, std::tuple{"sleep 900", Status::Lost, -1}}) {
            const QString id = aJob(name, percent);
            Registry::instance().update(id, [status = status](Job& job) {
                job.status = status;
                job.kind = "command";
            });
        }
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        w->table()->selectRow(w->rowOf(known));
        QVERIFY(QTest::qWaitForWindowExposed(w));
        for (const Qt::ColorScheme scheme : {Qt::ColorScheme::Light, Qt::ColorScheme::Dark}) {
            QGuiApplication::styleHints()->setColorScheme(scheme);
            QTest::qWait(600);
            const QString file = QDir(folder).filePath(scheme == Qt::ColorScheme::Dark ? "jobs-dark.png" : "jobs-light.png");
            QVERIFY(w->grab().save(file));
            qInfo("%s (%s)", qPrintable(file), qPrintable(QGuiApplication::platformName()));
        }
        QGuiApplication::styleHints()->unsetColorScheme();
    }

    // Opt in (QUCS_JOBS_REAL=1): the real claude
    // program, Haiku, a command in the background stopped from the window. It
    // uses tokens, a few.
    void againstClaudeCodeItself()
    {
        if (qEnvironmentVariableIsEmpty("QUCS_JOBS_REAL")) QSKIP("QUCS_JOBS_REAL=1 runs the real program");
        qunsetenv("CLAUDE_CONFIG_DIR");   // (the user's sign-in: useIsolatedSettings took it away)
        Session s;
        const QString program = QStandardPaths::findExecutable("claude");
        QVERIFY(!program.isEmpty());
        s.setProgram(program);
        s.setModel("haiku");
        s.setPermissionMode("acceptEdits");
        QTemporaryDir work;
        s.setWorkingDirectory(work.path());
        connect(&s, &Session::notice, &s, [](const QString& text) { qInfo("notice: %s", qPrintable(text)); });
        connect(&s, &Session::stateChanged, &s, [](qucs_s::claude::State state, const QString& detail) {
            qInfo("state: %s %s", qPrintable(qucs_s::claude::stateText(state)), qPrintable(detail));
        });
        connect(&s, &Session::failed, &s, [](const QString& text) { qInfo("failed: %s", qPrintable(text)); });
        connect(&s, &Session::toolStarted, &s, [](const QString&, const QString& tool, const QString& subject, const QString&) {
            qInfo("tool: %s %s", qPrintable(tool), qPrintable(subject));
        });
        connect(&s, &Session::permissionRequested, &s, [&s](const qucs_s::claude::PermissionRequest& r) { s.answer(r.id, true); });
        QSignalSpy turns(&s, &Session::turnFinished);
        const QString seconds = QString::number(600 + QRandomGenerator::global()->bounded(300));
        const QString command = QStringLiteral("perl -e 'sleep %1'").arg(seconds);
        QVERIFY(s.send(QStringLiteral("Use the Bash tool with run_in_background set to true to run exactly: %1\nThen end your turn with the word done.").arg(command)));
        QTRY_VERIFY_WITH_TIMEOUT(Registry::instance().count() >= 1, 60000);
        const Job job = Registry::instance().jobs().first();
        qInfo("job: %s", QJsonDocument(toJson(job, 0, true)).toJson(QJsonDocument::Compact).constData());
        QCOMPARE(job.kind, QStringLiteral("command"));
        QCOMPARE(job.detail, command);
        QVERIFY(job.canStop);
        QCOMPARE(job.percent, -1);
        const auto alive = [&seconds] {
            QProcess p;
            p.start("pgrep", {"-f", "sleep " + seconds});
            p.waitForFinished(5000);
            return !p.readAllStandardOutput().trimmed().isEmpty();
        };
        QTRY_VERIFY_WITH_TIMEOUT(alive(), 20000);
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QTest::mouseClick(stopOf(w, w->rowOf(job.id)), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(Registry::instance().job(job.id)->status, Status::Stopped, 30000);
        qInfo("after Stop: %s", QJsonDocument(toJson(*Registry::instance().job(job.id), 0, true)).toJson(QJsonDocument::Compact).constData());
        QTRY_VERIFY_WITH_TIMEOUT(!alive(), 10000);
        s.stop();
    }

    // Whatever a stream holds of tasks: within bounds, and no crash. (The
    // panel's fuzz has them in its stream too.)
    void damagedEvents()
    {
        Session s;
        const QStringList subtypes{"task_started", "task_updated", "task_progress", "task_notification", "task_", "task_nonsense"};
        const QList<QJsonValue> values{QJsonValue(), QJsonValue(true), QJsonValue(-1), QJsonValue(1e308), QJsonValue("k1"), QJsonValue(""),
                                       QJsonValue(QString(10000, QLatin1Char('y'))), QJsonArray{1, "x"}, QJsonObject{{"status", 7}},
                                       QJsonValue("completed"), QJsonValue("killed"), QJsonValue("running"), QJsonValue("pending"),
                                       QJsonObject{{"status", "failed"}, {"description", 3}, {"error", "e"}, {"is_backgrounded", "x"}}};
        const QStringList keys{"task_id", "description", "status", "patch", "usage", "summary", "output_file", "prompt", "tool_use_id",
                               "task_type", "is_backgrounded", "ambient", "reason", "last_tool_name", "parent_task_id"};
        QRandomGenerator random(20261107);
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        for (int i = 0; i < 4000; ++i) {
            QJsonObject m{{"type", "system"}, {"subtype", subtypes.at(random.bounded(int(subtypes.size())))}};
            if (random.bounded(4) != 0) m.insert("task_id", QStringLiteral("k%1").arg(random.bounded(8)));
            const int fields = random.bounded(6);
            for (int f = 0; f < fields; ++f)
                m.insert(keys.at(random.bounded(int(keys.size()))), values.at(random.bounded(int(values.size()))));
            if (random.bounded(5) == 0) m.insert("patch", QJsonObject{{"status", values.at(9 + random.bounded(4))}});
            s.handleLine(line(m));
            if (random.bounded(50) == 0) Registry::instance().clearFinished();
            if (random.bounded(50) == 0 && Registry::instance().count() > 0)
                Registry::instance().stop(Registry::instance().jobs().first().id);
            if (i % 200 == 0) QApplication::processEvents();
        }
        QVERIFY(Registry::instance().count() <= Registry::kMost);
        QCOMPARE(w->table()->rowCount(), Registry::instance().count());
        for (const Job& job : Registry::instance().jobs()) {
            QVERIFY(job.percent >= -1 && job.percent <= 100);
            QVERIFY(job.name.size() <= 300);
            QVERIFY(job.said.size() <= 1000);
            QVERIFY(!job.ended.isValid() || isOver(job.status));
            QVERIFY(w->rowOf(job.id) >= 0);
        }
    }

    // Random steps - jobs added (beyond the most listed), changed, ended,
    // stopped from the registry and from their rows, killed, cleared (the
    // chosen one with them, now and then the last shown), some begun
    // minutes or hours ago; rows chosen and unselected, the filter changed,
    // the clock's tick, a stop given up - and after each the window agrees
    // with the registry: the rows in order, their text, which are hidden,
    // each Stop, the summary, Clear Finished, Kill, and the details of the
    // job chosen and shown (none when the filter hides it): its name, status
    // and progress, and its time as its row's. QUCS_JOBS_SEED and
    // QUCS_JOBS_STEPS run others (32 000 steps of 8 seeds passed). A seed
    // takes the same steps each run: no patience runs out on the clock (an
    // hour); a stop is given up by a step of its own.
    void theWindowAgreesWithTheRegistry()
    {
        const quint32 seed = qEnvironmentVariableIsSet("QUCS_JOBS_SEED") ? quint32(qEnvironmentVariableIntValue("QUCS_JOBS_SEED")) : 1;
        const int steps = qEnvironmentVariableIsSet("QUCS_JOBS_STEPS") ? qEnvironmentVariableIntValue("QUCS_JOBS_STEPS") : 500;
        QRandomGenerator rng(seed);
        Registry::instance().setPatience(3600 * 1000);
        ClaudeJobsWindow* w = ClaudeJobsWindow::showWindow(nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        int made = 0;
        QStringList log;
        const auto any = [&rng](const QList<Job>& jobs) { return jobs.at(int(rng.bounded(quint32(jobs.size())))).id; };
        for (int step = 0; step < steps; ++step) {
            const QList<Job> jobs = Registry::instance().jobs();
            const int op = int(rng.bounded(14u));
            QString did;
            if (op <= 2 || jobs.isEmpty()) {
                Job job;
                const int who = int(rng.bounded(3u));
                job.source = who == 0 ? "user" : who == 1 ? "qucs-s" : "claude-code";
                static const char* kinds[] = {"simulation", "solve", "command", "agent", "tool", "sweep"};
                job.kind = kinds[rng.bounded(6u)];
                job.name = QStringLiteral("Job %1 \u00a0x\u2028y").arg(made++);
                job.detail = rng.bounded(2u) ? QStringLiteral("line\r\nline2") : QString();
                const int st = int(rng.bounded(3u));
                job.status = st == 0 ? Status::Queued : st == 1 ? Status::Started : Status::Running;
                // Now and then begun long ago: a time of minutes or hours.
                if (job.status != Status::Queued && rng.bounded(2u) == 0) job.began = QDateTime::currentDateTime().addSecs(-qint64(60 + rng.bounded(2u * 3600u)));
                job.percent = rng.bounded(2u) ? int(rng.bounded(101u)) : -1;
                job.canStop = rng.bounded(4u) != 0;
                const int mode = int(rng.bounded(3u));
                const Registry::Stop stop = !job.canStop ? Registry::Stop{} : mode == 0 ? Registry::Stop([] { return true; }) : mode == 1 ? Registry::Stop([] { return false; }) : Registry::Stop();
                if (job.canStop && mode == 2) {
                    // Ends at once when stopped.
                    auto idHolder = std::make_shared<QString>();
                    const QString id = Registry::instance().add(job, [idHolder] {
                        Registry::instance().update(*idHolder, [](Job& j) { j.status = Status::Stopped; });
                        return true;
                    });
                    *idHolder = id;
                    did = "add-ends " + id;
                } else {
                    did = "add " + Registry::instance().add(job, stop);
                }
            } else if (op <= 5) {
                const QString id = any(jobs);
                const int what = int(rng.bounded(5u));
                Registry::instance().update(id, [&](Job& job) {
                    if (what == 0) job.percent = int(rng.bounded(102u)) - 1;
                    else if (what == 1) job.said = QStringLiteral("said %1\r\nmore").arg(rng.bounded(1000u));
                    else if (what == 2) job.status = Status::Running;
                    else if (what == 3) {
                        static const Status ends[] = {Status::Finished, Status::Failed, Status::Stopped, Status::Lost};
                        job.status = ends[rng.bounded(4u)];
                        job.outcome = "done";
                    } else job.name = QStringLiteral("renamed %1").arg(rng.bounded(1000u));
                });
                did = QStringLiteral("update %1 %2").arg(id).arg(what);
            } else if (op == 6) {
                const QString id = any(jobs);
                QString why;
                Registry::instance().stop(id, &why);
                did = "stop " + id;
            } else if (op == 7) {
                const int row = int(rng.bounded(quint32(w->table()->rowCount() + 1))) - 1;
                w->table()->setCurrentCell(row, ClaudeJobsWindow::Name);
                did = QStringLiteral("choose row %1").arg(row);
                const int then = int(rng.bounded(4u));
                const auto chosen = row >= 0 && row < jobs.size() ? std::optional<Job>(jobs.at(row)) : std::nullopt;
                if (then == 2 && chosen && chosen->began.isValid()) {
                    // Begun long ago, as some are added: its time in minutes
                    // or hours, which the walk then compares.
                    const qint64 back = 60 + qint64(rng.bounded(2u * 3600u));
                    Registry::instance().update(chosen->id, [back](Job& job) { job.began = QDateTime::currentDateTime().addSecs(-back); });
                    did += " begun long ago";
                } else if (then == 0) {
                    w->killChosen();
                    did += " kill";
                } else if (then == 1 && chosen && !w->table()->isRowHidden(row)) {
                    // Chosen still but no longer selected, as a click with
                    // Ctrl leaves it. When it has not ended, first every
                    // other job shown ended and cleared away, and after it
                    // this one: the last shown goes, and its removal alone
                    // writes the details. (While another is shown the view
                    // chooses that one and selects it, which writes them.)
                    QTableWidget* t = w->table();
                    const bool last = !isOver(chosen->status);
                    if (last) {
                        const auto filter = ClaudeJobsWindow::Filter(w->filter()->currentData().toInt());
                        for (const Job& job : jobs)
                            if (job.id != chosen->id && ClaudeJobsWindow::passes(job, filter))
                                Registry::instance().update(job.id, [](Job& j) { j.status = Status::Finished; });
                        QTest::mouseClick(w->clearButton(), Qt::LeftButton);
                    }
                    QTest::mouseClick(t->viewport(), Qt::LeftButton, Qt::ControlModifier, t->visualItemRect(t->item(w->rowOf(chosen->id), ClaudeJobsWindow::Name)).center());
                    did += " unselect";
                    if (last) {
                        Registry::instance().update(chosen->id, [](Job& j) { j.status = Status::Finished; });
                        QTest::mouseClick(w->clearButton(), Qt::LeftButton);
                        did += " the last shown, end, clear";
                    }
                }
            } else if (op == 8) {
                // Now and then the chosen job ended first, so its row goes.
                const int cur = w->table()->currentRow();
                if (cur >= 0 && cur < jobs.size() && rng.bounded(2u) == 0) {
                    Registry::instance().update(jobs.at(cur).id, [](Job& job) { job.status = Status::Finished; });
                    did = "end chosen, ";
                }
                QTest::mouseClick(w->clearButton(), Qt::LeftButton);
                did += "clear";
            } else if (op == 9) {
                w->setFilter(ClaudeJobsWindow::Filter(rng.bounded(4u)));
                did = "filter " + w->filter()->currentText();
            } else if (op == 10) {
                // Now and then, first a wait (a second at most, no events)
                // until the chosen job's time is past what its details say:
                // this tick, the first since, must write them again.
                if (rng.bounded(6u) == 0) {
                    const int cur = w->table()->currentRow();
                    const auto job = cur >= 0 && cur < jobs.size() ? std::optional<Job>(jobs.at(cur)) : std::nullopt;
                    const QRegularExpressionMatch shown = QRegularExpression(QStringLiteral("\nTime: ([^\n]*)\n")).match(w->details()->toPlainText());
                    if (job && !isOver(job->status) && job->began.isValid() && shown.hasMatch()) {
                        const qint64 said = secondsOf(shown.captured(1));
                        QElapsedTimer waited;
                        waited.start();
                        while (job->began.secsTo(QDateTime::currentDateTime()) <= said && waited.elapsed() < 2500) QThread::msleep(10);
                        did = "past ";
                    }
                }
                for (QTimer* c : w->findChildren<QTimer*>())
                    if (c->interval() == 1000) QMetaObject::invokeMethod(c, "timeout");
                did += "tick";
            } else if (op == 11) {
                // Many at once, beyond the most listed.
                for (int i = 0; i < 30; ++i) aJob(QStringLiteral("Burst %1").arg(made++), -1, [] { return true; });
                did = "burst";
            } else if (op == 12) {
                // A stop that has not ended its job given up, as its
                // patience running out does.
                QStringList stopping;
                for (const Job& job : jobs)
                    if (job.status == Status::Stopping) stopping << job.id;
                if (!stopping.isEmpty()) {
                    const QString id = stopping.at(int(rng.bounded(quint32(stopping.size()))));
                    Registry::instance().stopRefused(id, QStringLiteral("given up"));
                    did = "give up " + id;
                } else {
                    did = "none to give up";
                }
            } else {
                // Its row's Stop button.
                const int row = int(rng.bounded(quint32(std::max(1, w->table()->rowCount()))));
                if (row < w->table()->rowCount()) {
                    QToolButton* b = stopOf(w, row);
                    if (b != nullptr && b->isVisible() && b->isEnabled()) QTest::mouseClick(b, Qt::LeftButton);
                }
                did = QStringLiteral("row stop %1").arg(row);
            }
            QCoreApplication::processEvents();
            log << did;
            if (log.size() > 12) log.removeFirst();
            // The window agrees with the registry.
            const QList<Job> now = Registry::instance().jobs();
            // (A QString: qPrintable() of it lives through the QVERIFY2 that
            // prints it, where one taken here would point at freed memory.)
            const auto fail = [&](const QString& what) { return QStringLiteral("step %1 (seed %2): %3; last: %4").arg(step).arg(seed).arg(what, log.join(" | ")); };
            QVERIFY2(w->table()->rowCount() == now.size(), qPrintable(fail(QStringLiteral("rows %1, jobs %2").arg(w->table()->rowCount()).arg(now.size()))));
            const auto filter = ClaudeJobsWindow::Filter(w->filter()->currentData().toInt());
            int going = 0, queued = 0, over = 0;
            for (int row = 0; row < now.size(); ++row) {
                const Job& job = now.at(row);
                QVERIFY2(w->rowOf(job.id) == row, qPrintable(fail(QStringLiteral("%1 at row %2, not %3").arg(job.id).arg(w->rowOf(job.id)).arg(row))));
                QVERIFY2(w->table()->item(row, ClaudeJobsWindow::Name)->text() == job.name, qPrintable(fail("name " + job.id)));
                QVERIFY2(w->table()->item(row, ClaudeJobsWindow::Status)->text() == statusText(job.status), qPrintable(fail("status " + job.id)));
                QVERIFY2(w->table()->isRowHidden(row) == !ClaudeJobsWindow::passes(job, filter), qPrintable(fail("hidden " + job.id)));
                QToolButton* b = stopOf(w, row);
                QVERIFY2(b->isEnabled() == (job.canStop && job.status != Status::Stopping && !isOver(job.status)), qPrintable(fail("stop button " + job.id)));
                isOver(job.status) ? ++over : job.status == Status::Queued ? ++queued : ++going;
            }
            // (Unless it says why a stop or a kill was refused.)
            if (!w->summary()->text().startsWith("It ") && !w->summary()->text().startsWith("There "))
                QVERIFY2(w->summary()->text() == QStringLiteral("%1 going, %2 queued, %3 over").arg(going).arg(queued).arg(over),
                         qPrintable(fail("summary " + w->summary()->text())));
            QVERIFY2(w->clearButton()->isEnabled() == (over > 0), qPrintable(fail("clear button")));
            const int cur = w->table()->currentRow();
            const bool shownRow = cur >= 0 && !w->table()->isRowHidden(cur);
            if (shownRow) {
                const Job& job = now.at(cur);
                QVERIFY2(w->killButton()->isEnabled() == (job.canStop && !isOver(job.status)), qPrintable(fail("kill button " + job.id)));
                // (As the document gives the text back: a no-break space a
                // space, a line separator a line's end.)
                QTextDocument head;
                head.setPlainText(job.name + QStringLiteral("\nStatus: ") + statusText(job.status) + QStringLiteral("\nProgress: ") + percentText(job) + '\n');
                const QString details = w->details()->toPlainText();
                QVERIFY2(details.startsWith(head.toPlainText()), qPrintable(fail("details of " + job.id + ": " + details.left(80))));
                // Its time: none before it began; never behind its row's,
                // which is written each second, the details with it (and
                // written again as the job or the choice changes).
                const QRegularExpressionMatch timeLine = QRegularExpression(QStringLiteral("\nTime: ([^\n]*)\n")).match(details);
                QVERIFY2(timeLine.hasMatch() == job.began.isValid(), qPrintable(fail("details' time of " + job.id + ": " + details.left(200))));
                if (timeLine.hasMatch()) {
                    const QString row = w->table()->item(cur, ClaudeJobsWindow::Time)->text();
                    QVERIFY2(secondsOf(row) >= 0 && secondsOf(timeLine.captured(1)) >= secondsOf(row),
                             qPrintable(fail(QStringLiteral("details' time of %1 %2, its row's %3").arg(job.id, timeLine.captured(1), row))));
                }
            } else {
                QVERIFY2(!w->killButton()->isEnabled(), qPrintable(fail("kill on with nothing shown chosen")));
            }
            if (!shownRow) QVERIFY2(w->details()->toPlainText().isEmpty(), qPrintable(fail("details with nothing shown chosen")));
        }
    }

};

// A program with one background command: "stop_task" ends it, as Claude Code
// 2.1.311 does - unless the prompt said Stubborn, when
// it answers success and goes on, or Refuse, when it refuses.
const char* const kFake = R"SH(#!/bin/sh
stubborn=
refuse=
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/jobs-in"
  id=$(printf '%s' "$line" | sed -n 's,.*"request_id":"\([^"]*\)".*,\1,p')
  case "$line" in
    *'"type":"user"'*)
      case "$line" in *Stubborn*) stubborn=1 ;; esac
      case "$line" in *Refuse*) refuse=1 ;; esac
      echo '{"type":"system","subtype":"init","session_id":"jobs-1","model":"claude-test-1"}'
      echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"make all -j8","run_in_background":true}}]}}'
      echo '{"type":"system","subtype":"task_started","task_id":"k1","tool_use_id":"t1","description":"Build it all","is_backgrounded":true,"task_type":"local_bash"}'
      echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"Running in the background","is_error":false}]}}'
      echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"jobs-1"}'
      ;;
    *'"subtype":"stop_task"'*)
      if [ -n "$refuse" ]; then
        echo '{"type":"control_response","response":{"subtype":"error","request_id":"'"$id"'","error":"No such task"}}'
      elif [ -n "$stubborn" ]; then
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{}}}'
      else
        echo '{"type":"system","subtype":"task_updated","task_id":"k1","patch":{"status":"killed","end_time":1794064106660}}'
        echo '{"type":"system","subtype":"task_notification","task_id":"k1","tool_use_id":"t1","status":"stopped","output_file":"/tmp/k1.output","summary":"Build it all"}'
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{}}}'
      fi
      ;;
    *'"type":"control_request"'*)
      echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{}}}'
      ;;
  esac
done
)SH";

QTEST_MAIN(TestClaudeJobs)
#include "test_claude_jobs.moc"
