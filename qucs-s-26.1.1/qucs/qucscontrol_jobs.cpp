/*
 * qucscontrol_jobs.cpp - the Qucs-S tools' calls as jobs (claudejobs.h): the
 *                        long ones listed as they begin, any other past a
 *                        moment; how far each has got, from what is doing the
 *                        work; and the tools that tell of them.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "qucscontrol.h"
#include "qucscontrol_p.h"

#include "claudejobs.h"
#include "claudejobswindow.h"
#include "dialogs/simmessage.h"
#include "multiphysics3ddoc.h"
#include "multiphysicsdoc.h"
#include "qucs.h"
#include "rf25doc.h"
#include "simulationconsole.h"
#include "simulationruns.h"

#include <QComboBox>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QProgressBar>
#include <QTableWidget>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <memory>

using namespace qucs_s::control;
namespace jobs = qucs_s::claude::jobs;

namespace {

// An RF 2.5D model's Parametric Sweep or Optimization run. (Not its result
// read, its Touchstone files written or its optimum applied.)
bool runsAnalysis(const QString& tool, const QJsonObject& arguments)
{
    return (tool == QLatin1String("rf25_sweep") || tool == QLatin1String("rf25_optimize"))
           && arguments.value(QLatin1String("action")).toString(QStringLiteral("run")) == QLatin1String("run");
}

// Listed as they begin: each is what a job is, whatever it takes.
QString kindOfTool(const QString& tool, const QJsonObject& arguments)
{
    if (runsAnalysis(tool, arguments)) return tool == QLatin1String("rf25_sweep") ? QStringLiteral("sweep") : QStringLiteral("optimization");
    if (tool == QLatin1String("simulate")) return QStringLiteral("simulation");
    if (tool == QLatin1String("fem_solve") || tool == QLatin1String("fem_converge") || tool == QLatin1String("rf25_solve")
        || tool == QLatin1String("rf25_converge") || tool == QLatin1String("rf25_inductance"))
        return QStringLiteral("solve");
    if (tool == QLatin1String("fem_build")) return QStringLiteral("build");
    // (Not its result read, or its optimum applied.)
    if (tool == QLatin1String("fem_optimize") && arguments.value(QLatin1String("action")).toString(QStringLiteral("run")).trimmed() == QLatin1String("run"))
        return QStringLiteral("optimization");
    if (tool == QLatin1String("tune")) return QStringLiteral("tune");
    return {};
}

// The stops asked of what \a doc runs (a solve, a build), counted.
quint64 stopsOf(QucsDoc* doc)
{
    if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) return model->stops();
    if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) return model3->stops();
    if (auto* rf = dynamic_cast<RF25Doc*>(doc)) return rf->stops();
    return 0;
}

// Whether \a doc, a multiphysics model, works on \a work or has it waiting its
// turn; and the number of what it works on now (0: none, or no such model).
bool worksOn(QucsDoc* doc, quint64 work)
{
    if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) return model->worksOn(work);
    if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) return model3->worksOn(work);
    return false;
}

quint64 workOf(QucsDoc* doc)
{
    if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) return model->workNumber();
    if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) return model3->workNumber();
    return 0;
}

bool isMultiphysics(QucsDoc* doc)
{
    return dynamic_cast<MultiphysicsDoc*>(doc) != nullptr || dynamic_cast<Multiphysics3DDoc*>(doc) != nullptr;
}

// Any other tool's call is listed once it has taken this long: a batch of
// edits, a script of a moment, are not jobs.
constexpr int kListedPast = 2000;   // ms
int listedPast = kListedPast;        // (as tests set it: QucsControl::setListedPast())
constexpr int kPollEvery = 250;     // ms

// (They say which run of a model they begin: a run is theirs by its number
// alone, whatever else goes on in that model while they are under way.)
bool isListedAtOnce(const QString& tool, const QJsonObject& arguments)
{
    return !kindOfTool(tool, arguments).isEmpty();
}

// Those that tell of jobs, and a wait: nothing runs in them. (A wait the user
// sends to the background is listed then.)
bool isNeverAJob(const QString& tool)
{
    return tool == QLatin1String("list_background_jobs") || tool == QLatin1String("get_background_job")
           || tool == QLatin1String("show_background_jobs");
}

// A batch's job, and a script's, is that of the calls in it.
bool holdsCalls(const QString& tool)
{
    return tool == QLatin1String("batch") || tool == QLatin1String("run_script");
}

// The stops: they work on a document whose run is another's.
bool isAStop(const QString& tool)
{
    return tool == QLatin1String("fem_stop") || tool == QLatin1String("rf25_stop") || tool == QLatin1String("stop_simulation");
}

// Those that may take long and begin no run of a document: one begun meanwhile
// is the user's, be it of the tab in front, which such a call is taken to be of
// where it names none.
bool beginsNoRun(const QString& tool)
{
    return tool == QLatin1String("wait_for") || tool == QLatin1String("console") || tool == QLatin1String("build_verilog_a")
           || isAStop(tool) || tool.startsWith(QLatin1String("git_"));
}

// Those that act as the user does, and may begin any run without a word of it.
bool actsAsTheUser(const QString& tool)
{
    return tool == QLatin1String("trigger_action") || tool == QLatin1String("send_input") || tool == QLatin1String("set_ui")
           || tool == QLatin1String("context_menu") || tool == QLatin1String("set_dialog");
}

QString whyNoPercentOf(const QString& tool)
{
    if (tool == QLatin1String("simulate"))
        return QCoreApplication::translate("QucsControl", "The simulator has said no percentage yet: this run may have none to say (a DC operating point, a build of ngspice that prints none).");
    if (tool == QLatin1String("fem_solve") || tool == QLatin1String("fem_build") || tool == QLatin1String("fem_converge")
        || tool == QLatin1String("fem_optimize"))
        return QCoreApplication::translate("QucsControl", "The model has not said how far it has got yet.");
    if (tool == QLatin1String("rf25_solve") || tool == QLatin1String("rf25_converge") || tool == QLatin1String("rf25_inductance"))
        return QCoreApplication::translate("QucsControl", "This step cannot be counted: a matrix being filled and factored says nothing until it is done.");
    if (tool == QLatin1String("rf25_sweep"))
        return QCoreApplication::translate("QucsControl", "No point of it is solved yet.");
    if (tool == QLatin1String("rf25_optimize"))
        return QCoreApplication::translate("QucsControl", "Its first solve is not done yet.");
    if (tool == QLatin1String("run_script"))
        return QCoreApplication::translate("QucsControl", "A script may do anything: nothing knows how much of it is left.");
    if (tool == QLatin1String("tune"))
        return QCoreApplication::translate("QucsControl", "It tunes until its targets are met, or its most runs are used: how many it will take is not known.");
    return QCoreApplication::translate("QucsControl", "This tool does not say how far it has got.");
}

// The result's text, and the object it is when it is JSON.
QString textOfResult(const QJsonObject& result)
{
    const QJsonArray content = result.value(QLatin1String("content")).toArray();
    return content.isEmpty() ? QString() : content.at(0).toObject().value(QLatin1String("text")).toString();
}

QJsonObject jsonOfResult(const QJsonObject& result)
{
    return QJsonDocument::fromJson(textOfResult(result).toUtf8()).object();
}

// Whether an answer is of what a run had when it was stopped: a 2D sweep's
// points before (why it stopped said), a convergence check's meshes, an
// optimization's best so far.
bool isCutShort(const QJsonObject& o)
{
    const QJsonValue stopped = o.value(QLatin1String("stopped"));
    const QString status = o.value(QLatin1String("status")).toString();
    return stopped.toBool() || !stopped.toString().isEmpty() || status == QLatin1String("cancelled") || status == QLatin1String("interrupted");
}

// The tool a batch's answer names in \a text, where that is the head of a
// call's answer ("[2] rf25_stop:", "[2] rf25_stop failed:"); empty where it
// is not.
QString toolOfHead(const QString& text)
{
    if (!text.startsWith(QLatin1Char('['))) return {};
    const qsizetype from = text.indexOf(QLatin1String("] "));
    if (from < 2) return {};
    qsizetype to = from + 2;
    while (to < text.size() && (text.at(to).isLetterOrNumber() || text.at(to) == QLatin1Char('_'))) ++to;
    const bool head = to > from + 2 && to < text.size() && (text.at(to) == QLatin1Char(':') || text.at(to) == QLatin1Char(' '));
    return head ? text.mid(from + 2, to - from - 2) : QString();
}

// Whether the last call of a batch, of those \a result holds, was stopped.
// (A stop's "stopped" is of what it stopped: the stop did its work.)
bool lastWasStopped(const QJsonObject& result)
{
    const QJsonArray content = result.value(QLatin1String("content")).toArray();
    const auto textAt = [&content](qsizetype i) { return content.at(i).toObject().value(QLatin1String("text")).toString(); };
    for (qsizetype i = content.size() - 1; i >= 0; --i)
        if (const QJsonObject o = QJsonDocument::fromJson(textAt(i).toUtf8()).object(); !o.isEmpty()) {
            for (qsizetype head = i - 1; head >= 0; --head)
                if (const QString tool = toolOfHead(textAt(head)); !tool.isEmpty()) return !isAStop(tool) && isCutShort(o);
            return isCutShort(o);
        }
    return false;
}

// An RF 2.5D model's sweep or optimization over, job \a id's: as its own
// result says it ended.
void analysisEnded(const QString& id, const RF25Doc::AnalysisEnd& end)
{
    jobs::Registry::instance().update(id, [&end](jobs::Job& job) {
        job.outcome = jobs::oneLine(end.said, 400);
        job.status = end.failed ? jobs::Status::Failed : end.stopped ? jobs::Status::Stopped : jobs::Status::Finished;
        if (job.status == jobs::Status::Finished) {
            job.percent = 100;
            if (job.stopAsked) job.said = QCoreApplication::translate("QucsControl", "It ended by itself before the stop reached it.");
        }
        job.canStop = false;
    });
}

// (\a ofAStop: the answer of a stop, whose "stopped" is what it stopped.)
QString outcomeOf(const QJsonObject& result, bool ofAStop)
{
    const QJsonObject o = jsonOfResult(result);
    if (o.isEmpty()) return jobs::oneLine(textOfResult(result), 400);
    if (o.value(QLatin1String("error")).isString()) return jobs::oneLine(o.value(QLatin1String("error")).toString(), 400);
    const QString note = o.value(QLatin1String("note")).toString();
    // (Said in full: by what alone was a tool's name, or nothing.)
    if (!ofAStop && o.value(QLatin1String("stopped")).toBool()) {
        const QString by = o.value(QLatin1String("stopped by")).toString();
        QString said = by.isEmpty() ? QCoreApplication::translate("QucsControl", "Stopped before it ended.")
                                    : QCoreApplication::translate("QucsControl", "Stopped by %1.").arg(by);
        if (!note.isEmpty()) said += QLatin1Char(' ') + note;
        return jobs::oneLine(said, 400);
    }
    return jobs::oneLine(note, 400);
}

// What the work of a model is at: 0 to 100, or -1 while it has said nothing.
// (Nought is nothing said: a bar at nought for all of a run claims the run
// has done nothing. The rest is as the model's own bar shows it.)
int percentOfFraction(double fraction)
{
    return fraction > 0 ? std::clamp(int(std::floor(100 * fraction)), 0, 100) : -1;
}

} // namespace

struct QucsControl::Jobs {
    struct One {
        quint64 number = 0;
        quint64 caller = 0;
        QString tool;
        QJsonObject arguments;
        QString id;              // the job in the list; empty: not listed (yet)
        QElapsedTimer age;
        bool queued = false;     // waits behind a call that runs alone
        bool answered = false;   // its call is over, and what it began goes on
        int simRun = 0;          // the run it goes on as, by its id
        bool followsDocument = false;   // ... or the document it solves
        quint64 stopsBefore = 0; // the document's stops as its run began
        int analysis = 0;        // the sweep or optimization followed, by RF25Doc::analysesBegun()
        quint64 work = 0;        // a multiphysics model's, by its number (worksOn())
        bool began = false;      // its run begun by it
        bool joins = false;      // waits on a run that is a job already: none of its own
        QPointer<QObject> document;     // what it works on (a model)
        // Of a batch or a script, the call in it under way, or the last one: by
        // it, and not by the tab in front as they began, a run is known as theirs.
        struct Within {
            QString tool;            // empty: none yet
            QJsonObject arguments;
            QPointer<QObject> document;
            int analysis = 0;        // as the above, of that call
            quint64 work = 0;
            bool began = false;
        } within;
        int stepDone = 0, stepOf = 0;   // a batch's calls, a convergence's meshes
    };

    ~Jobs()
    {
        // (Nothing left to say how they end: the control is going.)
        for (const One& one : std::as_const(all))
            if (!one.id.isEmpty())
                jobs::Registry::instance().update(one.id, [](jobs::Job& job) {
                    job.status = jobs::Status::Lost;
                    job.canStop = false;
                });
    }

    QMap<quint64, One> all;   // calls under way, and what goes on after them
    quint64 last = 0;
    QTimer* poll = nullptr;
};

QucsControl::Jobs& QucsControl::jobsOfCalls()
{
    if (!a_jobs) {
        a_jobs = std::make_shared<Jobs>();
        a_jobs->poll = new QTimer(this);
        a_jobs->poll->setInterval(kPollEvery);
        connect(a_jobs->poll, &QTimer::timeout, this, &QucsControl::pollJobs);
    }
    return *a_jobs;
}

quint64 QucsControl::jobBegins(quint64 caller, const QString& tool, const QJsonObject& arguments)
{
    if (isNeverAJob(tool)) return 0;
    // (A run the user began a moment ago is listed first, the user's: this call
    //  may be one that waits on it.)
    if (qucs_s::runs::Tracker* runs = a_app->runTracker(); runs != nullptr && isListedAtOnce(tool, arguments)) runs->pollNow();
    Jobs& jobs = jobsOfCalls();
    Jobs::One one;
    one.number = ++jobs.last;
    one.caller = caller;
    one.tool = tool;
    one.arguments = arguments;
    one.age.start();
    const quint64 number = one.number;
    jobs.all.insert(number, one);
    jobs.all[number].joins = joinsRun(number);
    if ((isListedAtOnce(tool, arguments) || (listedPast == 0 && tool != QLatin1String("wait_for"))) && !jobs.all.value(number).joins) listJob(number);
    if (!jobs.poll->isActive()) jobs.poll->start();
    return number;
}

// Whether call \a number waits on a run that is under way already - a solve, a
// sweep or an optimization asked for again, to wait more, or one the user
// began -: no run of its own.
bool QucsControl::joinsRun(quint64 number)
{
    Jobs& all = jobsOfCalls();
    const auto it = all.all.constFind(number);
    if (it == all.all.constEnd()) return false;
    const bool analysis = runsAnalysis(it->tool, it->arguments);
    const bool builds = it->tool == QLatin1String("fem_build");
    if (!analysis && !builds && it->tool != QLatin1String("fem_solve") && it->tool != QLatin1String("fem_optimize") && it->tool != QLatin1String("rf25_solve") && it->tool != QLatin1String("rf25_converge")
        && it->tool != QLatin1String("rf25_inductance"))
        return false;
    QucsDoc* doc = it->arguments.value(QLatin1String("path")).toString().isEmpty() ? a_app->getDoc() : jobDocument(number);
    if (auto* rf = dynamic_cast<RF25Doc*>(doc)) {
        const QString node = it->arguments.value(QLatin1String("node")).toString().trimmed();
        // (Another node's, or the other kind: refused, one at a time.)
        return analysis ? rf->isAnalysing() && rf->optimizing() == (it->tool == QLatin1String("rf25_optimize"))
                              && (node.isEmpty() || node == rf->analysisRunning())
                        : rf->isSolving();
    }
    if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) return model->isBusy() || (builds ? model->buildAwaited() : model->workAwaited());
    if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) return !model3->idle();
    return false;
}

void QucsControl::jobIsOf(const Running& call, QucsDoc* doc)
{
    if (call.job == 0 || !a_jobs) return;
    const auto it = a_jobs->all.find(call.job);
    if (it == a_jobs->all.end()) return;
    it->document = dynamic_cast<QObject*>(doc);
    if (holdsCalls(it->tool)) it->within.document = it->document;
}

void QucsControl::runBegins(const Running& call, QucsDoc* doc, int analysis)
{
    if (call.job == 0 || !a_jobs) return;
    const auto it = a_jobs->all.find(call.job);
    if (it == a_jobs->all.end()) return;
    jobIsOf(call, doc);
    // (A batch's or a script's job is that of all its calls: the run is of the
    //  one under way.)
    if (holdsCalls(it->tool)) {
        it->within.analysis = analysis;
        it->within.began = true;
        // (As below: a run it waited behind is seen to have ended.)
        runsSeen();
    }
    if (!isListedAtOnce(it->tool, it->arguments)) return;
    it->analysis = analysis;
    it->began = true;
    it->joins = false;
    it->stopsBefore = stopsOf(doc);
    listJob(call.job);
    // (What ran there before is seen to have ended, not taken for this one.)
    runsSeen();
}

void QucsControl::runIs(const Running& call, QucsDoc* doc, quint64 work)
{
    if (call.job == 0 || !a_jobs) return;
    const auto it = a_jobs->all.find(call.job);
    if (it == a_jobs->all.end()) return;
    (holdsCalls(it->tool) ? it->within.work : it->work) = work;
    // (Its caller's still, where it is first listed once this call is over.)
    if (qucs_s::runs::Tracker* runs = a_app->runTracker()) runs->askedBy(dynamic_cast<QObject*>(doc), work, call.caller);
}

void QucsControl::runsSeen()
{
    if (qucs_s::runs::Tracker* runs = a_app->runTracker()) runs->pollNow();
}

// The job's name: the tool, and what it was asked of - for a solve, a sweep or
// a simulation the document it is of, the one in front where it names none.
QString QucsControl::jobName(quint64 number)
{
    const Jobs::One one = jobsOfCalls().all.value(number);
    QString subject = one.tool == QLatin1String("batch")
                          ? tr("%n call(s)", nullptr, int(one.arguments.value(QLatin1String("calls")).toArray().size()))
                          : subjectOf(one.tool, one.arguments);
    if (subject.isEmpty() && isListedAtOnce(one.tool, one.arguments)) {
        // (By its path: it may not be open yet.)
        if (const QString path = one.arguments.value(QLatin1String("path")).toString().trimmed(); !path.isEmpty()) subject = QFileInfo(path).fileName();
        else if (QucsDoc* doc = jobDocument(number)) subject = titleOf(doc);
    }
    return jobs::oneLine(subject.isEmpty() ? one.tool : QStringLiteral("%1: %2").arg(one.tool, subject), 300);
}

void QucsControl::listJob(quint64 number)
{
    Jobs& all = jobsOfCalls();
    const auto it = all.all.find(number);
    if (it == all.all.end() || !it->id.isEmpty()) return;
    jobs::Job job;
    job.source = QStringLiteral("qucs-s");
    job.kind = kindOfTool(it->tool, it->arguments);
    if (job.kind.isEmpty()) {
        job.kind = it->tool == QLatin1String("run_script") ? QStringLiteral("script")
                   : it->tool == QLatin1String("batch")    ? QStringLiteral("batch")
                                                           : QStringLiteral("tool");
    }
    job.name = jobName(number);
    job.detail = QString::fromUtf8(QJsonDocument(it->arguments).toJson(QJsonDocument::Indented)).left(8000);
    job.tool = it->tool;
    job.caller = it->caller;
    job.status = it->queued ? jobs::Status::Queued : jobs::Status::Started;
    if (it->queued) job.queued = QDateTime::currentDateTime();
    job.whyNoPercent = whyNoPercentOf(it->tool);
    job.background = it->arguments.value(QLatin1String("background")).toBool();
    job.whyNoStop = it->tool == QLatin1String("tune")
                        ? tr("Qucs-S has no way to stop tune part way. Simulation > Stop Simulation stops the run it is at, which ends it.")
                        : tr("Qucs-S has no way to stop %1 part way: it ends by itself.").arg(it->tool);
    QPointer<QucsControl> self(this);
    it->id = jobs::Registry::instance().add(job, [self, number] { return self && self->stopJob(number); });
}

void QucsControl::jobQueued(quint64 number)
{
    if (number == 0) return;
    Jobs& jobs = jobsOfCalls();
    const auto it = jobs.all.find(number);
    if (it == jobs.all.end()) return;
    it->queued = true;
    if (it->id.isEmpty()) return;
    qucs_s::claude::jobs::Registry::instance().update(it->id, [](qucs_s::claude::jobs::Job& job) {
        job.status = qucs_s::claude::jobs::Status::Queued;
        job.queued = QDateTime::currentDateTime();
        job.began = {};
    });
}

void QucsControl::jobRuns(quint64 number)
{
    if (number == 0) return;
    Jobs& jobs = jobsOfCalls();
    const auto it = jobs.all.find(number);
    if (it == jobs.all.end()) return;
    it->queued = false;
    // (The documents there are followed: what it asks of one is known as its.)
    if (actsAsTheUser(it->tool)) runsSeen();
    // What it works on when it names none: what is in front as it begins. (A
    // batch or a script: what its calls do, jobStepsTo(). One that begins no
    // run: nothing, or it told of the user's in that tab as of its own.)
    if (!holdsCalls(it->tool) && (!beginsNoRun(it->tool) || isAStop(it->tool)) && it->arguments.value(QLatin1String("path")).toString().isEmpty())
        if (auto* object = dynamic_cast<QObject*>(a_app->getDoc())) it->document = object;
    if (it->id.isEmpty()) return;
    const QString name = jobName(number);
    qucs_s::claude::jobs::Registry::instance().update(it->id, [name](qucs_s::claude::jobs::Job& job) {
        job.name = name;
        if (job.status == qucs_s::claude::jobs::Status::Queued) job.status = qucs_s::claude::jobs::Status::Started;
    });
}

void QucsControl::jobStep(const Running& call, int done, int of)
{
    if (call.job == 0 || of <= 0) return;
    Jobs& jobs = jobsOfCalls();
    const auto it = jobs.all.find(call.job);
    if (it == jobs.all.end()) return;
    it->stepDone = std::clamp(done, 0, of);
    it->stepOf = of;
}

void QucsControl::jobStepsTo(const Running& call, const QString& tool, const QJsonObject& arguments)
{
    if (call.job == 0 || !a_jobs) return;
    const auto it = a_jobs->all.find(call.job);
    if (it == a_jobs->all.end() || !holdsCalls(it->tool)) return;
    // (As jobBegins(): a run the user began a moment ago is listed first; as
    //  jobRuns(): the documents followed.)
    if (isListedAtOnce(tool, arguments) || actsAsTheUser(tool)) runsSeen();
    // (And what that one worked on kept, as the file of the job.)
    jobDocument(call.job);
    // (One more of the same file: not looked for again, each call of a script
    //  of thousands through every open document.)
    const auto pathOf = [](const QJsonObject& a) { return a.value(QLatin1String("path")).toString().trimmed(); };
    const QString path = pathOf(arguments);
    const QPointer<QObject> same = !path.isEmpty() && path == pathOf(it->within.arguments) ? it->within.document : nullptr;
    it->within = {};
    it->within.tool = tool;
    it->within.arguments = arguments;
    it->within.document = path.isEmpty() ? dynamic_cast<QObject*>(a_app->getDoc()) : same.data();
}

void QucsControl::callSentToBackground(quint64 caller, const QString& tool)
{
    Jobs& jobs = jobsOfCalls();
    // (The latest of its name not sent yet: which call it was, the host is
    // not told.)
    for (auto it = jobs.all.end(); it != jobs.all.begin();) {
        --it;
        if (it->caller != caller || it->tool != tool || it->answered) continue;
        listJob(it.key());
        const QString id = it->id;
        bool sent = false;
        qucs_s::claude::jobs::Registry::instance().update(id, [&sent](qucs_s::claude::jobs::Job& job) {
            sent = job.background;
            job.background = true;
        });
        if (!sent) return;
    }
}

void QucsControl::jobCancelled(quint64 caller, const QString& tool)
{
    if (!a_jobs) return;
    for (const Jobs::One& one : std::as_const(a_jobs->all))
        if (one.caller == caller && one.tool == tool && !one.answered && !one.id.isEmpty())
            qucs_s::claude::jobs::Registry::instance().update(one.id, [](qucs_s::claude::jobs::Job& job) { job.stopAsked = true; });
}

QucsDoc* QucsControl::jobDocument(quint64 number)
{
    Jobs& jobs = jobsOfCalls();
    const auto it = jobs.all.find(number);
    if (it == jobs.all.end()) return nullptr;
    if (holdsCalls(it->tool)) {
        // (What its call works on. One that only looks leaves it at what the
        //  calls before it worked on.)
        if (!it->document || !a_readOnly.contains(it->within.tool))
            if (QucsDoc* doc = documentWithin(number)) it->document = dynamic_cast<QObject*>(doc);
        return dynamic_cast<QucsDoc*>(it->document.data());
    }
    if (!it->document) it->document = dynamic_cast<QObject*>(documentAt(it->arguments.value(QLatin1String("path")).toString()));
    return dynamic_cast<QucsDoc*>(it->document.data());
}

// What the call under way in a batch or a script, call \a number, works on.
QucsDoc* QucsControl::documentWithin(quint64 number)
{
    Jobs& jobs = jobsOfCalls();
    const auto it = jobs.all.find(number);
    // (A batch in a script, or a script in a batch, begins no run itself: the
    //  calls in it do, each told as it comes.)
    if (it == jobs.all.end() || beginsNoRun(it->within.tool) || holdsCalls(it->within.tool)) return nullptr;
    // (Looked for until it is there: the call may open it.)
    Jobs::One::Within& within = it->within;
    if (!within.document) within.document = dynamic_cast<QObject*>(documentAt(within.arguments.value(QLatin1String("path")).toString().trimmed()));
    return dynamic_cast<QucsDoc*>(within.document.data());
}

// The document a call's 'path' names, as the tools find it (document()), or the
// one kept running with its tab closed; none while its file is not open. (Never
// another of the same file name: its run would be taken for the call's, and
// stopped with it.)
QucsDoc* QucsControl::documentAt(const QString& path) const
{
    if (path.isEmpty()) return nullptr;
    QString none;
    if (QucsDoc* doc = document(QJsonObject{{QStringLiteral("path"), path}}, &none)) return doc;
    const qucs_s::runs::Tracker* runs = a_app->runTracker();
    return runs != nullptr ? dynamic_cast<QucsDoc*>(runs->parkedFile(absolute(path))) : nullptr;
}

QString QucsControl::jobWorkingOn(QObject* document, quint64* caller, quint64 run, bool lookOnly)
{
    if (caller != nullptr) *caller = 0;
    if (!a_jobs || document == nullptr) return {};
    // (The newest first: a later call is the one that began this run.)
    for (auto it = a_jobs->all.end(); it != a_jobs->all.begin();) {
        --it;
        if (it->queued) continue;
        // Of a batch or a script that waits on the calls in it, the one under
        // way: what that one works on, and the run it began.
        const bool holds = holdsCalls(it->tool);
        const QString tool = holds ? it->within.tool : it->tool;
        const QJsonObject arguments = holds ? it->within.arguments : it->arguments;
        if (tool.isEmpty() || beginsNoRun(tool)) continue;
        QucsDoc* doc = holds ? documentWithin(it.key()) : jobDocument(it.key());
        if (doc == nullptr || dynamic_cast<QObject*>(doc) != document) continue;
        // (Waiting on a run that is not its own.)
        if (it->joins) continue;
        // An RF 2.5D model's solve and its sweep run side by side, the one
        // Claude's and the other the user's; a multiphysics model does one thing
        // after the other: a call is of the one it began.
        if (isListedAtOnce(tool, arguments)) {
            const bool began = holds ? it->within.began : it->began;
            const int analysis = holds ? it->within.analysis : it->analysis;
            const quint64 work = holds ? it->within.work : it->work;
            if (dynamic_cast<RF25Doc*>(doc) != nullptr && (!began || quint64(analysis) != run)) continue;
            if (isMultiphysics(doc) && (work == 0 || work != run)) continue;
        }
        if (caller != nullptr && *caller == 0) *caller = it->caller;
        if (lookOnly) return {};
        // A tool that follows its run, or a batch or a script: their job is the
        // run's. (Any other - a menu action - ends before the run does: the run
        // is a job of its own, Claude's.)
        if (!holds && !isListedAtOnce(tool, arguments)) continue;
        listJob(it.key());
        return it->id;
    }
    return {};
}

void QucsControl::jobAnswered(quint64 number, const QJsonObject& result)
{
    Jobs& all = jobsOfCalls();
    const auto it = all.all.find(number);
    if (it == all.all.end()) return;
    it->answered = true;
    // (It waited on a run that has its own job: nothing of its own goes on.)
    if (it->joins && it->id.isEmpty()) return endJob(number, result);
    // Answered, and what it began goes on: a simulation followed by its id, a
    // solve past its call's timeout. Its job is not over.
    if (it->tool == QLatin1String("simulate")) {
        const QJsonObject o = jsonOfResult(result);
        // ('background': its id. Past its timeout: followed from this moment,
        // by the id just given to it - the answer says it only in words.)
        int id = o.value(QLatin1String("running")).toBool() ? o.value(QLatin1String("id")).toInt() : 0;
        if (o.contains(QLatin1String("finished")) && !o.value(QLatin1String("finished")).toBool() && !a_simRuns.isEmpty())
            id = a_simRuns.last().id;
        if (id > 0) {
            const SimRun* run = simRun(id);
            if (run != nullptr && run->ended.isValid()) return endJob(number, run->result);
            it->simRun = id;
            listJob(number);
            jobs::Registry::instance().update(it->id, [](jobs::Job& job) { job.background = true; });
            return;
        }
    } else if (QucsDoc* doc = it->began && it->analysis == 0 ? jobDocument(number) : nullptr; doc != nullptr) {
        // (A call that began no run of its own - refused beside another's, say -
        //  has none that goes on, or that was stopped.)
        bool busy = false;
        if (auto* rf = dynamic_cast<RF25Doc*>(doc)) busy = rf->isSolving();
        else busy = worksOn(doc, it->work);
        const bool failed = result.value(QLatin1String("isError")).toBool();
        // (A uniform convergence check ends with a solve of it that takes too
        //  long, the solve going on by itself.)
        const bool goesOn = it->tool != QLatin1String("fem_converge") || it->arguments.value(QLatin1String("method")).toString() == QLatin1String("adaptive");
        if (failed && busy && goesOn) {
            it->followsDocument = true;
            jobs::Registry::instance().update(it->id, [](jobs::Job& job) { job.background = true; });
            return;
        }
        // (Stopped in its tab, or by another call, while its call waited: it
        //  has nothing, or what it had then. One whose work was done before the
        //  stop reached it ended well.)
        if (stopsOf(doc) != it->stopsBefore && (failed || isCutShort(jsonOfResult(result)))) return endJob(number, result, true);
        // (An optimization over: as the run itself says, not its answer alone, as
        //  an RF 2.5D model's below.)
        if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc); model != nullptr && !failed && it->tool == QLatin1String("fem_optimize"))
            return endJob(number, result, false, model->errorOf(it->work));
    } else if (auto* rf = runsAnalysis(it->tool, it->arguments) ? dynamic_cast<RF25Doc*>(jobDocument(number)) : nullptr; rf != nullptr) {
        if (jsonOfResult(result).value(QLatin1String("running")).toBool() && rf->isAnalysing()) {
            it->followsDocument = true;
            if (it->analysis == 0) it->analysis = rf->analysesBegun();
            jobs::Registry::instance().update(it->id, [](jobs::Job& job) { job.background = true; });
            return;
        }
        // (Its run over: as the run itself says, not its answer alone, which
        //  gives a search that solved nothing as a result like any other.)
        if (!result.value(QLatin1String("isError")).toBool()) {
            const QString id = it->id;
            all.all.erase(it);
            analysisEnded(id, rf->analysisEnd());
            return;
        }
    }
    endJob(number, result);
}

// (\a why: it failed, whatever its answer is.)
void QucsControl::endJob(quint64 number, const QJsonObject& result, bool wasStopped, const QString& why)
{
    Jobs& all = jobsOfCalls();
    const auto it = all.all.find(number);
    if (it == all.all.end()) return;
    const QString id = it->id;
    const QString tool = it->tool;
    all.all.erase(it);
    if (id.isEmpty()) return;   // (over in a moment: no job)
    const QJsonObject o = jsonOfResult(result);
    const bool failed = !why.isEmpty() || result.value(QLatin1String("isError")).toBool()
                        || (tool == QLatin1String("simulate") && o.contains(QLatin1String("succeeded")) && !o.value(QLatin1String("succeeded")).toBool());
    // (A stop that did its work says "stopped": of what it stopped. It was not.)
    const bool aStop = isAStop(tool);
    const QString outcome = why.isEmpty() ? outcomeOf(result, aStop) : jobs::oneLine(why, 400);
    const bool stopped = wasStopped || (!aStop && o.value(QLatin1String("stopped")).toBool());
    // (A batch asked to stop: its last call says whether it was stopped there.)
    const bool within = tool == QLatin1String("batch") && lastWasStopped(result);
    jobs::Registry::instance().update(id, [failed, outcome, stopped, within](jobs::Job& job) {
        job.outcome = outcome;
        // A stop asked for, and it ended without having done its work: it was
        // stopped. It ended well: it got there first, and that is what is said.
        if ((job.stopAsked && (failed || within)) || stopped) {
            job.status = jobs::Status::Stopped;
        } else if (failed) {
            job.status = jobs::Status::Failed;
        } else {
            job.status = jobs::Status::Finished;
            job.percent = 100;
            if (job.stopAsked) job.said = QCoreApplication::translate("QucsControl", "It ended by itself before the stop reached it.");
        }
        job.canStop = false;
    });
}

void QucsControl::jobSimEnded(int simRunId, const QJsonObject& result)
{
    if (!a_jobs) return;
    for (const Jobs::One& one : std::as_const(a_jobs->all))
        if (one.simRun == simRunId) return endJob(one.number, result);
}

bool QucsControl::stopJob(quint64 number)
{
    Jobs& all = jobsOfCalls();
    const auto it = all.all.find(number);
    if (it == all.all.end()) return false;
    // Waiting its turn: taken out, as a call cancelled before it began.
    for (qsizetype i = 0; i < a_waiting.size(); ++i)
        if (a_waiting.at(i).job == number) {
            const Waiting w = a_waiting.takeAt(i);
            w.done(errorResult(tr("Stopped by the user before it began (the Background Jobs window).")));
            return true;
        }
    // Under way: what it waits on stopped, as when its client cancels it.
    // (A copy: a stop may end its call at once.)
    bool stopped = false;
    const QList<Stopper> stoppers = a_stoppers;
    for (const Stopper& s : stoppers)
        if (s.call.job == number) {
            s.stop();
            stopped = true;
        }
    if (stopped) return true;
    // Gone on after its answer.
    if (it->simRun != 0) {
        const int id = it->simRun;
        stopSimulation(QJsonObject{{QStringLiteral("id"), id}}, [](const QJsonObject&) {});
        // (As its outcome and the conversations' note say: not a tool's doing.)
        if (SimRun* run = simRun(id); run != nullptr && !run->ended.isValid())
            run->stoppedBy = tr("the Background Jobs window");
        return true;
    }
    if (it->followsDocument) {
        QucsDoc* doc = jobDocument(number);
        // (Its own work alone, whatever the user has asked for behind it.)
        if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) model->stopWork(it->work);
        else if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) model3->stopWork(it->work);
        else if (auto* rf = dynamic_cast<RF25Doc*>(doc); rf != nullptr && it->analysis == 0) rf->stopSolving();
        // (A sweep or an optimization as its tab's Stop does: it keeps what it has.)
        else if (rf != nullptr && rf->isAnalysing() && rf->analysesBegun() == it->analysis) rf->stopAnalysis();
        else return false;
        return true;
    }
    return false;
}

void QucsControl::setListedPast(int ms)
{
    listedPast = std::max(ms, 0);
}

void QucsControl::pollJobs()
{
    Jobs& all = jobsOfCalls();
    const QList<quint64> numbers = all.all.keys();
    for (const quint64 number : numbers) {
        const auto it = all.all.find(number);
        if (it == all.all.end()) continue;
        if (it->id.isEmpty() && it->tool != QLatin1String("wait_for") && !it->joins && it->age.elapsed() >= listedPast) listJob(number);
        if (it->id.isEmpty()) continue;

        // How far: from what does the work, as its own bar shows it.
        int percent = -1;
        QString said;
        QucsDoc* doc = jobDocument(number);
        // (Of a batch or a script, by the call in it under way. One that begins
        //  no run says nothing: what goes on in its tab is another's.)
        const bool holds = holdsCalls(it->tool);
        const QString tool = holds ? it->within.tool : it->tool;
        const QJsonObject arguments = holds ? it->within.arguments : it->arguments;
        const quint64 work = holds ? it->within.work : it->work;
        if (beginsNoRun(tool) || (isMultiphysics(doc) && isListedAtOnce(tool, arguments) && (work == 0 || work != workOf(doc)))) {
            // (Nothing: nor of what it waits behind.)
        } else if (tool == QLatin1String("simulate") && !it->queued) {
            if (SimulationConsole* console = a_app->simulationConsole(); console != nullptr && console->isRunning())
                percent = console->percent() > 0 ? console->percent() : -1;
            for (SimMessage* m : a_app->findChildren<SimMessage*>())
                if (m->SimProcess.state() != QProcess::NotRunning && m->SimProgress->value() > 0) percent = m->SimProgress->value();
        } else if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc); model != nullptr && model->isBusy()) {
            percent = percentOfFraction(model->jobFraction());
            said = model->jobProgress();
        } else if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc); model3 != nullptr && model3->isBusy()) {
            percent = percentOfFraction(model3->jobFraction());
            said = model3->jobProgress();
        } else if (auto* rf = dynamic_cast<RF25Doc*>(doc); rf != nullptr && runsAnalysis(tool, arguments)) {
            // (Not the solve that goes on beside it.)
            int done = 0, of = 0;
            if (rf->isAnalysing()) rf->analysisRunning(&done, &of, &said);
            percent = of > 0 && done > 0 ? std::clamp(int(100 * qint64(done) / of), 0, 100) : -1;
        } else if (auto* rf = dynamic_cast<RF25Doc*>(doc); rf != nullptr && rf->isSolving()) {
            int done = 0, of = 0;
            said = rf->solveCount(&done, &of);
            percent = of > 0 && done > 0 ? std::clamp(100 * done / of, 0, 100) : -1;
        }
        if (it->stepOf > 0) {
            // Of a batch's calls, a convergence's meshes: those done, and of
            // the one under way what it has said.
            percent = std::clamp((100 * it->stepDone + std::max(percent, 0)) / it->stepOf, 0, 100);
        }

        // Whether it can be stopped, as it stands now.
        bool stoppableNow = it->queued || it->simRun != 0 || it->followsDocument;
        for (const Stopper& s : std::as_const(a_stoppers))
            if (s.call.job == number) stoppableNow = true;
        for (const Waiting& w : std::as_const(a_waiting))
            if (w.job == number) stoppableNow = true;

        const QString file = doc != nullptr ? doc->getDocName() : QString();
        jobs::Registry::instance().update(it->id, [percent, said, stoppableNow, file](jobs::Job& job) {
            // (A later part may say nothing where an earlier said something:
            // what was said stands, as the last known.)
            if (percent >= 0) job.percent = percent;
            if (!said.isEmpty()) job.said = said;
            job.canStop = stoppableNow;
            // (What it works on, for the window's Show.)
            if (!file.isEmpty()) job.document = file;
        });

        // A solve followed past its answer: over when its document is free.
        if (it->followsDocument) {
            bool busy = false, stopsChanged = false, unsolved = false;
            std::optional<RF25Doc::AnalysisEnd> analysed;
            QString why;   // (it failed)
            const QString closed = doc == nullptr ? tr("Its document was closed.") : QString();
            if (auto* model = dynamic_cast<MultiphysicsDoc*>(doc)) {
                busy = model->worksOn(it->work);
                // (As its own end says, and not by whether the model was changed
                //  since: that is no failure of the solve.)
                why = tool == QLatin1String("fem_converge") ? model->convergenceError() : model->errorOf(it->work);
            } else if (auto* model3 = dynamic_cast<Multiphysics3DDoc*>(doc)) {
                busy = model3->worksOn(it->work);
                unsolved = tool == QLatin1String("fem_solve") && (!model3->solution() || model3->solutionStale());
            } else if (auto* rf = dynamic_cast<RF25Doc*>(doc)) {
                busy = it->analysis != 0 ? rf->isAnalysing() && rf->analysesBegun() == it->analysis : rf->isSolving();
                if (it->analysis != 0) analysed = rf->analysisEnd();
            }
            stopsChanged = stopsOf(doc) != it->stopsBefore;
            if (unsolved) why = tr("It ended without a solution of the model as it stands.");
            if (!busy) {
                const QString id = it->id;
                all.all.erase(it);
                if (analysed) {
                    analysisEnded(id, *analysed);
                    continue;
                }
                jobs::Registry::instance().update(id, [closed, stopsChanged, why](jobs::Job& job) {
                    if (!closed.isEmpty()) {
                        job.status = jobs::Status::Lost;
                        job.said = closed;
                    } else if (stopsChanged || job.stopAsked) {
                        job.status = jobs::Status::Stopped;
                    } else if (!why.isEmpty()) {
                        job.status = jobs::Status::Failed;
                        job.outcome = jobs::oneLine(why, 400);
                    } else {
                        job.status = jobs::Status::Finished;
                        job.percent = 100;
                    }
                    job.canStop = false;
                });
            }
        }
    }
    if (all.all.isEmpty()) all.poll->stop();
}

// ----------------------------------------------------------------------
// The tools

namespace {

// What is known of jobs under --mcp-server, for the answers there.
QString headlessNote()
{
    return QCoreApplication::translate(
        "QucsControl",
        "This is qucs-s --mcp-server: no window of it shows, and it knows only the Qucs-S tools called of it, this run. The commands "
        "and agents of the Claude Code that called it are its own (its /bashes, /agents).");
}

} // namespace

QJsonObject QucsControl::listBackgroundJobs(const QJsonObject& args)
{
    pollJobsIfAny();
    const QString status = args.value(QLatin1String("status")).toString().trimmed();
    static const QStringList kinds{QStringLiteral("all"), QStringLiteral("going"), QStringLiteral("over")};
    bool known = status.isEmpty() || kinds.contains(status);
    for (const jobs::Status s : {jobs::Status::Queued, jobs::Status::Started, jobs::Status::Running, jobs::Status::Stopping, jobs::Status::Finished,
                                 jobs::Status::Failed, jobs::Status::Stopped, jobs::Status::Lost})
        known = known || status == jobs::statusKey(s);
    if (!known)
        return errorResult(tr("'status' is all, going, over, or a job's status (queued, started, running, stopping, finished, failed, "
                              "stopped, lost): %1 is none of them. Nothing was listed.").arg(status));
    const bool mine = args.value(QLatin1String("mine")).toBool();
    const QString by = args.value(QLatin1String("started_by")).toString().trimmed();
    if (!by.isEmpty() && by != QLatin1String("any") && by != QLatin1String("user") && by != QLatin1String("claude"))
        return errorResult(tr("'started_by' is any, user or claude: %1 is none of them. Nothing was listed.").arg(by));
    if (args.contains(QLatin1String("max")) && args.value(QLatin1String("max")).toInt(0) < 1)
        return errorResult(tr("'max' is how many at most, 1 or more. Nothing was listed."));
    const int most = args.value(QLatin1String("max")).toInt(50);
    const quint64 caller = running().caller;
    QJsonArray list;
    int going = 0, over = 0, matching = 0;
    for (const jobs::Job& job : jobs::Registry::instance().jobs()) {
        jobs::isOver(job.status) ? ++over : ++going;
        if (mine && job.caller != caller) continue;
        if ((by == QLatin1String("user") || by == QLatin1String("claude")) && jobs::startedBy(job) != by) continue;
        if (status == QLatin1String("going") ? jobs::isOver(job.status)
            : status == QLatin1String("over") ? !jobs::isOver(job.status)
            : !status.isEmpty() && status != QLatin1String("all") ? jobs::statusKey(job.status) != status
                                                                  : false)
            continue;
        ++matching;
        if (list.size() < most) list.append(jobs::toJson(job, caller, false));
    }
    QJsonObject o{{QStringLiteral("going"), going}, {QStringLiteral("over"), over}, {QStringLiteral("jobs"), list}};
    if (matching > list.size()) o.insert(QStringLiteral("more"), tr("%1 more match: 'max' shows more.").arg(matching - list.size()));
    if (a_headless) o.insert(QStringLiteral("note"), headlessNote());
    return jsonResult(o);
}

QJsonObject QucsControl::getBackgroundJob(const QJsonObject& args)
{
    pollJobsIfAny();
    const QString id = args.value(QLatin1String("id")).toString().trimmed();
    if (id.isEmpty()) return errorResult(tr("get_background_job needs 'id', a job's id as list_background_jobs gives it (\"job-3\")."));
    const auto job = jobs::Registry::instance().job(id);
    if (!job) return errorResult(tr("There is no job %1 (list_background_jobs lists them; cleared ones are gone).").arg(id));
    QJsonObject o = jobs::toJson(*job, running().caller, true);
    if (a_headless) o.insert(QStringLiteral("note"), headlessNote());
    return jsonResult(o);
}

QJsonObject QucsControl::showBackgroundJobs(const QJsonObject& args)
{
    pollJobsIfAny();
    const QString filter = args.value(QLatin1String("filter")).toString().trimmed();
    static const QStringList filters{QStringLiteral("all"), QStringLiteral("simulations"), QStringLiteral("user"), QStringLiteral("claude")};
    if (!filter.isEmpty() && !filters.contains(filter))
        return errorResult(tr("'filter' is all, simulations, user or claude: %1 is none of them. The window was not opened.").arg(filter));
    QJsonArray list;
    const QList<jobs::Job> all = jobs::Registry::instance().jobs();
    int going = 0;
    for (const jobs::Job& job : all) {
        if (!jobs::isOver(job.status)) ++going;
        if (list.size() < 50) list.append(jobs::toJson(job, running().caller, false));
    }
    QJsonObject o{{QStringLiteral("going"), going}, {QStringLiteral("over"), int(all.size()) - going}, {QStringLiteral("jobs"), list}};
    if (a_headless) {
        o.insert(QStringLiteral("shown"), false);
        o.insert(QStringLiteral("note"), headlessNote());
        return jsonResult(o);
    }
    if (qucs_s::runs::Tracker* runs = a_app->runTracker()) runs->pollNow();
    ClaudeJobsWindow* window = ClaudeJobsWindow::showWindow(a_app);
    if (!filter.isEmpty())
        window->setFilter(filter == QLatin1String("simulations") ? ClaudeJobsWindow::Simulations
                          : filter == QLatin1String("user")      ? ClaudeJobsWindow::Yours
                          : filter == QLatin1String("claude")    ? ClaudeJobsWindow::Claudes
                                                                 : ClaudeJobsWindow::AllJobs);
    o.insert(QStringLiteral("shown"), window->isVisible());
    // (What can be known of it from here, as neither get_dialog nor screenshot
    // reads it.)
    o.insert(QStringLiteral("window"), QJsonObject{{QStringLiteral("title"), window->windowTitle()},
                                                   {QStringLiteral("active"), window->isActiveWindow()},
                                                   {QStringLiteral("rows"), window->table()->rowCount()},
                                                   {QStringLiteral("filter"), window->filter()->currentText()},
                                                   {QStringLiteral("note"), tr("The user can stop a job or clear those over there.")}});
    return jsonResult(o);
}

void QucsControl::pollJobsIfAny()
{
    if (a_jobs && !a_jobs->all.isEmpty()) pollJobs();
    // (And the user's runs, read now rather than at the next turn.)
    if (!a_headless)
        if (qucs_s::runs::Tracker* runs = a_app->runTracker()) runs->pollNow();
}
