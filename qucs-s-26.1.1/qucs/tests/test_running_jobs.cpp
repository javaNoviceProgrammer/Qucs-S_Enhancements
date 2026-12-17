/*
 * Running simulations (simulationruns.h, qucs_runs.cpp): a tab closed while
 * its document runs asks first, and the run goes on without its tab; it is
 * listed with the jobs, found from the toolbar, the status bar and the
 * window, stopped there, and brought back - the same document, with its run
 * and its results - from the window, Reopen Closed Tab or opening its file.
 * Each kind of document with a real run (a 2D and a 3D model, an RF 2.5D
 * model, a schematic with a simulator that takes its time); Quit with runs
 * going; the tabs closed lately; Claude's runs listed once.
 *
 * No test asserts on a time taken: each waits for a state (QTRY), for the
 * reason 3972088 and c6c7eb2 give. A run is closed the moment it has begun,
 * so that it is still running when its tab closes however fast the machine.
 */
#include <QtTest>
#include <QAction>
#include <QComboBox>
#include <QDialog>
#include <QFontDatabase>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>

#ifndef Q_OS_WIN
#include <csignal>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "claudejobs.h"
#include "claudejobswindow.h"
#include "config.h"
#include "extsimkernels/spicecompat.h"
#include "fullspeed.h"
#include "isolated_settings.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "multiphysics3ddoc.h"
#include "multiphysicsdoc.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "rf25/rf25_kept.h"
#include "rf25/rf25_model.h"
#include "rf25doc.h"
#include "schematic.h"
#include "simulationconsole.h"
#include "simulationruns.h"

using namespace qucs_s::claude::jobs;

class TestRunningJobs : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QucsApp* app = nullptr;
    QString answered;   // the buttons pressed in the questions, in order

    QString path(const QString& name) const { return dir.filePath("workspace/" + name); }
    QString write(const QString& name, const QByteArray& text) const
    {
        QFile f(path(name));
        if (!f.open(QIODevice::WriteOnly)) return {};
        f.write(text);
        return f.fileName();
    }
    qucs_s::runs::Tracker* runs() const { return app->runTracker(); }
    Registry& registry() const { return Registry::instance(); }

    // The next question (a close's, a quit's) answered with its button
    // \a button, as the user would; what it said kept.
    QString asked;
    void answerWith(const QString& button)
    {
        auto* timer = new QTimer(this);
        timer->setInterval(20);
        connect(timer, &QTimer::timeout, this, [this, timer, button] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr) return;
            auto* b = box->findChild<QPushButton*>(button);
            if (b == nullptr) return;
            asked = box->text();
            answered += button + QLatin1Char(' ');
            timer->stop();
            timer->deleteLater();
            b->click();
        });
        timer->start();
    }

    // A 2D model's transient that runs for hours unless stopped.
    QString longTransient(const QString& name)
    {
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/heater_transient.qfem"));
        if (!example.open(QIODevice::ReadOnly)) return {};
        QByteArray text = example.readAll();
        text.replace("range(0, 2[s], 60[s])", "range(0, 0.5[s], 100000[s])");
        return write(name, text);
    }
    // A 2D model's sweep of many points, each solved in a moment.
    QString longSweep(const QString& name)
    {
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/microstrip_sweep.qfem"));
        if (!example.open(QIODevice::ReadOnly)) return {};
        QByteArray text = example.readAll();
        text.replace("range(1, 0.5, 5)", "range(1, 0.002, 5)");
        return write(name, text);
    }
    MultiphysicsDoc* openModel(const QString& file)
    {
        if (!app->gotoPage(file)) return nullptr;
        return qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
    }
    // The job of the user's run of \a doc's file, the newest.
    std::optional<Job> userJobOf(const QString& file) const
    {
        for (const Job& job : registry().jobs())
            if (job.source == QLatin1String("user") && QFileInfo(job.document).fileName() == QFileInfo(file).fileName()) return job;
        return std::nullopt;
    }
    int tabIndexOf(QWidget* w) const
    {
        for (ContextMenuTabWidget* pane : app->panes())
            if (pane->indexOf(w) >= 0) return pane->indexOf(w);
        return -1;
    }
    // An RF 2.5D model, solved quasi-statically in a moment, with a
    // Parametric Sweep "widths" of \a values of its strip's width (or, none
    // given, 100 with as many of its length) and an Optimization "50 Ohm" that does
    // not end by itself soon; open, its shapes and mesh made.
    RF25Doc* openAnalysed(const QString& name, const QString& values = {}, const QString& quantity = QStringLiteral("Z0"),
                          const std::function<void(qucs_s::rf25::Model&)>& change = {})
    {
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/rf25/microstrip_width_optimization.qrf25"));
        if (!example.open(QIODevice::ReadOnly)) return nullptr;
        std::optional<qucs_s::rf25::Model> m = qucs_s::rf25::Model::fromJson(example.readAll());
        if (!m) return nullptr;
        qucs_s::rf25::Node sweep = m->make(QStringLiteral("rf_sweep"));
        sweep.label = QStringLiteral("widths");
        sweep.props.insert(QStringLiteral("parameters"),
                           values.isEmpty() ? QJsonArray() << QJsonArray{"w", "60[um]", "140[um]", "100", "lin", ""}
                                                           << QJsonArray{"L", "900[um]", "1100[um]", "100", "lin", ""}
                                            : QJsonArray() << QJsonArray{"w", "", "", "", "", values});
        sweep.props.insert(QStringLiteral("quantities"), QJsonArray() << QJsonArray{quantity});
        if (m->add(m->root.child(QStringLiteral("rf_analyses"))->tag, sweep) == nullptr) return nullptr;
        for (qucs_s::rf25::Node& n : m->root.child(QStringLiteral("rf_analyses"))->children)
            if (n.type == QLatin1String("rf_optimization")) {
                n.props.insert(QStringLiteral("method"), QStringLiteral("de"));
                n.props.insert(QStringLiteral("maxiter"), 500);
                n.props.insert(QStringLiteral("population"), 400);
                n.props.insert(QStringLiteral("tol"), QStringLiteral("1e-30"));
            }
        if (change) change(*m);
        if (!app->gotoPage(write(name, m->toJson()))) return nullptr;
        auto* doc = qobject_cast<RF25Doc*>(app->DocumentTab->currentWidget());
        return doc != nullptr && doc->waitForLayout(120000) && doc->waitForPrepared(120000) ? doc : nullptr;
    }
    // Of a permittivity below zero: no solve of it ends with a solution.
    static void unsolvable(qucs_s::rf25::Model& m)
    {
        for (qucs_s::rf25::Node& n : m.root.children)
            if (n.type == QLatin1String("rf_parameters"))
                n.props.insert(QStringLiteral("rows"), QJsonArray{QJsonArray{"h", "100[um]", ""}, QJsonArray{"er", "-1", ""},
                                                                  QJsonArray{"w", "60[um]", ""}, QJsonArray{"L", "1000[um]", ""}});
    }
    // Solved at 1 GHz up to 90 um of width and at 2 GHz past it, and read by its
    // sweep at 1 GHz: a point past 90 um solves, and cannot be read.
    static void unreadPast90um(qucs_s::rf25::Model& m)
    {
        for (qucs_s::rf25::Node& n : m.root.children)
            if (n.type == QLatin1String("rf_study"))
                for (const char* key : {"from", "to"}) n.props.insert(QLatin1String(key), QStringLiteral("if(w < 90[um], 1[GHz], 2[GHz])"));
        for (qucs_s::rf25::Node& n : m.root.child(QStringLiteral("rf_analyses"))->children)
            if (n.type == QLatin1String("rf_sweep"))
                n.props.insert(QStringLiteral("quantities"), QJsonArray() << QJsonArray{"Z0", "at", "", "", "1[GHz]"});
    }
    // \a n widths from \a from to \a to, um, for a sweep that takes some seconds.
    static QString manyWidths(double from, double to, int n)
    {
        QStringList widths;
        for (int i = 0; i < n; ++i) widths << QStringLiteral("%1[um]").arg(from + (to - from) * i / (n - 1), 0, 'g', 12);
        return widths.join(QStringLiteral(", "));
    }
    QString tagOf(const RF25Doc* doc, const QString& type) const
    {
        for (const qucs_s::rf25::Node& n : doc->model().root.child(QStringLiteral("rf_analyses"))->children)
            if (n.type == type) return n.tag;
        return {};
    }
    int going() const
    {
        int n = 0;
        for (const Job& job : registry().jobs()) n += isOver(job.status) ? 0 : 1;
        return n;
    }
    bool atFullSpeed() const { return runs()->fullSpeed()->wanted(); }
    static QJsonObject answerOf(const QJsonObject& result)
    {
        return QJsonDocument::fromJson(result.value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
    }
    // \a tool called by Claude (its conversation 7) and answered; \a meanwhile
    // each 50 ms while it waits. (The RF 2.5D tools wait within the call.)
    void claude(const QString& tool, const QJsonObject& arguments, std::optional<QJsonObject>* answer, const std::function<void()>& meanwhile = {})
    {
        answer->reset();
        QTimer look;
        look.setInterval(50);
        if (meanwhile) connect(&look, &QTimer::timeout, this, meanwhile);
        look.start();
        app->findChild<QucsControl*>()->callToolFor(7, tool, arguments, [answer](const QJsonObject& r) { *answer = r; });
        QTRY_VERIFY_WITH_TIMEOUT(answer->has_value(), 600000);
    }
    // \a tool with \a arguments as a call by itself (\a outer empty), or the one
    // call of a batch or of a script: the tool to call, and its arguments.
    static std::pair<QString, QJsonObject> asWithin(const QString& outer, const QString& tool, const QJsonObject& arguments)
    {
        return outer.isEmpty() ? std::pair{tool, arguments} : asWithin(outer, {{tool, arguments}});
    }
    // ... or \a calls of them, one after the other, whether they fail or not.
    static std::pair<QString, QJsonObject> asWithin(const QString& outer, const QList<std::pair<QString, QJsonObject>>& calls)
    {
        QJsonArray list;
        QStringList lines;
        for (const auto& [tool, arguments] : calls) {
            list.append(QJsonObject{{"tool", tool}, {"arguments", arguments}});
            lines << QStringLiteral("qucs.call(\"%1\", %2)").arg(tool, QString::fromUtf8(QJsonDocument(arguments).toJson(QJsonDocument::Compact)));
            if (calls.size() > 1) lines.last() = QStringLiteral("try { %1 } catch (e) { }").arg(lines.last());
        }
        if (outer == QLatin1String("batch")) return {outer, {{"calls", list}, {"keep_going", calls.size() > 1}}};
        return {outer, {{"script", lines.join(QLatin1Char('\n'))}, {"timeout", 300}}};
    }
    // What is listed, a line each, sorted: "claude both.qrf25".
    QStringList listed() const
    {
        QStringList lines;
        for (const Job& job : registry().jobs()) lines << startedBy(job) + QLatin1Char(' ') + QFileInfo(job.document).fileName();
        lines.sort();
        return lines;
    }
    void closeTabOf(QWidget* w)
    {
        app->showDocument(w);
        app->slotFileClose(app->DocumentTab->indexOf(w));
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.maxUndo = 20;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.tempFilesDir.setPath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("workspace"));
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("workspace"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("workspace"));
        QucsSettings.ExamplesDir = QStringLiteral(QUCS_EXAMPLES_DIR "/");
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        QucsSettings.font = QApplication::font();
        QucsSettings.appFont = QApplication::font();
        QucsSettings.textFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        // And main()'s large font size: left at 0, each simulation box drawn
        // asked QFont for a pixel size of 0, with a warning each time.
        QucsSettings.largeFontSize = 16.0;
        Module::registerModules();
        app = new QucsApp(false);
        QucsMain = app;
        app->resize(1300, 900);
        app->show();
        QVERIFY(runs() != nullptr);
    }

    void cleanupTestCase()
    {
        delete ClaudeJobsWindow::existing();
        runs()->setQuitting(true);
        for (QWidget* w : runs()->parked())
            if (auto* doc = dynamic_cast<QucsDoc*>(w)) doc->setDocChanged(false);
        runs()->releaseParked();
        for (QucsDoc* doc : app->allDocuments()) {
            runs()->stop(doc);
            if (auto* sch = dynamic_cast<Schematic*>(doc)) sch->setChanged(false);
            doc->setDocChanged(false);
        }
        app->closeAllFiles();
        delete app;
        QucsMain = nullptr;
    }

    void init()
    {
        // No QFont warning in any function.
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^QFont::")));
        registry().reset();
        answered.clear();
        asked.clear();
        runs()->setListedPast(qucs_s::runs::Tracker::kListedPast);
        QucsControl::setListedPast(2000);
    }

    void cleanup()
    {
        // Nothing left running, held or open for the next.
        runs()->setQuitting(true);
        for (QWidget* w : runs()->parked())
            if (auto* doc = dynamic_cast<QucsDoc*>(w)) doc->setDocChanged(false);
        runs()->releaseParked();
        for (QucsDoc* doc : app->allDocuments()) {
            runs()->stop(doc);
            if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) model->waitForJob(60000);
            if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) model3->waitForIdle(60000);
            if (auto* rf = dynamic_cast<RF25Doc*>(doc)) {
                rf->holdSolves(false);
                rf->waitForAnalysis(60000);
            }
            if (auto* sch = dynamic_cast<Schematic*>(doc)) sch->setChanged(false);
            doc->setDocChanged(false);
        }
        app->closeAllFiles();
        runs()->setQuitting(false);
        runs()->clearClosed();
        delete ClaudeJobsWindow::existing();
        registry().reset();
    }

    // In the window: a toolbar of its own with Jobs and Reopen Closed Tab (and
    // its list), Simulation > Running Jobs, File > Reopen Closed Tab with
    // Ctrl+Shift+T and the list of tabs closed lately.
    void theToolbarAndMenus()
    {
        QVERIFY(app->runsToolbar != nullptr);
        QVERIFY(app->toolbars().contains(app->runsToolbar));
        QVERIFY(app->runsToolbar->actions().contains(app->showJobsAction));
        auto* reopen = app->runsToolbar->findChild<QToolButton*>("reopenClosedButton");
        QVERIFY(reopen != nullptr);
        QCOMPARE(reopen->defaultAction(), app->reopenClosedAction);
        QCOMPARE(reopen->menu(), app->recentlyClosedMenu);
        QCOMPARE(app->reopenClosedAction->shortcut(), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_T));
        const auto inMenu = [](QAction* action, const QString& title) {
            for (QObject* o : action->associatedObjects())
                if (auto* menu = qobject_cast<QMenu*>(o); menu != nullptr && menu->title() == title) return true;
            return false;
        };
        QVERIFY(inMenu(app->reopenClosedAction, "&File"));
        QVERIFY(inMenu(app->recentlyClosedMenu->menuAction(), "&File"));
        QVERIFY(inMenu(app->showJobsAction, "&Simulation"));
        // Nothing closed yet: Reopen off.
        QVERIFY(!app->reopenClosedAction->isEnabled());
        // Jobs opens the one window, which has the filter and Show.
        app->showJobsAction->trigger();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        QVERIFY(w != nullptr && w->isVisible());
        QVERIFY(w->showButton() != nullptr && w->filter() != nullptr);
        QCOMPARE(w->table()->horizontalHeaderItem(ClaudeJobsWindow::StartedBy)->text(), QStringLiteral("Started by"));
        app->showJobsAction->trigger();
        QCOMPARE(ClaudeJobsWindow::existing(), w);
    }

    // macOS kept from slowing a run while no window shows (App Nap,
    // fullspeed.h): held from the first run that begins to the last that
    // ends, however each does; not for one that waits its turn, nor for a
    // task of the Claude Code program's own.
    void fullSpeedIsHeldWhileARunIsUnderWay()
    {
        const qucs_s::runs::FullSpeed* speed = runs()->fullSpeed();
        QVERIFY(speed != nullptr);
#ifdef Q_OS_MACOS
        const bool mac = true;
#else
        const bool mac = false;
#endif
        // (macOS's activity as the runs want it.)
        // (And none begun beside it, or left going on as it ended: macOS would
        //  not slow Qucs-S again until it quit.)
        const auto is = [speed, mac](bool wanted) {
            return speed->wanted() == wanted && speed->held() == (mac && wanted)
                   && qucs_s::runs::FullSpeed::activities() == (mac && wanted ? 1 : 0);
        };
        const auto made = [](const QString& source, Status status) {
            Job job;
            job.source = source;
            job.kind = QStringLiteral("simulation");
            job.name = QStringLiteral("made up");
            job.status = status;
            return job;
        };
        const auto to = [this](const QString& id, Status status) { registry().update(id, [status](Job& job) { job.status = status; }); };
        QVERIFY(is(false));
        registry().add(made(QStringLiteral("claude-code"), Status::Running));
        QVERIFY(is(false));
        const QString waits = registry().add(made(QStringLiteral("qucs-s"), Status::Queued));
        QVERIFY(is(false));
        const QString mine = registry().add(made(QStringLiteral("user"), Status::Started));
        QVERIFY(is(true));
#ifdef Q_OS_MACOS
        // (It keeps the run from being slowed, not the Mac from sleeping by
        //  itself: none of what pmset lists as holding it awake is ours.)
        QProcess pmset;
        pmset.start(QStringLiteral("/usr/bin/pmset"), {QStringLiteral("-g"), QStringLiteral("assertions")});
        QVERIFY(pmset.waitForFinished(30000));
        const QString holds = QString::fromUtf8(pmset.readAllStandardOutput());
        QVERIFY(holds.contains(QStringLiteral("PreventUserIdleSystemSleep")));
        for (const QString& line : holds.split(QLatin1Char('\n')))   // (QtTest has one of its own)
            QVERIFY2(!line.contains(QStringLiteral("pid %1(").arg(QCoreApplication::applicationPid())) || !line.contains(QStringLiteral("simulation")), qPrintable(line));
#endif
        to(waits, Status::Running);
        to(mine, Status::Finished);
        QVERIFY(is(true));   // (the other goes on)
        to(waits, Status::Stopping);
        QVERIFY(is(true));   // (asked to stop, not ended)
        to(waits, Status::Stopped);
        QVERIFY(is(false));
        for (const Status end : {Status::Failed, Status::Lost}) {
            const QString id = registry().add(made(QStringLiteral("user"), Status::Running));
            QVERIFY(is(true));
            to(id, end);
            QVERIFY(is(false));
        }
        // One taken off the list while it ran.
        registry().add(made(QStringLiteral("user"), Status::Running));
        QVERIFY(is(true));
        registry().reset();
        QVERIFY(is(false));
        // One made while a run is under way holds from the start.
        registry().add(made(QStringLiteral("user"), Status::Running));
        {
            const qucs_s::runs::FullSpeed later;
            QVERIFY(later.wanted());
            QCOMPARE(later.held(), mac);
            QCOMPARE(qucs_s::runs::FullSpeed::activities(), mac ? 2 : 0);
        }
        QVERIFY(is(true));
        registry().reset();

        // A model's own solve, from its start to its Cancel.
        MultiphysicsDoc* doc = openModel(longTransient("speed.qfem"));
        QVERIFY(doc != nullptr);
        QVERIFY(is(false));
        doc->compute();
        QTRY_VERIFY_WITH_TIMEOUT(is(true), 10000);
        QVERIFY(doc->isBusy());
        QVERIFY(runs()->stop(doc));
        QTRY_VERIFY_WITH_TIMEOUT(!doc->isBusy(), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(is(false), 10000);
    }

    // A 2D model solving, its tab closed: asked, kept running in the
    // background, still solving, listed and counted; opened again, the same
    // document with its run; closed again and stopped from the window.
    void aModelKeepsRunningWithItsTabClosed()
    {
        const QString file = longTransient("kept.qfem");
        MultiphysicsDoc* doc = openModel(file);
        QVERIFY(doc != nullptr);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        QVERIFY(doc->isBusy());
        // Listed as the user's run, at once (a solve is listed as it begins).
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        Job job = *userJobOf(file);
        QCOMPARE(job.kind, QStringLiteral("solve"));
        QCOMPARE(startedBy(job), QStringLiteral("user"));
        QVERIFY(QFileInfo(job.document) == QFileInfo(file));
        QVERIFY(job.canStop);
        QCOMPARE(toJson(job, 0, false).value("started_by").toString(), QStringLiteral("user"));

        answerWith("keepRunning");
        closeTabOf(doc);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY2(asked.contains("kept.qfem") && asked.contains("still running"), qPrintable(asked));
        // Its tab gone, the document not: hidden, held, still solving.
        QVERIFY(kept);
        QCOMPARE(tabIndexOf(doc), -1);
        QVERIFY(app->findDoc(file) == nullptr);
        QVERIFY(runs()->isParked(doc));
        QVERIFY(!doc->isVisible());
        QVERIFY(doc->isBusy());
        QVERIFY(!isOver(registry().job(job.id)->status));
        // Found: among the tabs closed lately, in the status bar's count.
        QVERIFY(app->reopenClosedAction->isEnabled());
        QCOMPARE(runs()->closed().size(), 1);
        QCOMPARE(runs()->closed().first().parked.data(), static_cast<QWidget*>(doc));
        auto* chip = app->statusBar()->findChild<QToolButton*>("statusJobs");
        QVERIFY(chip != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(chip->text().contains("1 running"), 5000);
        QVERIFY(app->showJobsAction->iconText().contains("1 running"));
        QVERIFY2(runs()->runningNow().join('\n').contains("kept.qfem"), qPrintable(runs()->runningNow().join('\n')));
        // Its percentage goes on as it solves, without its tab.
        QTRY_VERIFY_WITH_TIMEOUT(registry().job(job.id)->percent >= 0, 60000);

        // Opened again: the same document, still solving - not a copy.
        QVERIFY(app->gotoPage(file));
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));
        QVERIFY(!runs()->isParked(doc));
        QVERIFY(doc->isBusy());
        QCOMPARE(runs()->closed().size(), 0);   // (used up)
        QCOMPARE(registry().job(job.id)->status == Status::Running || registry().job(job.id)->status == Status::Started, true);

        // Closed again, and stopped from the window's row.
        answerWith("keepRunning");
        closeTabOf(doc);
        QVERIFY(runs()->isParked(doc));
        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        const int row = w->rowOf(job.id);
        QVERIFY(row >= 0);
        QCOMPARE(w->table()->item(row, ClaudeJobsWindow::StartedBy)->text(), QStringLiteral("You"));
        auto* stop = w->table()->cellWidget(row, ClaudeJobsWindow::Stop)->findChild<QToolButton*>("claudeJobStop");
        QVERIFY(stop->isEnabled());
        QTest::mouseClick(stop, Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(job.id)->status, Status::Stopped, 60000);
        QVERIFY(!doc->isBusy());
        // Stopped, and still held - with what it got to - until shown or cleared.
        QVERIFY(kept && runs()->isParked(doc));
        QTRY_VERIFY_WITH_TIMEOUT(chip->text().contains("kept in the background"), 5000);
    }

    // The window's Show brings a closed tab back; Clear Finished lets a
    // finished one go, unless it has changes, which come back to be saved.
    void theWindowShowsAndClears()
    {
        const QString file = longTransient("shown.qfem");
        MultiphysicsDoc* doc = openModel(file);
        QVERIFY(doc != nullptr);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        answerWith("keepRunning");
        closeTabOf(doc);
        QVERIFY(runs()->isParked(doc));
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;

        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        w->table()->selectRow(w->rowOf(id));
        QVERIFY(w->showButton()->isEnabled());
        QVERIFY(w->details()->toPlainText().contains("Started by: You"));
        QVERIFY(w->details()->toPlainText().contains("shown.qfem"));
        // The filter: a simulation, the user's; not Claude's.
        w->setFilter(ClaudeJobsWindow::Claudes);
        QVERIFY(w->table()->isRowHidden(w->rowOf(id)));
        QVERIFY(!w->showButton()->isEnabled());
        w->setFilter(ClaudeJobsWindow::Simulations);
        QVERIFY(!w->table()->isRowHidden(w->rowOf(id)));
        w->setFilter(ClaudeJobsWindow::Yours);
        QVERIFY(!w->table()->isRowHidden(w->rowOf(id)));
        w->setFilter(ClaudeJobsWindow::AllJobs);
        w->table()->selectRow(w->rowOf(id));
        QTest::mouseClick(w->showButton(), Qt::LeftButton);
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));
        QVERIFY(!runs()->isParked(doc));
        QVERIFY(doc->isBusy());

        // Stopped, closed (kept, as it has the stop's results), then cleared:
        // gone - nothing held for a row no longer listed.
        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(id)->status), 60000);
        QVERIFY(doc->waitForJob(60000));
        // (Idle now: closing asks nothing, and it closes as any tab does.)
        closeTabOf(doc);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QTRY_VERIFY_WITH_TIMEOUT(kept.isNull(), 10000);

        // One kept with changes not saved: Clear Finished brings it back.
        const QString other = longTransient("changed.qfem");
        MultiphysicsDoc* changed = openModel(other);
        QVERIFY(changed != nullptr);
        QPointer<MultiphysicsDoc> held(changed);
        changed->setDocChanged(true);
        changed->compute();
        answerWith("keepRunning");
        closeTabOf(changed);
        QVERIFY(runs()->isParked(changed));
        QVERIFY(changed->getDocChanged());   // (not asked about: kept with it)
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(other).has_value(), 10000);
        const QString otherId = userJobOf(other)->id;
        QVERIFY(registry().stop(otherId));
        QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(otherId)->status), 60000);
        QVERIFY(changed->waitForJob(60000));
        QCOMPARE(registry().clearFinished() >= 1, true);
        QTRY_VERIFY_WITH_TIMEOUT(held && !runs()->isParked(changed) && tabIndexOf(changed) >= 0, 5000);
        changed->setDocChanged(false);
    }

    // Stop and Close stops the run and closes; Cancel leaves the tab as it was.
    void stopAndCloseOrCancel()
    {
        const QString file = longTransient("stopped.qfem");
        MultiphysicsDoc* doc = openModel(file);
        QVERIFY(doc != nullptr);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;

        answerWith("cancelClose");
        closeTabOf(doc);
        QCOMPARE(answered, QStringLiteral("cancelClose "));
        QVERIFY(kept && tabIndexOf(doc) >= 0 && doc->isBusy());
        QVERIFY(!runs()->isParked(doc));
        QCOMPARE(runs()->closed().size(), 0);

        answerWith("stopAndClose");
        closeTabOf(doc);
        QTRY_VERIFY_WITH_TIMEOUT(kept.isNull(), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(id)->status), 10000);
        QCOMPARE(registry().job(id)->status, Status::Stopped);
        // Among the tabs closed lately, as any tab closed: its file opens again.
        QCOMPARE(runs()->closed().size(), 1);
        QVERIFY(runs()->closed().first().parked.isNull());
        QVERIFY(app->reopenClosedTab(0));
        QVERIFY(app->findDoc(file) != nullptr);
    }

    // A tab with nothing running closes as ever, with no question; Reopen
    // Closed Tab (and Ctrl+Shift+T's action) opens it again, the newest first.
    void reopenClosedTabs()
    {
        const QString a = longTransient("first.qfem");
        const QString b = longTransient("second.qfem");
        QVERIFY(openModel(a) != nullptr);
        QVERIFY(openModel(b) != nullptr);
        closeTabOf(QucsApp::documentWidget(app->findDoc(a)));
        closeTabOf(QucsApp::documentWidget(app->findDoc(b)));
        QVERIFY(answered.isEmpty());
        QVERIFY(app->findDoc(a) == nullptr && app->findDoc(b) == nullptr);
        QCOMPARE(runs()->closed().size(), 2);
        QCOMPARE(runs()->closed().first().title, QStringLiteral("second.qfem"));
        // The list in the menu: the newest first, and Clear List.
        emit app->recentlyClosedMenu->aboutToShow();
        const QList<QAction*> items = app->recentlyClosedMenu->actions();
        QVERIFY(items.size() >= 3);
        QVERIFY(items.at(0)->text().startsWith("second.qfem"));
        QVERIFY(items.at(1)->text().startsWith("first.qfem"));
        app->reopenClosedAction->trigger();
        QVERIFY(app->findDoc(b) != nullptr);
        QVERIFY(app->findDoc(a) == nullptr);
        items.at(1)->trigger();   // (first.qfem, from the menu)
        QVERIFY(app->findDoc(a) != nullptr);
        QCOMPARE(runs()->closed().size(), 0);
        QVERIFY(!app->reopenClosedAction->isEnabled());
        // At most kClosedMost.
        for (int i = 0; i < qucs_s::runs::Tracker::kClosedMost + 3; ++i) runs()->noteClosed(path(QStringLiteral("n%1.sch").arg(i)), QStringLiteral("n%1").arg(i));
        QCOMPARE(runs()->closed().size(), qucs_s::runs::Tracker::kClosedMost);
        // A file gone: said, nothing opened.
        runs()->clearClosed();
        runs()->noteClosed(path("gone.qfem"), "gone.qfem");
        QVERIFY(!app->reopenClosedTab(0));
    }

    // Close All with one running and one not: one question; the running one
    // kept, the other closed.
    void closeAllKeepsWhatRuns()
    {
        const QString running = longTransient("all_running.qfem");
        const QString idle = longTransient("all_idle.qfem");
        MultiphysicsDoc* doc = openModel(running);
        QVERIFY(openModel(idle) != nullptr);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        answerWith("keepRunning");
        QVERIFY(app->closeAllFiles());
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY(kept && runs()->isParked(doc) && doc->isBusy());
        QVERIFY(app->findDoc(idle) == nullptr);
        QCOMPARE(runs()->closed().size(), 2);
        // Opening the file brings it back, still running.
        QVERIFY(app->gotoPage(running));
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));
        QVERIFY(doc->isBusy());
    }

    // A 3D model's solve, its tab closed as it begins: it ends without its tab,
    // finished, and comes back with its solution.
    void a3DModelSolvesWithItsTabClosed()
    {
        const QString file = path("kept3d.qfem3d");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics3d/chip_heater.qfem3d"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        auto* doc = qobject_cast<Multiphysics3DDoc*>(app->DocumentTab->currentWidget());
        QVERIFY(doc != nullptr);
        QVERIFY(doc->waitForIdle(120000));
        QPointer<Multiphysics3DDoc> kept(doc);
        doc->compute();
        QVERIFY(doc->isBusy());
        answerWith("keepRunning");
        closeTabOf(doc);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY(kept && runs()->isParked(doc));
        // It ends by itself, without its tab: finished, at 100 %.
        QVERIFY2(doc->waitForIdle(600000), "the 3D solve ended");
        runs()->pollNow();
        std::optional<Job> job;
        QTRY_VERIFY_WITH_TIMEOUT((job = userJobOf(file)).has_value() && isOver(job->status), 10000);
        QCOMPARE(job->status, Status::Finished);
        QCOMPARE(job->percent, 100);
        QCOMPARE(job->kind, QStringLiteral("solve"));
        // Back, with its solution.
        QVERIFY(doc->solution() != nullptr);
        QVERIFY(app->showJobDocument(*job));
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));
        QVERIFY(doc->solution() != nullptr && !doc->solutionStale());
    }

    // An RF 2.5D model's solve, its tab closed as it begins: the same, back
    // with its extraction; and a solve stopped through the window.
    void anRf25ModelSolvesWithItsTabClosed()
    {
        const QString gds = QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/thermo_optic_heater.gds");
        if (!QFileInfo::exists(gds)) QSKIP("the example layout is not in this build");
        QFile::remove(path("heater.gds"));
        QVERIFY(QFile::copy(gds, path("heater.gds")));
        // As test_qucs_control's line: a ground, a substrate, one metal.
        qucs_s::rf25::Model m = qucs_s::rf25::Model::blank();
        m.layout().props.insert(QStringLiteral("file"), QStringLiteral("heater.gds"));
        // (Built by append: QJsonArray rows{QJsonArray{...}} is the row
        // itself, not a list of it, to Apple's newer clang - CI's -, and
        // the map named no layer there: "4 shape(s) are on layers the map
        // does not name", red on macOS CI from v27.0.8.)
        QJsonArray rows;
        rows.append(QJsonArray{QStringLiteral("1"), QStringLiteral("0"), QStringLiteral("M1")});
        m.layout().child(QStringLiteral("rf_layer_map"))->props.insert(QStringLiteral("rows"), rows);
        m.mesh().props.insert(QStringLiteral("maximum"), QStringLiteral("20[um]"));
        m.mesh().props.insert(QStringLiteral("cells_across"), 0);
        const QString file = write("kept.qrf25", m.toJson());
        QVERIFY(app->gotoPage(file));
        auto* doc = qobject_cast<RF25Doc*>(app->DocumentTab->currentWidget());
        QVERIFY(doc != nullptr);
        QVERIFY(doc->waitForLayout(120000));
        QVERIFY(doc->waitForPrepared(120000));
        QPointer<RF25Doc> kept(doc);
        doc->solve();
        // (Why it declined, if it did: on macOS CI at v27.0.8 it did, and passed here.)
        QVERIFY2(doc->isSolving(), qPrintable(doc->solveProblem() + QStringLiteral(" | ") + doc->preparedLines().join(QStringLiteral(" | "))));
        answerWith("keepRunning");
        closeTabOf(doc);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY(kept && runs()->isParked(doc));
        QVERIFY2(doc->waitForSolved(600000), "the RF 2.5D solve ended");
        runs()->pollNow();
        std::optional<Job> job;
        QTRY_VERIFY_WITH_TIMEOUT((job = userJobOf(file)).has_value() && isOver(job->status), 10000);
        QVERIFY2(job->status == Status::Finished, qPrintable(job->outcome));
        QVERIFY(doc->extraction() != nullptr);
        // Reopen Closed Tab: the same, with its extraction.
        QVERIFY(app->reopenClosedTab(0));
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));
        QVERIFY(doc->extraction() != nullptr);

        // Solved again, stopped through the window's Stop (the registry's).
        doc->solve();
        QVERIFY(doc->isSolving());
        runs()->pollNow();
        std::optional<Job> again;
        QTRY_VERIFY_WITH_TIMEOUT((again = userJobOf(file)).has_value() && again->id != job->id, 10000);
        if (!isOver(registry().job(again->id)->status) && doc->isSolving()) {
            QVERIFY(registry().stop(again->id));
            QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(again->id)->status), 60000);
            // (Stopped, or finished first: what happened is what is said.)
            QVERIFY(registry().job(again->id)->status == Status::Stopped || registry().job(again->id)->status == Status::Finished);
        }
    }

    // An RF 2.5D model's Parametric Sweep and its Optimization are runs as a
    // solve is: listed with how far they are, at full speed, asked about as
    // the tab closes, going on without it, stopped from the window - and said
    // to be stopped. (Neither was a run before: nothing was listed or asked,
    // and the tab closed over it ended it.)
    void anRf25AnalysisIsARun_data()
    {
        QTest::addColumn<QString>("type");
        QTest::addColumn<QString>("kind");
        QTest::newRow("sweep") << QStringLiteral("rf_sweep") << QStringLiteral("sweep");
        QTest::newRow("optimization") << QStringLiteral("rf_optimization") << QStringLiteral("optimization");
    }
    void anRf25AnalysisIsARun()
    {
        QFETCH(QString, type);
        QFETCH(QString, kind);
        RF25Doc* doc = openAnalysed("analysed.qrf25");
        QVERIFY(doc != nullptr);
        const QString file = doc->getDocName();
        QVERIFY(!runs()->isBusy(doc) && !atFullSpeed());
        QString why;
        QVERIFY2(doc->runAnalysis(tagOf(doc, type), &why), qPrintable(why));
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;
        QCOMPARE(userJobOf(file)->kind, kind);
        QVERIFY(ClaudeJobsWindow::passes(*userJobOf(file), ClaudeJobsWindow::Simulations));
        QVERIFY(atFullSpeed());
        QVERIFY(runs()->isBusy(doc));
        QCOMPARE(runs()->runningNow().size(), 1);   // (what quitting asks about)
        QTRY_VERIFY_WITH_TIMEOUT(registry().job(id)->said.contains(QStringLiteral("solve")), 60000);

        answerWith("keepRunning");
        QPointer<RF25Doc> kept(doc);
        closeTabOf(doc);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY(kept && runs()->isParked(doc) && doc->isAnalysing());
        runs()->pollNow();
        QVERIFY(!isOver(registry().job(id)->status) && atFullSpeed());
        QVERIFY(app->reopenClosedTab(0));
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));

        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(id)->status), 60000);
        QVERIFY2(registry().job(id)->status == Status::Stopped, qPrintable(registry().job(id)->outcome));
        QVERIFY(!registry().job(id)->outcome.isEmpty());
        QVERIFY(!doc->isAnalysing() && !atFullSpeed());
        QCOMPARE(registry().count(), 1);

        // Stopped by the tab's own Stop: the same.
        QVERIFY2(doc->runAnalysis(tagOf(doc, type), &why), qPrintable(why));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
        auto* stop = doc->findChild<QToolButton*>(QStringLiteral("rfProgressStop"));
        QVERIFY(stop != nullptr);
        stop->click();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QCOMPARE(registry().count(), 2);
        for (const Job& job : registry().jobs()) QCOMPARE(int(job.status), int(Status::Stopped));
    }

    // A sweep that comes to its end is finished, its model never solved by
    // itself; one that reads what is not there has failed, and says why.
    void anRf25SweepEndsAsItsResultSays()
    {
        RF25Doc* doc = openAnalysed("ends.qrf25", QStringLiteral("60[um], 100[um]"));
        QVERIFY(doc != nullptr);
        QVERIFY(doc->extraction() == nullptr && doc->fullWave() == nullptr);
        QVERIFY(doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep"))));
        runs()->pollNow();
        QVERIFY(doc->waitForAnalysis(600000));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && going() == 0, 10000);
        const Job done = registry().jobs().first();
        QVERIFY2(done.status == Status::Finished, qPrintable(done.outcome));
        QCOMPARE(done.percent, 100);
        QVERIFY2(done.outcome.contains(QStringLiteral("2 of 2")), qPrintable(done.outcome));

        registry().reset();
        RF25Doc* bad = openAnalysed("bad.qrf25", QStringLiteral("60[um], 100[um]"), QStringLiteral("nothing_here"));
        QVERIFY(bad != nullptr);
        QVERIFY(bad->runAnalysis(tagOf(bad, QStringLiteral("rf_sweep"))));
        runs()->pollNow();
        QVERIFY(bad->waitForAnalysis(600000));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && going() == 0, 10000);
        const Job failed = registry().jobs().first();
        QVERIFY2(failed.status == Status::Failed, qPrintable(failed.outcome));
        QVERIFY2(failed.outcome.contains(QStringLiteral("nothing_here")), qPrintable(failed.outcome));

        // Run by Claude's tool: that tool's job says the same. Its result
        // read again is no run, and no job.
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        for (RF25Doc* asked : {doc, bad}) {
            registry().reset();
            std::optional<QJsonObject> answer;
            const auto done = [&answer](const QJsonObject& r) { answer = r; };
            control->callToolFor(7, "rf25_sweep", {{"path", asked->getDocName()}}, done);
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 600000);
            runs()->pollNow();
            QCOMPARE(registry().count(), 1);
            QCOMPARE(int(registry().jobs().first().status), int(asked == bad ? Status::Failed : Status::Finished));
            answer.reset();
            control->callToolFor(7, "rf25_sweep", {{"path", asked->getDocName()}, {"action", "result"}}, done);
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
            QCOMPARE(registry().count(), 1);
        }
    }

    // A solve stopped by the tab's own buttons - Solve, pressed again, and
    // the bar's Stop - was stopped: it was listed as failed, "It ended
    // without a result."
    void anRf25SolveStoppedInItsTabWasStopped()
    {
        RF25Doc* doc = openAnalysed("stopped.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        for (const char* name : {"rfSolve", "rfProgressStop"}) {
            registry().reset();
            doc->solve();
            QVERIFY(doc->isSolving());
            QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
            auto* button = doc->findChild<QToolButton*>(QLatin1String(name));
            QVERIFY(button != nullptr);
            button->click();
            QVERIFY(!doc->isSolving());
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
            const Job job = registry().jobs().first();
            QVERIFY2(job.status == Status::Stopped, qPrintable(QLatin1String(name) + QStringLiteral(": ") + job.outcome));
        }

        // rf25_solve's, its call answered before it ended: the same. And one
        // let go on after those is finished, for the user and for Claude.
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        for (const bool stopped : {true, false}) {
            registry().reset();
            doc->holdSolves(true);
            std::optional<QJsonObject> answer;
            control->callToolFor(7, "rf25_solve", {{"path", doc->getDocName()}, {"timeout", 1}}, [&answer](const QJsonObject& r) { answer = r; });
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
            QVERIFY(doc->isSolving());
            QCOMPARE(registry().count(), 1);
            QCOMPARE(going(), 1);
            if (stopped) doc->findChild<QToolButton*>(QStringLiteral("rfSolve"))->click();
            doc->holdSolves(false);
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
            QCOMPARE(int(registry().jobs().first().status), int(stopped ? Status::Stopped : Status::Finished));
        }
        registry().reset();
        doc->solve();
        runs()->pollNow();
        QVERIFY(doc->waitForSolved(600000));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && going() == 0, 10000);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Finished));
    }

    // The model solved beside its sweep: two runs, the one listed as the
    // other ends, each with its own Stop and its own end.
    void anRf25SolveBesideASweep()
    {
        RF25Doc* doc = openAnalysed("beside.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        doc->solve();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
        const QString solve = registry().jobs().first().id;
        QCOMPARE(registry().job(solve)->kind, QStringLiteral("solve"));
        QVERIFY(doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep"))));
        runs()->pollNow();
        QVERIFY(!isOver(registry().job(solve)->status));
        QVERIFY(registry().stop(solve));
        QVERIFY(!doc->isSolving() && doc->isAnalysing());
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2 && going() == 1, 10000);
        QCOMPARE(int(registry().job(solve)->status), int(Status::Stopped));
        const auto sweep = userJobOf(doc->getDocName());
        QVERIFY(sweep.has_value() && sweep->id != solve);
        QCOMPARE(sweep->kind, QStringLiteral("sweep"));
        QVERIFY(atFullSpeed());
        // (The sweep not stopped with it: more of its points than were under
        //  way are solved after.)
        int before = 0;
        doc->analysisRunning(&before);
        const auto solved = [doc] {
            int done = 0;
            doc->analysisRunning(&done);
            return done;
        };
        QTRY_VERIFY_WITH_TIMEOUT(solved() > before + 20, 60000);
        // Stop and Close, or a stop of the document: both.
        doc->solve();
        QVERIFY(doc->isSolving());
        QVERIFY(runs()->stop(doc));
        QVERIFY(!doc->isSolving());
        doc->holdSolves(false);
        QTRY_VERIFY_WITH_TIMEOUT(!doc->isAnalysing() && going() == 0, 60000);
        QCOMPARE(int(registry().job(sweep->id)->status), int(Status::Stopped));
        QVERIFY(!atFullSpeed());
    }

    // A sweep run again the moment it ends, before its end was seen: another
    // run, the first one's end its own.
    void anRf25SweepRunAgainAtOnce()
    {
        RF25Doc* doc = openAnalysed("again.qrf25");
        QVERIFY(doc != nullptr);
        const QString tag = tagOf(doc, QStringLiteral("rf_sweep"));
        QVERIFY(doc->runAnalysis(tag));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        const QString first = registry().jobs().first().id;
        bool again = false;
        const auto rerun = connect(doc, &RF25Doc::analysedChanged, this, [&] {
            if (!again && !doc->isAnalysing()) again = doc->runAnalysis(tag);
        });
        doc->stopAnalysis();
        QTRY_VERIFY_WITH_TIMEOUT(again, 60000);
        disconnect(rerun);
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2, 10000);
        QCOMPARE(int(registry().job(first)->status), int(Status::Stopped));
        QCOMPARE(going(), 1);
        QVERIFY(atFullSpeed());
    }

    // rf25_sweep and rf25_optimize past their timeout: the call has answered,
    // the run goes on as the same one job - at full speed, with its Stop -,
    // and a second call that waits more adds none. (The job was said to be
    // finished as the call answered, its points a part of them solved.)
    void claudesRf25AnalysisIsOneJob_data() { anRf25AnalysisIsARun_data(); }
    void claudesRf25AnalysisIsOneJob()
    {
        QFETCH(QString, type);
        QFETCH(QString, kind);
        const QString tool = kind == QLatin1String("sweep") ? QStringLiteral("rf25_sweep") : QStringLiteral("rf25_optimize");
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        RF25Doc* doc = openAnalysed("asked.qrf25");
        QVERIFY(doc != nullptr);
        const QString file = doc->getDocName();
        std::optional<QJsonObject> answer;
        const auto done = [&answer](const QJsonObject& r) { answer = r; };
        control->callToolFor(7, tool, {{"path", file}, {"timeout", 1}}, done);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QVERIFY2(answerOf(*answer).value("running").toBool(), qPrintable(QJsonDocument(*answer).toJson()));
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        const QString id = registry().jobs().first().id;
        QCOMPARE(registry().job(id)->kind, kind);
        QCOMPARE(registry().job(id)->source, QStringLiteral("qucs-s"));
        QVERIFY(!isOver(registry().job(id)->status) && doc->isAnalysing() && atFullSpeed());

        // Asked again, to wait more; longer than a call is listed for at all.
        answer.reset();
        control->callToolFor(7, tool, {{"path", file}, {"timeout", 3}}, done);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QVERIFY(answerOf(*answer).value("running").toBool());
        QCOMPARE(registry().count(), 1);
        QVERIFY(!isOver(registry().job(id)->status) && atFullSpeed());

        // Stopped from the window.
        QTRY_VERIFY_WITH_TIMEOUT(registry().job(id)->canStop, 10000);
        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(id)->status), 60000);
        QVERIFY2(registry().job(id)->status == Status::Stopped, qPrintable(registry().job(id)->outcome));
        QVERIFY(!doc->isAnalysing() && !atFullSpeed());

        // Gone on past its call again, and stopped by its tab's Stop.
        registry().reset();
        answer.reset();
        control->callToolFor(7, tool, {{"path", file}, {"timeout", 1}}, done);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QVERIFY(doc->isAnalysing());
        QCOMPARE(going(), 1);
        doc->findChild<QToolButton*>(QStringLiteral("rfProgressStop"))->click();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Stopped));

        // And while its call waits: stopped the same, its call answered.
        registry().reset();
        answer.reset();
        bool asked = false;
        QTimer asks;
        asks.setInterval(50);
        connect(&asks, &QTimer::timeout, this, [&] {
            if (asked || registry().count() == 0 || !registry().jobs().first().canStop || !doc->isAnalysing()) return;
            asked = registry().stop(registry().jobs().first().id);
        });
        asks.start();
        control->callToolFor(7, tool, {{"path", file}, {"timeout", 120}}, done);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 130000);
        QVERIFY(asked);
        QVERIFY(answerOf(*answer).value("stopped").toBool());
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Stopped));
    }

    // A batch whose sweep goes on past what it waited: the batch is over, and
    // the run is a job of its own - Claude's, at full speed, stopped there.
    // (Asked by a conversation of the panel's, 7, and by a client of the
    // server's that is none, 0.)
    void aRunOutlivesClaudesBatch_data()
    {
        QTest::addColumn<quint64>("caller");
        QTest::newRow("a conversation") << quint64(7);
        QTest::newRow("another client") << quint64(0);
    }
    void aRunOutlivesClaudesBatch()
    {
        QFETCH(quint64, caller);
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        RF25Doc* doc = openAnalysed("batched.qrf25");
        QVERIFY(doc != nullptr);
        std::optional<QJsonObject> answer;
        control->callToolFor(caller, "batch",
                             {{"calls", QJsonArray{QJsonObject{{"tool", "rf25_sweep"},
                                                               {"arguments", QJsonObject{{"path", doc->getDocName()}, {"timeout", 2}}}}}}},
                             [&answer](const QJsonObject& r) { answer = r; });
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QVERIFY2(doc->isAnalysing(), qPrintable(QJsonDocument(*answer).toJson()));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2 && going() == 1, 10000);
        QVERIFY(atFullSpeed());
        QString run;
        for (const Job& job : registry().jobs()) {
            QCOMPARE(startedBy(job), QStringLiteral("claude"));
            if (!isOver(job.status)) run = job.id;
        }
        QCOMPARE(registry().job(run)->kind, QStringLiteral("sweep"));
        QVERIFY(registry().stop(run));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QCOMPARE(int(registry().job(run)->status), int(Status::Stopped));
        QVERIFY(!atFullSpeed());
    }

    // How far each has got: the user's sweep, Claude's past its call, and the
    // solve listed beside a sweep, each its own and not the other's.
    void anRf25RunsProgressIsItsOwn()
    {
        QStringList widths;
        for (int w = 60; w < 160; ++w) widths << QStringLiteral("%1[um]").arg(w);
        RF25Doc* doc = openAnalysed("progress.qrf25", widths.join(QStringLiteral(", ")));
        QVERIFY(doc != nullptr);
        const QString tag = tagOf(doc, QStringLiteral("rf_sweep"));
        // (What the job says lies between what the run had done before it was
        //  read and after: the sweep goes on meanwhile.)
        const auto itsOwn = [&](const QString& id, const std::function<void()>& read) {
            for (int i = 0; i < 600 && doc->isAnalysing(); ++i) {
                int before = 0, after = 0, of = 0;
                doc->analysisRunning(&before, &of);
                read();
                const int said = registry().job(id)->percent;
                doc->analysisRunning(&after);
                if (before > 0 && before < of && said >= 100 * before / of && said <= 100 * after / of && said > 0 && said < 100) return true;
                QTest::qWait(10);
            }
            return false;
        };
        const auto tracker = [this] { runs()->pollNow(); };
        QVERIFY(doc->runAnalysis(tag));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        const Job users = registry().jobs().first();
        QVERIFY2(users.name.contains(QStringLiteral("progress.qrf25")) && users.name.contains(QStringLiteral("widths")), qPrintable(users.name));
        QVERIFY(itsOwn(users.id, tracker));
        doc->stopAnalysis();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);

        // A solve held at its start has got nowhere, whatever the sweep beside it has.
        registry().reset();
        doc->holdSolves(true);
        doc->solve();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
        const QString solve = registry().jobs().first().id;
        QVERIFY(doc->runAnalysis(tag));
        int done = 0;
        QTRY_VERIFY_WITH_TIMEOUT((doc->analysisRunning(&done), done > 2), 60000);
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        QCOMPARE(registry().job(solve)->percent, -1);
        QVERIFY2(!registry().job(solve)->said.contains(QStringLiteral("widths")), qPrintable(registry().job(solve)->said));
        runs()->stop(doc);
        doc->holdSolves(false);
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0 && !doc->isAnalysing(), 60000);

        registry().reset();
        // (Claude's, of more points: they outlast its call.)
        doc = openAnalysed("progress2.qrf25", manyWidths(60, 120, 1500));
        QVERIFY(doc != nullptr);
        std::optional<QJsonObject> answer;
        claude("rf25_sweep", {{"path", doc->getDocName()}, {"timeout", 1}}, &answer);
        QVERIFY2(answerOf(*answer).value("running").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QCOMPARE(registry().count(), 1);
        // (Read by the calls' own timer, which a test cannot call.)
        const QString id = registry().jobs().first().id;
        int was = 0;
        bool own = false;
        while (!own && doc->isAnalysing()) {
            int of = 0, now = 0;
            doc->analysisRunning(&was, &of);
            QTest::qWait(300);
            doc->analysisRunning(&now);
            const int said = registry().job(id)->percent;
            own = said > 0 && said >= 100 * was / of && said <= 100 * now / of && said < 100;
        }
        QVERIFY(own);
        doc->stopAnalysis();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
    }

    // How one failed, each way alone: a sweep that solves no point of any, one
    // that solves some and cannot read another, a search that solves nothing.
    // The user's, Claude's while its call waits, and past its call: failed, and
    // why. (Claude's search that solved nothing was listed as finished, 100 %,
    // with nothing said.)
    void anRf25AnalysisFailsAsItsResultSays_data()
    {
        QTest::addColumn<QString>("type");
        QTest::addColumn<bool>("solvesNone");
        QTest::addColumn<QString>("says");
        QTest::newRow("a sweep that solves nothing") << QStringLiteral("rf_sweep") << true << QStringLiteral("0 of 2");
        QTest::newRow("a sweep with a point it cannot read")
            << QStringLiteral("rf_sweep") << false << QStringLiteral("outside the solution's frequencies");
        QTest::newRow("a search that solves nothing") << QStringLiteral("rf_optimization") << true << QStringLiteral("NO SOLUTION");
    }
    void anRf25AnalysisFailsAsItsResultSays()
    {
        QFETCH(QString, type);
        QFETCH(bool, solvesNone);
        QFETCH(QString, says);
        RF25Doc* doc = openAnalysed("fails.qrf25", QStringLiteral("60[um], 100[um]"), QStringLiteral("Z0"), [&](qucs_s::rf25::Model& m) {
            if (!solvesNone) unreadPast90um(m);
            if (solvesNone) unsolvable(m);
            for (qucs_s::rf25::Node& n : m.root.child(QStringLiteral("rf_analyses"))->children)
                if (n.type == QLatin1String("rf_optimization")) {
                    n.props.insert(QStringLiteral("method"), QStringLiteral("nm"));
                    n.props.insert(QStringLiteral("maxiter"), 5);
                }
        });
        QVERIFY(doc != nullptr);
        const auto failed = [&](const char* whose) {
            const Job job = registry().jobs().first();
            if (registry().count() == 1 && job.status == Status::Failed && job.outcome.contains(says)) return true;
            qWarning("%s: %d job(s), status %d, %d %%: %s", whose, registry().count(), int(job.status), job.percent, qPrintable(job.outcome));
            return false;
        };
        QString why;
        QVERIFY2(doc->runAnalysis(tagOf(doc, type), &why), qPrintable(why));
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && going() == 0, 600000);
        QVERIFY(failed("the user's"));
        if (type == QLatin1String("rf_sweep")) QCOMPARE(doc->sweepResult().solved, solvesNone ? 0 : 1);
        const QString tool = type == QLatin1String("rf_sweep") ? QStringLiteral("rf25_sweep") : QStringLiteral("rf25_optimize");
        registry().reset();
        std::optional<QJsonObject> answer;
        claude(tool, {{"path", doc->getDocName()}, {"timeout", 600}}, &answer);
        QVERIFY(!answerOf(*answer).value("running").toBool());
        QCOMPARE(going(), 0);
        QVERIFY(failed("Claude's"));
    }

    // Claude's sweep that goes on past its call and then fails: failed, and why.
    void claudesSweepFailsPastItsCall()
    {
        RF25Doc* doc = openAnalysed("later.qrf25", manyWidths(60, 80, 1500) + QStringLiteral(", 100[um]"), QStringLiteral("Z0"), unreadPast90um);
        QVERIFY(doc != nullptr);
        std::optional<QJsonObject> answer;
        claude("rf25_sweep", {{"path", doc->getDocName()}, {"timeout", 1}}, &answer);
        QVERIFY2(answerOf(*answer).value("running").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 600000);
        QCOMPARE(registry().count(), 1);
        const Job job = registry().jobs().first();
        QCOMPARE(int(job.status), int(Status::Failed));
        QVERIFY2(job.outcome.contains(QStringLiteral("outside the solution's frequencies")), qPrintable(job.outcome));
        QCOMPARE(doc->sweepResult().solved, 1500);
    }

    // Stopped - in the window, or by its client - while it waits, a call of
    // Claude's stops the sweep or the search it began, by itself, in a batch or
    // in a script; and is said to have been stopped. (In a batch or a script the
    // call waited out its time, and the run went on with no job and no Stop.)
    void aStoppedCallStopsItsAnalysis_data()
    {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<QString>("within");
        QTest::addColumn<bool>("window");
        for (const char* tool : {"rf25_sweep", "rf25_optimize"})
            for (const char* within : {"", "batch", "run_script"})
                for (const bool window : {true, false})
                    QTest::addRow("%s, %s, %s", tool, *within == 0 ? "by itself" : within, window ? "the window" : "its client")
                        << QString(tool) << QString(within) << window;
    }
    void aStoppedCallStopsItsAnalysis()
    {
        QFETCH(QString, tool);
        QFETCH(QString, within);
        QFETCH(bool, window);
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        RF25Doc* doc = openAnalysed("stops.qrf25");
        QVERIFY(doc != nullptr);
        const auto [outer, arguments] = asWithin(within, tool, {{"path", doc->getDocName()}, {"timeout", 300}});
        bool stopped = false;
        std::optional<QJsonObject> answer;
        QElapsedTimer since;
        claude(outer, arguments, &answer, [&] {
            int done = 0;
            QString said;
            doc->analysisRunning(&done, nullptr, &said);
            if (stopped || !doc->isAnalysing() || registry().count() == 0 || (done == 0 && said.isEmpty())) return;
            if (window && !registry().jobs().first().canStop) return;
            stopped = true;
            since.start();
            if (window) QVERIFY(registry().stop(registry().jobs().first().id));
            else control->cancelCall(7, outer);
            // (Seen while it ends: no run of its own.)
            runs()->pollNow();
        });
        QVERIFY(stopped && answer.has_value());
        QVERIFY2(!doc->isAnalysing(), "the run went on");
        QVERIFY2(since.elapsed() < 120000, "the call waited out its time");
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        QVERIFY2(registry().jobs().first().status == Status::Stopped, qPrintable(registry().jobs().first().said));
        QVERIFY(!atFullSpeed());
    }

    // The user's own sweep, waited for by a call of Claude's that is then
    // stopped: the call ends, and the sweep goes on, the user's still.
    void aStoppedCallLeavesTheUsersSweep_data()
    {
        QTest::addColumn<QString>("within");
        QTest::newRow("by itself") << QString();
        QTest::newRow("in a batch") << QStringLiteral("batch");
        QTest::newRow("in a script") << QStringLiteral("run_script");
    }
    void aStoppedCallLeavesTheUsersSweep()
    {
        QFETCH(QString, within);
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        RF25Doc* doc = openAnalysed("theirs.qrf25");
        QVERIFY(doc != nullptr);
        const QString tag = tagOf(doc, QStringLiteral("rf_sweep"));
        QVERIFY(doc->runAnalysis(tag));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        const QString users = registry().jobs().first().id;
        const auto [outer, arguments] = asWithin(within, QStringLiteral("rf25_sweep"), {{"path", doc->getDocName()}, {"timeout", 300}});
        std::optional<QJsonObject> answer;
        QElapsedTimer since;
        int looks = 0;
        claude(outer, arguments, &answer, [&] {
            if (++looks != 10) return;
            since.start();
            control->cancelCall(7, outer);
        });
        QVERIFY(answer.has_value());
        QVERIFY2(since.isValid() && since.elapsed() < 120000, "the call waited out its time");
        runs()->pollNow();
        QVERIFY(doc->isAnalysing() && !doc->analysisStopping());
        QVERIFY(!isOver(registry().job(users)->status) && atFullSpeed());
        QCOMPARE(startedBy(*registry().job(users)), QStringLiteral("user"));
        QCOMPARE(going(), 1);
        QVERIFY(registry().stop(users));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0 && !doc->isAnalysing(), 60000);
    }

    // One model solved and swept at once, the one by Claude and the other by the
    // user: Claude's over - ended by itself, stopped in its tab or in the window,
    // its call waiting or past its timeout -, the user's is the user's, listed,
    // at full speed, with its Stop. (It was in no list, or listed as Claude's.)
    void theUsersRunBesideClaudes_data()
    {
        QTest::addColumn<bool>("claudeSweeps");
        QTest::addColumn<bool>("waits");
        QTest::addColumn<QString>("end");
        for (const bool sweeps : {true, false})
            for (const bool waits : {true, false})
                for (const char* end : {"by itself", "its tab", "the window"})
                    QTest::addRow("Claude's %s, %s, %s", sweeps ? "sweep" : "solve", waits ? "its call waiting" : "past its call", end)
                        << sweeps << waits << QString(end);
    }
    void theUsersRunBesideClaudes()
    {
        QFETCH(bool, claudeSweeps);
        QFETCH(bool, waits);
        QFETCH(QString, end);
        RF25Doc* doc = openAnalysed("both.qrf25", claudeSweeps && end == QLatin1String("by itself") ? manyWidths(60, 120, 1500) : QString());
        QVERIFY(doc != nullptr);
        const QString tag = tagOf(doc, QStringLiteral("rf_sweep"));
        doc->holdSolves(true);   // (a solve lasts until it is let go)
        const auto claudes = [&] { return claudeSweeps ? doc->isAnalysing() : doc->isSolving(); };
        const auto users = [&] { return claudeSweeps ? doc->isSolving() : doc->isAnalysing(); };
        QString id;
        bool ended = false;
        const auto begin = [&] {
            if (claudeSweeps) doc->solve();
            else QVERIFY(doc->runAnalysis(tag));
        };
        const auto finish = [&] {
            ended = true;
            if (end == QLatin1String("the window")) QVERIFY(registry().stop(id));
            else if (end == QLatin1String("its tab")) claudeSweeps ? doc->stopAnalysis() : doc->stopSolving();
            else if (!claudeSweeps) doc->holdSolves(false);
        };
        std::optional<QJsonObject> answer;
        claude(claudeSweeps ? QStringLiteral("rf25_sweep") : QStringLiteral("rf25_solve"),
               {{"path", doc->getDocName()}, {"timeout", waits ? 300 : 1}}, &answer, [&] {
                   if (!waits || ended || !claudes() || registry().count() == 0 || !registry().jobs().first().canStop) return;
                   if (!users()) return begin();
                   if (id.isEmpty()) id = registry().jobs().first().id;
                   else finish();
               });
        QVERIFY(answer.has_value());
        if (!waits) {
            QVERIFY(claudes());
            id = registry().jobs().first().id;
            begin();
            QTRY_VERIFY_WITH_TIMEOUT(registry().job(id)->canStop, 10000);
            finish();
        }
        QVERIFY(ended);
        QTRY_VERIFY_WITH_TIMEOUT(!claudes() && isOver(registry().job(id)->status), 300000);
        QVERIFY(users());
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2 && going() == 1, 10000);
        QCOMPARE(int(registry().job(id)->status), int(end == QLatin1String("by itself") ? Status::Finished : Status::Stopped));
        // (Claude's sweep over, what it said last is its own, not the solve's.)
        if (claudeSweeps) QVERIFY2(!registry().job(id)->said.contains(QStringLiteral("Solving")), qPrintable(registry().job(id)->said));
        const auto theirs = userJobOf(doc->getDocName());
        QVERIFY(theirs.has_value() && theirs->id != id);
        QCOMPARE(theirs->kind, claudeSweeps ? QStringLiteral("solve") : QStringLiteral("sweep"));
        QVERIFY(!isOver(theirs->status) && atFullSpeed());
        QVERIFY(registry().stop(theirs->id));
        QTRY_VERIFY_WITH_TIMEOUT(!users() && going() == 0, 60000);
        QCOMPARE(int(registry().job(theirs->id)->status), int(Status::Stopped));
        QCOMPARE(registry().count(), 2);
    }

    // A run a batch or a script of Claude's begins is its job, with the file it
    // is of, whatever tab was in front as it began - and what the user begins
    // meanwhile in that tab is the user's. (The first was listed as the user's,
    // the second as Claude's.)
    void aRunWithinIsOfItsFile_data()
    {
        QTest::addColumn<QString>("within");
        QTest::addColumn<bool>("rf");
        QTest::addColumn<bool>("byPath");
        for (const char* within : {"batch", "run_script"})
            for (const bool rf : {false, true})
                for (const bool byPath : {true, false})
                    QTest::addRow("%s, %s, %s", within, rf ? "RF 2.5D" : "2D", byPath ? "named" : "brought in front")
                        << QString(within) << rf << byPath;
    }
    void aRunWithinIsOfItsFile()
    {
        QFETCH(QString, within);
        QFETCH(bool, rf);
        QFETCH(bool, byPath);
        QucsDoc* theirs = nullptr;
        if (rf) theirs = openAnalysed("within.qrf25");
        else theirs = openModel(longTransient("within.qfem"));
        QVERIFY(theirs != nullptr);
        const QString file = theirs->getDocName(), name = QFileInfo(file).fileName();
        MultiphysicsDoc* front = openModel(longTransient("front.qfem"));
        QVERIFY(front != nullptr && front->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        QJsonObject arguments{{"timeout", 300}};
        QList<std::pair<QString, QJsonObject>> calls;
        if (byPath) arguments.insert("path", file);
        else calls.append({QStringLiteral("show_document"), {{"path", file}}});
        calls.append({rf ? QStringLiteral("rf25_sweep") : QStringLiteral("fem_solve"), arguments});
        const auto [outer, asked] = asWithin(within, calls);
        QStringList alone, both;
        int looks = 0;
        std::optional<QJsonObject> answer;
        claude(outer, asked, &answer, [&] {
            if (!runs()->isBusy(theirs) || !both.isEmpty() || ++looks % 10 != 0) return;
            if (alone.isEmpty()) {
                alone = listed();
                front->compute();
            } else {
                both = listed();
                runs()->stop(theirs);
            }
        });
        QCOMPARE(alone, QStringList{"claude " + name});
        QCOMPARE(both, (QStringList{"claude " + name, "user front.qfem"}));
        QVERIFY(front->isBusy() && atFullSpeed());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
        QVERIFY(runs()->stop(front));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QCOMPARE(registry().count(), 2);
    }

    // What a batch's job is of, for the window's Show: the file it solves, not
    // one it looks at after.
    void aBatchsJobIsOfWhatItSolves()
    {
        const QString file = longTransient("solved.qfem");
        QVERIFY(openModel(file) != nullptr);
        const QString other = longTransient("looked_at.qfem");
        QVERIFY(openModel(other) != nullptr);
        const auto [outer, arguments] = asWithin(QStringLiteral("batch"), {{"fem_solve", {{"path", file}, {"timeout", 1}}},
                                                                          {"fem_describe", {{"path", other}}},
                                                                          {"list_background_jobs", {}}});
        std::optional<QJsonObject> answer;
        claude(outer, arguments, &answer);
        const Job job = registry().jobs().last();
        QCOMPARE(job.tool, QStringLiteral("batch"));
        QCOMPARE(QFileInfo(job.document).fileName(), QStringLiteral("solved.qfem"));
        // One that it changes after is the one it is of then.
        QucsDoc* solved = app->findDoc(file);
        QVERIFY(solved != nullptr);
        runs()->stop(solved);
        QVERIFY(dynamic_cast<MultiphysicsDoc*>(solved)->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        const QJsonObject more{{"path", other}, {"action", "parameters"}, {"parameters", QJsonArray{QJsonObject{{"name", "extra"}, {"expression", "1"}}}}};
        const auto [again, both] = asWithin(QStringLiteral("batch"), {{"fem_solve", {{"path", file}, {"timeout", 1}}}, {"fem_edit", more}, {"list_background_jobs", {}}});
        claude(again, both, &answer);
        QCOMPARE(registry().jobs().last().tool, QStringLiteral("batch"));
        QCOMPARE(QFileInfo(registry().jobs().last().document).fileName(), QStringLiteral("looked_at.qfem"));
    }

    // A run the user began the moment before a batch or a script of Claude's
    // asks for one of the same model, or while a call of Claude's only waits, its
    // tab in front: the user's. (The second was listed as Claude's.)
    void theUsersRunBesideAWaitingCall_data()
    {
        QTest::addColumn<QString>("within");
        QTest::newRow("a batch") << QStringLiteral("batch");
        QTest::newRow("a script") << QStringLiteral("run_script");
        QTest::newRow("a script in a batch") << QStringLiteral("batch run_script");
        QTest::newRow("a batch in a script") << QStringLiteral("run_script batch");
        QTest::newRow("wait_for") << QString();
    }
    void theUsersRunBesideAWaitingCall()
    {
        QFETCH(QString, within);
        MultiphysicsDoc* model = openModel(longTransient("users.qfem"));
        QVERIFY(model != nullptr && model->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        std::pair<QString, QJsonObject> call{QStringLiteral("wait_for"), {{"event", "dialog"}, {"timeout", 2}}};
        if (!within.isEmpty()) {
            call = {QStringLiteral("fem_solve"), {{"path", model->getDocName()}, {"timeout", 5}}};
            const QStringList outers = within.split(QLatin1Char(' '));   // (the outermost first)
            for (qsizetype i = outers.size() - 1; i >= 0; --i) call = asWithin(outers.at(i), call.first, call.second);
        }
        const auto& [tool, arguments] = call;
        if (!within.isEmpty()) model->compute();
        std::optional<QJsonObject> answer;
        QStringList during;
        claude(tool, arguments, &answer, [&] {
            if (!model->isBusy()) model->compute();
            else if (during.isEmpty()) during = listed();
        });
        QCOMPARE(during, QStringList{"user users.qfem"});
        QVERIFY(model->isBusy());
        runs()->pollNow();
        QVERIFY(userJobOf(model->getDocName()).has_value());
        QCOMPARE(going(), 1);
    }

    // So, too, one model solved and swept at once, the one by a batch of Claude's
    // that has more to do, the other by the user.
    void theUsersRunBesideABatchs_data()
    {
        QTest::addColumn<bool>("claudeSweeps");
        QTest::newRow("Claude's sweep") << true;
        QTest::newRow("Claude's solve") << false;
    }
    void theUsersRunBesideABatchs()
    {
        QFETCH(bool, claudeSweeps);
        const QString next = longTransient("next.qfem");
        QVERIFY(openModel(next) != nullptr);
        RF25Doc* doc = openAnalysed("both.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        const auto [outer, arguments] = asWithin(QStringLiteral("batch"), {{claudeSweeps ? "rf25_sweep" : "rf25_solve", {{"path", doc->getDocName()}, {"timeout", 300}}},
                                                                          {"fem_solve", {{"path", next}, {"timeout", 300}}}});
        auto* other = dynamic_cast<MultiphysicsDoc*>(app->findDoc(next));
        QVERIFY(other != nullptr);
        bool begun = false, stopped = false;
        QStringList during;
        std::optional<QJsonObject> answer;
        claude(outer, arguments, &answer, [&] {
            if (!begun) {
                if (registry().count() == 0 || !(claudeSweeps ? doc->isAnalysing() : doc->isSolving())) return;
                begun = true;
                if (claudeSweeps) doc->solve();
                else doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep")));
            } else if (!stopped) {
                stopped = true;
                claudeSweeps ? doc->stopAnalysis() : doc->stopSolving();
            } else if (other->isBusy() && going() == 2) {
                during = listed();
                other->cancelJob();
            }
        });
        QCOMPARE(during, (QStringList{"claude next.qfem", "user both.qrf25"}));
        QVERIFY(userJobOf(doc->getDocName()).has_value());
        QCOMPARE(userJobOf(doc->getDocName())->kind, claudeSweeps ? QStringLiteral("solve") : QStringLiteral("sweep"));
        QCOMPARE(going(), 1);
    }

    // A call cancelled that waits on a solve it did not begin - the user's, or an
    // earlier call's -: it ends at once, and that solve goes on. (It waited out
    // its time, in a batch or a script with every other call behind it.)
    void aCancelledCallLeavesTheSolveItJoined_data()
    {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<bool>("users");
        QTest::addColumn<QString>("within");
        for (const char* within : {"", "batch", "run_script"}) {
            const auto row = [within](const char* tool, bool users) {
                QTest::addRow("%s, %s%s%s", tool, users ? "the user's" : "Claude's", *within ? ", in a " : "", within)
                    << QString(tool) << users << QString(within);
            };
            row("rf25_solve", true);
            row("rf25_solve", false);
            row("rf25_converge", false);   // (the tab begins no such check)
            row("rf25_inductance", true);
            row("rf25_inductance", false);
        }
    }
    void aCancelledCallLeavesTheSolveItJoined()
    {
        QFETCH(QString, tool);
        QFETCH(bool, users);
        QFETCH(QString, within);
        RF25Doc* doc = openAnalysed("joined.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        std::optional<QJsonObject> answer;
        if (users) doc->solve();
        else claude(tool, {{"path", doc->getDocName()}, {"timeout", 1}}, &answer);
        QTRY_VERIFY_WITH_TIMEOUT(doc->isSolving() && registry().count() == 1, 10000);
        const QString id = registry().jobs().first().id;
        const quint64 stops = doc->stops();
        QElapsedTimer since;
        int looks = 0;
        const auto [outer, arguments] = asWithin(within, tool, {{"path", doc->getDocName()}, {"timeout", 120}});
        claude(outer, arguments, &answer, [&, outer = outer] {
            if (++looks != 10) return;
            since.start();
            app->findChild<QucsControl*>()->cancelCall(7, outer);
        });
        QVERIFY(since.isValid());
        QVERIFY2(since.elapsed() < 60000, "the call waited out its time");
        QVERIFY(answer->value("isError").toBool());
        // (A script is stopped there: what its call answered is not its answer.)
        const QByteArray said = QJsonDocument(*answer).toJson();
        if (within != QLatin1String("run_script")) QVERIFY2(said.contains("which it had not begun, goes on"), said.left(600).constData());
        runs()->pollNow();
        QVERIFY(doc->isSolving());
        QCOMPARE(doc->stops(), stops);
        QCOMPARE(going(), 1);
        QVERIFY(!isOver(registry().job(id)->status) && atFullSpeed());
        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0 && !doc->isSolving(), 60000);
        QCOMPARE(int(registry().job(id)->status), int(Status::Stopped));
    }

    // Claude's run of a file beside the user's of another file of the same name:
    // its job is of its own file, and Stop on it stops its own run. (It was taken
    // for the user's, whose run the Stop then stopped.)
    void aJobIsOfItsFileNotOfItsName_data()
    {
        QTest::addColumn<bool>("rf");
        QTest::addColumn<bool>("open");
        QTest::newRow("2D, by a relative path") << false << true;
        QTest::newRow("2D, not open yet") << false << false;
        QTest::newRow("RF 2.5D, by a relative path") << true << true;
        QTest::newRow("RF 2.5D, not open yet") << true << false;
    }
    void aJobIsOfItsFileNotOfItsName()
    {
        QFETCH(bool, rf);
        QFETCH(bool, open);
        const QString name = rf ? QStringLiteral("same.qrf25") : QStringLiteral("same.qfem");
        QVERIFY(QDir().mkpath(path("a")) && QDir().mkpath(path("b")));
        const QString theirs = path("a/" + name), its = path("b/" + name);
        // (The user's the first of the tabs: the first of that name.)
        for (const QString& file : {QStringLiteral("a/"), QStringLiteral("b/")}) {
            if (rf) QVERIFY(openAnalysed(file + name) != nullptr);
            else QVERIFY(openModel(longTransient(file + name)) != nullptr);
        }
        if (!open) closeTabOf(app->documentWidget(app->findDoc(its)));
        QCOMPARE(app->findDoc(its) != nullptr, open);
        QucsDoc* users = app->findDoc(theirs);
        QVERIFY(users != nullptr);
        if (auto* model = dynamic_cast<MultiphysicsDoc*>(users)) QVERIFY(model->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        if (auto* model = dynamic_cast<MultiphysicsDoc*>(users)) model->compute();
        if (auto* model = dynamic_cast<RF25Doc*>(users)) QVERIFY(model->runAnalysis(tagOf(model, QStringLiteral("rf_sweep"))));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        std::optional<QJsonObject> answer;
        claude(rf ? "rf25_sweep" : "fem_solve", {{"path", open ? "b/" + name : its}, {"timeout", 1}}, &answer);
        QucsDoc* claudes = app->findDoc(its);
        QVERIFY(claudes != nullptr && claudes != users);
        QVERIFY(runs()->isBusy(claudes) && runs()->isBusy(users));
        runs()->pollNow();
        QTest::qWait(600);
        QCOMPARE(registry().count(), 2);
        const auto job = userJobOf(theirs);
        QVERIFY(job.has_value() && QFileInfo(job->document) == QFileInfo(theirs));
        QString id;
        for (const Job& j : registry().jobs())
            if (startedBy(j) == QLatin1String("claude")) id = j.id;
        QVERIFY(!id.isEmpty());
        QVERIFY2(QFileInfo(registry().job(id)->document) == QFileInfo(its), qPrintable(registry().job(id)->document));
        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(isOver(registry().job(id)->status) && !runs()->isBusy(claudes), 60000);
        QCOMPARE(int(registry().job(id)->status), int(Status::Stopped));
        QVERIFY(runs()->isBusy(users) && !isOver(registry().job(job->id)->status));
    }

    // Named as the tools take it - a model with no file by its title, a file by
    // its name in another case -: the one job. (The run was listed as the user's.)
    void aJobOfAModelNamedOtherwise_data()
    {
        QTest::addColumn<bool>("saved");
        QTest::addColumn<QString>("within");
        for (const char* within : {"", "batch", "run_script"}) {
            QTest::addRow("by its title%s%s", *within ? ", in a " : "", within) << false << QString(within);
            QTest::addRow("in another case%s%s", *within ? ", in a " : "", within) << true << QString(within);
        }
    }
    void aJobOfAModelNamedOtherwise()
    {
        QFETCH(bool, saved);
        QFETCH(QString, within);
        const QString file = longTransient("named.qfem");
        MultiphysicsDoc* front = openModel(longTransient("front.qfem"));
        QVERIFY(front != nullptr);
        std::optional<QJsonObject> answer;
        QString name = QStringLiteral("NAMED.qfem");
        if (saved) {
            QVERIFY(openModel(file) != nullptr);
        } else {
            QFile f(file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            claude("fem_model", {{"action", "new"}, {"model", QJsonDocument::fromJson(f.readAll()).object()}}, &answer);
            name = app->DocumentTab->tabText(app->DocumentTab->currentIndex()).remove(QLatin1Char('&'));
        }
        auto* model = qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
        QVERIFY(model != nullptr && model->getDocName().isEmpty() != saved);
        app->showDocument(front);
        QVERIFY(model->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        const auto [tool, arguments] = asWithin(within, QStringLiteral("fem_solve"), {{"path", name}, {"timeout", 300}});
        QStringList owners;
        int looks = 0;
        claude(tool, arguments, &answer, [&] {
            if (!model->isBusy() || ++looks != 10) return;
            for (const Job& job : registry().jobs()) owners << startedBy(job);
            model->cancelJob();
        });
        QVERIFY2(looks >= 10, QJsonDocument(*answer).toJson().left(400).constData());
        QCOMPARE(owners, QStringList{"claude"});
        model->setDocChanged(false);
    }

    // A fem_build that waits behind the user's solve of the model, and is
    // cancelled: it ends at once, the solve goes on, and nothing is built after
    // it. (It stopped the solve.)
    void aCancelledBuildLeavesTheUsersSolve_data()
    {
        QTest::addColumn<bool>("three");
        QTest::addColumn<QString>("within");
        for (const bool three : {false, true})
            for (const char* within : {"", "batch", "run_script"})
                QTest::addRow("%s%s%s", three ? "3D" : "2D", *within ? ", in a " : "", within) << three << QString(within);
    }
    // The model of \a three dimensions, or two, open: the first solves in some
    // seconds, the second for hours unless \a brief.
    QWidget* openToBuild(bool three, bool brief = false)
    {
        QString file = path("built.qfem3d");
        if (three) {
            QFile::remove(file);
            if (!QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics3d/chip_heater.qfem3d"), file)) return nullptr;
            QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        } else if (brief) {
            QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/heater_transient.qfem"));
            if (!example.open(QIODevice::ReadOnly)) return nullptr;
            file = write("brief.qfem", example.readAll());
        } else {
            file = longTransient("built.qfem");
        }
        if (!app->gotoPage(file)) return nullptr;
        QWidget* tab = app->DocumentTab->currentWidget();
        if (auto* model = qobject_cast<MultiphysicsDoc*>(tab)) {
            model->waitForJob(60000);
            if (brief) model->buildMesh();   // (its solve makes none then)
            model->waitForJob(60000);
        }
        if (auto* model = qobject_cast<Multiphysics3DDoc*>(tab)) model->waitForIdle(60000);
        runs()->pollNow();
        registry().reset();
        return tab;
    }
    static void changeItsMesh(MultiphysicsDoc* model)
    {
        qucs_s::fem::Model m = model->model();
        if (qucs_s::fem::Node* mesh = m.find(m.mesh().tag)) mesh->props.insert(QStringLiteral("size"), QStringLiteral("coarse"));
        model->setModel(m, QStringLiteral("a coarser mesh"));
    }
    void aCancelledBuildLeavesTheUsersSolve()
    {
        QFETCH(bool, three);
        QFETCH(QString, within);
        QWidget* tab = openToBuild(three, true);
        auto* model = qobject_cast<MultiphysicsDoc*>(tab);
        auto* model3 = qobject_cast<Multiphysics3DDoc*>(tab);
        QVERIFY(three ? model3 != nullptr : model != nullptr);
        three ? model3->compute() : model->compute();
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        const quint64 stops = three ? model3->stops() : model->stops();
        const auto [outer, arguments] = asWithin(within, QStringLiteral("fem_build"),
                                                 {{"path", dynamic_cast<QucsDoc*>(tab)->getDocName()}, {"what", "mesh"}, {"timeout", 120}});
        QTimer::singleShot(0, this, [&, outer = outer] { app->findChild<QucsControl*>()->cancelCall(7, outer); });
        std::optional<QJsonObject> answer;
        bool busy = false;
        app->findChild<QucsControl*>()->callToolFor(7, outer, arguments, [&](const QJsonObject& r) {
            busy = three ? model3->solving() : model->isBusy();
            answer = r;
        });
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QVERIFY(busy && answer->value("isError").toBool());
        const QByteArray said = QJsonDocument(*answer).toJson();
        if (within != QLatin1String("run_script")) QVERIFY2(said.contains("which it had not begun, goes on"), said.left(600).constData());
        QCOMPARE(three ? model3->stops() : model->stops(), stops);
        QCOMPARE(registry().count(), 1);
        const auto users = userJobOf(dynamic_cast<QucsDoc*>(tab)->getDocName());
        QVERIFY(users.has_value() && !isOver(users->status));
        // The user's over by itself, nothing is built for the call that went: the
        // 3D mesh the solve's, the 2D one, of a size changed meanwhile, not made.
        std::shared_ptr<const void> its;
        if (three) {
            connect(model3, &Multiphysics3DDoc::stateChanged, this, [&, model3] {
                if (its == nullptr && !model3->isBusy()) its = model3->mesh();
            });
        } else {
            changeItsMesh(model);
        }
        QVERIFY(three ? model3->waitForIdle(600000) : model->waitForJob(120000));
        QTest::qWait(600);
        if (three) disconnect(model3, &Multiphysics3DDoc::stateChanged, this, nullptr);
        QVERIFY(!runs()->isBusy(dynamic_cast<QucsDoc*>(tab)));
        if (three) QVERIFY(model3->solution() != nullptr && !model3->solutionStale() && its != nullptr && model3->mesh() == its);
        else QVERIFY(model->meshStale());
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().job(users->id)->status), int(Status::Finished));
    }

    // Not cancelled: past its time it says so, the solve still the user's, with
    // its one job; the solve ended, it answers with the mesh, or builds it; the
    // solve stopped, it builds nothing.
    void aBuildBehindTheUsersSolve_data()
    {
        QTest::addColumn<bool>("three");
        QTest::addColumn<QString>("end");
        for (const bool three : {false, true})
            for (const char* end : {"ended", "stopped"}) QTest::addRow("%s, %s", three ? "3D" : "2D", end) << three << QString(end);
        QTest::newRow("2D, ended, changed meanwhile") << false << QStringLiteral("ended, changed meanwhile");
        QTest::newRow("2D, past its time") << false << QStringLiteral("past its time");   // (the 3D one solves within it)
    }
    void aBuildBehindTheUsersSolve()
    {
        QFETCH(bool, three);
        QFETCH(QString, end);
        const bool late = end == QLatin1String("past its time"), stopped = end == QLatin1String("stopped"), ended = end.startsWith(QLatin1String("ended"));
        const bool changed = end.endsWith(QLatin1String("meanwhile"));
        QWidget* tab = openToBuild(three, ended);
        auto* model = qobject_cast<MultiphysicsDoc*>(tab);
        auto* model3 = qobject_cast<Multiphysics3DDoc*>(tab);
        QVERIFY(three ? model3 != nullptr : model != nullptr);
        three ? model3->compute() : model->compute();
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        const QString users = registry().jobs().first().id;
        if (stopped) QTimer::singleShot(50, this, [&] { three ? model3->cancel() : model->cancelJob(); });
        if (changed) QTimer::singleShot(0, this, [&] { changeItsMesh(model); });
        std::optional<QJsonObject> answer;
        claude("fem_build", {{"path", dynamic_cast<QucsDoc*>(tab)->getDocName()}, {"what", "mesh"}, {"timeout", late ? 1 : 250}}, &answer);
        const QByteArray said = QJsonDocument(*answer).toJson();
        QCOMPARE(answer->value("isError").toBool(), !ended);
        if (late) QVERIFY2(said.contains("It is still busy with other work"), said.left(600).constData());
        if (stopped) QVERIFY2(said.contains("Not built"), said.left(600).constData());
        runs()->pollNow();
        if (late) {
            QTest::qWait(600);
            QCOMPARE(registry().count(), 1);
            QVERIFY(model->isBusy() && !isOver(registry().job(users)->status));
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
            QCOMPARE(int(registry().job(users)->status), int(stopped ? Status::Stopped : Status::Finished));
        }
        if (ended) QVERIFY(three ? model3->mesh() && !model3->meshStale() : model->mesh() && !model->meshStale());
        QCOMPARE(startedBy(*registry().job(users)), QStringLiteral("user"));
        // (What it built after is a job of its own.)
        const bool built = changed || (three && ended);
        QCOMPARE(registry().count(), built ? 2 : 1);
        for (const Job& job : registry().jobs())
            if (job.id != users) QVERIFY(job.tool == QLatin1String("fem_build") && job.status == Status::Finished);
    }

    // A build that it began, cancelled: stopped.
    void aCancelledBuildIsStopped_data()
    {
        QTest::addColumn<bool>("three");
        QTest::newRow("2D") << false;
        QTest::newRow("3D") << true;
    }
    void aCancelledBuildIsStopped()
    {
        QFETCH(bool, three);
        QWidget* tab = openToBuild(three);
        auto* model = qobject_cast<MultiphysicsDoc*>(tab);
        auto* model3 = qobject_cast<Multiphysics3DDoc*>(tab);
        QVERIFY(three ? model3 != nullptr : model != nullptr);
        const quint64 stops = three ? model3->stops() : model->stops();
        std::optional<QJsonObject> answer;
        app->findChild<QucsControl*>()->callToolFor(7, "fem_build", {{"path", dynamic_cast<QucsDoc*>(tab)->getDocName()}, {"what", "mesh"}, {"timeout", 120}},
                                                    [&](const QJsonObject& r) { answer = r; });
        QVERIFY(three ? model3->meshing() : model->isBusy());
        app->findChild<QucsControl*>()->cancelCall(7, "fem_build");
        QCOMPARE(three ? model3->stops() : model->stops(), stops + 1);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value() && going() == 0, 60000);
        QVERIFY(!runs()->isBusy(dynamic_cast<QucsDoc*>(tab)));
    }

    // A solve of Claude's that waited behind the user's of the same model and began
    // as that ended: two runs, each its own. (In a batch or a script it was the
    // user's one job with the first.)
    void aSolveBehindTheUsersIsItsOwn_data()
    {
        QTest::addColumn<QString>("within");
        QTest::newRow("by itself") << QString();
        QTest::newRow("in a batch") << QStringLiteral("batch");
        QTest::newRow("in a script") << QStringLiteral("run_script");
    }
    void aSolveBehindTheUsersIsItsOwn()
    {
        QFETCH(QString, within);
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/heater_transient.qfem"));
        QVERIFY(example.open(QIODevice::ReadOnly));
        QByteArray text = example.readAll();
        text.replace("range(0, 2[s], 60[s])", "range(0, 0.5[s], 1500[s])");
        MultiphysicsDoc* model = openModel(write("behind.qfem", text));
        QVERIFY(model != nullptr && model->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        model->compute();
        // (It waits a second at most: asked for as the user's is about to end.)
        while (model->isBusy() && model->jobFraction() < 0.95) QTest::qWait(5);
        QVERIFY(model->isBusy());
        QCOMPARE(listed(), QStringList{"user behind.qfem"});
        const auto [tool, arguments] = asWithin(within, QStringLiteral("fem_solve"), {{"path", model->getDocName()}, {"timeout", 250}});
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer);
        QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(listed(), (QStringList{"claude behind.qfem", "user behind.qfem"}));
        for (const Job& job : registry().jobs()) QCOMPARE(int(job.status), int(Status::Finished));
    }

    // A run that is first seen at work once the call that asked for it is over -
    // an optimum applied, in a batch that looks at another file next; Compute
    // pressed while the model's geometry is still built -: Claude's. (It was
    // listed as the user's.)
    void whatClaudeAskedForIsClaudes_data()
    {
        QTest::addColumn<bool>("presses");
        QTest::addColumn<bool>("more");
        QTest::newRow("applies an optimum") << false << false;
        QTest::newRow("applies an optimum, in a batch, and looks on") << false << true;
        QTest::newRow("presses Compute") << true << false;
        QTest::newRow("presses Compute, and waits") << true << true;
        QTest::newRow("presses Compute, the build long listed") << true << true;
        QTest::newRow("opens it and presses Compute, in a batch") << true << false;
        QTest::newRow("opens it and presses Compute, in a script") << true << false;
    }
    void whatClaudeAskedForIsClaudes()
    {
        QFETCH(bool, presses);
        QFETCH(bool, more);
        std::optional<QJsonObject> answer;
        if (presses) {
            // (A process flow, its anneal built in the background as it opens.)
            const bool late = QLatin1String(QTest::currentDataTag()).endsWith(QLatin1String("listed"));
            const QString file = write("flow.qfem", QByteArray(R"({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
              "geometry": [{"type": "process", "tag": "pf1", "width": "2", "dx": "50[nm]", "dy": "2[nm]", "depth": "1", "features": [
                  {"type": "substrate", "tag": "sub", "label": "si", "material": "Silicon", "thickness": "2", "dopant": "P", "concentration": "1e15"},
                  {"type": "implant", "tag": "imp", "species": "B", "energy": "40", "dose": "1e15"},
                  {"type": "diffuse", "tag": "anl", "temperature": "1000[degC]", "time": "30[min]"}]},
                {"type": "form union", "tag": "fin"}],
              "materials": [{"tag": "m1", "material": "Silicon", "selection": {"all": true}}],
              "physics": [{"type": "electrostatics", "tag": "es", "features": [
                  {"type": "terminal", "name": "1", "V0": "1[V]", "selection": {"of": ["si"], "side": "top"}},
                  {"type": "ground", "selection": {"of": ["si"], "side": "bottom"}}]}],
              "mesh": {"size": "normal", "custom": true, "hmax": "0.02"}}],
              "studies": [{"type": "study", "tag": "std1", "steps": [{"type": "stationary"}]}]})")
                                                       .replace("\"dx\": \"50[nm]\", \"dy\": \"2[nm]\"", late ? "\"dx\": \"30[nm]\", \"dy\": \"1.5[nm]\"" : "\"dx\": \"50[nm]\", \"dy\": \"2[nm]\""));
            if (const QString row = QLatin1String(QTest::currentDataTag()); row.startsWith(QLatin1String("opens"))) {
                runs()->pollNow();
                registry().reset();
                const auto [tool, arguments] = asWithin(row.endsWith(QLatin1String("batch")) ? "batch" : "run_script", {{"open_document", {{"path", file}}}, {"trigger_action", {{"action", "Multiphysics > Compute"}}}});
                claude(tool, arguments, &answer);
                auto* model = qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
                QVERIFY(model != nullptr && model->workAwaited());
                QVERIFY(model->waitForJob(120000));
                runs()->pollNow();
                QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
                QStringList solves;
                for (const Job& job : registry().jobs())
                    if (job.kind == QLatin1String("solve")) solves << startedBy(job);
                QCOMPARE(solves, QStringList{"claude"});
                return;
            }
            MultiphysicsDoc* model = openModel(file);
            QVERIFY(model != nullptr);
            // (Built to be shown, and seen so before Compute asks for more.)
            QTRY_VERIFY_WITH_TIMEOUT(model->buildAwaited(), 10000);
            QVERIFY(!model->workAwaited());
            const quint64 shown = model->workNumber();
            if (more) runs()->pollNow();   // (else pressed as it opens, not looked at yet)
            if (late) {   // (the user's: the model opened)
                runs()->setListedPast(300);
                QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
                QCOMPARE(listed(), QStringList{"user flow.qfem"});
            }
            claude("trigger_action", {{"action", "Multiphysics > Compute"}}, &answer);
            QVERIFY2(model->building() && !model->isBusy(), "its geometry was built before Compute was pressed");
            QVERIFY(model->workAwaited() && model->workNumber() != shown);
            if (late) {
                QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2, 120000);
                QCOMPARE(listed(), (QStringList{"claude flow.qfem", "user flow.qfem"}));
                QVERIFY(model->waitForJob(120000));
                return;
            }
            QCOMPARE(registry().count(), 0);
            if (more) claude("wait_for", {{"event", "dialog"}, {"timeout", 5}}, &answer);
            QTRY_VERIFY_WITH_TIMEOUT(registry().count() > 0, 120000);
            QCOMPARE(listed(), QStringList{"claude flow.qfem"});
            QVERIFY(model->waitForJob(120000));
            return;
        }
        MultiphysicsDoc* other = openModel(longTransient("other.qfem"));
        QVERIFY(other != nullptr);
        RF25Doc* doc = openAnalysed("applied.qrf25");
        QVERIFY(doc != nullptr);
        // (An optimum to apply: what a search had when it was stopped.)
        QVERIFY(doc->runAnalysis(tagOf(doc, QStringLiteral("rf_optimization"))));
        QElapsedTimer since;
        since.start();
        int solved = 0;
        while (solved < 5 && since.elapsed() < 60000) {
            QTest::qWait(50);
            doc->analysisRunning(&solved);
        }
        doc->stopAnalysis();
        QVERIFY(doc->waitForAnalysis(60000));
        runs()->pollNow();
        registry().reset();
        doc->holdSolves(true);
        const std::pair<QString, QJsonObject> apply{QStringLiteral("rf25_optimize"), {{"path", doc->getDocName()}, {"action", "apply"}}};
        const auto [tool, arguments] = more ? asWithin(QStringLiteral("batch"), {apply, {QStringLiteral("fem_describe"), {{"path", other->getDocName()}}}}) : apply;
        claude(tool, arguments, &answer);
        QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QVERIFY(doc->isSolving());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
        QTest::qWait(600);
        for (const QString& line : listed()) QVERIFY2(line.startsWith(QLatin1String("claude ")), qPrintable(line));
        QCOMPARE(going(), 1);
    }

    // A call of Claude's that begins no run, the user solving the tab in front
    // meanwhile: the solve is the user's, and Claude's job says nothing of it, nor
    // is it of that tab unless it names it. (It told of the solve as of its own.)
#ifndef Q_OS_WIN
    void aCallThatBeginsNoRunSaysNothingOfTheUsers_data()
    {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<QString>("within");
        for (const char* tool : {"console", "build_verilog_a", "git_commit"}) QTest::newRow(tool) << QString(tool) << QString();
        for (const char* within : {"batch", "run_script"}) QTest::addRow("console in a %s", within) << QStringLiteral("console") << QString(within);
    }
    void aCallThatBeginsNoRunSaysNothingOfTheUsers()
    {
        QFETCH(QString, tool);
        QFETCH(QString, within);
        const auto back = qScopeGuard([openvaf = QucsSettings.OpenVAFExecutable] { QucsSettings.OpenVAFExecutable = openvaf; });
        QJsonObject arguments{{"kind", "terminal"}, {"input", "sleep 4"}, {"wait", 10}};
        if (tool == QLatin1String("build_verilog_a")) {
            const QString slow = write("slow-openvaf.sh", "#!/bin/sh\nsleep 4\nexit 1\n");
            QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
            QucsSettings.OpenVAFExecutable = slow;
            arguments = {{"file", write("some.va", "module some(p, n);\nendmodule\n")}};
        } else if (tool == QLatin1String("git_commit")) {
            const QString repository = path("repository");
            QDir(repository).removeRecursively();
            QVERIFY(QDir().mkpath(repository));
            const auto git = [&](const QStringList& words) {
                QProcess p;
                p.setWorkingDirectory(repository);
                p.start(QStringLiteral("git"), words);
                return p.waitForFinished(20000) && p.exitCode() == 0;
            };
            if (!git({"init", "-q"})) QSKIP("git is not here");
            QVERIFY(git({"config", "user.name", "Test"}) && git({"config", "user.email", "test@example.invalid"}));
            QVERIFY(QDir().mkpath(repository + "/.git/hooks"));
            const QString hook = write("repository/.git/hooks/pre-commit", "#!/bin/sh\nsleep 4\n");
            QFile::setPermissions(hook, QFile::permissions(hook) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
            write("repository/a.txt", "one\n");
            QVERIFY(git({"add", "a.txt"}));
            arguments = {{"path", write("repository/front.qfem", "")}, {"message", "some"}};
        }
        const QString looked = longTransient("looked_at.qfem");
        QVERIFY(openModel(looked) != nullptr);
        // (For git, a file of the repository it is asked of.)
        MultiphysicsDoc* front = openModel(longTransient(tool == QLatin1String("git_commit") ? "repository/front.qfem" : "front.qfem"));
        QVERIFY(front != nullptr && front->waitForJob(60000));
        runs()->pollNow();
        registry().reset();
        // (A batch, a script that has looked at another file: that one is its file.)
        auto call = std::pair{tool, arguments};
        if (!within.isEmpty()) call = asWithin(within, {{"fem_describe", {{"path", looked}}}, {tool, arguments}});
        QElapsedTimer since;
        since.start();
        std::optional<Job> its;
        QStringList during;
        std::optional<QJsonObject> answer;
        claude(call.first, call.second, &answer, [&] {
            if (!front->isBusy()) front->compute();
            if (since.elapsed() < 3000 || its) return;
            during = listed();
            for (const Job& job : registry().jobs())
                if (startedBy(job) == QLatin1String("claude")) its = job;
        });
        QVERIFY2(its.has_value(), QJsonDocument(*answer).toJson().left(400).constData());
        // (git's is of the file it names.)
        const QString of = !within.isEmpty() ? "looked_at.qfem" : tool == QLatin1String("git_commit") ? "front.qfem" : "";
        QCOMPARE(during, (QStringList{"claude " + of, "user front.qfem"}));
        QVERIFY2(its->said.isEmpty(), qPrintable(its->said));
        QVERIFY(its->percent <= 50);
        QVERIFY(front->isBusy());
    }
#endif

    // How far a sweep in a batch or a script is, the user's solve of the model
    // beside it or not: the sweep's points, and nothing of the solve. (It said
    // nothing by itself, and the solve's beside it.)
    void aSweepWithinSaysHowFarItIs_data()
    {
        QTest::addColumn<QString>("within");
        QTest::newRow("a batch") << QStringLiteral("batch");
        QTest::newRow("a script") << QStringLiteral("run_script");
    }
    void aSweepWithinSaysHowFarItIs()
    {
        QFETCH(QString, within);
        RF25Doc* doc = openAnalysed("far.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        const auto [tool, arguments] = asWithin(within, QStringLiteral("rf25_sweep"), {{"path", doc->getDocName()}, {"timeout", 300}});
        QString alone, beside;
        int percent = -1;
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer, [&] {
            int done = 0;
            doc->analysisRunning(&done);
            if (done < 200 || registry().count() == 0) return;
            const Job job = registry().jobs().last();
            if (alone.isEmpty()) {
                alone = job.said;
                percent = job.percent;
                if (!alone.isEmpty()) doc->solve();
            } else if (beside.isEmpty() && job.said != alone) {
                beside = job.said;
                doc->stopAnalysis();
            }
        });
        QVERIFY2(alone.contains(QLatin1String("point(s) solved")), qPrintable(alone));
        QVERIFY2(beside.contains(QLatin1String("point(s) solved")), qPrintable(beside));
        QVERIFY(percent >= 0);
        QVERIFY(doc->isSolving());
    }

    // The user's solve begun while a solve in a batch of Claude's still waits for
    // the model's mesh, its first or one after another: the user's, which that
    // call then waits on.
    void theUsersSolveBeforeABatchsBegins_data()
    {
        QTest::addColumn<bool>("second");
        QTest::newRow("its first") << false;
        QTest::newRow("its second") << true;
    }
    void theUsersSolveBeforeABatchsBegins()
    {
        QFETCH(bool, second);
        RF25Doc* doc = openAnalysed("before.qrf25");
        QVERIFY(doc != nullptr);
        const QString file = doc->getDocName();
        const std::pair<QString, QJsonObject> solve{QStringLiteral("rf25_solve"), {{"path", file}, {"timeout", 4}}};
        const QString rows = QStringLiteral("rows");
        const auto parameters = [](qucs_s::rf25::Model& m) -> qucs_s::rf25::Node* {
            for (qucs_s::rf25::Node& n : m.root.children)
                if (n.type == QLatin1String("rf_parameters")) return &n;
            return nullptr;
        };
        qucs_s::rf25::Model wider = doc->model();
        QVERIFY(parameters(wider) != nullptr);
        QJsonArray changed;
        for (const QJsonValue& row : parameters(wider)->props.value(rows).toArray())
            changed.append(row.toArray().at(0).toString() == QLatin1String("w") ? QJsonValue(QJsonArray{"w", "75[um]", ""}) : row);
        parameters(wider)->props.insert(rows, changed);
        QList<std::pair<QString, QJsonObject>> calls{solve};
        if (second) {
            calls.append({QStringLiteral("rf25_edit"),
                          {{"path", file}, {"action", "set"}, {"node", parameters(wider)->tag}, {"properties", QJsonObject{{"rows", changed}}}}});
            calls.append(solve);
        } else {
            QVERIFY(doc->setModel(wider, QStringLiteral("wider")));
        }
        const auto [tool, arguments] = asWithin(QStringLiteral("batch"), calls);
        // (Pressed as soon as the mesh is made anew: the call is waiting for it.)
        bool users = false;
        QTimer press;
        press.setInterval(0);
        connect(&press, &QTimer::timeout, this, [&] {
            if (users || !doc->isPreparing() || doc->isSolving() || doc->solvesBegun() != int(second)) return;
            users = true;
            doc->holdSolves(true);
            doc->solve();
        });
        press.start();
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer);
        press.stop();
        QVERIFY2(users, QJsonDocument(*answer).toJson().left(1500).constData());
        QVERIFY(doc->isSolving());
        runs()->pollNow();
        const auto theirs = userJobOf(file);
        QVERIFY2(theirs.has_value() && !isOver(theirs->status), qPrintable(listed().join(QLatin1String(", "))));
        QCOMPARE(going(), 1);
    }

    // A call of Claude's that waits on the user's solve of a model whose tab is
    // closed: that solve's one job.
    void aCallJoinsASolveWithoutATab()
    {
        RF25Doc* doc = openAnalysed("parked.qrf25");
        QVERIFY(doc != nullptr);
        const QString file = doc->getDocName();
        doc->holdSolves(true);
        doc->solve();
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        answerWith("keepRunning");
        closeTabOf(doc);
        QVERIFY(runs()->isParked(doc));
        std::optional<QJsonObject> answer;
        claude("rf25_solve", {{"path", file}, {"timeout", 3}}, &answer);
        QVERIFY(doc->isSolving());
        QCOMPARE(listed(), QStringList{"user parked.qrf25"});
        QCOMPARE(going(), 1);
    }

    // Cancelled just as the solve it joined ends: not told that the solve goes on.
    void aCallCancelledAsItsSolveEnds_data()
    {
        QTest::addColumn<QString>("tool");
        for (const char* tool : {"rf25_solve", "rf25_converge", "rf25_inductance"}) QTest::newRow(tool) << QString(tool);
    }
    void aCallCancelledAsItsSolveEnds()
    {
        QFETCH(QString, tool);
        RF25Doc* doc = openAnalysed("ends.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        std::optional<QJsonObject> answer;
        claude(tool, {{"path", doc->getDocName()}, {"timeout", 1}}, &answer);
        QVERIFY(doc->isSolving());
        bool cancelled = false;
        const auto ends = connect(doc, &RF25Doc::solvedChanged, this, [&] {
            if (cancelled || doc->isSolving()) return;
            cancelled = true;
            app->findChild<QucsControl*>()->cancelCall(7, tool);
        });
        int looks = 0;
        claude(tool, {{"path", doc->getDocName()}, {"timeout", 250}}, &answer, [&] {
            if (++looks == 5) doc->holdSolves(false);
        });
        disconnect(ends);
        QVERIFY(cancelled && !doc->isSolving());
        const QByteArray said = QJsonDocument(*answer).toJson();
        QVERIFY2(!said.contains("goes on"), said.left(600).constData());
        // (What the solve came to: this model has no ports, so no loop.)
        if (tool == QLatin1String("rf25_inductance")) QVERIFY2(said.contains("No ports"), said.left(600).constData());
        else QVERIFY2(!answer->value("isError").toBool(), said.left(600).constData());
    }

    // A 2D model whose geometry is a process flow's, made in the background in
    // some seconds, and whose solve is over in a moment or (\a lasts) runs for
    // hours; open, its geometry made, then changed: to be made again.
    MultiphysicsDoc* openFlow(bool lasts) { return openFlowOf(flowFile(lasts ? "range(0, 1[ns], 200[us])" : "range(0, 1[us], 5[us])")); }
    // ... solved at \a times; \a slow: its geometry over twice as long in
    // the making. (Listed in a moment, setListedPast(), where it is to be.)
    QString flowFile(const char* times, bool slow = false)
    {
        return write("flows.qfem", QByteArray(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
              "geometry": [{"type": "process", "tag": "pf1", "width": "2", "dx": "50[nm]", "dy": "2[nm]", "depth": "1", "features": [
                  {"type": "substrate", "tag": "sub", "label": "si", "material": "Silicon", "thickness": "2", "dopant": "P", "concentration": "1e15"},
                  {"type": "implant", "tag": "imp", "species": "B", "energy": "40", "dose": "1e15"},
                  {"type": "diffuse", "tag": "anl", "temperature": "1000[degC]", "time": "30[min]"}]},
                {"type": "form union", "tag": "fin"}],
              "materials": [{"tag": "m1", "material": "Silicon", "selection": {"all": true}}],
              "physics": [{"type": "heat", "tag": "ht", "features": [
                  {"type": "init", "default": true, "T0": "20[degC]", "selection": {"all": true}},
                  {"type": "source", "kind": "power", "P0": "1[mW]", "selection": {"all": true}},
                  {"type": "temperature", "T0": "20[degC]", "selection": {"of": ["si"], "side": "bottom"}}]}],
              "mesh": {"size": "normal"}}],
              "studies": [{"type": "study", "tag": "std1", "steps": [{"type": "transient", "times": "TIMES"}]}]})json")
                                       .replace("TIMES", times)
                                       .replace("\"dx\": \"50[nm]\", \"dy\": \"2[nm]\"", slow ? "\"dx\": \"30[nm]\", \"dy\": \"1.5[nm]\"" : "\"dx\": \"50[nm]\", \"dy\": \"2[nm]\""));
    }
    MultiphysicsDoc* openFlowOf(const QString& file)
    {
        MultiphysicsDoc* model = openModel(file);
        if (model == nullptr) return nullptr;
        QElapsedTimer since;
        since.start();
        while ((model->building() || model->geometryStale()) && since.elapsed() < 300000) QTest::qWait(20);
        if (!model->editNode(QStringLiteral("anl"), [](qucs_s::fem::Node& n) { n.props.insert(QStringLiteral("time"), QStringLiteral("31[min]")); }, QStringLiteral("a longer anneal"))) return nullptr;
        runs()->pollNow();
        registry().reset();
        return model;
    }
    // Its anneal longer, its geometry to be made again; \a fails: with a step after
    // it that cannot be, found once that is done.
    static bool changeFlow(MultiphysicsDoc* model, bool fails)
    {
        qucs_s::fem::Model m = model->model();
        m.find(QStringLiteral("anl"))->props.insert(QStringLiteral("time"), QStringLiteral("33[min]"));
        if (fails) {
            qucs_s::fem::Node again = *m.find(QStringLiteral("anl"));
            again.tag = QStringLiteral("anl2");
            again.props.insert(QStringLiteral("time"), QStringLiteral("no_such_time"));
            if (m.parentOf(QStringLiteral("anl")) == nullptr) return false;
            m.parentOf(QStringLiteral("anl"))->children.push_back(again);
        }
        return model->setModel(m, QStringLiteral("a longer flow"));
    }
    // Its source of a name that nothing has: no solve of it is done.
    static bool sourceOfNothing(MultiphysicsDoc* model)
    {
        qucs_s::fem::Model m = model->model();
        for (const qucs_s::fem::Node* physics : m.physics())
            for (const qucs_s::fem::Node& f : physics->children)
                if (f.type.endsWith(QLatin1String("source"))) m.find(f.tag)->props.insert(QStringLiteral("P0"), QStringLiteral("nothing_of_this_name"));
        return model->setModel(m, QStringLiteral("a source of nothing"));
    }
    // What is listed, the first first: "user build finished".
    QStringList ends() const
    {
        QStringList lines;
        for (const Job& job : registry().jobs()) lines.prepend(QStringLiteral("%1 %2 %3").arg(startedBy(job), job.kind, statusKey(job.status)));
        return lines;
    }
    std::optional<Job> claudesJob() const
    {
        for (const Job& job : registry().jobs())
            if (startedBy(job) == QLatin1String("claude")) return job;
        return std::nullopt;
    }

    // The user's Compute, pressed while a call of Claude's works on the model:
    // done after it, a run of its own in the list, and not stopped with it - the
    // call cancelled, or its job stopped, before the solve has begun or while it
    // runs. (It was listed as Claude's, and stopped with it.)
    void theUsersComputeBehindClaudesWork_data()
    {
        QTest::addColumn<bool>("three");
        QTest::addColumn<QString>("claudes");
        QTest::addColumn<QString>("how");
        for (const bool three : {false, true})
            for (const char* claudes : {"geometry", "mesh", "solve"}) {
                for (const char* how : {"left", "cancelled"}) QTest::addRow("%s, %s, %s", three ? "3D" : "2D", claudes, how) << three << QString(claudes) << QString(how);
                if (!three) QTest::addRow("2D, %s, its job stopped", claudes) << three << QString(claudes) << QStringLiteral("stopped");
            }
    }
    void theUsersComputeBehindClaudesWork()
    {
        QFETCH(bool, three);
        QFETCH(QString, claudes);
        QFETCH(QString, how);
        QWidget* tab = three ? openToBuild(true) : openFlow(false);
        auto* model = qobject_cast<MultiphysicsDoc*>(tab);
        auto* model3 = qobject_cast<Multiphysics3DDoc*>(tab);
        QVERIFY(three ? model3 != nullptr : model != nullptr);
        const QString file = dynamic_cast<QucsDoc*>(tab)->getDocName();
        const bool solves = claudes == QLatin1String("solve");
        if (three && !solves) {   // (a wider heater: its geometry to make too; a solve would wait for it)
            qucs_s::fem::Model m = model3->model();
            QList<qucs_s::fem::Model::Parameter> parameters = m.parameters();
            QVERIFY(!parameters.isEmpty());
            for (qucs_s::fem::Model::Parameter& p : parameters)
                if (p.name == QLatin1String("w")) p.expression = QStringLiteral("41[um]");
            m.setParameters(parameters);
            QVERIFY(model3->setModel(m, QStringLiteral("wider")));
        }
        QJsonObject arguments{{"path", file}, {"timeout", 250}};
        if (!solves) arguments.insert("what", claudes);
        std::optional<QJsonObject> answer;
        int answers = 0;
        auto* control = app->findChild<QucsControl*>();
        const QString tool = solves ? QStringLiteral("fem_solve") : QStringLiteral("fem_build");
        control->callToolFor(7, tool, arguments, [&](const QJsonObject& r) {
            answer = r;
            ++answers;
        });
        QVERIFY(!answer.has_value());
        const quint64 users = three ? model3->compute() : model->compute();
        QVERIFY(users != 0 && (three ? model3->worksOn(users) && model3->workNumber() != users : model->worksOn(users) && model->workNumber() != users));
        if (how == QLatin1String("cancelled")) {
            if (!three) QTest::qWait(0);   // (a 3D geometry is made in a moment)
            control->cancelCall(7, tool);
            QVERIFY(three || (!model->worksOn(users - 1) && model->worksOn(users)));   // (taken back, and not done for nobody)
        } else if (how == QLatin1String("stopped")) {
            QTRY_VERIFY_WITH_TIMEOUT(claudesJob().has_value() && claudesJob()->canStop, 10000);
            QVERIFY(model->building());
            QVERIFY(registry().stop(claudesJob()->id));
        }
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 300000);
        QVERIFY(three ? model3->waitForIdle(600000) : model->waitForJob(300000));
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(answers, 1);
        const QByteArray said = QJsonDocument(*answer).toJson().left(600);
        QVERIFY2(answer->value("isError").toBool() == (how != QLatin1String("left")), said.constData());
        // The user's: solved, of the model as it is.
        if (three) QVERIFY(model3->solution() != nullptr && !model3->solutionStale());
        else QVERIFY2(model->solution() != nullptr && !model->solutionStale() && model->lastError().isEmpty(), qPrintable(model->lastError()));
        const auto its = userJobOf(file);
        QVERIFY2(its.has_value(), qPrintable(listed().join(QLatin1String(", "))));
        QCOMPARE(its->kind, QStringLiteral("solve"));
        QCOMPARE(int(its->status), int(Status::Finished));
        QVERIFY(claudesJob().has_value());
        QCOMPARE(int(claudesJob()->status), int(how == QLatin1String("left") ? Status::Finished : Status::Stopped));
        QCOMPARE(registry().count(), 2);
    }

    // What the user asks for as a stop of Claude's, or a cancel, comes to its end:
    // done after it, the user's, and the stop answered without waiting for it. (A
    // 3D solve was listed as Claude's, and fem_stop waited for it; a 2D one,
    // asked for while the geometry came to its stop, was dropped.)
    void whatIsAskedForAfterAStop_data()
    {
        QTest::addColumn<QString>("what");
        QTest::addColumn<QString>("how");
        QTest::newRow("3D, fem_stop") << QStringLiteral("3D") << QStringLiteral("fem_stop");
        QTest::newRow("2D, fem_stop") << QStringLiteral("2D") << QStringLiteral("fem_stop");
        QTest::newRow("2D, fem_stop in a batch") << QStringLiteral("2D") << QStringLiteral("batch");
        QTest::newRow("2D, Claude's solve cancelled") << QStringLiteral("2D") << QStringLiteral("cancelled");
        QTest::newRow("2D, the user's Cancel") << QStringLiteral("2D") << QStringLiteral("Cancel");
        QTest::newRow("RF 2.5D, rf25_stop") << QStringLiteral("RF") << QStringLiteral("rf25_stop");
    }
    void whatIsAskedForAfterAStop()
    {
        QFETCH(QString, what);
        QFETCH(QString, how);
        const bool three = what == QLatin1String("3D");
        std::optional<QJsonObject> answer;
        if (what == QLatin1String("RF")) {
            RF25Doc* doc = openAnalysed("stopped.qrf25");
            QVERIFY(doc != nullptr);
            runs()->pollNow();
            registry().reset();
            doc->holdSolves(true);
            doc->solve();
            QTRY_COMPARE_WITH_TIMEOUT(listed(), QStringList{"user stopped.qrf25"}, 10000);
            bool again = false;
            // (As soon as the call waits: it is over in a moment.)
            QTimer::singleShot(0, this, [&] {
                again = !answer.has_value() && !doc->isSolving();
                runs()->pollNow();   // (the first seen to have ended)
                doc->solve();
                runs()->pollNow();
            });
            claude(how, {{"path", doc->getDocName()}, {"timeout", 1}}, &answer);
            QVERIFY(again);
            QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
            QVERIFY(doc->isSolving());
            QCOMPARE(listed(), (QStringList{"user stopped.qrf25", "user stopped.qrf25"}));
            doc->stopSolving();
            doc->holdSolves(false);
            QVERIFY(doc->waitForSolved(60000));
            return;
        }
        QWidget* tab = three ? openToBuild(true) : openFlow(false);
        auto* model = qobject_cast<MultiphysicsDoc*>(tab);
        auto* model3 = qobject_cast<Multiphysics3DDoc*>(tab);
        QVERIFY(three ? model3 != nullptr : model != nullptr);
        const QString file = dynamic_cast<QucsDoc*>(tab)->getDocName();
        auto* control = app->findChild<QucsControl*>();
        const bool claudes = how == QLatin1String("cancelled");
        const auto press = [&] { return three ? model3->compute() : model->compute(); };
        quint64 stopped = 0, again = 0;
        bool going = false;   // the new one, as the answer came
        const auto answered = [&](const QJsonObject& r) {
            answer = r;
            going = three ? model3->worksOn(again) : model->worksOn(again);
        };
        if (claudes) control->callToolFor(7, "fem_solve", {{"path", file}, {"timeout", 250}}, answered);
        else stopped = press();
        QTest::qWait(three ? 300 : 100);
        QVERIFY(three ? model3->worksOn(stopped) : model->building());
        runs()->pollNow();
        if (claudes) control->cancelCall(7, "fem_solve");
        else if (how == QLatin1String("Cancel")) model->cancelJob();
        else {
            const auto [tool, arguments] = asWithin(how == QLatin1String("batch") ? how : QString(), QStringLiteral("fem_stop"), {{"path", file}, {"timeout", 250}});
            control->callToolFor(7, tool, arguments, answered);
        }
        QVERIFY(!answer.has_value());
        again = press();
        QVERIFY(again != 0 && (three ? model3->worksOn(again) : model->worksOn(again)));
        if (how != QLatin1String("Cancel")) {
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
            QVERIFY2(going, QJsonDocument(*answer).toJson().left(600).constData());
            QCOMPARE(answer->value("isError").toBool(), claudes);
        }
        QVERIFY(three ? model3->waitForIdle(600000) : model->waitForJob(250000));
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(this->going() == 0, 10000);
        if (three) QVERIFY(model3->solution() != nullptr && !model3->solutionStale());
        else QVERIFY2(model->solution() != nullptr && !model->solutionStale() && model->lastError().isEmpty(), qPrintable(model->lastError()));
        QStringList ended;
        for (const Job& job : registry().jobs())
            if (job.tool.isEmpty()) ended << QStringLiteral("%1 %2 %3").arg(startedBy(job), job.kind, statusKey(job.status));
        QVERIFY2(ended.contains(QLatin1String("user solve finished")), qPrintable(ended.join(QLatin1String(", "))));
        QVERIFY2(ended.filter(QLatin1String("claude")).isEmpty(), qPrintable(ended.join(QLatin1String(", "))));
    }

    // A solve cancelled as its geometry is made, the model changed before that
    // has stopped: the geometry is made of it as it is, and nothing is solved. The
    // geometry asked for by itself after a Cancel: made, and no failure, whatever
    // an earlier solve came to.
    void aCancelledSolveStaysCancelled()
    {
        MultiphysicsDoc* model = openFlow(false);
        QVERIFY(model != nullptr);
        const auto anneal = [model](const char* time) {
            return model->editNode(QStringLiteral("anl"), [time](qucs_s::fem::Node& n) { n.props.insert(QStringLiteral("time"), QString::fromLatin1(time)); }, QStringLiteral("anneal"));
        };
        model->compute();
        QTest::qWait(100);
        QVERIFY(model->building());
        model->cancelJob();
        QVERIFY(anneal("33[min]") && model->building());
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(!model->geometryStale() && !model->building(), 250000);
        QTest::qWait(300);
        QVERIFY(!model->isBusy() && model->solution() == nullptr && model->mesh() == nullptr);

        QVERIFY(anneal("34[min]"));
        model->compute();
        QTest::qWait(100);
        model->cancelJob();
        std::optional<bool> built;
        quint64 number = 0;
        const auto asked = connect(model, &MultiphysicsDoc::workAsked, this, [&](quint64 n) { number = n; });
        model->requestGeometry([&](bool ok) { built = ok; });
        disconnect(asked);
        QTRY_VERIFY_WITH_TIMEOUT(built.has_value(), 250000);
        QVERIFY(*built && !model->geometryStale() && model->solution() == nullptr);
        QVERIFY(number != 0 && !model->lastError().isEmpty());
        QCOMPARE(model->errorOf(number), QString());
    }

    // A solve listed while its geometry is made is the same job, a solve, once it
    // solves. (It was a build to its end.)
    void aRunIsWhatItIsAt()
    {
        runs()->setListedPast(300);
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[ns], 200[us])"));
        QVERIFY(model != nullptr);
        model->compute();
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 60000);
        QVERIFY2(model->building() && !model->isBusy(), "its geometry was made before it was listed");
        const QString id = registry().jobs().first().id;
        QCOMPARE(registry().job(id)->kind, QStringLiteral("build"));
        int percent = 100;   // (as it is first said to solve: its mesh is the first 30)
        QObject here;
        connect(&registry(), &Registry::changed, &here, [&](const QString& which) {
            if (which == id && percent == 100 && registry().job(id)->kind == QLatin1String("solve")) percent = registry().job(id)->percent;
        });
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(id)->kind, QStringLiteral("solve"), 250000);
        QVERIFY2(registry().job(id)->name.contains(QLatin1String("std1")), qPrintable(registry().job(id)->name));
        QVERIFY2(percent < 50, qPrintable(QString::number(percent)));
        QCOMPARE(registry().count(), 1);
        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
    }

    // The geometry of a model that Claude opened, and one whose building Claude
    // pressed for: Claude's. (The user's, they were.)
    void aGeometryIsOfWhoAskedForIt_data()
    {
        QTest::addColumn<QString>("how");
        for (const char* how : {"opened by Claude", "opened in a batch", "opened by Claude, then asked for", "opened by the user", "opened by the user, then asked for by Claude",
                                "pressed by Claude", "pressed by the user", "asked for by Claude after the user's Cancel", "changed by the user, then asked for by Claude"})
            QTest::newRow(how) << QString(how);
    }
    void aGeometryIsOfWhoAskedForIt()
    {
        QFETCH(QString, how);
        runs()->setListedPast(300);
        // (fem_build, beside what others asked for: no job of its own. Its call's
        //  time is past before the geometry is made.)
        const bool asked = how.contains(QLatin1String("asked for"));
        const QString file = flowFile("range(0, 1[us], 5[us])", asked);
        const QJsonObject build{{"path", file}, {"timeout", 1}};
        std::optional<QJsonObject> answer;
        MultiphysicsDoc* model = nullptr;
        if (how.startsWith(QLatin1String("opened"))) {
            runs()->pollNow();
            registry().reset();
            if (how.startsWith(QLatin1String("opened by the user"))) {
                QVERIFY(app->gotoPage(file));
            } else {
                const auto [tool, arguments] = asWithin(how.endsWith(QLatin1String("batch")) ? "batch" : "", QStringLiteral("open_document"), {{"path", file}});
                claude(tool, arguments, &answer);
            }
            model = qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
            QVERIFY(model != nullptr && model->building());
        } else {
            model = openFlowOf(file);
            QVERIFY(model != nullptr);
            if (how == QLatin1String("pressed by Claude")) claude("trigger_action", {{"action", "Multiphysics > Build Geometry"}}, &answer);
            else if (how == QLatin1String("pressed by the user")) model->requestGeometry([](bool) {});
            else if (how.startsWith(QLatin1String("changed"))) QTest::qWait(150);
            else {
                model->compute();
                model->cancelJob();
            }
            QVERIFY(model->building());
        }
        if (asked) {
            claude("fem_build", build, &answer);
            QVERIFY2(model->building() && answer->value("isError").toBool(), "the geometry was made before its call's time was past");
        }
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 60000);
        const bool users = how.endsWith(QLatin1String("by the user")) || how.contains(QLatin1String("by the user, "));
        QCOMPARE(startedBy(registry().jobs().first()), users ? QStringLiteral("user") : QStringLiteral("claude"));
        QCOMPARE(registry().jobs().first().kind, QStringLiteral("build"));
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Finished));
    }

    // fem_build of a file not open yet: the geometry built as it opens is that
    // call's job, and no other beside it. (A build of the user's was listed too.)
    void aBuildThatOpensItsFileIsOneJob_data()
    {
        QTest::addColumn<QString>("within");
        QTest::addColumn<QString>("what");
        QTest::addColumn<QString>("then");
        QTest::newRow("by itself") << QString() << QStringLiteral("geometry") << QStringLiteral("finished");
        QTest::newRow("its mesh") << QString() << QStringLiteral("mesh") << QStringLiteral("finished");
        QTest::newRow("in a batch") << QStringLiteral("batch") << QStringLiteral("geometry") << QStringLiteral("finished");
        QTest::newRow("in a script") << QStringLiteral("run_script") << QStringLiteral("geometry") << QStringLiteral("finished");
        QTest::newRow("past its call's time") << QString() << QStringLiteral("geometry") << QStringLiteral("past");
        QTest::newRow("its job stopped") << QString() << QStringLiteral("geometry") << QStringLiteral("stopped");
        QTest::newRow("cancelled") << QString() << QStringLiteral("geometry") << QStringLiteral("cancelled");
    }
    void aBuildThatOpensItsFileIsOneJob()
    {
        QFETCH(QString, within);
        QFETCH(QString, what);
        QFETCH(QString, then);
        runs()->setListedPast(300);
        runs()->pollNow();
        registry().reset();
        QucsControl* control = app->findChild<QucsControl*>();
        const QString file = flowFile("range(0, 1[us], 5[us])", true);
        const auto [tool, arguments] = asWithin(within, QStringLiteral("fem_build"), {{"path", file}, {"what", what}, {"timeout", then == QLatin1String("past") ? 1 : 250}});
        const auto jobs = [this] {
            QStringList lines;
            for (const Job& job : registry().jobs()) lines << startedBy(job) + QLatin1Char(' ') + job.tool;
            return lines;
        };
        // (Looked at from a timer: a script's call comes back once it is over.)
        std::optional<QStringList> seen;
        QElapsedTimer since;
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer, [&] {
            const auto* doc = qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
            if (seen || doc == nullptr || !doc->building()) return;
            if (!since.isValid()) since.start();
            if (since.elapsed() < 800) return;   // (past the time a build is listed after)
            seen = jobs();
            if (then == QLatin1String("stopped")) registry().stop(registry().jobs().first().id);
            if (then == QLatin1String("cancelled")) control->cancelCall(7, tool);
        });
        QVERIFY2(seen.has_value(), "the geometry was made before the list was looked at");
        QCOMPARE(*seen, QStringList{QStringLiteral("claude ") + tool});
        const QString id = registry().jobs().first().id;
        auto* model = qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
        QVERIFY(model != nullptr);
        QCOMPARE(answer->value("isError").toBool(), then != QLatin1String("finished"));
        if (then == QLatin1String("past")) QVERIFY(model->building() && going() == 1);
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(jobs(), QStringList{QStringLiteral("claude ") + tool});
        const bool made = then == QLatin1String("finished") || then == QLatin1String("past");
        QCOMPARE(statusKey(registry().job(id)->status), made ? QStringLiteral("finished") : QStringLiteral("stopped"));
        QCOMPARE(model->geometryStale(), !made);
        QCOMPARE(model->mesh() != nullptr, what == QLatin1String("mesh"));
    }

    // A geometry asked for by itself, long in the making, after a solve that
    // failed: it ends as it ends - well, or not, and then why -, whatever that
    // solve came to; Claude's past its call's time, or waited for, the user's, or
    // an edit's. (It was listed as failed, with that solve's error; and one that
    // failed past its call's time as finished.)
    void aGeometryEndsAsItEnds_data()
    {
        QTest::addColumn<QString>("who");
        QTest::addColumn<bool>("fails");
        for (const char* who : {"Claude's, past its call", "Claude's, waited for", "the user's", "an edit's"})
            for (const bool fails : {false, true}) QTest::addRow("%s, %s", who, fails ? "failing" : "right") << QString(who) << fails;
    }
    void aGeometryEndsAsItEnds()
    {
        QFETCH(QString, who);
        QFETCH(bool, fails);
        runs()->setListedPast(300);
        const bool claudes = who.startsWith(QLatin1String("Claude"));
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[ns], 60[ns])", who.endsWith(QLatin1String("past its call"))));
        QVERIFY(model != nullptr);
        QVERIFY(sourceOfNothing(model));
        model->compute();
        QVERIFY(model->waitForJob(250000));
        const QString error = model->lastError();
        QVERIFY(!error.isEmpty());
        runs()->pollNow();
        registry().reset();
        QVERIFY(changeFlow(model, fails));
        std::optional<QJsonObject> answer;
        if (claudes) claude("fem_build", {{"path", model->getDocName()}, {"timeout", who.endsWith(QLatin1String("call")) ? 1 : 250}}, &answer);
        else if (who.startsWith(QLatin1String("the user"))) model->requestGeometry([](bool) {});
        else QTest::qWait(300);
        QCOMPARE(model->building(), !who.endsWith(QLatin1String("for")));
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(model->geometry().ok(), !fails);
        QCOMPARE(registry().count(), 1);
        const Job job = registry().jobs().first();
        QCOMPARE(startedBy(job), claudes ? QStringLiteral("claude") : QStringLiteral("user"));
        QVERIFY2(int(job.status) == int(fails ? Status::Failed : Status::Finished), qPrintable(statusKey(job.status) + QLatin1Char(' ') + job.outcome));
        QVERIFY2(!job.outcome.contains(error.left(20)), qPrintable(job.outcome));
        if (fails) QVERIFY(!job.outcome.isEmpty());
    }

    // A build listed for an edit, and more asked of that geometry since: it goes
    // on, and ends as it ends. (It was listed as finished there and then, also
    // where it failed.) Its Stop leaves what others asked for.
    void aListedBuildGoesOn_data()
    {
        QTest::addColumn<QString>("then");
        QTest::addColumn<bool>("fails");
        for (const char* then : {"Compute", "fem_build"})
            for (const bool fails : {false, true}) QTest::addRow("%s, %s", then, fails ? "failing" : "right") << QString(then) << fails;
        QTest::newRow("Compute, and its Stop") << QStringLiteral("Stop") << false;
        // (Whose it is then: Claude's alone. It stayed the user's.)
        QTest::newRow("fem_build, and its Stop") << QStringLiteral("fem_build, Stop") << false;
    }
    void aListedBuildGoesOn()
    {
        QFETCH(QString, then);
        QFETCH(bool, fails);
        runs()->setListedPast(300);
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[us], 5[us])", true));
        QVERIFY(model != nullptr && changeFlow(model, fails));
        QTRY_COMPARE_WITH_TIMEOUT(ends(), QStringList{"user build started"}, 60000);
        std::optional<QJsonObject> answer;
        const bool builds = then.startsWith(QLatin1String("fem_build")), stops = then.endsWith(QLatin1String("Stop"));
        if (builds) app->findChild<QucsControl*>()->callToolFor(7, QStringLiteral("fem_build"), {{"path", model->getDocName()}, {"timeout", 250}}, [&](const QJsonObject& r) { answer = r; });
        else QVERIFY(model->compute() != 0);
        runs()->pollNow();
        QVERIFY2(model->building() && model->workAwaited(), "the geometry was made before more was asked of it");
        QCOMPARE(ends(), QStringList{"user build started"});
        if (stops) {
            QVERIFY(registry().stop(registry().jobs().first().id));
            QVERIFY(model->building() && model->workAwaited());
            // (It has ended: what goes on is the Compute's, or the call's.)
            runs()->pollNow();
            QVERIFY(model->building());
            QCOMPARE(ends(), QStringList{"user build stopped"});
        }
        QVERIFY(model->waitForJob(250000));
        if (builds) QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        if (stops) QCOMPARE(ends(), (QStringList{"user build stopped", builds ? "claude build finished" : "user solve finished"}));
        else if (fails) QCOMPARE(ends(), QStringList{"user build failed"});
        else QCOMPARE(ends(), then == QLatin1String("Compute") ? (QStringList{"user build finished", "user solve finished"}) : QStringList{"user build finished"});
        if (fails) QVERIFY(!registry().jobs().first().outcome.isEmpty());
        QCOMPARE(model->solution() != nullptr, !fails && !builds);
    }

    // A Compute at once after an edit, whose build is not listed yet: one run, the
    // solve, from its geometry on.
    void aComputeAtOnceAfterAnEditIsOneJob()
    {
        runs()->setListedPast(1000);
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[us], 5[us])", true));
        QVERIFY(model != nullptr && changeFlow(model, false));
        QTRY_VERIFY_WITH_TIMEOUT(model->building(), 10000);
        runs()->pollNow();   // (the edit's build, seen)
        QVERIFY(model->compute() != 0);
        runs()->pollNow();
        QCOMPARE(registry().count(), 0);
        QVERIFY2(model->building() && !model->isBusy(), "the geometry was made before the Compute");
        QTRY_COMPARE_WITH_TIMEOUT(ends(), QStringList{"user build started"}, 60000);
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(ends(), QStringList{"user solve finished"});
    }

    // A solve that fails, 70 other things asked of the model since, each over
    // before it: failed. (Its own end was the first to be forgotten: finished.)
    void aLongSolveThatFails()
    {
        MultiphysicsDoc* model = openModel(longTransient("long.qfem"));
        QVERIFY(model != nullptr && model->waitForJob(60000));
        QVERIFY(sourceOfNothing(model));
        QTRY_VERIFY_WITH_TIMEOUT(!model->geometryStale(), 60000);
        runs()->pollNow();
        registry().reset();
        const quint64 solve = model->compute();
        runs()->pollNow();
        QList<quint64> others;
        for (int k = 0; k < 70; ++k) others << model->askGeometry();
        QVERIFY(model->worksOn(solve) && std::none_of(others.cbegin(), others.cend(), [&](quint64 n) { return model->worksOn(n); }));
        QVERIFY(model->waitForJob(60000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QVERIFY(!model->lastError().isEmpty());
        QCOMPARE(model->errorOf(solve), model->lastError());
        QCOMPARE(ends(), QStringList{"user solve failed"});
        for (const quint64 n : others) QCOMPARE(model->errorOf(n), QString());
    }

    // The user's Compute, its geometry not to be made, a call of Claude's waiting
    // behind it as that is found: failed, and why. (The call woke as it was said,
    // before it was kept: finished.)
    void aComputeFailsBesideAWaitingCall_data()
    {
        QTest::addColumn<QString>("tool");
        for (const char* tool : {"fem_solve", "batch", "fem_optimize"}) QTest::newRow(tool) << QString(tool);
    }
    void aComputeFailsBesideAWaitingCall()
    {
        QFETCH(QString, tool);
        runs()->setListedPast(300);
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[ns], 60[ns])"));
        QVERIFY(model != nullptr);
        if (tool == QLatin1String("fem_optimize")) {
            QJsonObject o = QJsonDocument::fromJson(model->model().toJson()).object();
            o["parameters"] = QJsonArray{QJsonObject{{"name", "P"}, {"expression", "1[mW]"}}};
            o["optimizations"] = QJsonArray{QJsonObject{{"type", "optimization"}, {"tag", "opt1"}, {"study", "std1"}, {"method", "bayes"}, {"maxiter", 2},
                                                        {"variables", QJsonArray() << QJsonArray{"P", "", "0.5[mW]", "2[mW]", "LIN_DOUBLE", "yes"}},
                                                        {"objectives", QJsonArray() << QJsonArray{"ht.Tmax", "MIN"}}}};
            QString why;
            const std::optional<qucs_s::fem::Model> m = qucs_s::fem::Model::fromJson(QJsonDocument(o).toJson(), &why);
            QVERIFY2(m.has_value(), qPrintable(why));
            QVERIFY(model->setModel(*m, QStringLiteral("an optimization")));
        }
        QVERIFY(changeFlow(model, true));
        runs()->pollNow();
        registry().reset();
        const quint64 users = model->compute();
        QTRY_COMPARE_WITH_TIMEOUT(ends(), QStringList{"user build started"}, 60000);
        const QString id = registry().jobs().first().id;
        const auto [name, arguments] = asWithin(tool == QLatin1String("batch") ? tool : QString(), tool == QLatin1String("batch") ? QStringLiteral("fem_solve") : tool, {{"path", model->getDocName()}, {"timeout", 60}});
        // (Each waits a second at most, and says that the model is busy.)
        std::optional<QJsonObject> answer;
        int asked = 0;
        while (model->building()) {
            claude(name, arguments, &answer);
            ++asked;
        }
        QVERIFY(asked > 0 && !model->geometry().ok());
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QVERIFY(!model->errorOf(users).isEmpty());
        QCOMPARE(statusKey(registry().job(id)->status), QStringLiteral("failed"));
        QVERIFY(!registry().job(id)->outcome.isEmpty());
    }

    // Two things asked of one geometry: who waits for the second is told of its
    // own end, not as the first begins; nor, where there is no geometry, before
    // why it was not begun can be read.
    void twoWaitForOneGeometry_data()
    {
        QTest::addColumn<bool>("fails");
        QTest::newRow("right") << false;
        QTest::newRow("failing") << true;
    }
    void twoWaitForOneGeometry()
    {
        QFETCH(bool, fails);
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[us], 5[us])"));
        QVERIFY(model != nullptr && changeFlow(model, fails));
        const quint64 first = model->compute(), second = model->buildMesh();
        QVERIFY(first != 0 && second != 0 && model->worksOn(second));
        bool told = false, firstOver = false;
        QString why;
        model->whenWorkEnds(second, 250000, [&](bool ended) {
            told = ended;
            firstOver = !model->worksOn(first) && (model->solution() != nullptr || fails);
            why = model->errorOf(second);
        });
        QVERIFY(!told && model->waitForJob(250000));
        QVERIFY(told && firstOver);
        QCOMPARE(!why.isEmpty(), fails);
        QCOMPARE(!model->errorOf(first).isEmpty(), fails);
    }

    // Several calls of Claude's at once on a model solved before and changed since,
    // each solve of it failing, or not: each is told of its own. (The one waiting
    // for the model was woken first and began its solve, and the one before it,
    // which had failed, was answered as solved: with the old solution.)
    void eachCallIsToldOfItsOwnSolve_data()
    {
        QTest::addColumn<QStringList>("tools");
        QTest::addColumn<bool>("usersFirst");
        QTest::addColumn<bool>("fails");
        for (const bool fails : {true, false}) {
            const char* how = fails ? "failing" : "right";
            QTest::addRow("three solves, %s", how) << QStringList{"fem_solve", "fem_solve", "fem_solve"} << false << fails;
            QTest::addRow("two beside the user's, %s", how) << QStringList{"fem_solve", "fem_solve"} << true << fails;
            QTest::addRow("two and an optimization, %s", how) << QStringList{"fem_solve", "fem_solve", "fem_optimize"} << false << fails;
            QTest::addRow("two and a check of the mesh, %s", how) << QStringList{"fem_solve", "fem_solve", "fem_converge"} << false << fails;
        }
    }
    void eachCallIsToldOfItsOwnSolve()
    {
        QFETCH(QStringList, tools);
        QFETCH(bool, usersFirst);
        QFETCH(bool, fails);
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/heater_transient.qfem"));
        QVERIFY(example.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(example.readAll()).object();
        o["optimizations"] = QJsonArray{QJsonObject{{"type", "optimization"}, {"tag", "opt1"}, {"method", "bayes"}, {"maxiter", 2},
                                                    {"variables", QJsonArray() << QJsonArray{"P", "", "0.5[W]", "2[W]", "LIN_DOUBLE", "yes"}},
                                                    {"objectives", QJsonArray() << QJsonArray{"ht.Tmax", "MIN"}}}};
        MultiphysicsDoc* model = openModel(write("together.qfem", QJsonDocument(o).toJson()));
        QVERIFY(model != nullptr && model->waitForJob(60000));
        QVERIFY(model->compute() != 0 && model->waitForJob(60000));
        QVERIFY(model->solution() != nullptr && !model->solutionStale());
        const QString before = model->solution()->globalText(QStringLiteral("ht.Tmax"));
        if (fails) {
            QVERIFY(sourceOfNothing(model));
        } else {
            qucs_s::fem::Model m = model->model();
            QList<qucs_s::fem::Model::Parameter> parameters = m.parameters();
            for (qucs_s::fem::Model::Parameter& p : parameters)
                if (p.name == QLatin1String("P")) p.expression = QStringLiteral("2*(%1)").arg(p.expression);
            m.setParameters(parameters);
            QVERIFY(model->setModel(m, QStringLiteral("twice the power")));
        }
        QTRY_VERIFY_WITH_TIMEOUT(!model->geometryStale(), 60000);
        QVERIFY(model->solutionStale());
        if (usersFirst) QVERIFY(model->compute() != 0);
        std::vector<std::optional<QJsonObject>> told(std::size_t(tools.size()));
        for (int k = 0; k < tools.size(); ++k) {
            QJsonObject arguments{{"path", model->getDocName()}, {"timeout", 250}};
            if (tools.at(k) == QLatin1String("fem_converge")) {
                arguments.insert("method", "adaptive");
                arguments.insert("values", QJsonArray{"ht.Tmax"});
                arguments.insert("max_meshes", 2);
            }
            app->findChild<QucsControl*>()->callToolFor(quint64(20 + k), tools.at(k), arguments, [&told, k](const QJsonObject& r) { told[std::size_t(k)] = r; });
        }
        QTRY_VERIFY_WITH_TIMEOUT(std::all_of(told.begin(), told.end(), [](const auto& r) { return r.has_value(); }), 250000);
        QVERIFY(model->waitForJob(250000));
        int answered = 0;
        for (int k = 0; k < tools.size(); ++k) {
            if (tools.at(k) != QLatin1String("fem_solve")) continue;
            const QJsonObject& r = *told[std::size_t(k)];
            const QString text = QString::fromUtf8(QJsonDocument(r).toJson(QJsonDocument::Compact)).left(600);
            // (Not its turn within a second, where the solves are slow.)
            if (text.contains(QLatin1String("It is busy building or solving"))) continue;
            ++answered;
            QVERIFY2(r.value("isError").toBool() == fails, qPrintable(QStringLiteral("call %1: %2").arg(k + 1).arg(text)));
            if (fails) QVERIFY2(text.contains(QLatin1String("nothing_of_this_name")), qPrintable(text));
            else QVERIFY2(answerOf(r).value("globals").toObject().value("ht.Tmax").toString() != before, qPrintable(before));
        }
        QVERIFY(answered > 0 || usersFirst);
    }

    // A solve refused as its turn comes, the study taken out while the one before
    // it runs: who waits for it is told once why can be read.
    void aRefusedSolveSaysWhyAtOnce()
    {
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[ns], 300[ns])"));
        QVERIFY(model != nullptr);
        const quint64 first = model->compute(), second = model->compute();
        std::optional<QString> why;
        model->whenWorkEnds(second, 250000, [&](bool) { why = model->errorOf(second); });
        QTRY_VERIFY_WITH_TIMEOUT(model->isBusy(), 250000);
        QVERIFY(model->worksOn(first) && model->worksOn(second) && !why.has_value());
        qucs_s::fem::Model m = model->model();
        QVERIFY(m.remove(QStringLiteral("std1")));
        QVERIFY(model->setModel(m, QStringLiteral("no study")));
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(why.has_value(), 10000);
        QVERIFY2(why->contains(QLatin1String("no study")), qPrintable(*why));
        QCOMPARE(model->errorOf(first), QString());
    }

    // An RF 2.5D model's solve, its study made full-wave meanwhile: what it is, it
    // stays. (It took the name of the study.)
    void aSolveIsNotOfTheStudyChangedSince()
    {
        RF25Doc* doc = openAnalysed("study.qrf25");
        QVERIFY(doc != nullptr);
        runs()->pollNow();
        registry().reset();
        doc->holdSolves(true);
        doc->solve();
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        const QString name = registry().jobs().first().name;
        qucs_s::rf25::Model m = doc->model();
        for (qucs_s::rf25::Node& n : m.root.children)
            if (n.type == QLatin1String("rf_study")) n.props.insert(QStringLiteral("kind"), QStringLiteral("full_wave"));
        QVERIFY(!doc->studyIsFullWave());
        doc->setModel(m, QStringLiteral("the study"));
        QVERIFY(doc->studyIsFullWave() && doc->isSolving() && !doc->solvingFullWave());
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        QCOMPARE(registry().jobs().first().name, name);
        doc->stopSolving();
        doc->holdSolves(false);
    }

    // One asked for with a solver of its own, not the study's, while its mesh is
    // made: named by its own from the start.
    void aSolveWaitingIsOfItsOwnSolver()
    {
        RF25Doc* doc = openAnalysed("solver.qrf25");
        QVERIFY(doc != nullptr && !doc->studyIsFullWave());
        doc->holdSolves(true);
        RF25Doc::holdPreparing(true);
        const auto freed = qScopeGuard([] { RF25Doc::holdPreparing(false); });
        doc->prepare();
        QVERIFY(doc->isPreparing());
        runs()->pollNow();
        registry().reset();
        qucs_s::rf25::SolveRequest request;
        request.solver = QStringLiteral("full_wave");
        doc->solveWith(request);
        QVERIFY(doc->isSolving() && doc->solvingFullWave());
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        QVERIFY2(registry().jobs().first().name.contains(QLatin1String("full-wave")), qPrintable(registry().jobs().first().name));
        doc->stopSolving();
        doc->holdSolves(false);
    }

    // fem_stop of a 3D model just changed, its geometry not being made yet: there
    // was nothing to stop, and so it says.
    void aStopOfNothingSaysSo()
    {
        auto* model = qobject_cast<Multiphysics3DDoc*>(openToBuild(true));
        QVERIFY(model != nullptr);
        qucs_s::fem::Model m = model->model();
        QList<qucs_s::fem::Model::Parameter> parameters = m.parameters();
        for (qucs_s::fem::Model::Parameter& p : parameters)
            if (p.name == QLatin1String("w")) p.expression = QStringLiteral("42[um]");
        m.setParameters(parameters);
        QVERIFY(model->setModel(m, QStringLiteral("wider")) && !model->idle() && !model->isBusy());
        std::optional<QJsonObject> answer;
        claude("fem_stop", {{"path", model->getDocName()}}, &answer);
        QVERIFY2(answerOf(*answer).contains("stopped") && !answerOf(*answer).value("stopped").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
    }

    // A stop that stopped what it was asked to: its own job finished, and says
    // what it stopped. (Its answer's "stopped", of what it stopped, was taken as
    // its own: listed as "Stopped before it ended".)
    void aStopIsNotItselfStopped_data()
    {
        QTest::addColumn<QString>("what");
        QTest::newRow("rf25_stop") << QStringLiteral("RF");
        QTest::newRow("fem_stop") << QStringLiteral("2D");
    }
    void aStopIsNotItselfStopped()
    {
        QFETCH(QString, what);
        const bool rf = what == QLatin1String("RF");
        RF25Doc* doc = rf ? openAnalysed("stopper.qrf25") : nullptr;
        MultiphysicsDoc* model = rf ? nullptr : openFlow(false);
        QVERIFY(rf ? doc != nullptr : model != nullptr);
        const QString file = rf ? doc->getDocName() : model->getDocName();
        registry().reset();
        runs()->setListedPast(0);   // (the user's build listed as it begins)
        if (rf) {
            doc->holdSolves(true);
            doc->solve();
        } else {
            model->compute();
        }
        QTRY_VERIFY_WITH_TIMEOUT(rf ? doc->isSolving() : model->building(), 10000);
        runs()->pollNow();
        // (A stop is over in a moment: listed as it begins.)
        QucsControl::setListedPast(0);
        std::optional<QJsonObject> answer;
        claude(rf ? QStringLiteral("rf25_stop") : QStringLiteral("fem_stop"), {{"path", file}, {"timeout", 250}}, &answer);
        QVERIFY2(answerOf(*answer).value("stopped").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        std::optional<Job> stop;
        QStringList stopped, all;
        for (const Job& job : registry().jobs()) {
            if (!job.tool.isEmpty()) stop = job;
            else if (job.status == Status::Stopped) stopped << job.kind;
            all << QStringLiteral("%1 %2 %3 %4").arg(startedBy(job), job.kind, statusKey(job.status), job.outcome);
        }
        QVERIFY2(stop.has_value(), qPrintable(listed().join(QLatin1String(", "))));
        QVERIFY2(stop->status == Status::Finished, qPrintable(statusKey(stop->status) + QLatin1String(": ") + stop->outcome));
        QVERIFY2(!stop->outcome.startsWith(QLatin1String("Stopped before")), qPrintable(stop->outcome));
        QVERIFY2(!stopped.isEmpty(), qPrintable(all.join(QLatin1String(" | "))));
    }

    // A batch whose Stop is pressed as its last call, a stop, does its work: the
    // batch ended by itself, its last call stopping what it was asked to. (It
    // was taken to have been stopped there: the stop's "stopped" read as its.)
    void aBatchEndingInAStopIsNotStopped_data()
    {
        QTest::addColumn<bool>("brief");
        QTest::newRow("its calls' answers") << false;
        QTest::newRow("brief") << true;
    }
    void aBatchEndingInAStopIsNotStopped()
    {
        QFETCH(bool, brief);
        RF25Doc* doc = openAnalysed("batch_stop.qrf25");
        QVERIFY(doc != nullptr);
        registry().reset();
        doc->holdSolves(true);
        doc->solve();
        QVERIFY(doc->isSolving());
        QucsControl::setListedPast(0);
        // (Pressed as the stop asks the solve to end, before that has ended.)
        bool pressed = false;
        const auto press = connect(doc, &RF25Doc::solvedChanged, this, [this, &pressed] {
            if (pressed) return;
            for (const Job& job : registry().jobs())
                if (job.tool == QLatin1String("batch")) pressed = registry().stop(job.id);
        });
        // (The jobs looked at first: the batch is seen to be one that stops.)
        const auto [tool, arguments] = asWithin(QStringLiteral("batch"), {{QStringLiteral("list_background_jobs"), QJsonObject{}},
                                                                          {QStringLiteral("rf25_stop"), {{"path", doc->getDocName()}, {"timeout", 250}}}});
        QJsonObject asked = arguments;
        asked.insert("brief", brief);
        std::optional<QJsonObject> answer;
        claude(tool, asked, &answer);
        disconnect(press);
        QVERIFY2(pressed, QJsonDocument(*answer).toJson().left(1500).constData());
        QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(600).constData());
        QVERIFY(!doc->isSolving());
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        std::optional<Job> batch;
        for (const Job& job : registry().jobs())
            if (job.tool == QLatin1String("batch")) batch = job;
        QVERIFY(batch.has_value() && batch->stopAsked);
        QVERIFY2(batch->status == Status::Finished, qPrintable(statusKey(batch->status) + QLatin1String(": ") + batch->outcome));
        QVERIFY2(batch->said.contains(QLatin1String("before the stop reached it")), qPrintable(batch->said));
    }

    // A batch stopped between two of its calls - those that do not wait run
    // one after the other, and a stop comes between two -: stopped, the rest
    // not run, and said to be stopped on request. (It was listed as finished,
    // having "ended by itself", and its answer named keep_going.)
    void aBatchStoppedBetweenItsCalls_data()
    {
        QTest::addColumn<bool>("brief");
        QTest::addColumn<QString>("also");
        QTest::newRow("its calls' answers") << false << QString();
        QTest::newRow("brief") << true << QString();
        QTest::newRow("keep_going false") << false << QStringLiteral("keep_going");
        QTest::newRow("atomic") << false << QStringLiteral("atomic");
    }
    void aBatchStoppedBetweenItsCalls()
    {
        QFETCH(bool, brief);
        QFETCH(QString, also);
        registry().reset();
        QucsControl::setListedPast(0);
        // (The jobs looked at by each: the batch is seen to be one that stops.)
        auto [tool, arguments] = asWithin(QStringLiteral("batch"), {{QStringLiteral("list_background_jobs"), QJsonObject{}},
                                                                    {QStringLiteral("list_background_jobs"), QJsonObject{}},
                                                                    {QStringLiteral("list_background_jobs"), QJsonObject{}}});
        arguments.insert("brief", brief);
        if (also == QLatin1String("keep_going")) arguments.insert("keep_going", false);
        if (also == QLatin1String("atomic")) arguments.insert("atomic", true);
        std::optional<QJsonObject> answer;
        app->findChild<QucsControl*>()->callToolFor(7, tool, arguments, [&answer](const QJsonObject& r) { answer = r; });
        // (Its first call answered, the next one's turn to come.)
        QVERIFY(!answer.has_value());
        std::optional<Job> batch;
        for (const Job& job : registry().jobs())
            if (job.tool == QLatin1String("batch")) batch = job;
        QVERIFY2(batch.has_value() && batch->canStop, qPrintable(listed().join(QLatin1String(", "))));
        QVERIFY(registry().stop(batch->id));
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 10000);
        const QString said = answer->value("content").toArray().first().toObject().value("text").toString();
        QVERIFY2(said.startsWith(QLatin1String("1 of 3 calls done; stopped on request, the rest not run.")), qPrintable(said.left(400)));
        QVERIFY2(!said.contains(QLatin1String("keep_going")), qPrintable(said.left(400)));
        QVERIFY2(!QJsonDocument(*answer).toJson().contains("[2]"), QJsonDocument(*answer).toJson().left(1500).constData());
        QVERIFY(!answer->value("isError").toBool());
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        batch = registry().job(batch->id);
        QVERIFY(batch.has_value() && batch->stopAsked);
        QVERIFY2(batch->status == Status::Stopped, qPrintable(statusKey(batch->status) + QLatin1String(": ") + batch->outcome));
        QVERIFY2(!batch->said.contains(QLatin1String("before the stop reached it")), qPrintable(batch->said));
    }

    // A solve going on, the study or an analysis renamed - nothing solved reads
    // those names -: it goes on, and its solution is kept beside the model as
    // the model's as it is now. A shape renamed: the solve begins again on it.
    // (Any rename began the solve again: of a full-wave sweep, every frequency
    // done was lost.)
    void aRenameOfNothingSolvedLeavesTheSolve_data()
    {
        QTest::addColumn<QString>("renamed");
        QTest::addColumn<bool>("again");
        QTest::newRow("the study") << QStringLiteral("study") << false;
        QTest::newRow("an optimization") << QStringLiteral("opt") << false;
        QTest::newRow("the analyses") << QStringLiteral("analyses") << false;
        QTest::newRow("an export") << QStringLiteral("export") << false;
        QTest::newRow("the study, undone") << QStringLiteral("undone") << false;
        QTest::newRow("a shape") << QStringLiteral("shape") << true;
    }
    void aRenameOfNothingSolvedLeavesTheSolve()
    {
        QFETCH(QString, renamed);
        QFETCH(bool, again);
        // (An export: none of it solved.)
        const auto anExport = [](qucs_s::rf25::Model& m) {
            m.add(m.root.child(QStringLiteral("rf_exports"))->tag, m.make(QStringLiteral("rf_touchstone")));
        };
        RF25Doc* doc = openAnalysed(QStringLiteral("renamed_%1.qrf25").arg(renamed), {}, QStringLiteral("Z0"),
                                    renamed == QLatin1String("export") ? std::function<void(qucs_s::rf25::Model&)>(anExport) : nullptr);
        QVERIFY(doc != nullptr);
        const QString kept = qucs_s::rf25::solutionPathOf(doc->getDocName());
        QFile::remove(kept);
        registry().reset();
        doc->holdSolves(true);
        doc->solve();
        QVERIFY(doc->isSolving());
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        const QString id = registry().jobs().first().id;
        const int prepared = doc->preparedRuns();
        const quint64 stops = doc->stops();
        QString tag = doc->model().root.child(QStringLiteral("rf_study"))->tag;
        if (renamed == QLatin1String("opt")) tag = tagOf(doc, QStringLiteral("rf_optimization"));
        if (renamed == QLatin1String("analyses")) tag = doc->model().root.child(QStringLiteral("rf_analyses"))->tag;
        if (renamed == QLatin1String("export")) tag = doc->model().root.child(QStringLiteral("rf_exports"))->children.front().tag;
        if (renamed == QLatin1String("shape")) tag = doc->model().root.child(QStringLiteral("rf_layout"))->child(QStringLiteral("rf_shapes"))->children.front().tag;
        QVERIFY(doc->editNode(tag, [](qucs_s::rf25::Node& n) { n.label = QStringLiteral("renamed"); }, QStringLiteral("Rename")));
        if (renamed == QLatin1String("undone")) doc->undo();
        QTest::qWait(700);   // (past the moment an edit's shapes wait for)
        QVERIFY(doc->isSolving());
        if (again) {
            QVERIFY(doc->waitForPrepared(60000));
            QVERIFY(doc->preparedRuns() > prepared);
        } else {
            QVERIFY(!doc->isPreparing() && doc->preparedRuns() == prepared);
            runs()->pollNow();
            QVERIFY(registry().job(id).has_value() && !isOver(registry().job(id)->status));
        }
        doc->holdSolves(false);
        QVERIFY(doc->waitForSolved(120000));
        QVERIFY2(doc->extraction() != nullptr && doc->extraction()->ok(), qPrintable(doc->solveProblem()));
        QCOMPARE(doc->stops(), stops);
        // (Kept as the model is saved, renamed.)
        QVERIFY(QFileInfo::exists(kept) != doc->getDocChanged());
        QCOMPARE(doc->save(), 0);
        QVERIFY2(QFileInfo::exists(kept), "the solve not kept beside the model");
        QString why;
        const std::optional<qucs_s::rf25::KeptSolution> read = qucs_s::rf25::readSolution(kept, &why);
        QVERIFY2(read.has_value(), qPrintable(why));
        QCOMPARE(read->modelHash, qucs_s::rf25::solveStampOf(doc->model()));
        if (!again) {
            runs()->pollNow();
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
            QCOMPARE(statusKey(registry().job(id)->status), QStringLiteral("finished"));
        }
    }

    // ... and renamed once it is solved: its solution stays, and is kept beside
    // the model as the renamed model's. (It was solved again.)
    void aRenameOfNothingSolvedLeavesTheSolution()
    {
        RF25Doc* doc = openAnalysed(QStringLiteral("renamed_after.qrf25"));
        QVERIFY(doc != nullptr);
        const QString kept = qucs_s::rf25::solutionPathOf(doc->getDocName());
        doc->solve();
        QVERIFY(doc->waitForSolved(120000));
        QVERIFY2(doc->extraction() != nullptr && doc->extraction()->ok(), qPrintable(doc->solveProblem()));
        QVERIFY(QFileInfo::exists(kept));
        QFile::remove(kept);
        const auto solved = doc->extraction();
        const int prepared = doc->preparedRuns();
        QVERIFY(doc->editNode(doc->model().root.child(QStringLiteral("rf_study"))->tag,
                              [](qucs_s::rf25::Node& n) { n.label = QStringLiteral("renamed"); }, QStringLiteral("Rename")));
        QTest::qWait(700);
        QVERIFY(doc->extraction() == solved && doc->preparedRuns() == prepared && !doc->isSolving());
        QCOMPARE(doc->save(), 0);
        QVERIFY2(QFileInfo::exists(kept), "the solution not kept beside the model");
        QString why;
        const std::optional<qucs_s::rf25::KeptSolution> read = qucs_s::rf25::readSolution(kept, &why);
        QVERIFY2(read.has_value(), qPrintable(why));
        QCOMPARE(read->modelHash, qucs_s::rf25::solveStampOf(doc->model()));
    }

    // ... and what the model says of itself says it by its new name at once: a
    // problem of an optimization's, by its label. (The old name stayed.)
    void aRenameOfNothingSolvedIsShown()
    {
        RF25Doc* doc = openAnalysed(QStringLiteral("renamed_shown.qrf25"), {}, QStringLiteral("Z0"), [](qucs_s::rf25::Model& m) {
            for (qucs_s::rf25::Node& n : m.root.child(QStringLiteral("rf_analyses"))->children)
                if (n.type == QLatin1String("rf_optimization")) {
                    QJsonArray variables;   // (appended: a braced list of one list is a copy to some compilers)
                    variables.append(QJsonArray{"w", "", "20[um]", "200[um]", "ODD"});
                    n.props.insert(QStringLiteral("variables"), variables);
                }
        });
        QVERIFY(doc != nullptr);
        const auto* shown = doc->findChild<QPlainTextEdit*>(QStringLiteral("rfProblems"));
        QVERIFY(shown != nullptr);
        QVERIFY2(shown->toPlainText().contains(QLatin1String("50 Ohm: w's Type \"ODD\"")), qPrintable(shown->toPlainText()));
        const int prepared = doc->preparedRuns();
        QVERIFY(doc->editNode(tagOf(doc, QStringLiteral("rf_optimization")), [](qucs_s::rf25::Node& n) { n.label = QStringLiteral("renamed"); },
                              QStringLiteral("Rename")));
        QVERIFY2(shown->toPlainText().contains(QLatin1String("renamed: w's Type \"ODD\"")), qPrintable(shown->toPlainText()));
        QVERIFY(!shown->toPlainText().contains(QLatin1String("50 Ohm:")));
        QVERIFY(!doc->isPreparing() && doc->preparedRuns() == prepared);
    }

    // A solve refused once its geometry is made - the model's study taken out
    // meanwhile -: failed, and why; asked for of a model without one, as well.
    void aRefusedSolveFails()
    {
        MultiphysicsDoc* model = openFlowOf(flowFile("range(0, 1[ns], 60[ns])"));
        QVERIFY(model != nullptr);
        const quint64 behind = model->compute();
        qucs_s::fem::Model m = model->model();
        QVERIFY(m.remove(QStringLiteral("std1")));
        QVERIFY(model->setModel(m, QStringLiteral("no study")));
        QVERIFY(behind != 0 && model->worksOn(behind) && model->errorOf(behind).isEmpty());
        QVERIFY(model->waitForJob(250000));
        QVERIFY(!model->worksOn(behind) && !model->geometryStale());
        QVERIFY2(model->errorOf(behind).contains(QLatin1String("no study")), qPrintable(model->errorOf(behind)));
        const quint64 at = model->compute();
        QVERIFY(at != 0 && !model->worksOn(at));
        QVERIFY(model->errorOf(at).contains(QLatin1String("no study")));
    }

    // Two things asked of a 2D model for one geometry, the second waiting behind
    // the first.
    void whatWaitsBehindARun_data()
    {
        QTest::addColumn<QString>("what");
        QTest::newRow("Cancel: neither goes on") << QStringLiteral("cancel");
        QTest::newRow("Stop on the first: the second goes on") << QStringLiteral("stop");
        QTest::newRow("Claude's solve: after both") << QStringLiteral("claude");
        QTest::newRow("the first fails: the second did not") << QStringLiteral("fails");
    }
    void whatWaitsBehindARun()
    {
        QFETCH(QString, what);
        MultiphysicsDoc* model = openFlowOf(flowFile(what == QLatin1String("claude") ? "range(0, 1[ns], 60[ns])" : "range(0, 1[ns], 300[ns])"));
        QVERIFY(model != nullptr);
        if (what == QLatin1String("fails")) {
            QVERIFY(sourceOfNothing(model));
            model->compute();
            model->buildMesh();
            QVERIFY(model->waitForJob(250000));
            runs()->pollNow();
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
            QStringList ended;
            for (const Job& job : registry().jobs()) ended << QStringLiteral("%1 %2").arg(job.kind, statusKey(job.status));
            ended.sort();
            QCOMPARE(ended, (QStringList{"mesh finished", "solve failed"}));
            return;
        }
        QList<quint64> began;
        QObject here;
        connect(model, &MultiphysicsDoc::stateChanged, &here, [&] {
            if (!model->computing().isEmpty() && !began.contains(model->workNumber())) began << model->workNumber();
        });
        const quint64 first = model->compute(), second = model->compute();
        QTRY_VERIFY_WITH_TIMEOUT(began.contains(first), 250000);
        QVERIFY(model->worksOn(first) && model->worksOn(second));
        std::optional<QJsonObject> answer;
        if (what == QLatin1String("cancel")) {
            model->cancelJob();
            QVERIFY(!model->worksOn(second));
        } else if (what == QLatin1String("stop")) {
            QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && registry().jobs().first().canStop, 10000);
            QVERIFY(model->worksOn(first));
            QVERIFY(registry().stop(registry().jobs().first().id));
        } else {
            app->findChild<QucsControl*>()->callToolFor(7, "fem_solve", {{"path", model->getDocName()}, {"timeout", 250}}, [&](const QJsonObject& r) { answer = r; });
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 250000);
        }
        QVERIFY(model->waitForJob(250000));
        QTest::qWait(200);
        if (what == QLatin1String("cancel")) {
            QCOMPARE(began, QList<quint64>{first});
            QVERIFY(model->solution() == nullptr);
            return;
        }
        QVERIFY(began.size() >= 2);
        QCOMPARE(began.at(1), second);
        QVERIFY(model->solution() != nullptr && !model->solutionStale());
    }

    // ... and cancelled once the user's solve runs, the call waiting on for its
    // mesh: that solve goes on. What was made for the call alone is answered as
    // it is made, not once the solve behind it has ended.
    void aBuildBesideTheUsersComputeEnds_data()
    {
        QTest::addColumn<bool>("mesh");
        QTest::newRow("a geometry") << false;
        QTest::newRow("a mesh, cancelled") << true;
    }
    void aBuildBesideTheUsersComputeEnds()
    {
        QFETCH(bool, mesh);
        MultiphysicsDoc* model = openFlow(true);
        QVERIFY(model != nullptr);
        auto* control = app->findChild<QucsControl*>();
        std::optional<QJsonObject> answer;
        control->callToolFor(7, "fem_build", {{"path", model->getDocName()}, {"what", mesh ? "mesh" : "geometry"}, {"timeout", 250}}, [&](const QJsonObject& r) { answer = r; });
        const quint64 users = model->compute();
        QTRY_VERIFY_WITH_TIMEOUT(model->isBusy() && model->workNumber() == users, 120000);
        runs()->pollNow();
        QVERIFY(userJobOf(model->getDocName()).has_value());
        const quint64 stops = model->stops();
        if (mesh) {
            QTest::qWait(300);
            QVERIFY(!answer.has_value());
            QVERIFY(!claudesJob()->said.contains(QLatin1String("Time Dependent")));   // (the solve's, not its own)
            control->cancelCall(7, "fem_build");
        }
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 5000);
        QCOMPARE(answer->value("isError").toBool(), mesh);
        if (mesh) QVERIFY(QJsonDocument(*answer).toJson().contains("which it had not begun, goes on"));
        QTest::qWait(300);
        QVERIFY(model->isBusy() && model->workNumber() == users);
        QCOMPARE(model->stops(), stops);
        QCOMPARE(going(), 1);
        // Its own Stop stops it.
        QVERIFY(registry().stop(userJobOf(model->getDocName())->id));
        QTRY_VERIFY_WITH_TIMEOUT(!model->isBusy() && going() == 0, 60000);
        QCOMPARE(int(userJobOf(model->getDocName())->status), int(Status::Stopped));
    }

    // The user's asked for first, of a model whose geometry is being made: what
    // Claude then asks for takes no part of it for its own, and its cancel leaves
    // it. (A solve took the user's for its own.)
    void claudesWorkBehindTheUsersCompute_data()
    {
        QTest::addColumn<QString>("claudes");
        QTest::addColumn<bool>("cancelled");
        for (const char* claudes : {"geometry", "mesh", "solve"})
            for (const bool cancelled : {true, false}) QTest::addRow("%s, %s", claudes, cancelled ? "cancelled" : "left") << QString(claudes) << cancelled;
    }
    void claudesWorkBehindTheUsersCompute()
    {
        QFETCH(QString, claudes);
        QFETCH(bool, cancelled);
        MultiphysicsDoc* model = openFlow(true);
        QVERIFY(model != nullptr);
        const quint64 users = model->compute();
        QVERIFY(model->workAwaited() && model->workNumber() == users);
        const bool solves = claudes == QLatin1String("solve");
        QJsonObject arguments{{"path", model->getDocName()}, {"timeout", 8}};
        if (!solves) arguments.insert("what", claudes);
        auto* control = app->findChild<QucsControl*>();
        const QString tool = solves ? QStringLiteral("fem_solve") : QStringLiteral("fem_build");
        std::optional<QJsonObject> answer;
        control->callToolFor(7, tool, arguments, [&](const QJsonObject& r) { answer = r; });
        if (cancelled) {
            QTest::qWait(0);
            control->cancelCall(7, tool);
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 500);
            QVERIFY(model->building());
        }
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QCOMPARE(answer->value("isError").toBool(), cancelled || claudes != QLatin1String("geometry"));
        // (A solve behind another's, as ever: asked for again in a while.)
        if (solves && !cancelled) QVERIFY(QJsonDocument(*answer).toJson().contains("It is busy building or solving"));
        QTRY_VERIFY_WITH_TIMEOUT(model->isBusy(), 120000);
        QCOMPARE(model->workNumber(), users);
        runs()->pollNow();
        QTest::qWait(300);
        QCOMPARE(going(), 1);
        const auto its = userJobOf(model->getDocName());
        QVERIFY2(its.has_value() && !isOver(its->status), qPrintable(listed().join(QLatin1String(", "))));
        QCOMPARE(registry().count(), 1);   // (the call, waiting on it, has no job of its own)
    }

    // A solve of a batch's that begins once the batch is over - it waited for the
    // geometry longer than its call did -: Claude's still.
    void aBatchsSolveBegunAfterIt()
    {
        MultiphysicsDoc* model = openFlow(true);
        QVERIFY(model != nullptr);
        const auto [tool, arguments] = asWithin(QStringLiteral("batch"), QStringLiteral("fem_solve"), {{"path", model->getDocName()}, {"timeout", 1}});
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer);
        QVERIFY(model->building() && !model->isBusy());
        QTRY_VERIFY_WITH_TIMEOUT(model->isBusy(), 120000);
        QTRY_VERIFY_WITH_TIMEOUT(going() == 1, 10000);
        for (const Job& job : registry().jobs()) QCOMPARE(startedBy(job), QStringLiteral("claude"));
    }

    // Two solves of one model asked for while its geometry is made: one after
    // the other, each a run; the second taken back, the first alone.
    void twoSolvesOfOneGeometry()
    {
        MultiphysicsDoc* model = openFlow(false);
        QVERIFY(model != nullptr);
        int begun = 0;
        quint64 at = 0;
        connect(model, &MultiphysicsDoc::stateChanged, this, [&, model] {
            if (!model->computing().isEmpty() && model->workNumber() != at) {
                at = model->workNumber();
                ++begun;
            }
        });
        const quint64 first = model->compute(), second = model->compute();
        QVERIFY(first != 0 && second != 0 && first != second);
        bool answered = false;
        model->whenWorkEnds(first, 250000, [&](bool ended) { answered = ended && model->worksOn(second) && model->solution() != nullptr; });
        QVERIFY(model->waitForJob(250000));
        QVERIFY(answered);
        QCOMPARE(begun, 2);
        QVERIFY(model->editNode(QStringLiteral("anl"), [](qucs_s::fem::Node& n) { n.props.insert(QStringLiteral("time"), QStringLiteral("32[min]")); }, QStringLiteral("longer still")));
        begun = 0;
        const quint64 third = model->compute(), fourth = model->compute();
        QTRY_COMPARE_WITH_TIMEOUT(begun, 1, 120000);
        QCOMPARE(model->workNumber(), third);
        QVERIFY(model->worksOn(fourth) && !model->stopWork(fourth) && !model->worksOn(fourth));
        QVERIFY(model->waitForJob(60000));
        QTest::qWait(100);
        QCOMPARE(begun, 1);
        disconnect(model, &MultiphysicsDoc::stateChanged, this, nullptr);

        // A mesh asked for first: the solve after it all the same. (Dropped,
        // without a word.)
        QVERIFY(model->editNode(QStringLiteral("anl"), [](qucs_s::fem::Node& n) { n.props.insert(QStringLiteral("time"), QStringLiteral("33[min]")); }, QStringLiteral("and longer")));
        const quint64 mesh = model->buildMesh(), solve = model->compute();
        QVERIFY(mesh != 0 && model->worksOn(mesh) && model->worksOn(solve));
        QVERIFY(model->waitForJob(250000));
        QVERIFY(!model->meshStale() && !model->solutionStale());
        QVERIFY2(model->lastError().isEmpty(), qPrintable(model->lastError()));
    }

    // One job of a 3D model for two who asked while its geometry was made: the
    // call cancelled, it goes on for the user; its own Stop stops it.
    void oneJobForTwo_data()
    {
        QTest::addColumn<bool>("stops");
        QTest::newRow("the call cancelled") << false;
        QTest::newRow("stopped in the window") << true;
    }
    void oneJobForTwo()
    {
        QFETCH(bool, stops);
        auto* model = qobject_cast<Multiphysics3DDoc*>(openToBuild(true));
        QVERIFY(model != nullptr);
        model->requestGeometry();
        QVERIFY(model->isBusy() && !model->meshing());
        auto* control = app->findChild<QucsControl*>();
        std::optional<QJsonObject> answer;
        control->callToolFor(7, "fem_build", {{"path", model->getDocName()}, {"what", "mesh"}, {"timeout", 250}}, [&](const QJsonObject& r) { answer = r; });
        const quint64 users = model->compute();
        QTRY_VERIFY_WITH_TIMEOUT(model->solving(), 60000);
        QCOMPARE(model->workNumber(), users);
        QVERIFY(!answer.has_value());
        runs()->pollNow();
        const auto its = userJobOf(model->getDocName());
        QVERIFY2(its.has_value(), qPrintable(listed().join(QLatin1String(", "))));
        if (stops) {
            QVERIFY(registry().stop(its->id));
        } else {
            control->cancelCall(7, "fem_build");
            QVERIFY(answer.has_value() && model->solving());
            QVERIFY2(QJsonDocument(*answer).toJson().contains("which others asked for too"), QJsonDocument(*answer).toJson().constData());
        }
        QVERIFY(model->waitForIdle(600000));
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value() && going() == 0, 10000);
        QCOMPARE(int(registry().job(its->id)->status), int(stops ? Status::Stopped : Status::Finished));
        QCOMPARE(model->solution() != nullptr, !stops);
    }

    // The user's Build Mesh of a 3D model, Claude's behind it cancelled: made.
    // And a build asked for as an edit's is about to be made is Claude's job.
    void a3DBuildBesideAnother()
    {
        auto* model = qobject_cast<Multiphysics3DDoc*>(openToBuild(true));
        QVERIFY(model != nullptr && model->mesh() == nullptr);
        model->buildMesh();
        QVERIFY(model->meshing());
        auto* control = app->findChild<QucsControl*>();
        std::optional<QJsonObject> answer;
        const QJsonObject arguments{{"path", model->getDocName()}, {"what", "mesh"}, {"timeout", 250}};
        control->callToolFor(7, "fem_build", arguments, [&](const QJsonObject& r) { answer = r; });
        control->cancelCall(7, "fem_build");
        QVERIFY(answer.has_value() && model->meshing());
        QVERIFY(QJsonDocument(*answer).toJson().contains("which it had not begun, goes on"));
        QVERIFY(model->waitForIdle(120000));
        QVERIFY(model->mesh() != nullptr && !model->meshStale());

        registry().reset();
        qucs_s::fem::Model m = model->model();
        QVERIFY(m.remove(m.geometry().children.at(m.geometry().children.size() - 2).tag));
        QVERIFY(model->setModel(m, QStringLiteral("one less")));
        QVERIFY(!model->idle() && !model->isBusy());
        claude("fem_build", {{"path", model->getDocName()}, {"timeout", 250}}, &answer);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(registry().jobs().first().tool, QStringLiteral("fem_build"));
    }

    // A 3D model's change, and a mesh of it asked for before the change is built by
    // itself: who waits for the model to be idle is told as the mesh is made. (It
    // was never told, where that took less time than the change waits.)
    void a3DModelIdleAgainIsSaid()
    {
        auto* model = qobject_cast<Multiphysics3DDoc*>(openToBuild(true));
        QVERIFY(model != nullptr);
        qucs_s::fem::Model m = model->model();
        QList<qucs_s::fem::Model::Parameter> parameters = m.parameters();
        for (qucs_s::fem::Model::Parameter& p : parameters)
            if (p.name == QLatin1String("w")) p.expression = QStringLiteral("41[um]");
        m.setParameters(parameters);
        QVERIFY(model->setModel(m, QStringLiteral("wider")));
        std::optional<bool> told;
        model->whenJobEnds(60000, [&](bool ended) { told = ended; });
        QVERIFY(!told.has_value());
        model->buildMesh();
        QTRY_VERIFY_WITH_TIMEOUT(!model->isBusy(), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(told.has_value(), 5000);
        QVERIFY(*told && model->idle() && !model->meshStale());
    }

    // fem_optimize: one job, its run's, from its beginning to its end, also past
    // the time its call waits. (It was listed twice, and its run beside it.)
    void anOptimizationIsOneJob_data()
    {
        QTest::addColumn<QString>("how");
        for (const char* how : {"done", "in a batch", "past its call", "stopped", "behind the user's solve", "none of its solves done", "none of them done, past its call", "none of the user's done"})
            QTest::newRow(how) << QString(how);
    }
    void anOptimizationIsOneJob()
    {
        QFETCH(QString, how);
        const bool behind = how.startsWith(QLatin1String("behind")), late = how.endsWith(QLatin1String("past its call")), stops = how == QLatin1String("stopped");
        const bool none = how.startsWith(QLatin1String("none"));
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/heater_transient.qfem"));
        QVERIFY(example.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(example.readAll()).object();
        o["optimizations"] = QJsonArray{QJsonObject{{"type", "optimization"}, {"tag", "opt1"}, {"method", "bayes"}, {"maxiter", stops ? 200 : late ? 40 : 8},
                                                    {"variables", QJsonArray() << QJsonArray{"P", "", "0.5[W]", "2[W]", "LIN_DOUBLE", "yes"}},
                                                    {"objectives", QJsonArray() << QJsonArray{"ht.Tmax", "MIN"}}}};
        QByteArray text = QJsonDocument(o).toJson();
        text.replace("range(0, 2[s], 60[s])", behind ? "range(0, 0.5[s], 100000[s])" : "range(0, 0.1[s], 60[s])");
        MultiphysicsDoc* model = openModel(write("optimized.qfem", text));
        QVERIFY(model != nullptr && model->waitForJob(60000));
        if (none) {
            if (!late) {
                QVERIFY(sourceOfNothing(model));
            } else {   // (each near its end, which takes its time)
                qucs_s::fem::Model m = model->model();
                for (const qucs_s::fem::Node* physics : m.physics())
                    for (const qucs_s::fem::Node& f : physics->children)
                        if (f.type.endsWith(QLatin1String("temperature"))) m.find(f.tag)->props.insert(QStringLiteral("T0"), QStringLiteral("293.15[K]*sqrt(1 - t/59[s])"));
                QVERIFY(model->setModel(m, QStringLiteral("a temperature that ends")));
            }
            QTRY_VERIFY_WITH_TIMEOUT(!model->geometryStale(), 60000);
        }
        runs()->pollNow();
        registry().reset();
        std::optional<QJsonObject> answer;
        if (how.contains(QLatin1String("the user's done"))) {
            QVERIFY(model->optimize(QStringLiteral("opt1")) != 0);
            runs()->pollNow();
            QVERIFY(model->waitForJob(250000));
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
            QCOMPARE(ends(), QStringList{"user optimization failed"});
            QVERIFY(!registry().jobs().first().outcome.isEmpty());
            return;
        }
        if (behind) {
            model->compute();
            QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
            claude("fem_optimize", {{"path", model->getDocName()}}, &answer);
            QVERIFY(answer->value("isError").toBool());
            QCOMPARE(listed(), QStringList{"user optimized.qfem"});
            return;
        }
        const auto [tool, arguments] = asWithin(how.endsWith(QLatin1String("batch")) ? "batch" : "", QStringLiteral("fem_optimize"), {{"path", model->getDocName()}, {"timeout", late ? 1 : 250}});
        qsizetype most = 0;
        claude(tool, arguments, &answer, [&] {
            runs()->pollNow();
            most = std::max<qsizetype>(most, registry().count());
            if (stops && model->jobFraction() > 0.02) model->cancelJob();
        });
        // (Over before it was looked at, where its solves fail at once.)
        most = std::max<qsizetype>(most, registry().count());
        QCOMPARE(most, 1);
        const QString id = registry().jobs().first().id;
        if (tool == QLatin1String("fem_optimize")) QCOMPARE(registry().job(id)->kind, QStringLiteral("optimization"));
        if (late) {
            QVERIFY2(model->isBusy() && going() == 1, QJsonDocument(*answer).toJson(QJsonDocument::Compact).right(900).constData());
            QVERIFY(registry().job(id)->background);
        }
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(statusKey(registry().job(id)->status), statusKey(stops ? Status::Stopped : none ? Status::Failed : Status::Finished));
        if (none) QVERIFY(!registry().job(id)->outcome.isEmpty());
        // (Its result read, its optimum written in: no run, and no job.)
        for (const char* action : {"result", "apply"}) {
            claude("fem_optimize", {{"path", model->getDocName()}, {"action", action}}, &answer);
            QCOMPARE(registry().count(), 1);
        }
    }

    // A solve of Claude's past its call's time, as it ends by itself: done, though
    // the model was changed meanwhile; failed, and why, though there was never a
    // solution. (They were listed as failed, and as finished.)
    void aSolvePastItsCallEnds_data()
    {
        QTest::addColumn<QString>("what");
        QTest::newRow("done, the model changed") << QStringLiteral("changed");
        QTest::newRow("failed") << QStringLiteral("fails");
        QTest::newRow("failed, solved before") << QStringLiteral("fails again");
    }
    void aSolvePastItsCallEnds()
    {
        QFETCH(QString, what);
        QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/heater_transient.qfem"));
        QVERIFY(example.open(QIODevice::ReadOnly));
        QByteArray text = example.readAll();
        text.replace("range(0, 2[s], 60[s])", "range(0, 0.002[s], 10[s])");
        MultiphysicsDoc* model = openModel(write("late.qfem", text));
        QVERIFY(model != nullptr && model->waitForJob(60000));
        const auto of = [model](const QString& type) {
            for (const qucs_s::fem::Node* physics : model->model().physics())
                for (const qucs_s::fem::Node& feature : physics->children)
                    if (feature.type.endsWith(type)) return feature.tag;
            return QString();
        };
        if (what == QLatin1String("fails again")) {
            model->compute();
            QVERIFY(model->waitForJob(250000));
            QVERIFY(model->solution() != nullptr);
        }
        // (An air that is no number from the third second on.)
        if (what != QLatin1String("changed"))
            QVERIFY(model->editNode(of(QStringLiteral("flux")), [](qucs_s::fem::Node& n) {
                n.props.insert(QStringLiteral("h"), QStringLiteral("15[W/(m^2*K)]*if(t < 3[s], 1, sqrt(-1))"));
            }, QStringLiteral("an air that fails")));
        runs()->pollNow();
        registry().reset();
        std::optional<QJsonObject> answer;
        claude("fem_solve", {{"path", model->getDocName()}, {"timeout", 1}}, &answer);
        QVERIFY2(model->isBusy(), QJsonDocument(*answer).toJson().left(600).constData());
        if (what == QLatin1String("changed"))
            QVERIFY(model->editNode(of(QStringLiteral("source")), [](qucs_s::fem::Node& n) { n.props.insert(QStringLiteral("P0"), QStringLiteral("2*P")); }, QStringLiteral("twice the power")));
        QVERIFY(model->waitForJob(250000));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        const Job job = registry().jobs().first();
        if (what == QLatin1String("changed")) {
            QVERIFY(model->solutionStale());
            QCOMPARE(int(job.status), int(Status::Finished));
            return;
        }
        QVERIFY(!model->lastError().isEmpty());
        QCOMPARE(int(job.status), int(Status::Failed));
        QVERIFY2(job.outcome.startsWith(oneLine(model->lastError(), 60).left(40)), qPrintable(job.outcome));
    }

    // Claude presses Compute of a model whose geometry is yet to be made, or is
    // being made for the user's: Claude's, beside the user's; in a batch too,
    // which does something else next.
    void claudesPressIsClaudes_data()
    {
        QTest::addColumn<bool>("usersFirst");
        QTest::addColumn<bool>("inABatch");
        for (const bool usersFirst : {false, true})
            for (const bool inABatch : {false, true})
                QTest::addRow("%s%s", usersFirst ? "behind the user's" : "by itself", inABatch ? ", in a batch" : "") << usersFirst << inABatch;
    }
    void claudesPressIsClaudes()
    {
        QFETCH(bool, usersFirst);
        QFETCH(bool, inABatch);
        MultiphysicsDoc* model = openFlow(false);
        QVERIFY(model != nullptr);
        QVERIFY(!model->building() && model->geometryStale());
        if (usersFirst) model->compute();
        const std::pair<QString, QJsonObject> press{QStringLiteral("trigger_action"), {{"action", "Multiphysics > Compute"}}};
        const auto [tool, arguments] = inABatch ? asWithin(QStringLiteral("batch"), {press, {QStringLiteral("list_documents"), {}}}) : press;
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer);
        QVERIFY2(!answer->value("isError").toBool() && model->building(), QJsonDocument(*answer).toJson().left(600).constData());
        QVERIFY(model->waitForJob(250000));
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QStringList solves;
        for (const Job& job : registry().jobs())
            if (job.kind == QLatin1String("solve")) solves << startedBy(job);
        solves.sort();
        QCOMPARE(solves, usersFirst ? (QStringList{"claude", "user"}) : QStringList{"claude"});
    }

#ifndef Q_OS_WIN
    // How far a simulation in a batch or a script is, as its simulator says.
    void aSimulationWithinSaysHowFarItIs_data()
    {
        QTest::addColumn<QString>("within");
        QTest::newRow("a batch") << QStringLiteral("batch");
        QTest::newRow("a script") << QStringLiteral("run_script");
    }
    void aSimulationWithinSaysHowFarItIs()
    {
        QFETCH(QString, within);
        const auto back = qScopeGuard([simulatorWas = QucsSettings.DefaultSimulator, ngspiceWas = QucsSettings.NgspiceExecutable] {
            QucsSettings.DefaultSimulator = simulatorWas;
            QucsSettings.NgspiceExecutable = ngspiceWas;
        });
        const QString slow = write("slow-ngspice.sh", "#!/bin/sh\nprintf '%%42.00%%\\n'\nexec sleep 120\n");
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.NgspiceExecutable = slow;
        const QString file = path("RCL_resonance.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        Schematic* sch = app->currentSchematic();
        QVERIFY(sch != nullptr);
        const auto [tool, arguments] = asWithin(within, QStringLiteral("simulate"), {{"path", file}, {"timeout", 100}});
        int percent = -1;
        QElapsedTimer since;
        since.start();
        std::optional<QJsonObject> answer;
        claude(tool, arguments, &answer, [&] {
            if (percent < 0 && registry().count() > 0) percent = registry().jobs().first().percent;
            if (percent > 0 || since.elapsed() > 20000) runs()->stop(sch);
            else percent = -1;
        });
        QCOMPARE(percent, 42);
        QTRY_VERIFY_WITH_TIMEOUT(!runs()->isBusy(sch) && going() == 0, 30000);
    }

    // A stop of a simulation that stopped it: its own job finished, as the
    // stops of the models' runs. (Its answer's "stopped" was taken as its own.)
    void aStopOfASimulationIsNotItselfStopped()
    {
        const auto back = qScopeGuard([simulatorWas = QucsSettings.DefaultSimulator, ngspiceWas = QucsSettings.NgspiceExecutable] {
            QucsSettings.DefaultSimulator = simulatorWas;
            QucsSettings.NgspiceExecutable = ngspiceWas;
        });
        const QString slow = write("slow-ngspice-stopped.sh", "#!/bin/sh\necho slow\nexec sleep 120\n");
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.NgspiceExecutable = slow;
        const QString file = path("stopped_simulation.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        registry().reset();
        std::optional<QJsonObject> answer;
        claude(QStringLiteral("simulate"), {{"path", file}, {"background", true}}, &answer);
        QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(600).constData());
        QTRY_VERIFY_WITH_TIMEOUT(app->simulationConsole()->isRunning(), 10000);
        // (A stop is over in a moment: listed as it begins.)
        QucsControl::setListedPast(0);
        claude(QStringLiteral("stop_simulation"), {}, &answer);
        QVERIFY2(QJsonDocument(*answer).toJson(QJsonDocument::Compact).contains(R"(\"stopped\":true)"),
                 QJsonDocument(*answer).toJson().left(600).constData());
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 30000);
        std::optional<Job> stop;
        for (const Job& job : registry().jobs())
            if (job.tool == QLatin1String("stop_simulation")) stop = job;
        QVERIFY2(stop.has_value(), qPrintable(listed().join(QLatin1String(", "))));
        QVERIFY2(stop->status == Status::Finished, qPrintable(statusKey(stop->status) + QLatin1String(": ") + stop->outcome));
        // (What it says is the simulation's own note: of the run it stopped.)
        QVERIFY2(!stop->outcome.startsWith(QLatin1String("Stopped by")), qPrintable(stop->outcome));
    }
#endif

    // A stop that comes as the work is done, before the call is answered: it
    // ended, and was not stopped.
    void aStopAfterTheEndIsNoStop()
    {
        const QString file = path("ended.qfem3d");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics3d/chip_heater.qfem3d"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        auto* model = qobject_cast<Multiphysics3DDoc*>(app->DocumentTab->currentWidget());
        QVERIFY(model != nullptr && model->waitForIdle(60000));
        registry().reset();
        QVERIFY(!model->mesh());
        const quint64 stops = model->stops();
        // (Told before the call's own wait is: it waits from its call on.)
        const auto late = connect(model, &Multiphysics3DDoc::stateChanged, this, [&] {
            if (model->idle() && model->mesh() && model->stops() == stops) model->cancel();
        });
        std::optional<QJsonObject> answer;
        claude("fem_build", {{"path", file}, {"what", "mesh"}, {"timeout", 300}}, &answer);
        disconnect(late);
        QCOMPARE(model->stops(), stops + 1);
        QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Finished));
    }

    // A solve stopped in its tab while a tool of Claude's waits for it, the
    // model solved before: the tool says it was stopped, and its job that. (The
    // earlier solution was answered as this solve's, and the job finished.)
    void aSolveStoppedUnderItsCallIsNoAnswer_data()
    {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<bool>("joined");
        QTest::newRow("rf25_solve") << QStringLiteral("rf25_solve") << false;
        QTest::newRow("rf25_solve, the user's") << QStringLiteral("rf25_solve") << true;
        QTest::newRow("rf25_converge") << QStringLiteral("rf25_converge") << false;
        QTest::newRow("rf25_inductance") << QStringLiteral("rf25_inductance") << false;
    }
    void aSolveStoppedUnderItsCallIsNoAnswer()
    {
        QFETCH(QString, tool);
        QFETCH(bool, joined);
        RF25Doc* doc = openAnalysed("solved.qrf25");
        QVERIFY(doc != nullptr);
        std::optional<QJsonObject> answer;
        claude(tool, {{"path", doc->getDocName()}, {"timeout", 300}}, &answer);   // (solved, or - of a line without ports - not)
        registry().reset();
        doc->holdSolves(true);
        if (joined) doc->solve();
        bool stopped = false;
        int looks = 0;
        claude(tool, {{"path", doc->getDocName()}, {"timeout", 300}}, &answer, [&] {
            if (stopped || !doc->isSolving() || ++looks < 5) return;
            stopped = true;
            doc->findChild<QToolButton*>(QStringLiteral("rfProgressStop"))->click();
        });
        doc->holdSolves(false);
        QVERIFY(stopped);
        const QString said = answer->value("content").toArray().first().toObject().value("text").toString();
        QVERIFY2(answer->value("isError").toBool() && said.contains(QStringLiteral("was stopped")), qPrintable(said.left(300)));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Stopped));
    }

    // A 2D or 3D model's run stopped in its tab while a tool of Claude's waits
    // for it: the job is stopped - not failed, nor finished with what there was -,
    // and nothing of an earlier solve, of the same study or of another, is the
    // answer. (A 3D solve's was the earlier solution.)
    void aModelsRunStoppedUnderItsCall_data()
    {
        QTest::addColumn<QString>("file");
        QTest::addColumn<QString>("tool");
        QTest::addColumn<QJsonObject>("more");
        QTest::addColumn<QString>("says");   // (the error's; none: an answer with what there was)
        QTest::newRow("2D solve") << QStringLiteral("2d") << QStringLiteral("fem_solve") << QJsonObject() << QStringLiteral("cancelled");
        QTest::newRow("2D sweep") << QStringLiteral("sweep") << QStringLiteral("fem_solve") << QJsonObject() << QString();
        QTest::newRow("2D mesh") << QStringLiteral("2d") << QStringLiteral("fem_build") << QJsonObject{{"what", "mesh"}} << QStringLiteral("cancelled");
        QTest::newRow("2D convergence, uniform")
            << QStringLiteral("2d") << QStringLiteral("fem_converge") << QJsonObject{{"values", QJsonArray{"ht.Tmax"}}} << QStringLiteral("cancelled");
        QTest::newRow("2D convergence, adaptive")
            << QStringLiteral("sweep") << QStringLiteral("fem_converge") << QJsonObject{{"method", "adaptive"}, {"values", QJsonArray{"es.C11"}}} << QString();
        QTest::newRow("3D solve") << QStringLiteral("3d") << QStringLiteral("fem_solve") << QJsonObject() << QStringLiteral("was stopped");
        QTest::newRow("3D, its second study")
            << QStringLiteral("3d") << QStringLiteral("fem_solve") << QJsonObject{{"study", "second"}} << QStringLiteral("was stopped");
        QTest::newRow("3D mesh") << QStringLiteral("3d") << QStringLiteral("fem_build") << QJsonObject{{"what", "mesh"}} << QStringLiteral("not made");
    }
    void aModelsRunStoppedUnderItsCall()
    {
        QFETCH(QString, file);
        QFETCH(QString, tool);
        QFETCH(QJsonObject, more);
        QFETCH(QString, says);
        QString path;
        std::optional<QJsonObject> answer;
        const bool three = file == QLatin1String("3d");
        if (three) {
            QFile example(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics3d/chip_heater.qfem3d"));
            QVERIFY(example.open(QIODevice::ReadOnly));
            QJsonObject model = QJsonDocument::fromJson(example.readAll()).object();
            QJsonArray studies = model.value("studies").toArray();
            QJsonObject second = studies.first().toObject();
            second.insert("tag", "second");
            second.insert("label", "Study 2");
            studies.append(second);
            model.insert("studies", studies);
            path = write("stopped.qfem3d", QJsonDocument(model).toJson());
        } else if (file == QLatin1String("sweep")) {
            path = longSweep("stopped_sweep.qfem");
        } else {
            path = longTransient("stopped.qfem");
        }
        QVERIFY(app->gotoPage(path));
        QWidget* const tab = app->DocumentTab->currentWidget();
        auto* model = qobject_cast<MultiphysicsDoc*>(tab);
        auto* model3 = qobject_cast<Multiphysics3DDoc*>(tab);
        QVERIFY(three ? model3 != nullptr : model != nullptr);
        // Solved before, the 3D one: that solution stays the tab's. (Not for its
        // mesh, which that solve would have made.)
        if (three) QVERIFY(model3->waitForIdle(60000));
        if (three && tool == QLatin1String("fem_solve")) {
            claude("fem_solve", {{"path", path}}, &answer);
            QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        }
        const auto kept = three ? model3->solution() : nullptr;
        if (!three) QVERIFY(model->waitForJob(60000));
        runs()->pollNow();
        registry().reset();

        more.insert("path", path);
        more.insert("timeout", 300);
        bool stopped = false;
        answer.reset();
        app->findChild<QucsControl*>()->callToolFor(7, tool, more, [&answer](const QJsonObject& r) { answer = r; });
        const auto stop = [&] {
            stopped = true;
            if (three) model3->cancel();
            else model->cancelJob();
        };
        if (says.isEmpty()) {   // (a sweep's, once some of its points are solved)
            QTRY_VERIFY_WITH_TIMEOUT(answer.has_value() || model->jobFraction() > 0.02, 60000);
            QVERIFY(!answer.has_value());
            stop();
        } else if (three ? model3->isBusy() : model->isBusy()) {
            stop();
        }
        QVERIFY(stopped);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        const QString said = answer->value("content").toArray().first().toObject().value("text").toString();
        QCOMPARE(answer->value("isError").toBool(), !says.isEmpty());
        QVERIFY2(said.contains(says), qPrintable(said.left(400)));
        if (three) QVERIFY(model3->solution() == kept);
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        const Job job = registry().jobs().first();
        QCOMPARE(int(job.status), int(Status::Stopped));
        QVERIFY(job.percent < 100);

        // Not stopped, the next one ends as it ends: the stop was that one's.
        if (!three) return;
        registry().reset();
        claude(tool, more, &answer);
        QVERIFY2(!answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Finished));
    }

    // A batch stopped at a 2D sweep, which keeps its points: stopped, as it was.
    void aBatchStoppedAtASweep_data()
    {
        QTest::addColumn<bool>("brief");
        QTest::newRow("its calls' answers") << false;
        // (Its calls' answers a line each: the sweep's "stopped" not among
        //  them. It was listed as finished, having ended by itself.)
        QTest::newRow("brief") << true;
    }
    void aBatchStoppedAtASweep()
    {
        QFETCH(bool, brief);
        const QString file = longSweep(brief ? "batch_sweep_brief.qfem" : "batch_sweep.qfem");
        MultiphysicsDoc* model = openModel(file);
        QVERIFY(model != nullptr && model->waitForJob(60000));
        registry().reset();
        const auto [outer, arguments] = asWithin(QStringLiteral("batch"), QStringLiteral("fem_solve"), {{"path", file}, {"timeout", 300}});
        QJsonObject asked = arguments;
        asked.insert("brief", brief);
        std::optional<QJsonObject> answer;
        app->findChild<QucsControl*>()->callToolFor(7, outer, asked, [&answer](const QJsonObject& r) { answer = r; });
        QTRY_VERIFY_WITH_TIMEOUT(model->jobFraction() > 0.02 && registry().count() == 1 && registry().jobs().first().canStop, 60000);
        QVERIFY(registry().stop(registry().jobs().first().id));
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value() && going() == 0, 60000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Stopped));
    }

    // An adaptive convergence check past its call goes on as its job: stopped in
    // its tab, it was stopped. (It was listed as failed while it went on.)
    void aConvergenceCheckGoesOnPastItsCall()
    {
        const QString file = longSweep("check.qfem");
        MultiphysicsDoc* model = openModel(file);
        QVERIFY(model != nullptr && model->waitForJob(60000));
        registry().reset();
        std::optional<QJsonObject> answer;
        claude("fem_converge", {{"path", file}, {"method", "adaptive"}, {"values", QJsonArray{"es.C11"}}, {"tolerance", 1e-7},
                                {"max_meshes", 40}, {"max_unknowns", 5e6}, {"timeout", 1}}, &answer);
        QVERIFY2(answer->value("isError").toBool() && model->isBusy(), QJsonDocument(*answer).toJson().left(600).constData());
        runs()->pollNow();
        QTest::qWait(600);
        QCOMPARE(registry().count(), 1);
        const QString id = registry().jobs().first().id;
        QVERIFY(!isOver(registry().job(id)->status) && atFullSpeed());
        model->cancelJob();
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().job(id)->status), int(Status::Stopped));
    }

    // One that ends while a run goes on that is not its own - the user's, beside
    // which it is refused; a solve of the uniform method's that takes too long,
    // past which it checks no more -: failed, that run a job by itself.
    void aConvergenceCheckEndsBesideARun()
    {
        const QString file = longTransient("beside.qfem");
        MultiphysicsDoc* model = openModel(file);
        QVERIFY(model != nullptr && model->waitForJob(60000));
        registry().reset();
        std::optional<QJsonObject> answer;
        for (const bool users : {true, false}) {
            if (users) model->compute();
            claude("fem_converge", {{"path", file}, {"method", users ? "adaptive" : "uniform"}, {"values", QJsonArray{"ht.Tmax"}}, {"timeout", 2}}, &answer);
            QVERIFY(answer->value("isError").toBool() && model->isBusy());
            runs()->pollNow();
            QTest::qWait(600);
            QCOMPARE(registry().count(), 2);
            QCOMPARE(going(), 1);
            int failed = 0;
            for (const Job& job : registry().jobs()) {
                if (isOver(job.status)) {
                    QCOMPARE(job.tool, QStringLiteral("fem_converge"));
                    QCOMPARE(int(job.status), int(Status::Failed));
                    ++failed;
                } else {
                    QCOMPARE(startedBy(job), users ? QStringLiteral("user") : QStringLiteral("claude"));
                }
            }
            QCOMPARE(failed, 1);
            model->cancelJob();
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0 && !model->isBusy(), 60000);
            runs()->pollNow();
            registry().reset();
        }
    }

    // One that fails past its call: failed, and why. (Its mesh fine enough for
    // its first solve to outlast the call; its value is of no result.)
    void aConvergenceCheckFailsPastItsCall()
    {
        QFile example(longSweep("fails_late.qfem"));
        QVERIFY(example.open(QIODevice::ReadOnly));
        QJsonObject o = QJsonDocument::fromJson(example.readAll()).object();
        example.close();
        QJsonArray components = o.value("components").toArray();
        QJsonObject component = components.first().toObject();
        component.insert("mesh", QJsonObject{{"size", "normal"}, {"custom", true}, {"hmax", "0.1[mm]"}});
        components[0] = component;
        o.insert("components", components);
        const QString file = write("fails_late.qfem", QJsonDocument(o).toJson());
        MultiphysicsDoc* model = openModel(file);
        QVERIFY(model != nullptr && model->waitForJob(60000));
        registry().reset();
        std::optional<QJsonObject> answer;
        claude("fem_converge", {{"path", file}, {"method", "adaptive"}, {"values", QJsonArray{"es.nothing"}}, {"timeout", 1}}, &answer);
        QVERIFY2(answer->value("isError").toBool() && model->isBusy(), QJsonDocument(*answer).toJson().left(600).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 120000);
        QCOMPARE(registry().count(), 1);
        const Job job = registry().jobs().first();
        QCOMPARE(int(job.status), int(Status::Failed));
        QVERIFY2(job.outcome.contains(QStringLiteral("es.nothing")), qPrintable(job.outcome));
    }

    // A solve that fails in a model whose solve before was stopped: failed.
    void aSolveThatFailsAfterAStoppedOne()
    {
        RF25Doc* doc = openAnalysed("unsolvable.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        doc->solve();
        QTRY_VERIFY_WITH_TIMEOUT(doc->isSolving(), 10000);
        doc->stopSolving();
        doc->holdSolves(false);
        QVERIFY(doc->waitForSolved(60000) && doc->stops() > 0);
        qucs_s::rf25::Model m = doc->model();
        unsolvable(m);
        doc->setModel(m, QStringLiteral("Not to be solved"));
        runs()->pollNow();
        registry().reset();
        std::optional<QJsonObject> answer;
        claude("rf25_solve", {{"path", doc->getDocName()}, {"timeout", 300}}, &answer);
        QVERIFY2(answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Failed));
    }

    // rf25_sweep and rf25_optimize stopped while the model's layout is still
    // read: nothing is run.
    void aSweepStoppedBeforeItBegan()
    {
        RF25Doc* doc = openAnalysed("early.qrf25");
        QVERIFY(doc != nullptr);
        const QString file = doc->getDocName();
        closeTabOf(app->documentWidget(doc));
        QucsControl* control = app->findChild<QucsControl*>();
        for (const QString& tool : {QStringLiteral("rf25_sweep"), QStringLiteral("rf25_optimize")}) {
            registry().reset();
            bool early = false;
            QTimer::singleShot(0, this, [&] {
                auto* opened = dynamic_cast<RF25Doc*>(app->findDoc(file));
                early = opened != nullptr && opened->analysesBegun() == 0;
                control->cancelCall(7, tool);
            });
            std::optional<QJsonObject> answer;
            claude(tool, {{"path", file}, {"timeout", 5}}, &answer);
            QVERIFY(early);
            QVERIFY2(answer->value("isError").toBool(), QJsonDocument(*answer).toJson().left(400).constData());
            auto* opened = dynamic_cast<RF25Doc*>(app->findDoc(file));
            QVERIFY(opened != nullptr);
            QCOMPARE(opened->analysesBegun(), 0);
            QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
            QCOMPARE(int(registry().jobs().first().status), int(Status::Stopped));
            closeTabOf(app->documentWidget(opened));
        }
    }

    // rf25_inductance is the solve it waits for: one job past two seconds too,
    // with its Stop, which it says. (It was two: the tool, without one, and the
    // solve.)
    void anInductanceIsOneJob()
    {
        RF25Doc* doc = openAnalysed("loop.qrf25");
        QVERIFY(doc != nullptr);
        registry().reset();
        doc->holdSolves(true);
        bool stopped = false;
        int most = 0;
        std::optional<QJsonObject> answer;
        QElapsedTimer since;
        since.start();
        claude("rf25_inductance", {{"path", doc->getDocName()}, {"timeout", 300}}, &answer, [&] {
            most = std::max(most, int(registry().count()));
            if (stopped || since.elapsed() < 3000 || !registry().jobs().first().canStop) return;
            stopped = registry().stop(registry().jobs().first().id);
        });
        QVERIFY(stopped);
        QVERIFY(since.elapsed() < 60000);
        doc->holdSolves(false);
        QCOMPARE(most, 1);
        QVERIFY2(QJsonDocument(*answer).toJson().contains("was stopped"), QJsonDocument(*answer).toJson().left(400).constData());
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 10000);
        QCOMPARE(registry().count(), 1);
        QCOMPARE(registry().jobs().first().kind, QStringLiteral("solve"));
        QCOMPARE(int(registry().jobs().first().status), int(Status::Stopped));
    }

    // Claude's sweep past its call, stopped in its tab and begun again there at
    // once: the first Claude's and stopped, the second the user's.
    void theUsersSweepAfterClaudes()
    {
        RF25Doc* doc = openAnalysed("after.qrf25");
        QVERIFY(doc != nullptr);
        std::optional<QJsonObject> answer;
        claude("rf25_sweep", {{"path", doc->getDocName()}, {"timeout", 1}}, &answer);
        QVERIFY(doc->isAnalysing());
        const QString first = registry().jobs().first().id;
        bool again = false;
        const auto rerun = connect(doc, &RF25Doc::analysedChanged, this, [&] {
            if (!again && !doc->isAnalysing()) again = doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep")));
        });
        doc->stopAnalysis();
        QTRY_VERIFY_WITH_TIMEOUT(again, 60000);
        disconnect(rerun);
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2 && going() == 1, 10000);
        QCOMPARE(int(registry().job(first)->status), int(Status::Stopped));
        QVERIFY(userJobOf(doc->getDocName()).has_value() && !isOver(userJobOf(doc->getDocName())->status));
        QVERIFY(atFullSpeed());
    }

    // A batch over while its sweep goes on: asked to stop in that moment, the
    // sweep is no run of its own, coming to its end; waited for in that moment
    // by another call of Claude's, it is one job beside the batch's, and no third.
    void aBatchsSweepStoppedOrAskedForAgain()
    {
        RF25Doc* doc = openAnalysed("taken.qrf25");
        QVERIFY(doc != nullptr);
        const auto [outer, arguments] = asWithin(QStringLiteral("batch"), QStringLiteral("rf25_sweep"), {{"path", doc->getDocName()}, {"timeout", 1}});
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        std::optional<QJsonObject> answer;
        control->callToolFor(7, outer, arguments, [&](const QJsonObject& r) {
            answer = r;
            doc->stopAnalysis();
            runs()->pollNow();
            QCOMPARE(registry().count(), 1);
            QVERIFY(doc->isAnalysing());
        });
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QTRY_VERIFY_WITH_TIMEOUT(!doc->isAnalysing(), 60000);
        QTest::qWait(600);
        QCOMPARE(registry().count(), 1);

        registry().reset();
        answer.reset();
        std::optional<QJsonObject> second;
        control->callToolFor(7, outer, arguments, [&](const QJsonObject& r) {
            answer = r;
            QTimer::singleShot(0, this, [&] { control->callToolFor(8, "rf25_sweep", {{"path", doc->getDocName()}, {"timeout", 2}}, [&](const QJsonObject& s) { second = s; }); });
        });
        QTRY_VERIFY_WITH_TIMEOUT(second.has_value(), 60000);
        QVERIFY(answerOf(*second).value("running").toBool());
        runs()->pollNow();
        QCOMPARE(registry().count(), 2);
        QCOMPARE(going(), 1);
        QVERIFY(atFullSpeed());
    }

    // Asked for again while it goes on, a solve is the one job it was: begun by
    // an earlier call, or by the user. (It was listed a second time beside it.)
    void aSolveAskedForAgainIsOneJob_data()
    {
        QTest::addColumn<QString>("tool");
        QTest::addColumn<bool>("users");
        QTest::newRow("RF 2.5D, Claude's") << QStringLiteral("rf25_solve") << false;
        QTest::newRow("RF 2.5D, the user's") << QStringLiteral("rf25_solve") << true;
        QTest::newRow("RF 2.5D's inductance, Claude's") << QStringLiteral("rf25_inductance") << false;
        QTest::newRow("RF 2.5D's inductance, the user's") << QStringLiteral("rf25_inductance") << true;
        QTest::newRow("2D, Claude's") << QStringLiteral("fem_solve") << false;
        QTest::newRow("2D, the user's") << QStringLiteral("fem_solve") << true;
    }
    void aSolveAskedForAgainIsOneJob()
    {
        QFETCH(QString, tool);
        QFETCH(bool, users);
        QString file;
        RF25Doc* rf = nullptr;
        MultiphysicsDoc* model = nullptr;
        if (tool.startsWith(QLatin1String("rf25_"))) {
            rf = openAnalysed("twice.qrf25");
            QVERIFY(rf != nullptr);
            rf->holdSolves(true);
            file = rf->getDocName();
            if (users) rf->solve();
        } else {
            file = longTransient("twice.qfem");
            model = openModel(file);
            QVERIFY(model != nullptr);
            if (users) model->compute();
        }
        std::optional<QJsonObject> answer;
        if (!users) claude(tool, {{"path", file}, {"timeout", 1}}, &answer);
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && going() == 1, 60000);
        const QString id = registry().jobs().first().id;
        QCOMPARE(startedBy(*registry().job(id)), users ? QStringLiteral("user") : QStringLiteral("claude"));
        claude(tool, {{"path", file}, {"timeout", 3}}, &answer);
        QVERIFY(answer->value("isError").toBool());   // (still solving)
        runs()->pollNow();
        QTest::qWait(600);
        QCOMPARE(registry().count(), 1);
        QVERIFY(!isOver(registry().job(id)->status) && atFullSpeed());
        QTRY_VERIFY_WITH_TIMEOUT(registry().job(id)->canStop, 10000);
        QVERIFY(registry().stop(id));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QCOMPARE(int(registry().job(id)->status), int(Status::Stopped));
    }

    // What waited on a run of another's and then began its own has a job: a
    // fem_solve behind a short mesh, an rf25_sweep whose turn came once the
    // sweep it was to join had ended.
    void aCallThatBeginsAfterAnothersRunHasItsJob()
    {
        const QString file = longTransient("behind.qfem");
        MultiphysicsDoc* model = openModel(file);
        QVERIFY(model != nullptr);
        model->buildMesh();
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        const QString mesh = registry().jobs().first().id;
        std::optional<QJsonObject> answer;
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        control->callToolFor(7, "fem_solve", {{"path", file}, {"timeout", 300}}, [&answer](const QJsonObject& r) { answer = r; });
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2 && going() == 1, 60000);
        QVERIFY(isOver(registry().job(mesh)->status));
        const Job solve = registry().jobs().first();
        QTRY_VERIFY_WITH_TIMEOUT(registry().job(solve.id)->canStop, 10000);
        QCOMPARE(startedBy(solve), QStringLiteral("claude"));
        QVERIFY2(solve.name.contains(QStringLiteral("behind.qfem")), qPrintable(solve.name));
        QVERIFY(registry().stop(solve.id));
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value() && going() == 0, 60000);
        QCOMPARE(registry().count(), 2);

        // An optimization and another node's sweep asked for while a sweep runs,
        // refused: calls of their own, that failed.
        QString another;
        RF25Doc* doc = openAnalysed("turn.qrf25", {}, QStringLiteral("Z0"), [&another](qucs_s::rf25::Model& m) {
            qucs_s::rf25::Node sweep = m.make(QStringLiteral("rf_sweep"));
            sweep.label = QStringLiteral("another");
            sweep.props.insert(QStringLiteral("parameters"), QJsonArray() << QJsonArray{"w", "", "", "", "", "70[um], 80[um]"});
            sweep.props.insert(QStringLiteral("quantities"), QJsonArray() << QJsonArray{"Z0"});
            if (const auto* added = m.add(m.root.child(QStringLiteral("rf_analyses"))->tag, sweep)) another = added->tag;
        });
        QVERIFY(doc != nullptr);
        registry().reset();
        QVERIFY(doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep"))));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        const QString users = registry().jobs().first().id;
        claude("rf25_optimize", {{"path", doc->getDocName()}}, &answer);
        QVERIFY(answer->value("isError").toBool());
        QCOMPARE(registry().count(), 2);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Failed));
        QVERIFY(!another.isEmpty() && another != doc->analysisRunning());
        claude("rf25_sweep", {{"path", doc->getDocName()}, {"node", another}}, &answer);
        QVERIFY(answer->value("isError").toBool());
        QCOMPARE(registry().count(), 3);
        QCOMPARE(int(registry().jobs().first().status), int(Status::Failed));
        QVERIFY(!isOver(registry().job(users)->status));

        // Asked for behind a batch while the user's goes on, which ends before
        // the batch does.
        registry().reset();
        QVERIFY(registry().count() == 0);
        doc->stopAnalysis();
        QVERIFY(doc->waitForAnalysis(60000));
        runs()->pollNow();
        registry().reset();
        QVERIFY(doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep"))));
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1, 10000);
        std::optional<QJsonObject> script, sweep;
        bool asked = false;
        QTimer later;
        later.setInterval(50);
        connect(&later, &QTimer::timeout, this, [&] {
            if (asked) return;
            asked = true;
            control->callToolFor(8, "rf25_sweep", {{"path", doc->getDocName()}, {"timeout", 2}}, [&sweep](const QJsonObject& r) { sweep = r; });
            doc->stopAnalysis();
        });
        later.start();
        const auto [outer, arguments] = asWithin(QStringLiteral("batch"), QStringLiteral("rf25_sweep"), {{"path", doc->getDocName()}, {"timeout", 60}});
        control->callToolFor(7, outer, arguments, [&script](const QJsonObject& r) { script = r; });
        QTRY_VERIFY_WITH_TIMEOUT(script.has_value() && sweep.has_value(), 60000);
        later.stop();
        QVERIFY(answerOf(*sweep).value("running").toBool());
        runs()->pollNow();
        QCOMPARE(going(), 1);
        QCOMPARE(startedBy(registry().jobs().first()), QStringLiteral("claude"));
        QCOMPARE(registry().jobs().first().kind, QStringLiteral("sweep"));
        QVERIFY(atFullSpeed());
    }

    // A sweep whose node is taken out of the model while it runs: it goes on,
    // named by its tag, and can be stopped.
    void aSweepWhoseNodeIsGone()
    {
        RF25Doc* doc = openAnalysed("gone.qrf25");
        QVERIFY(doc != nullptr);
        const QString tag = tagOf(doc, QStringLiteral("rf_sweep"));
        QVERIFY(doc->runAnalysis(tag));
        qucs_s::rf25::Model without = doc->model();
        QVERIFY(without.remove(tag));
        QVERIFY(doc->setModel(without, QStringLiteral("without")));
        QVERIFY(doc->model().find(tag) == nullptr);
        runs()->pollNow();
        QCOMPARE(registry().count(), 1);
        const Job job = registry().jobs().first();
        QVERIFY2(job.name.contains(tag), qPrintable(job.name));
        QVERIFY(runs()->isBusy(doc) && runs()->runningNow().size() == 1);
        QVERIFY(registry().stop(job.id));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0 && !doc->isAnalysing(), 60000);
        QCOMPARE(int(registry().job(job.id)->status), int(Status::Stopped));
    }

    // Said in words: a run of Claude's by its tool and its model, named or in
    // front, and each kind whole in the window's column.
    void claudesRunsAreNamed()
    {
        RF25Doc* doc = openAnalysed("named.qrf25");
        QVERIFY(doc != nullptr);
        doc->holdSolves(true);
        for (const char* tool : {"rf25_sweep", "rf25_optimize", "rf25_solve"})
            for (const bool byPath : {true, false}) {
                registry().reset();
                app->showDocument(doc);
                QJsonObject arguments{{"timeout", 1}};
                if (byPath) arguments.insert(QStringLiteral("path"), doc->getDocName());
                std::optional<QJsonObject> answer;
                claude(QString(tool), arguments, &answer);
                QCOMPARE(registry().count(), 1);
                QCOMPARE(registry().jobs().first().name, QStringLiteral("%1: named.qrf25").arg(QLatin1String(tool)));
                runs()->stop(doc);
                QTRY_VERIFY_WITH_TIMEOUT(going() == 0 && !doc->isAnalysing(), 60000);
            }
        doc->holdSolves(false);
        registry().reset();
        QVERIFY(doc->runAnalysis(tagOf(doc, QStringLiteral("rf_sweep"))));
        runs()->pollNow();
        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        QVERIFY(w != nullptr);
        const QTableWidgetItem* kind = w->table()->item(w->rowOf(registry().jobs().first().id), ClaudeJobsWindow::Kind);
        QVERIFY(kind != nullptr);
        QCOMPARE(kind->text(), QStringLiteral("Parametric sweep"));
        const int room = w->table()->columnWidth(ClaudeJobsWindow::Kind);
        for (const char* text : {"Parametric sweep", "Mesh convergence", "Qucs-S tool"})
            QVERIFY2(w->table()->fontMetrics().horizontalAdvance(QLatin1String(text)) + 12 <= room, text);
        // And list_background_jobs says what it lists.
        std::optional<QJsonObject> said;
        claude("describe_tool", {{"name", "list_background_jobs"}}, &said);
        const QString text = said->value("content").toArray().first().toObject().value("text").toString();
        for (const char* word : {"parametric sweep", "rf25_sweep", "rf25_optimize", "rf25_converge"}) QVERIFY2(text.contains(QLatin1String(word)), word);
    }

#ifndef Q_OS_WIN
    // A circuit simulation that goes on past what its batch or its script
    // waited, its schematic in front: a job of Claude's own from there, at full
    // speed, with its Stop; where the batch was stopped, its simulation was, and
    // nothing more is listed. (It was in no list, with no Stop.)
    void aSimulationOutlivesClaudesBatch_data()
    {
        QTest::addColumn<QString>("within");
        QTest::addColumn<bool>("qucsator");
        QTest::newRow("a batch, ngspice") << QStringLiteral("batch") << false;
        QTest::newRow("a script, ngspice") << QStringLiteral("run_script") << false;
        QTest::newRow("a batch, Qucsator") << QStringLiteral("batch") << true;
    }
    void aSimulationOutlivesClaudesBatch()
    {
        QFETCH(QString, within);
        QFETCH(bool, qucsator);
        const auto back = qScopeGuard([simulatorWas = QucsSettings.DefaultSimulator, ngspiceWas = QucsSettings.NgspiceExecutable, qucsatorWas = QucsSettings.Qucsator] {
            QucsSettings.DefaultSimulator = simulatorWas;
            QucsSettings.NgspiceExecutable = ngspiceWas;
            QucsSettings.Qucsator = qucsatorWas;
        });
        const QString slow = write("slow-simulator.sh", "#!/bin/sh\nexec sleep 120\n");
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.DefaultSimulator = qucsator ? spicecompat::simQucsator : spicecompat::simNgspice;
        (qucsator ? QucsSettings.Qucsator : QucsSettings.NgspiceExecutable) = slow;
        const QString file = path(qucsator ? "bridge.sch" : "RCL_resonance.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(qucsator ? QStringLiteral(QUCS_EXAMPLES_DIR "/qucsator/General Electronics/bridge.sch")
                                     : QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        Schematic* sch = app->currentSchematic();
        QVERIFY(sch != nullptr);
        const auto [outer, arguments] = asWithin(within, QStringLiteral("simulate"), {{"path", file}, {"timeout", 5}});
        std::optional<QJsonObject> answer;
        claude(outer, arguments, &answer);
        QVERIFY2(runs()->isBusy(sch), QJsonDocument(*answer).toJson().constData());
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 2 && going() == 1, 10000);
        const Job run = registry().jobs().first();
        QVERIFY(!isOver(run.status) && atFullSpeed());
        QCOMPARE(run.kind, QStringLiteral("simulation"));
        QCOMPARE(startedBy(run), QStringLiteral("claude"));
        QVERIFY(run.canStop && run.name.contains(QFileInfo(file).fileName()));
        QTest::qWait(1000);   // (read again: listed once)
        QCOMPARE(registry().count(), 2);
        QVERIFY(registry().stop(run.id));
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 30000);
        QCOMPARE(int(registry().job(run.id)->status), int(Status::Stopped));
        QVERIFY(!atFullSpeed());

        // Stopped while its batch or script waits: the one job, stopped.
        registry().reset();
        const auto [again, long_] = asWithin(within, QStringLiteral("simulate"), {{"path", file}, {"timeout", 100}});
        bool stopped = false;
        claude(again, long_, &answer, [&] {
            if (stopped || !runs()->isBusy(sch) || registry().count() == 0 || !registry().jobs().first().canStop) return;
            stopped = registry().stop(registry().jobs().first().id);
            runs()->pollNow();
        });
        QVERIFY(stopped);
        QTRY_VERIFY_WITH_TIMEOUT(!runs()->isBusy(sch) && going() == 0, 30000);
        QTest::qWait(600);
        QCOMPARE(registry().count(), 1);
        for (QDialog* d : app->findChildren<QDialog*>())
            if (d->inherits("SimMessage")) d->close();
    }

    // A schematic's simulation (a simulator that says a percentage, then
    // takes its time), its tab closed: the run goes on, listed with its
    // percentage; reopened, the same schematic; stopped from the window.
    void aSchematicKeepsSimulatingWithItsTabClosed()
    {
        const QString simulatorWas = QucsSettings.NgspiceExecutable;
        const auto back = qScopeGuard([simulatorWas] { QucsSettings.NgspiceExecutable = simulatorWas; });
        const QString slow = write("slow-ngspice.sh", "#!/bin/sh\nprintf '%%42.00%%\\n'\nexec sleep 120\n");
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.NgspiceExecutable = slow;
        // (Named as its dataset and data page are: no question of renaming them.)
        const QString file = path("RCL_resonance.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        Schematic* sch = app->currentSchematic();
        QVERIFY(sch != nullptr);
        QPointer<Schematic> kept(sch);
        app->slotSimulate();
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;
        QCOMPARE(registry().job(id)->kind, QStringLiteral("simulation"));
        QVERIFY(registry().job(id)->name.contains("ngspice"));
        QVERIFY(runs()->isBusy(sch));

        answerWith("keepRunning");
        closeTabOf(sch);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY(kept && runs()->isParked(sch));
        QVERIFY(app->simulationConsole()->isRunning());
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(id)->percent, 42, 20000);
        QVERIFY(!isOver(registry().job(id)->status));

        // Opened again: the same schematic, still simulating.
        QVERIFY(app->gotoPage(file));
        QCOMPARE(app->currentSchematic(), sch);
        QVERIFY(app->simulationConsole()->isRunning());

        // Closed again, and stopped from the window.
        answerWith("keepRunning");
        closeTabOf(sch);
        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        auto* stop = w->table()->cellWidget(w->rowOf(id), ClaudeJobsWindow::Stop)->findChild<QToolButton*>("claudeJobStop");
        QVERIFY(stop->isEnabled());
        QTest::mouseClick(stop, Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(id)->status, Status::Stopped, 30000);
        QCOMPARE(registry().job(id)->percent, 42);
        QVERIFY(!app->simulationConsole()->isRunning());
        // Its data page was not opened for it, nor its tab: still held.
        QVERIFY(kept && runs()->isParked(sch));
    }

    // Qucsator's run (its own window, SimMessage) likewise: kept, listed,
    // stopped through the window.
    void aQucsatorRunKeepsGoingWithItsTabClosed()
    {
        const int simulatorWas = QucsSettings.DefaultSimulator;
        const QString qucsatorWas = QucsSettings.Qucsator;
        const auto back = qScopeGuard([simulatorWas, qucsatorWas] {
            QucsSettings.DefaultSimulator = simulatorWas;
            QucsSettings.Qucsator = qucsatorWas;
        });
        const QString slow = write("slow-qucsator.sh", "#!/bin/sh\nexec sleep 120\n");
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.DefaultSimulator = spicecompat::simQucsator;
        QucsSettings.Qucsator = slow;
        const QString file = path("bridge.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/qucsator/General Electronics/bridge.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        Schematic* sch = app->currentSchematic();
        QVERIFY(sch != nullptr);
        QPointer<Schematic> kept(sch);
        app->slotSimulate();
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;
        QVERIFY(registry().job(id)->name.contains("Qucsator"));
        QTRY_VERIFY_WITH_TIMEOUT(runs()->isBusy(sch), 10000);
        answerWith("keepRunning");
        closeTabOf(sch);
        QCOMPARE(answered, QStringLiteral("keepRunning "));
        QVERIFY(kept && runs()->isParked(sch));
        QVERIFY(!isOver(registry().job(id)->status));
        QVERIFY(registry().stop(id));
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(id)->status, Status::Stopped, 30000);
        QVERIFY(kept && runs()->isParked(sch));
        // (Its window, the Qucsator's own, closed.)
        for (QDialog* d : app->findChildren<QDialog*>())
            if (d->inherits("SimMessage")) d->close();
    }

    // Qucsator's window, its run over: "Goto display page" goes to the
    // schematic's data display. The connect by name asked for a slot
    // taking QString& - slotChangePage takes const QString& -, so it was
    // never made, and the button only closed the window.
    void qucsatorsGotoDisplayPageGoesThere()
    {
        const int simulatorWas = QucsSettings.DefaultSimulator;
        const QString qucsatorWas = QucsSettings.Qucsator;
        const auto back = qScopeGuard([this, simulatorWas, qucsatorWas] {
            QucsSettings.DefaultSimulator = simulatorWas;
            QucsSettings.Qucsator = qucsatorWas;
            for (QDialog* d : app->findChildren<QDialog*>())
                if (d->inherits("SimMessage")) d->close();
        });
        const QString quick = write("quick-qucsator.sh", "#!/bin/sh\nexit 0\n");
        QFile::setPermissions(quick, QFile::permissions(quick) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.DefaultSimulator = spicecompat::simQucsator;
        QucsSettings.Qucsator = quick;
        const QString file = path("bridge.sch");
        QFile::remove(file);
        QFile::remove(path("bridge.dpl"));
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/qucsator/General Electronics/bridge.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        QVERIFY(app->currentSchematic() != nullptr);
        app->slotSimulate();
        // Its window, the run over (the button is enabled then).
        QPointer<QDialog> window;
        QPushButton* go = nullptr;
        const auto over = [&] {
            for (QDialog* d : app->findChildren<QDialog*>()) {
                if (!d->inherits("SimMessage") || !d->isVisible()) continue;
                for (QPushButton* b : d->findChildren<QPushButton*>())
                    if (b->text() == QLatin1String("Goto display page") && b->isEnabled()) {
                        window = d;
                        go = b;
                        return true;
                    }
            }
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(over(), 20000);
        // (Its schematic says not to open the display at the run's end.)
        QCOMPARE(QFileInfo(app->getDoc()->getDocName()).fileName(), QStringLiteral("bridge.sch"));
        QTest::mouseClick(go, Qt::LeftButton);
        QTRY_VERIFY(window.isNull() || !window->isVisible());
        QCOMPARE(QFileInfo(app->getDoc()->getDocName()).fileName(), QStringLiteral("bridge.dpl"));
    }

    // Kill, in the window, ends a simulation outright: the simulator and what
    // it started (a script that runs the simulator, mpirun's ranks, ASCO's
    // simulations), not the first process alone. So does the status bar's
    // question of its version, given up after 3 s.
    void killEndsTheSimulatorAndWhatItStarted()
    {
        const QString simulatorWas = QucsSettings.NgspiceExecutable;
        const auto back = qScopeGuard([simulatorWas] { QucsSettings.NgspiceExecutable = simulatorWas; });
        const QString runPid = path("run.pid"), versionPid = path("version.pid");
        QFile::remove(runPid);
        QFile::remove(versionPid);
        // (Not exec: the shell waits for its child, as a wrapper or mpirun would.)
        const QString slow = write("wrapping-ngspice.sh",
                                   QStringLiteral("#!/bin/sh\n"
                                                  "if [ \"$1\" = --version ]; then out='%1'; else out='%2'; printf '%%17.00%%\\n'; fi\n"
                                                  "sleep 300 &\necho $! > \"$out\"\nwait\n")
                                       .arg(versionPid, runPid)
                                       .toUtf8());
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.NgspiceExecutable = slow;
        const auto pidIn = [](const QString& name) {
            QFile f(name);
            return f.open(QIODevice::ReadOnly) ? pid_t(f.readAll().trimmed().toInt()) : pid_t(0);
        };
        const auto alive = [](pid_t pid) { return pid > 0 && ::kill(pid, 0) == 0; };
        pid_t run = 0, version = 0;
        const auto reap = qScopeGuard([&] {
            for (pid_t pid : {run, version})
                if (alive(pid)) ::kill(pid, SIGKILL);
        });
        const QString file = path("RCL_resonance.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        QVERIFY(app->currentSchematic() != nullptr);
        app->slotSimulate();
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;
        QTRY_VERIFY_WITH_TIMEOUT((run = pidIn(runPid)) > 0, 20000);
        QVERIFY(alive(run));

        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        w->table()->setCurrentCell(w->rowOf(id), ClaudeJobsWindow::Name);
        QVERIFY(w->killButton()->isEnabled());
        QTest::mouseClick(w->killButton(), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(id)->status, Status::Stopped, 30000);
        QVERIFY(!app->simulationConsole()->isRunning());
        // What the simulator started is gone too (reaped: no longer there).
        QTRY_VERIFY_WITH_TIMEOUT(!alive(run), 10000);

        // The version asked of the same program: given up, and its child gone.
        QTRY_VERIFY_WITH_TIMEOUT((version = pidIn(versionPid)) > 0, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(!alive(version), 20000);
    }

    // Qucsator's run (its own window, SimMessage) likewise: Kill ends the
    // simulator and what it started (ASCO's simulations).
    void killEndsQucsatorAndWhatItStarted()
    {
        const int simulatorWas = QucsSettings.DefaultSimulator;
        const QString qucsatorWas = QucsSettings.Qucsator;
        const auto back = qScopeGuard([simulatorWas, qucsatorWas] {
            QucsSettings.DefaultSimulator = simulatorWas;
            QucsSettings.Qucsator = qucsatorWas;
        });
        const QString runPid = path("qucsator-run.pid");
        QFile::remove(runPid);
        // (The status bar asks the same program its version, with -v: that
        // one's child is the other test's.)
        const QString slow = write("wrapping-qucsator.sh",
                                   QStringLiteral("#!/bin/sh\n[ \"$1\" = -v ] && exit 0\nsleep 300 &\necho $! > '%1'\nwait\n")
                                       .arg(runPid)
                                       .toUtf8());
        QFile::setPermissions(slow, QFile::permissions(slow) | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        QucsSettings.DefaultSimulator = spicecompat::simQucsator;
        QucsSettings.Qucsator = slow;
        pid_t run = 0;
        const auto alive = [](pid_t pid) { return pid > 0 && ::kill(pid, 0) == 0; };
        const auto reap = qScopeGuard([&] {
            if (alive(run)) ::kill(run, SIGKILL);
            for (QDialog* d : app->findChildren<QDialog*>())
                if (d->inherits("SimMessage")) d->close();
        });
        const QString file = path("bridge.sch");
        QFile::remove(file);
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/qucsator/General Electronics/bridge.sch"), file));
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(app->gotoPage(file));
        app->slotSimulate();
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(file).has_value(), 10000);
        const QString id = userJobOf(file)->id;
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            QFile f(runPid);
            return f.open(QIODevice::ReadOnly) && (run = pid_t(f.readAll().trimmed().toInt())) > 0;
        }(), 20000);
        QVERIFY(alive(run));
        // Its group is one of those a terminal's signal kills (once its start
        // is handled: the stand-in may write its pid before that).
        QTRY_VERIFY_WITH_TIMEOUT(misc::ownProcessGroups().contains(qint64(::getpgid(run))), 10000);
        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        w->table()->setCurrentCell(w->rowOf(id), ClaudeJobsWindow::Name);
        QTest::mouseClick(w->killButton(), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(registry().job(id)->status, Status::Stopped, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(!alive(run), 10000);
    }

    // What a terminal's Ctrl+C, hangup or SIGTERM does before Qucs-S ends
    // (its handler is not installed where QtTest's own is): every group
    // running killed, and a group forgotten once its process ends.
    void theGroupsAreKilledAtTheEnd()
    {
        const QString childPid = path("group-child.pid");
        QFile::remove(childPid);
        QProcess p;
        misc::ownProcessGroup(&p);
        p.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 300 & echo $! > '%1'; wait").arg(childPid)});
        QVERIFY(p.waitForStarted(10000));
        const qint64 leader = p.processId();
        QVERIFY(misc::ownProcessGroups().contains(leader));
        pid_t child = 0;
        QTRY_VERIFY_WITH_TIMEOUT([&] {
            QFile f(childPid);
            return f.open(QIODevice::ReadOnly) && (child = pid_t(f.readAll().trimmed().toInt())) > 0;
        }(), 10000);
        const auto reap = qScopeGuard([child] {
            if (::kill(child, 0) == 0) ::kill(child, SIGKILL);
        });
        misc::killOwnProcessGroups();
        QVERIFY(p.waitForFinished(10000));
        QTRY_VERIFY_WITH_TIMEOUT(::kill(child, 0) != 0, 10000);
        QVERIFY(!misc::ownProcessGroups().contains(leader));

        // One that ends of itself, as most do: forgotten too.
        QProcess quick;
        misc::ownProcessGroup(&quick);
        quick.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 1")});
        QVERIFY(quick.waitForStarted(10000));
        const qint64 quickLeader = quick.processId();
        QVERIFY(misc::ownProcessGroups().contains(quickLeader));
        QVERIFY(quick.waitForFinished(10000));
        QCOMPARE(quick.exitStatus(), QProcess::NormalExit);
        QCOMPARE(quick.exitCode(), 0);
        QVERIFY(!misc::ownProcessGroups().contains(quickLeader));
    }

    // Run alone, in a copy of this program with no crash handler of QtTest's
    // (aSignalKillsTheGroups): a group with a child, its pid written and the
    // group known; then waits for the signal.
    void aGroupForTheSignal()
    {
        const QString out = qEnvironmentVariable("QUCS_GROUP_SIGNAL");
        if (out.isEmpty()) QSKIP("run by aSignalKillsTheGroups");
        QProcess p;
        misc::ownProcessGroup(&p);
        p.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("sleep 300 & echo $! > '%1'; wait").arg(out)});
        QVERIFY(p.waitForStarted(10000));
        // Ready: its group known, and its child's pid written (the shell may
        // not have run that yet).
        QVERIFY(misc::ownProcessGroups().contains(p.processId()));
        QTRY_VERIFY_WITH_TIMEOUT([&out] {
            QFile f(out);
            return f.open(QIODevice::ReadOnly) && f.readAll().trimmed().toInt() > 0;
        }(), 20000);
        QFile ready(out + ".ready");
        QVERIFY(ready.open(QIODevice::WriteOnly));
        ready.close();
        QTest::qWait(60000);
        QFAIL("no signal came");
    }

    // A terminal's Ctrl+C (SIGINT), its hangup, a SIGTERM: Qucs-S ends of it
    // as before, and the groups it started go with it. A signal it was
    // started with ignored - nohup's SIGHUP - stays ignored: it and its
    // groups keep running, and a SIGTERM still ends them all.
    void aSignalKillsTheGroups_data()
    {
        QTest::addColumn<int>("sig");
        QTest::addColumn<bool>("ignored");
        QTest::newRow("SIGINT") << int(SIGINT) << false;
        QTest::newRow("SIGTERM") << int(SIGTERM) << false;
        QTest::newRow("SIGHUP") << int(SIGHUP) << false;
        QTest::newRow("SIGHUP ignored") << int(SIGHUP) << true;
    }
    void aSignalKillsTheGroups()
    {
        QFETCH(int, sig);
        QFETCH(bool, ignored);
        const QString childPid = path(QStringLiteral("signal-child-%1%2.pid").arg(sig).arg(ignored ? QStringLiteral("-ignored") : QString()));
        QFile::remove(childPid);
        QFile::remove(childPid + ".ready");
        QProcess self;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QUCS_GROUP_SIGNAL"), childPid);
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        // (Its temporary folder, which it does not live to remove, in ours.)
        QDir().mkpath(path("helper-tmp"));
        env.insert(QStringLiteral("TMPDIR"), path("helper-tmp"));
        self.setProcessEnvironment(env);
        self.setStandardInputFile(QProcess::nullDevice());
        self.setStandardOutputFile(QProcess::nullDevice());
        // The signal at its default, as from a terminal. Started in the
        // background, or by nohup, this program may have SIGINT or SIGHUP
        // ignored, which the helper would keep through exec - and Qucs-S
        // leaves an ignored signal ignored, so it would never end of it.
        // (Or ignored, as by nohup, and SIGTERM at its default to end it.)
        self.setChildProcessModifier([sig, ignored] {
            ::signal(sig, ignored ? SIG_IGN : SIG_DFL);
            ::signal(SIGTERM, SIG_DFL);
        });
        self.start(QCoreApplication::applicationFilePath(), {QStringLiteral("-nocrashhandler"), QStringLiteral("aGroupForTheSignal")});
        QVERIFY(self.waitForStarted(10000));
        const auto end = qScopeGuard([&self] {
            if (self.state() != QProcess::NotRunning) {
                self.kill();
                self.waitForFinished(10000);
            }
        });
        pid_t child = 0;
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(childPid + ".ready"), 60000);
        QFile f(childPid);
        QVERIFY(f.open(QIODevice::ReadOnly));
        child = pid_t(f.readAll().trimmed().toInt());
        QVERIFY(child > 0);
        // (Its whole group, should it be left: never ours.)
        const auto reap = qScopeGuard([child] {
            if (const pid_t group = ::getpgid(child); group > 1 && group != ::getpgrp()) ::kill(-group, SIGKILL);
        });
        QCOMPARE(::kill(child, 0), 0);
        QCOMPARE(::kill(pid_t(self.processId()), sig), 0);
        if (ignored) {
            // Nothing done: still running, and its group's child too.
            QVERIFY(!self.waitForFinished(3000));
            QCOMPARE(::kill(child, 0), 0);
            sig = SIGTERM;
            QCOMPARE(::kill(pid_t(self.processId()), sig), 0);
        }
        QVERIFY(self.waitForFinished(20000));
        // Ended by the signal, as it would have been.
        QCOMPARE(self.exitStatus(), QProcess::CrashExit);
        QCOMPARE(self.exitCode(), sig);
        QTRY_VERIFY_WITH_TIMEOUT(::kill(child, 0) != 0, 10000);
    }
#endif

    // Claude's run is that tool's job, listed once, with its document; the
    // user closing its tab keeps it running - not lost - and it can be shown.
    // The tools tell the user's runs apart.
    void claudesRunIsListedOnce()
    {
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const QString file = longTransient("claudes.qfem");
        QVERIFY(openModel(file) != nullptr);
        auto* doc = qobject_cast<MultiphysicsDoc*>(app->DocumentTab->currentWidget());
        QPointer<MultiphysicsDoc> kept(doc);
        std::optional<QJsonObject> answer;
        control->callToolFor(7, "fem_solve", {{"path", file}, {"timeout", 600}}, [&answer](const QJsonObject& r) { answer = r; });
        QTRY_VERIFY_WITH_TIMEOUT(doc->isBusy(), 10000);
        runs()->pollNow();
        QTRY_VERIFY_WITH_TIMEOUT(registry().count() == 1 && !registry().jobs().first().document.isEmpty(), 10000);
        const Job job = registry().jobs().first();
        QCOMPARE(job.source, QStringLiteral("qucs-s"));
        QCOMPARE(startedBy(job), QStringLiteral("claude"));
        QVERIFY(QFileInfo(job.document) == QFileInfo(file));
        QVERIFY(!userJobOf(file).has_value());

        // The tools: started_by, document; the user's alone, Claude's alone.
        std::optional<QJsonObject> listed;
        control->callToolFor(8, "list_background_jobs", {}, [&listed](const QJsonObject& r) { listed = r; });
        QTRY_VERIFY(listed.has_value());
        const QJsonObject all = QJsonDocument::fromJson(listed->value("content").toArray().first().toObject().value("text").toString().toUtf8()).object();
        QCOMPARE(all.value("jobs").toArray().size(), 1);
        QCOMPARE(all.value("jobs").toArray().first().toObject().value("started_by").toString(), QStringLiteral("claude"));
        QVERIFY(all.value("jobs").toArray().first().toObject().value("document").toString().endsWith("claudes.qfem"));
        listed.reset();
        control->callToolFor(8, "list_background_jobs", {{"started_by", "user"}}, [&listed](const QJsonObject& r) { listed = r; });
        QTRY_VERIFY(listed.has_value());
        QCOMPARE(QJsonDocument::fromJson(listed->value("content").toArray().first().toObject().value("text").toString().toUtf8())
                     .object().value("jobs").toArray().size(), 0);
        listed.reset();
        control->callToolFor(8, "list_background_jobs", {{"started_by", "someone"}}, [&listed](const QJsonObject& r) { listed = r; });
        QTRY_VERIFY(listed.has_value());
        QVERIFY(listed->value("isError").toBool());

        // Closed by the user: kept running, Claude's job going on (not lost).
        answerWith("keepRunning");
        closeTabOf(doc);
        QVERIFY(kept && runs()->isParked(doc) && doc->isBusy());
        QTest::qWait(600);   // (several readings of the documents and of the calls)
        QVERIFY(!isOver(registry().job(job.id)->status));
        QCOMPARE(registry().count(), 1);
        // A tool asked of it while it has no tab: told where it is.
        std::optional<QJsonObject> state;
        control->callToolFor(8, "fem_describe", {{"path", file}}, [&state](const QJsonObject& r) { state = r; });
        QTRY_VERIFY(state.has_value());
        if (state->value("isError").toBool())
            QVERIFY2(QJsonDocument(*state).toJson().contains("open_document brings"), QJsonDocument(*state).toJson().constData());
        // Show brings it back; then Claude's stop by its job.
        QVERIFY(app->showJobDocument(*registry().job(job.id)));
        QCOMPARE(app->DocumentTab->currentWidget(), static_cast<QWidget*>(doc));
        QVERIFY(registry().stop(job.id));
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 60000);
        QCOMPARE(registry().job(job.id)->status, Status::Stopped);

        // show_background_jobs with a filter.
        std::optional<QJsonObject> shown;
        control->callToolFor(8, "show_background_jobs", {{"filter", "user"}}, [&shown](const QJsonObject& r) { shown = r; });
        QTRY_VERIFY(shown.has_value());
        QVERIFY(!shown->value("isError").toBool());
        QCOMPARE(ClaudeJobsWindow::existing()->filter()->currentData().toInt(), int(ClaudeJobsWindow::Yours));
        shown.reset();
        control->callToolFor(8, "show_background_jobs", {{"filter", "some"}}, [&shown](const QJsonObject& r) { shown = r; });
        QTRY_VERIFY(shown.has_value());
        QVERIFY(shown->value("isError").toBool());
    }

    // A tool of Claude's closing a running tab: nobody to ask; it closes, its
    // run stopped, as before.
    void aToolClosingARunningTabStopsIt()
    {
        QucsControl* control = app->findChild<QucsControl*>();
        const QString file = longTransient("toolclosed.qfem");
        MultiphysicsDoc* doc = openModel(file);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        QVERIFY(doc->isBusy());
        std::optional<QJsonObject> closed;
        control->callToolFor(7, "close_document", {{"path", file}}, [&closed](const QJsonObject& r) { closed = r; });
        QTRY_VERIFY(closed.has_value());
        QVERIFY2(!closed->value("isError").toBool(), QJsonDocument(*closed).toJson().constData());
        QVERIFY(answered.isEmpty());
        QVERIFY(!runs()->isParked(doc));
        QTRY_VERIFY_WITH_TIMEOUT(kept.isNull(), 60000);
    }

    // Quit with runs going: asked; Cancel stays, everything as it was. Stop
    // Them and Quit: a held one with changes back in a tab for the save
    // question; every held one let go, its run stopped.
    void quitWithRunsGoing()
    {
        const QString file = longTransient("quit.qfem");
        MultiphysicsDoc* doc = openModel(file);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        const QString other = longTransient("quit_changed.qfem");
        MultiphysicsDoc* changed = openModel(other);
        QPointer<MultiphysicsDoc> held(changed);
        changed->setDocChanged(true);
        changed->compute();
        answerWith("keepRunning");
        QVERIFY(app->closeAllFiles());
        QVERIFY(runs()->isParked(doc) && runs()->isParked(changed));

        // The window closed (as Cmd-Q does): asked, cancelled - nothing changes.
        answerWith("cancelQuit");
        QCloseEvent close;
        QApplication::sendEvent(app, &close);
        QVERIFY(!close.isAccepted());
        QCOMPARE(answered, QStringLiteral("keepRunning cancelQuit "));
        QVERIFY2(asked.contains("quit.qfem") && asked.contains("quit_changed.qfem"), qPrintable(asked));
        QVERIFY(!runs()->quitting());
        QVERIFY(kept && held && runs()->isParked(doc) && runs()->isParked(changed));
        QVERIFY(doc->isBusy());

        // Stop Them and Quit (the steps of the window's close, after its
        // question): the changed one back in a tab, asked about there; the
        // rest let go, stopped.
        answerWith("stopAndQuit");
        QVERIFY(app->confirmQuitWithRuns());
        QVERIFY(runs()->quitting());
        QVERIFY(held && !runs()->isParked(changed) && tabIndexOf(changed) >= 0);
        QVERIFY(runs()->isParked(doc));
        changed->setDocChanged(false);   // (as Don't Save in the save question)
        QVERIFY(app->closeAllFiles());   // (no question of keeping it running: quitting)
        QCOMPARE(answered, QStringLiteral("keepRunning cancelQuit stopAndQuit "));
        app->quitEnded(true);
        QTRY_VERIFY_WITH_TIMEOUT(kept.isNull() && held.isNull(), 60000);
        QCOMPARE(runs()->parked().size(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(([this] {
            for (const Job& job : registry().jobs())
                if (!isOver(job.status)) return false;
            return true;
        }()), 10000);
        runs()->setQuitting(false);
        // Nothing running: no question.
        answered.clear();
        QVERIFY(app->confirmQuitWithRuns());
        QVERIFY(answered.isEmpty());
        runs()->setQuitting(false);
    }

    // While a call of Claude's waits for a solve, what the user does asks as it
    // does when no tool is called: a tab closed with its run going, changes not
    // saved, a file written over, Quit. (They were answered for the user: the
    // run stopped, the file written over, Qucs-S quit.) With no window, there
    // is no one to ask.
    void aWaitingCallLeavesTheUserTheirQuestions_data()
    {
        QTest::addColumn<QString>("within");
        QTest::addColumn<QString>("tool");
        QTest::addColumn<bool>("headless");
        for (const char* tool : {"rf25_solve", "rf25_sweep"}) {
            QTest::addRow("%s", tool) << QString() << QString(tool) << false;
            QTest::addRow("%s in a script", tool) << QStringLiteral("run_script") << QString(tool) << false;
            QTest::addRow("%s, no window", tool) << QString() << QString(tool) << true;
        }
        QTest::newRow("fem_solve in a script") << QStringLiteral("run_script") << QStringLiteral("fem_solve") << false;
        QTest::newRow("fem_solve in a script, no window") << QStringLiteral("run_script") << QStringLiteral("fem_solve") << true;
    }
    void aWaitingCallLeavesTheUserTheirQuestions()
    {
        QFETCH(QString, within);
        QFETCH(QString, tool);
        QFETCH(bool, headless);
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        // Another model of the user's, solving.
        MultiphysicsDoc* other = openModel(longTransient("others.qfem"));
        QVERIFY(other != nullptr);
        const QPointer<MultiphysicsDoc> others(other);
        other->compute();
        // One changed, and changed on disk since.
        const QString changedFile = longTransient("changed.qfem");
        MultiphysicsDoc* changed = openModel(changedFile);
        QVERIFY(changed != nullptr);
        const QPointer<MultiphysicsDoc> changes(changed);
        // The one Claude's call works on.
        QString file;
        RF25Doc* rf = nullptr;
        if (tool == QLatin1String("fem_solve")) {
            file = longTransient("claudes.qfem");
            QVERIFY(openModel(file) != nullptr);
        } else {
            rf = openAnalysed("claudes.qrf25");
            QVERIFY(rf != nullptr);
            file = rf->getDocName();
            if (tool == QLatin1String("rf25_solve")) rf->holdSolves(true);
        }
        QucsDoc* model = app->findDoc(file);
        QVERIFY(model != nullptr);

        control->setHeadless(headless);
        const auto unset = qScopeGuard([&] {
            control->setHeadless(false);
            runs()->setQuitting(false);
        });
        // Each question as it comes, its Cancel the answer.
        QStringList questions;
        QTimer user;
        user.setInterval(20);
        connect(&user, &QTimer::timeout, this, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr || !box->isVisible() || headless) return;
            questions << (box->objectName().isEmpty() ? box->text().section(QLatin1Char('\n'), 0, 0) : box->objectName());
            box->button(QMessageBox::Cancel)->click();
        });
        user.start();

        bool done = false, quits = true, saved = true, othersGoes = false, claudesGoes = false, changesKept = false;
        int looks = 0;
        std::optional<QJsonObject> answer;
        const auto [outer, arguments] = asWithin(within, tool, {{"path", file}, {"timeout", 300}});
        claude(outer, arguments, &answer, [&] {
            if (done || !runs()->isBusy(model) || ++looks < 10) return;
            done = true;
            closeTabOf(app->documentWidget(other));
            othersGoes = others && others->isBusy();
            closeTabOf(app->documentWidget(model));
            claudesGoes = app->findDoc(file) != nullptr && runs()->isBusy(model);
            if (!headless) quits = app->confirmQuitWithRuns();
            changed->setDocChanged(true);
            closeTabOf(app->documentWidget(changed));
            changesKept = !changes.isNull();
            if (!changesKept) return;
            QFile disk(changedFile);
            if (disk.open(QIODevice::ReadWrite)) disk.setFileTime(QDateTime::currentDateTime().addSecs(60), QFileDevice::FileModificationTime);
            disk.close();
            app->showDocument(changed);
            saved = app->saveFile(changed);
            if (claudesGoes) runs()->stop(model);
        });
        user.stop();
        if (rf != nullptr && app->findDoc(file) == rf) rf->holdSolves(false);
        QVERIFY(done);
        QVERIFY(changesKept);   // (with no window: closed by its Cancel)
        if (headless) {
            QVERIFY2(questions.isEmpty(), qPrintable(questions.join(QLatin1Char(' '))));
            QVERIFY(!othersGoes && !claudesGoes);
            QVERIFY(saved);
        } else {
            QCOMPARE(questions, (QStringList{"closeRunningQuestion", "closeRunningQuestion", "quitWithRunsQuestion",
                                             QucsApp::tr("The document contains unsaved changes!\n").trimmed(), "writeOverChanged"}));
            QVERIFY(othersGoes && claudesGoes && !quits && !saved);
            QVERIFY(runs()->stop(other));
        }
        QTRY_VERIFY_WITH_TIMEOUT(going() == 0, 60000);
        QVERIFY(!misc::ErrorCapture::active());
    }

    // So too while a call waits for the user's own answer to a card.
    void aCardWaitedForIsTheUsers()
    {
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const QString there = write("there.qfem", "there");
        MultiphysicsDoc* doc = openModel(longTransient("card.qfem"));
        QVERIFY(doc != nullptr);
        int asked = 0, kept = 0;   // (the cards; those during which errors were the call's)
        control->setAsker(7, [&](const QString&, const QJsonObject&, std::function<void(const QJsonObject&)> answer) {
            QTimer::singleShot(100, this, [&, answer] {
                ++asked;
                if (misc::ErrorCapture::active()) ++kept;
                answer(QJsonObject{{"action", "decline"}});
            });
        });
        const auto none = qScopeGuard([&] { control->setAsker(7, {}); });
        std::optional<QJsonObject> answer;
        claude("save_document", {{"path", doc->getDocName()}, {"as", there}}, &answer);
        QVERIFY(answer->value("isError").toBool());
        QCOMPARE(asked, 1);
        QCOMPARE(kept, 0);
    }

    // A box that a call itself raises is still closed, not left for the user, and
    // said in its answer: one of a script's calls too.
    void aBoxOfACallWithinAScriptIsAnswered()
    {
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const QString file = longTransient("boxed.qfem");
        int raised = 0;
        const auto link = connect(app->DocumentTab, &QTabWidget::currentChanged, this, [&raised] {
            if (raised++ == 0) QMessageBox::information(nullptr, QStringLiteral("Raised"), QStringLiteral("raised within the call"));
        });
        const auto off = qScopeGuard([&] { disconnect(link); });
        QTimer late;   // (left open: closed here, and the test fails)
        bool leftOpen = false;
        late.setInterval(5000);
        connect(&late, &QTimer::timeout, this, [&] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                leftOpen = true;
                box->reject();
            }
        });
        late.start();
        const auto [outer, arguments] = asWithin(QStringLiteral("run_script"), QStringLiteral("open_document"), {{"path", file}});
        std::optional<QJsonObject> answer;
        QJsonObject said = arguments;
        said.insert("script", QStringLiteral("return ") + arguments.value("script").toString());
        claude(outer, said, &answer);
        QCOMPARE(raised > 0, true);
        QVERIFY(!leftOpen);
        QVERIFY2(QJsonDocument(*answer).toJson().contains("raised within the call"), QJsonDocument(*answer).toJson().left(600).constData());
    }

    // Headless (--mcp-server, whose client has gone: its quit closes the
    // window), quitting with runs going asks no one: they are stopped, a held
    // one with changes left as it was saved - not back in a tab for a save
    // question -, every held one let go. Asked, the question waited for an
    // answer from no one for ever.
    void aHeadlessQuitWithRunsAsksNoOne()
    {
        const QString file = longTransient("headless.qfem");
        MultiphysicsDoc* doc = openModel(file);
        QPointer<MultiphysicsDoc> kept(doc);
        doc->compute();
        const QString other = longTransient("headless_changed.qfem");
        MultiphysicsDoc* changed = openModel(other);
        QPointer<MultiphysicsDoc> held(changed);
        changed->setDocChanged(true);
        changed->compute();
        answerWith("keepRunning");
        QVERIFY(app->closeAllFiles());
        QVERIFY(runs()->isParked(doc) && runs()->isParked(changed));
        answered.clear();
        QucsControl* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        control->setHeadless(true);
        const auto unset = qScopeGuard([control] { control->setHeadless(false); });
        QVERIFY(app->confirmQuitWithRuns());
        QVERIFY2(answered.isEmpty(), qPrintable(answered));
        QVERIFY(runs()->quitting());
        QVERIFY(held && runs()->isParked(changed) && tabIndexOf(changed) < 0);
        QVERIFY(app->closeAllFiles());
        app->quitEnded(true);
        QTRY_VERIFY_WITH_TIMEOUT(kept.isNull() && held.isNull(), 60000);
        QCOMPARE(runs()->parked().size(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(([this] {
            for (const Job& job : registry().jobs())
                if (!isOver(job.status)) return false;
            return true;
        }()), 10000);
        runs()->setQuitting(false);
    }

    // Opt in (QUCS_RUNS_PICTURES=<folder>): the window, the toolbar and the
    // status bar's count, and the Close question, with real runs, light and dark.
    void pictures()
    {
        const QString folder = qEnvironmentVariable("QUCS_RUNS_PICTURES");
        if (folder.isEmpty()) QSKIP("QUCS_RUNS_PICTURES names a folder for the pictures");
        QDir().mkpath(folder);
        const QString closedFile = longTransient("heater_transient.qfem");
        const QString openFile = longTransient("bent_beam.qfem");
        MultiphysicsDoc* closedDoc = openModel(closedFile);
        MultiphysicsDoc* openDoc = openModel(openFile);
        QVERIFY(closedDoc != nullptr && openDoc != nullptr);
        openDoc->compute();
        closedDoc->compute();
        QTRY_VERIFY_WITH_TIMEOUT(userJobOf(closedFile).has_value() && userJobOf(openFile).has_value(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(registry().job(userJobOf(closedFile)->id)->percent >= 0, 60000);
        // The question, as it shows.
        app->showDocument(closedDoc);
        auto* timer = new QTimer(this);
        timer->setInterval(50);
        connect(timer, &QTimer::timeout, this, [timer, folder] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr || !box->isVisible()) return;
            timer->stop();
            timer->deleteLater();
            QTest::qWait(400);
            box->grab().save(QDir(folder).filePath("close-question.png"));
            box->findChild<QPushButton*>("keepRunning")->click();
        });
        timer->start();
        closeTabOf(closedDoc);
        QVERIFY(runs()->isParked(closedDoc));
        // Made-up rows beside the real ones: one of Claude's, one ended.
        Job claudes;
        claudes.source = "qucs-s";
        claudes.kind = "simulation";
        claudes.name = "simulate: amp.sch";
        claudes.conversation = "The amplifier";
        claudes.document = path("amp.sch");
        claudes.status = Status::Running;
        claudes.percent = 63;
        claudes.canStop = true;
        registry().add(claudes, [] { return true; });
        Job ended;
        ended.source = "user";
        ended.kind = "simulation";
        ended.name = "filter.sch: simulation (ngspice)";
        ended.document = path("filter.sch");
        ended.status = Status::Finished;
        ended.percent = 100;
        registry().add(ended);
        QTest::qWait(1000);
        app->showRunningJobs();
        ClaudeJobsWindow* w = ClaudeJobsWindow::existing();
        w->table()->selectRow(w->rowOf(userJobOf(closedFile)->id));
        QVERIFY(QTest::qWaitForWindowExposed(w));
        for (const Qt::ColorScheme scheme : {Qt::ColorScheme::Light, Qt::ColorScheme::Dark}) {
            QGuiApplication::styleHints()->setColorScheme(scheme);
            QTest::qWait(1200);
            const QString dark = scheme == Qt::ColorScheme::Dark ? "-dark" : "-light";
            QVERIFY(w->grab().save(QDir(folder).filePath("jobs" + dark + ".png")));
            // (The main window in the dark only: switched under it here, a light
            // capture keeps the dark tool bars of the look it began in.)
            if (scheme == Qt::ColorScheme::Dark) QVERIFY(app->grab().save(QDir(folder).filePath("main-window" + dark + ".png")));
            emit app->recentlyClosedMenu->aboutToShow();
            qInfo("%s (%s)", qPrintable(folder), qPrintable(QGuiApplication::platformName()));
        }
        QGuiApplication::styleHints()->unsetColorScheme();
    }

    // Finished documents held for their results: at most kIdleParkedMost,
    // the oldest let go first; a running one never.
    void heldDocumentsHaveALimit()
    {
        QList<QPointer<MultiphysicsDoc>> docs;
        for (int i = 0; i < qucs_s::runs::Tracker::kIdleParkedMost + 2; ++i) {
            MultiphysicsDoc* doc = openModel(longTransient(QStringLiteral("idle%1.qfem").arg(i)));
            QVERIFY(doc != nullptr);
            docs << doc;
            // (Held as a closed running tab is: kept without its tab.)
            const int index = app->DocumentTab->indexOf(doc);
            app->DocumentTab->removeTab(index);
            runs()->park(doc);
        }
        runs()->pollNow();
        QCOMPARE(int(runs()->parked().size()), qucs_s::runs::Tracker::kIdleParkedMost);
        QVERIFY(docs.at(0).isNull() && docs.at(1).isNull());
        QVERIFY(!docs.last().isNull());
    }
};

QTEST_MAIN(TestRunningJobs)
#include "test_running_jobs.moc"
