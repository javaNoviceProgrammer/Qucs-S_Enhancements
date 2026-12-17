/*
 * multiphysicsdoc.cpp - a multiphysics model in a tab of Qucs-S
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "multiphysicsdoc.h"
#include "multiphysicsoptimization.h"
#include "multiphysicsconvergence.h"
#include "elidedlabel.h"
#include "fem_import.h"
#include "fem_materials.h"
#include "fem_process_results.h"
#include "layout.h"
#include "layoutdoc.h"

#include "config.h"
#include "dataimport.h"
#include "fem_export.h"
#include "fem_lumerical.h"
#include "ink.h"
#include "misc.h"
#include "qucs.h"

#include <QApplication>
#include <QClipboard>
#include <QColorDialog>
#include <QComboBox>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPrinter>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSaveFile>
#include <QSplitter>
#include <QStatusBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QDeadlineTimer>
#include <QThread>
#include <QUndoCommand>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

using namespace qucs_s::fem;

namespace {

/// How long a closed tab waits for its job to stop before leaving it to end.
constexpr int kJobStopMs = 2000;

/// A change of the model: the model before and after, whole (it is small).
class ModelCommand : public QUndoCommand
{
public:
    ModelCommand(std::function<void(const Model&)> apply, Model before, Model after, const QString& what)
        : QUndoCommand(what), a_apply(std::move(apply)), a_before(std::move(before)), a_after(std::move(after))
    {}
    void undo() override { a_apply(a_before); }
    void redo() override
    {
        // (The first time, it is applied already.)
        if (a_first) a_first = false;
        else a_apply(a_after);
    }

private:
    std::function<void(const Model&)> a_apply;
    Model a_before, a_after;
    bool a_first = true;
};

QByteArray compact(const QJsonValue& v)
{
    if (v.isObject()) return QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact);
    if (v.isArray()) return QJsonDocument(v.toArray()).toJson(QJsonDocument::Compact);
    return v.toVariant().toString().toUtf8();
}

struct Sections {
    QByteArray parameters, geometry, mesh, physics, studies, results;
    QByteArray materials;   // (in physics too)
    bool flow = false;      // a process flow in its geometry
};

Sections sections(const Model& m)
{
    const QJsonObject o = m.toObject();
    // (A geometry object's or a material's colour is how it is drawn, not
    //  what is built, meshed or solved.)
    const QJsonObject c = Model::withoutAppearance(o.value(QStringLiteral("components")).toArray()).first().toObject();
    Sections s;
    s.parameters = compact(o.value(QStringLiteral("parameters"))) + compact(o.value(QStringLiteral("functions")));
    s.geometry = compact(c.value(QStringLiteral("geometry"))) + compact(c.value(QStringLiteral("unit")));
    s.mesh = compact(c.value(QStringLiteral("mesh"))) + compact(c.value(QStringLiteral("selections")));
    // (All of the component that is not drawn, built or meshed with: its
    //  thickness, whether it is of revolution - left out, a solution of the
    //  plane stayed current of the body -, what it may come to have.)
    QJsonObject solved = c;
    for (const char* key : {"tag", "label", "unit", "geometry", "mesh"}) solved.remove(QLatin1String(key));
    s.physics = compact(solved);
    s.studies = compact(o.value(QStringLiteral("studies")));
    s.results = compact(o.value(QStringLiteral("results")));
    s.materials = compact(c.value(QStringLiteral("materials")));
    for (const Node& g : m.geometry().children)
        if (g.type == QLatin1String("process")) s.flow = true;
    return s;
}

/// \a values over axes of \a sizes (the first the fastest), its axes taken
/// in \a order instead (the first the fastest): each value where it then is.
QVector<double> reordered(const QVector<double>& values, const QList<qsizetype>& sizes, const QList<int>& order)
{
    qsizetype count = 1;
    for (qsizetype n : sizes) count *= n;
    if (count != values.size() || order.size() != sizes.size()) return values;
    QVector<double> out(values.size());
    std::vector<qsizetype> at(std::size_t(sizes.size()), 0);   // along each axis as stored
    for (qsizetype t = 0; t < values.size(); ++t) {
        qsizetype s = 0, stride = 1;
        for (qsizetype a = 0; a < sizes.size(); ++a) {
            s += at[std::size_t(a)] * stride;
            stride *= sizes[a];
        }
        out[t] = values[s];
        for (int a : order) {
            if (++at[std::size_t(a)] < sizes[a]) break;
            at[std::size_t(a)] = 0;
        }
    }
    return out;
}

/// Each study by its tag, as it is solved (its label left out).
std::map<QString, QByteArray> studiesOf(const Model& m)
{
    std::map<QString, QByteArray> out;
    for (const QJsonValue& v : m.toObject().value(QStringLiteral("studies")).toArray()) {
        QJsonObject o = v.toObject();
        const QString tag = o.value(QStringLiteral("tag")).toString();
        o.remove(QStringLiteral("label"));
        out[tag] = compact(o);
    }
    return out;
}

QColor colorOf(const QString& text, const QColor& fallback)
{
    const QColor c = QColor::fromString(text.trimmed());
    return c.isValid() ? c : fallback;
}

// A job's stage beside its progress bar: one line, elided to the room it
// has, whole in its tool tip. (In the bar itself Fusion wraps a text too
// long and cuts it off, and macOS's style draws none.)
class StageLabel : public QLabel
{
public:
    explicit StageLabel(QWidget* parent) : QLabel(parent)
    {
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        setTextFormat(Qt::PlainText);
    }

    void setStage(const QString& stage)
    {
        if (stage == a_full) return;
        a_full = stage;
        setToolTip(stage);
        elide();
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        elide();
    }

private:
    QString a_full;

    void elide()
    {
        const int room = contentsRect().width();
        QLabel::setText(room > 0 ? fontMetrics().elidedText(a_full, Qt::ElideRight, room) : a_full);
    }
};

/// A geometry with a process flow: built in the background - its anneals
/// and oxidations take seconds to minutes (71 s for one hostile flow, the
/// window frozen).
bool slowGeometry(const Model& m)
{
    for (const Node& g : m.geometry().children)
        if (g.enabled && g.type == QLatin1String("process")) return true;
    return false;
}

} // namespace

struct MultiphysicsDoc::Job {
    QString what;
    std::atomic<bool> cancel{false};
    std::atomic<double> fraction{0};
    QElapsedTimer started;
    std::mutex mutex;
    QString stage;
    QThread* thread = nullptr;
    Model model;
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<const Topology> topology;
    std::shared_ptr<const Mesh> mesh;
    quint64 number = 0;   // of what was asked for (worksOn())
    bool meshIt = false;
    // The model changed since it began, by an edit or a drawing it imports: its
    // mesh, its solution of the model as it was.
    bool meshOld = false, solutionOld = false;
    QString study;
    StudyRun run;
    QString error;
    QString nothingFound;   // it came to its end for nothing (an optimization, none of its solves done): so it says
    QStringList warnings;
    std::function<void(Job&)> done;
    bool ended = false;   // its end handled (on the window's thread)
    // Built in the background: the whole geometry, or a flow's step's state
    // (\a upTo; as a solution, at \a x) - for the model of these revisions;
    // stopped for a newer model (superseded), not by the user.
    bool whole = false, solution = false, superseded = false;
    bool preview = false;   // a step chosen, shown once built: a newer choice stops it
    quint64 geometryRevision = 0, revision = 0;
    QString upTo;
    std::optional<double> x;
    GeometryBuild geometry;
    std::shared_ptr<Solution> stepSolution;
    qint64 ms = 0;
    // An optimization's: what it found, and (under its mutex) what it told
    // since the window last looked.
    OptimizationResult optimization;
    std::vector<OptimizationRow> optimizationRows;
    QStringList optimizationColumns, optimizationLines;
    // A mesh convergence check's: as an optimization's.
    ConvergenceResult convergence;
    std::vector<ConvergenceRow> convergenceRows;
    QStringList convergenceColumns, convergencePoints, convergenceLines;

    Progress progress(double from, double to)
    {
        return [this, from, to](double f, const QString& what) {
            fraction = from + (to - from) * std::clamp(f, 0.0, 1.0);
            {
                std::lock_guard<std::mutex> lock(mutex);
                stage = what;
            }
            return !cancel.load();
        };
    }
};

MultiphysicsDoc::MultiphysicsDoc(QucsApp* app, const QString& name) : QFrame(), QucsDoc(app, name)
{
    setObjectName(QStringLiteral("MultiphysicsDoc"));
    a_model = starterModel();
    a_undo = new QUndoStack(this);
    connect(a_undo, &QUndoStack::cleanChanged, this, [this](bool clean) {
        setDocChanged(!clean);
        emit signalFileChanged(!clean);
    });
    const auto front = [this] { return a_App != nullptr && a_App->DocumentTab != nullptr && a_App->DocumentTab->currentWidget() == this; };
    connect(a_undo, &QUndoStack::canUndoChanged, this, [this, front](bool can) {
        if (front()) a_App->undo->setEnabled(can);
    });
    connect(a_undo, &QUndoStack::canRedoChanged, this, [this, front](bool can) {
        if (front()) a_App->redo->setEnabled(can);
    });
    a_geometryTimer = new QTimer(this);
    a_geometryTimer->setSingleShot(true);
    a_geometryTimer->setInterval(120);
    connect(a_geometryTimer, &QTimer::timeout, this, [this] {
        if (!a_geometryStale) return;
        auto shown = [this](bool) {
            if (a_view->show() != GraphicsView::Show::Results || a_plotGroup.isEmpty()) showGeometry();
            updateHighlight();
        };
        // (A process flow's in the background, shown once built.)
        if (slowGeometry(a_model) || a_build) {
            const quint64 number = ++a_works;
            return requestGeometryFor(number, false, geometryAlone(number, shown));
        }
        if (isBusy()) return;
        QString why;
        shown(buildGeometry(&why));
    });
    // A drawing an Import reads, changed: the geometry made again.
    a_watcher = new QFileSystemWatcher(this);
    connect(a_watcher, &QFileSystemWatcher::fileChanged, this, [this](const QString& path) {
        if (QFileInfo::exists(path) && !a_watcher->files().contains(path)) a_watcher->addPath(path);   // (written anew)
        say(tr("%1 changed: the geometry is built again").arg(QFileInfo(path).fileName()));
        a_processSolutions.clear();
        ++a_geometryRevision;
        ++a_revision;
        if (a_build) {
            a_build->superseded = true;
            a_build->cancel = true;
        }
        a_geometryStale = true;
        a_meshStale = true;
        for (auto& [tag, stale] : a_stale) stale = true;
        if (a_job) a_job->meshOld = a_job->solutionOld = true;
        a_geometryTimer->start();
        updateState();
        emit stateChanged();
    });
    buildUi();
    if (app != nullptr) connect(this, SIGNAL(signalFileChanged(bool)), app, SLOT(slotFileChanged(bool)));
}

MultiphysicsDoc::~MultiphysicsDoc()
{
    // Its undo stack goes with it, emitting its clean and can-undo changes:
    // not to this, half gone (a cast UBSan calls undefined), nor to the
    // window, which may be going too.
    disconnect(a_undo, nullptr, this, nullptr);
    // A call waiting for its job told it is gone - once this is, from the
    // event loop, where the call's own pointer to it reads null. (Deleted
    // under a wait - the application closing every document as it quits, in
    // the very answer to that wait -, the wait took its count off the freed
    // model, and its timer, deleted with this, told it of a model half
    // destroyed.)
    const std::map<quint64, std::function<void()>> waits = std::move(a_jobWaits);
    a_jobWaits.clear();
    for (const auto& [id, abandon] : waits) abandon();
    // (Both stopped, then waited for: a process flow stops at its next step
    // or time step.)
    for (const std::shared_ptr<Job>& job : {a_job, a_build})
        if (job && job->thread) job->cancel = true;
    // A job that does not ask whether to stop - a ray trace, a mesh's
    // boundaries walked, a long spectrum - is not waited for past a moment:
    // closing the tab (or quitting) waited for ever, and the 3D model's
    // the same. Left to end on its own: the thread holds the job, all it reads
    // (its work captures values, not this), and deletes itself.
    for (const std::shared_ptr<Job>& job : {a_job, a_build})
        if (job && job->thread) {
            if (job->thread->wait(QDeadlineTimer(kJobStopMs))) {
                delete job->thread;
            } else {
                QThread* left = job->thread;
                QObject::disconnect(left, nullptr, this, nullptr);
                QObject::connect(left, &QThread::finished, left, &QObject::deleteLater);
                if (left->isFinished()) left->deleteLater();
            }
            job->thread = nullptr;
        }
}

Model MultiphysicsDoc::starterModel()
{
    Model m = Model::blank();
    return m;
}

void MultiphysicsDoc::buildUi()
{
    auto* all = new QVBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(0);
    auto* bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("multiphysicsToolbar"));
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(6, 3, 6, 3);
    row->setSpacing(4);
    auto button = [&](const QString& text, const QString& tip, const char* name) {
        auto* b = new QToolButton(bar);
        b->setText(text);
        b->setToolTip(tip);
        b->setObjectName(QString::fromLatin1(name));
        b->setToolButtonStyle(Qt::ToolButtonTextOnly);
        b->setAutoRaise(true);
        row->addWidget(b);
        return b;
    };
    a_buildGeometry = button(tr("Build Geometry"), tr("Build the geometry's features and make them one (Form Union)"), "mpBuildGeometry");
    a_buildMesh = button(tr("Build Mesh"), tr("Mesh the geometry as the Mesh node says"), "mpBuildMesh");
    a_compute = button(tr("Compute"), tr("Solve the first study: its geometry and mesh first, when they changed (F2)"), "mpCompute");
    connect(a_buildGeometry, &QToolButton::clicked, this, [this] {
        requestGeometry([this](bool built) {
            if (built) showGeometry();
        });
    });
    connect(a_buildMesh, &QToolButton::clicked, this, &MultiphysicsDoc::buildMesh);
    connect(a_compute, &QToolButton::clicked, this, [this] { compute(); });
    a_optimize = button(tr("Optimize"), tr("Run the first optimization of the model: a study solved again and again"), "mpOptimize");
    connect(a_optimize, &QToolButton::clicked, this, [this] { optimize(a_shownOptimization); });
    a_optimize->hide();
    row->addSpacing(10);
    row->addWidget(new QLabel(tr("Show:"), bar));
    a_showBox = new QComboBox(bar);
    a_showBox->setObjectName(QStringLiteral("mpShow"));
    a_showBox->addItems({tr("Geometry"), tr("Mesh"), tr("Results")});
    row->addWidget(a_showBox);
    a_plotBox = new QComboBox(bar);
    a_plotBox->setObjectName(QStringLiteral("mpPlotGroup"));
    a_plotBox->setMinimumContentsLength(14);
    a_plotBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    row->addWidget(a_plotBox);
    connect(a_showBox, &QComboBox::activated, this, [this](int index) {
        if (index == 0) showGeometry();
        else if (index == 1) showMesh();
        else if (a_plotBox->count() > 0) {
            QString why;
            if (!showPlotGroup(a_plotBox->currentData().toString(), &why)) say(why, true);
        } else {
            say(tr("No plot group yet: Compute a study first."), true);
            showGeometry();
        }
    });
    connect(a_plotBox, &QComboBox::activated, this, [this](int) {
        QString why;
        if (!showPlotGroup(a_plotBox->currentData().toString(), &why)) say(why, true);
    });
    // The time and parameter value the plot group shows (a study in time,
    // a sweep): its settings changed, a step of Undo.
    a_instanceBox = new QComboBox(bar);
    a_instanceBox->setObjectName(QStringLiteral("mpInstance"));
    a_instanceBox->setMinimumContentsLength(12);
    a_instanceBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    a_instanceBox->setToolTip(tr("The output time and parameter value the plot group shows"));
    a_instanceBox->hide();
    row->addWidget(a_instanceBox);
    connect(a_instanceBox, &QComboBox::activated, this, [this](int index) {
        const QStringList v = a_instanceBox->itemData(index).toStringList();
        const QString group = a_plotGroup;
        if (group.isEmpty() || v.size() < 2) return;
        editNode(group, [v](Node& n) {
            n.props.insert(QStringLiteral("point"), v[0].toInt());
            // (a time, or in the frequency domain a frequency; a mode)
            n.props.insert(v.value(2, QStringLiteral("time")), v[1]);
            if (v.size() > 3 && v[3].toInt() > 0) n.props.insert(QStringLiteral("mode"), v[3].toInt());
        }, tr("Show %1").arg(a_instanceBox->itemText(index)));
    });
    // What the view draws besides the domains and the results: the 3D tab's
    // Draw menu, its arrow in its text as there.
    a_drawButton = button(tr("Draw"), tr("What the view draws besides the domains and the results: the geometry's vertices and edges, "
                                         "the mesh's nodes and edges"), "mpDraw");
    a_drawButton->setPopupMode(QToolButton::InstantPopup);
    a_drawButton->setText(tr("Draw") + QStringLiteral(" \u25BE"));
    a_drawButton->setAccessibleName(tr("Draw"));
    a_drawButton->setStyleSheet(QStringLiteral("QToolButton#mpDraw::menu-indicator { image: none; width: 0px; }"));
    {
        auto* menu = new QMenu(a_drawButton);
        menu->setObjectName(QStringLiteral("mpDrawMenu"));
        auto add = [&](const QString& text, const char* name, bool on) {
            QAction* a = menu->addAction(text);
            a->setObjectName(QString::fromLatin1(name));
            a->setCheckable(true);
            a->setChecked(on);
            connect(a, &QAction::toggled, this, [this] {
                a_view->setDrawn({a_drawVertices->isChecked(), a_drawEdges->isChecked(), a_drawMeshNodes->isChecked(), a_drawMeshEdges->isChecked()});
            });
            return a;
        };
        const GraphicsView::Drawn drawn;
        a_drawVertices = add(tr("Vertices"), "mpDrawVertices", drawn.vertices);
        a_drawEdges = add(tr("Edges"), "mpDrawEdges", drawn.edges);
        menu->addSeparator();
        a_drawMeshNodes = add(tr("Mesh Nodes"), "mpDrawMeshNodes", drawn.meshNodes);
        a_drawMeshEdges = add(tr("Mesh Edges"), "mpDrawMeshEdges", drawn.meshEdges);
        a_drawButton->setMenu(menu);
    }
    row->addStretch(1);
    // At the right: the pen, as the other viewers have it - what the user
    // draws over the model, Claude reads (its menu: the arrow beside it) -,
    // then the view's own tools as icons, drawn and styled as a layout's
    // tab draws them (they were words after the plot's boxes).
    a_penButton = new qucs_s::markup::PenButton(tr("Model"), bar);
    a_penButton->setObjectName(QStringLiteral("mpPen"));
    a_penButton->setProperty("layoutTool", true);
    row->addWidget(a_penButton);
    const auto tool = [&](const QIcon& icon, const QString& tip, const char* name) {
        auto* b = new QToolButton(bar);
        b->setIcon(icon);
        b->setToolTip(tip);
        b->setAccessibleName(tip.section(QLatin1String(" ("), 0, 0).section(QLatin1String(": "), 0, 0));
        b->setObjectName(QLatin1String(name));
        LayoutDoc::makeToolButton(b);
        row->addWidget(b);
        return b;
    };
    // The ruler, as a layout's tab has it.
    a_rulerButton = tool(LayoutDoc::toolIcon(LayoutDoc::ToolIcon::Ruler),
                         tr("Ruler: drag to measure, snapped to corners and edges (Shift: across or up only; Escape clears)"), "mpRuler");
    a_rulerButton->setCheckable(true);
    a_fit = tool(LayoutDoc::toolIcon(LayoutDoc::ToolIcon::Fit), tr("Zoom Extents: show it all (F)"), "mpFit");
    connect(a_fit, &QToolButton::clicked, this, [this] { a_view->fit(); });
    a_image = tool(LayoutDoc::toolIcon(LayoutDoc::ToolIcon::Picture), tr("Save Image: the Graphics view as a PNG image"), "mpImage");
    connect(a_image, &QToolButton::clicked, this, [this] {
        const InADialog inADialog(this);   // (not freed under its own dialog)
        const QString base = getDocName().isEmpty() ? QStringLiteral("model.png") : QFileInfo(getDocName()).completeBaseName() + QStringLiteral(".png");
        const QString path = QFileDialog::getSaveFileName(this, tr("Save Image"), QFileInfo(getDocName()).absoluteDir().filePath(base),
                                                          tr("PNG images (*.png)"));
        if (path.isEmpty()) return;
        QString why;
        if (!exportImage(path, &why)) QMessageBox::warning(this, tr("Save Image"), why);
    });
    restyleTools();
    all->addWidget(bar);

    // A job's progress in a row of its own below: its stage as whole as the
    // window's width allows, the bar its percentage. Shown once the job has
    // taken a quarter of a second, it never flashes up and away (a geometry
    // is built in a millisecond).
    a_progressRow = new QWidget(this);
    a_progressRow->setObjectName(QStringLiteral("mpProgressRow"));
    auto* progressRow = new QHBoxLayout(a_progressRow);
    progressRow->setContentsMargins(8, 0, 6, 3);
    progressRow->setSpacing(6);
    a_stage = new StageLabel(a_progressRow);
    a_stage->setObjectName(QStringLiteral("mpStage"));
    progressRow->addWidget(a_stage, 1);
    a_progress = new QProgressBar(a_progressRow);
    a_progress->setObjectName(QStringLiteral("mpProgress"));
    a_progress->setRange(0, 1000);
    a_progress->setFixedWidth(160);
    a_progress->setTextVisible(true);
    progressRow->addWidget(a_progress);
    a_cancel = new QPushButton(tr("Cancel"), a_progressRow);
    a_cancel->setObjectName(QStringLiteral("mpCancel"));
    connect(a_cancel, &QPushButton::clicked, this, &MultiphysicsDoc::cancelJob);
    progressRow->addWidget(a_cancel);
    a_progressRow->hide();
    all->addWidget(a_progressRow);

    a_banner = new QLabel(this);
    a_banner->setObjectName(QStringLiteral("mpBanner"));
    a_banner->setWordWrap(true);
    a_banner->setContentsMargins(8, 3, 8, 3);
    a_banner->setStyleSheet(QStringLiteral("QLabel { background: rgba(230, 160, 20, 60); }"));
    a_banner->hide();
    all->addWidget(a_banner);

    a_splitter = new QSplitter(Qt::Vertical, this);
    a_splitter->setObjectName(QStringLiteral("mpSplitter"));
    a_view = new GraphicsView(a_splitter);
    connect(a_view, &GraphicsView::pointerMoved, this, &MultiphysicsDoc::pointerMoved);
    connect(a_view, &GraphicsView::picked, this, &MultiphysicsDoc::picked);
    // The pen taken up and put down; its menu's undo and clearing (one part:
    // the model, through its geometry, mesh and results).
    connect(a_penButton, &QToolButton::toggled, a_view, &GraphicsView::setPenActive);
    connect(a_view, &GraphicsView::penActiveChanged, this, [this](bool on) {
        const QSignalBlocker block(a_penButton);
        a_penButton->setChecked(on);
    });
    a_penButton->setColorChooser([this](const QColor& now) {
        const InADialog inADialog(this);   // (not freed under its own dialog)
        return QColorDialog::getColor(now, this, tr("The Pen's Colour"));
    });
    connect(a_penButton, &qucs_s::markup::PenButton::undoRequested, a_view, [this] { a_view->undoDrawing(); });
    connect(a_penButton, &qucs_s::markup::PenButton::clearPartRequested, a_view, [this] { a_view->clearDrawing(); });
    connect(a_penButton, &qucs_s::markup::PenButton::clearAllRequested, a_view, [this] { a_view->clearDrawing(); });
    connect(a_view, &GraphicsView::drawingChanged, this, &MultiphysicsDoc::updatePen);
    // The ruler taken up and put down (the pen put down with it, and it
    // with the pen); what the last ruler measures, in the status line.
    connect(a_rulerButton, &QToolButton::toggled, a_view, &GraphicsView::setRulerActive);
    connect(a_view, &GraphicsView::rulerActiveChanged, this, [this](bool on) {
        const QSignalBlocker block(a_rulerButton);
        a_rulerButton->setChecked(on);
    });
    connect(a_view, &GraphicsView::rulersChanged, this, &MultiphysicsDoc::showStatus);
    updatePen();
    a_bottom = new QTabWidget(a_splitter);
    a_bottom->setObjectName(QStringLiteral("mpBottom"));
    a_bottom->setDocumentMode(true);
    a_log = new QPlainTextEdit(a_bottom);
    a_log->setObjectName(QStringLiteral("mpMessages"));
    a_log->setReadOnly(true);
    a_log->setMaximumBlockCount(2000);
    a_bottom->addTab(a_log, tr("Messages"));
    a_table = new QTableWidget(0, 3, a_bottom);
    a_table->setObjectName(QStringLiteral("mpTable"));
    a_table->setHorizontalHeaderLabels({tr("Derived value"), tr("Expression"), tr("Value")});
    a_table->horizontalHeader()->setStretchLastSection(true);
    a_table->verticalHeader()->hide();
    a_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    a_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    a_bottom->addTab(a_table, tr("Table"));
    a_optimizationPage = new OptimizationPage(a_bottom);
    a_optimizationPage->hide();
    connect(a_optimizationPage, &OptimizationPage::applyRequested, this, [this](int point) {
        const InADialog inADialog(this);   // (not freed under its own dialog)
        QString why;
        const QString tag = a_shownOptimization;
        QStringList written;
        // (Of the model as it was: asked first, as the page says it is old.)
        if (optimizationStale(tag)
            && QMessageBox::question(this, tr("Apply Optimum"),
                                     tr("The model has changed since this result: its values were the optimum of the model as it was, and may "
                                        "not be of this one. Write them in anyway? (Undo takes them back.)"),
                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                   != QMessageBox::Yes)
            return;
        if (!applyOptimum(tag, point, &written, &why)) {
            say(why, true);
            return;
        }
        // (Solved there: the model as it now is, what the run said it would be.)
        const Node* node = a_model.find(tag);
        if (node) compute(node->text(QStringLiteral("study")));
    });
    a_convergencePage = new ConvergencePage(a_bottom);
    a_convergencePage->hide();
    connect(a_convergencePage, &ConvergencePage::keepRequested, this, [this] {
        QString why;
        if (!keepRefinedMesh(a_shownConvergence, &why)) say(why, true);
    });
    connect(a_convergencePage, &ConvergencePage::showMeshRequested, this, [this] {
        QString why;
        if (!showRefinedMesh(a_shownConvergence, &why)) say(why, true);
    });
    a_splitter->addWidget(a_view);
    a_splitter->addWidget(a_bottom);
    a_splitter->setStretchFactor(0, 5);
    a_splitter->setStretchFactor(1, 1);
    a_splitter->setSizes({500, 140});
    all->addWidget(a_splitter, 1);
    a_status = new ElidedLabel(this);
    a_status->setObjectName(QStringLiteral("mpStatus"));
    a_status->setContentsMargins(8, 2, 8, 2);
    a_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    all->addWidget(a_status);

    a_progressTimer = new QTimer(this);
    a_progressTimer->setInterval(100);
    connect(a_progressTimer, &QTimer::timeout, this, [this] {
        // (The job's, else what is built in the background.)
        const std::shared_ptr<Job> job = a_job ? a_job : a_build;
        if (!job) return;
        if (job == a_job && !a_jobOptimization.isEmpty()) takeOptimizationRows(*job);
        if (job == a_job && !a_jobConvergence.isEmpty()) takeConvergenceRows(*job);
        a_progress->setValue(int(job->fraction * 1000));
        QString stage;
        {
            std::lock_guard<std::mutex> lock(job->mutex);
            stage = job->stage.isEmpty() ? job->what : job->stage;
        }
        static_cast<StageLabel*>(a_stage)->setStage(stage);
        if (a_progressRow->isHidden() && job->started.elapsed() >= 250) a_progressRow->show();
    });
    updateState();
}

void MultiphysicsDoc::changeEvent(QEvent* event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::PaletteChange) a_view->update();
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
        QTimer::singleShot(0, this, &MultiphysicsDoc::restyleTools);   // (once the palette has settled)
}

void MultiphysicsDoc::restyleTools()
{
    // (The layout tab's flat icons, hovered and checked as there: each its
    //  own sheet, as RF 2.5D's tab has them - one on the bar would draw its
    //  words' buttons square.)
    const QString sheet = LayoutDoc::toolButtonRules(palette());
    for (QToolButton* b : {static_cast<QToolButton*>(a_penButton), a_rulerButton, a_fit, a_image})
        if (b != nullptr && b->styleSheet() != sheet) b->setStyleSheet(sheet);
}

// ------------------------------------------------------------------ QucsDoc

void MultiphysicsDoc::setName(const QString& name)
{
    a_DocName = name;
    a_model.fileName = name;
    // (The tree's root is its file's name.)
    emit stateChanged();
}

bool MultiphysicsDoc::load()
{
    const QFileInfo asRead(a_DocName);
    QFile file(a_DocName);
    if (!file.open(QIODevice::ReadOnly)) {
        misc::reportError(tr("Cannot read %1:\n%2").arg(a_DocName, file.errorString()));
        return false;
    }
    QString why;
    std::optional<Model> m = Model::fromJson(file.readAll(), &why);
    if (!m) {
        misc::reportError(tr("Cannot read %1:\n%2").arg(a_DocName, why));
        return false;
    }
    // (A 3D model's file: Multiphysics 3D's, a .qfem3d.)
    if (m->is3D()) {
        misc::reportError(tr("Cannot read %1:\nit is a 3D model - Multiphysics 3D opens it (as a .qfem3d)").arg(a_DocName));
        return false;
    }
    if (!why.isEmpty()) say(tr("Read with notes: %1").arg(why));
    a_readNotes = why;
    m->fileName = a_DocName;
    a_undo->clear();
    applyModel(*m, true);
    a_undo->setClean();
    setDocChanged(false);
    stampedAs(asRead);
    say(tr("Opened %1").arg(QFileInfo(a_DocName).fileName()));
    // (A process flow's geometry in the background: the tab open at once,
    // the structure shown when built.)
    if (slowGeometry(a_model)) {
        showGeometry();
        // (Whose it is, read as the model is first looked at: nobody is told yet.)
        a_opening = {++a_works, QucsDoc::editor()};
        requestGeometryFor(a_opening.first, false, geometryAlone(a_opening.first, [this](bool) {
            showGeometry();
            a_view->fit();
        }));
        return true;
    }
    QString error;
    buildGeometry(&error);
    showGeometry();
    a_view->fit();
    return true;
}

bool MultiphysicsDoc::reload()
{
    const QFileInfo asRead(a_DocName);
    QFile file(a_DocName);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QString why;
    std::optional<Model> m = Model::fromJson(file.readAll(), &why);
    if (!m || m->is3D()) return false;
    a_readNotes = why;
    m->fileName = a_DocName;
    const QString focus = a_focus;
    a_undo->clear();   // (its steps were of the model as it was)
    applyModel(*m, true);
    setDocChanged(false);
    emit signalFileChanged(false);
    stampedAs(asRead);
    if (!focus.isEmpty() && a_model.find(focus)) focusNode(focus);
    say(tr("Read again: %1 changed on disk").arg(QFileInfo(a_DocName).fileName()));
    return true;
}

bool MultiphysicsDoc::writeTo(const QString& path)
{
    const QByteArray bytes = a_model.toJson();
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

int MultiphysicsDoc::save()
{
    if (!writeTo(a_DocName)) {
        misc::reportError(tr("Cannot write %1").arg(a_DocName));
        return -1;
    }
    a_model.fileName = a_DocName;
    a_undo->setClean();
    setDocChanged(false);
    emit signalFileChanged(false);
    // The date and size the file itself has, not the clock's reading of
    // this moment: the two differ by a little, and changedOnDisk() would
    // then take the file this just wrote for another program's.
    stampedFromFile();
    return 0;
}

void MultiphysicsDoc::print(QPrinter*, QPainter* painter, bool, bool)
{
    const QImage image = a_view->picture();
    const QRect page = painter->viewport();
    const QSize fitted = image.size().scaled(page.size(), Qt::KeepAspectRatio);
    painter->drawImage(QRect(page.topLeft(), fitted), image);
}

void MultiphysicsDoc::becomeCurrent(bool)
{
    if (a_App != nullptr) {
        a_App->undo->setEnabled(a_undo->canUndo());
        a_App->redo->setEnabled(a_undo->canRedo());
    }
}

double MultiphysicsDoc::zoomBy(double factor)
{
    a_view->zoomBy(factor);
    return a_view->scale();
}

void MultiphysicsDoc::showAll()
{
    a_view->fit();
}

void MultiphysicsDoc::zoomToSelection()
{
    a_view->fit();
}

void MultiphysicsDoc::showNoZoom()
{
    a_view->fit();
}

void MultiphysicsDoc::undo()
{
    a_undo->undo();
}

void MultiphysicsDoc::redo()
{
    a_undo->redo();
}

// ------------------------------------------------------------------ The model

bool MultiphysicsDoc::setModel(const Model& model, const QString& what)
{
    if (model.toObject() == a_model.toObject()) return false;
    const Model before = a_model;
    applyModel(model);
    QPointer<MultiphysicsDoc> self = this;
    a_undo->push(new ModelCommand([self](const Model& m) {
        if (self) self->applyModel(m);
    }, before, model, what));
    return true;
}

bool MultiphysicsDoc::editNode(const QString& tag, const std::function<void(Node&)>& change, const QString& what, QString* error)
{
    Model m = a_model;
    Node* n = m.find(tag);
    if (!n) {
        if (error) *error = tr("there is no node %1").arg(tag);
        return false;
    }
    change(*n);
    setModel(m, what);
    return true;
}

void MultiphysicsDoc::showTopology(std::shared_ptr<const Topology> topology)
{
    a_view->setTopology(topology);
    updateDomainColors();
}

void MultiphysicsDoc::updateDomainColors()
{
    // The model's own colours for the geometry shown: a geometry object's,
    // else its material's (an unreadable one: the view's).
    std::vector<QColor> colors;
    if (std::shared_ptr<const Topology> t = a_view->topology())
        for (const QString& name : domainColors(*t, a_model)) {
            const QColor c = QColor::fromString(name);
            colors.push_back(c.isValid() ? c : QColor());
        }
    a_view->setDomainColors(colors);
}

void MultiphysicsDoc::applyModel(const Model& model, bool read)
{
    const Model before = a_model;
    a_model = model;
    a_model.fileName = a_DocName;
    a_paramsStale = true;
    a_view->setAxisymmetric(a_model.axisymmetric());
    invalidate(before, a_model);
    if (read) contentRead();
    else edited();
    fillPlotBox();
    updateOptimizationPage();
    updateConvergencePage();
    updateDomainColors();
    emit modelChanged();
    updateState();
    updateHighlight();
}

void MultiphysicsDoc::invalidate(const Model& before, const Model& after)
{
    const Sections a = sections(before), b = sections(after);
    // (A process flow reads the materials - a III-V's composition, for its
    // intermixing: changed, it runs again; it was left as it was.)
    const bool geometry = a.parameters != b.parameters || a.geometry != b.geometry || (b.flow && a.materials != b.materials);
    const bool mesh = geometry || a.mesh != b.mesh;
    const bool physics = mesh || a.physics != b.physics;
    // (A step's state as a solution: its flow and its mesh's. A plot of it
    // changed, kept - it was built again, the flow's minutes.)
    if (mesh) a_processSolutions.clear();
    // (What is built in the background of the model as it was: stopped, for
    // one of it as it is - a step's state, meshed, its mesh's changes too.)
    ++a_revision;
    if (geometry) ++a_geometryRevision;
    if (a_build && (geometry || (mesh && !a_buildWhole))) {
        a_build->superseded = true;
        a_build->cancel = true;
    }
    if (geometry && !a_geometryStale) {
        a_geometryStale = true;
        a_geometryTimer->start();
    } else if (geometry) {
        a_geometryTimer->start();
    }
    if (mesh) a_meshStale = true;
    if (mesh && a_job) a_job->meshOld = true;
    if (physics) {
        for (auto& [tag, stale] : a_stale) stale = true;
        if (a_job) a_job->solutionOld = true;
    } else if (a.studies != b.studies) {
        // A study changed: its solution old, not the others' (one added and
        // deleted leaves them as they were).
        const std::map<QString, QByteArray> was = studiesOf(before), now = studiesOf(after);
        const auto changed = [&was, &now](const QString& tag) {
            const auto i = was.find(tag), j = now.find(tag);
            return i == was.end() || j == now.end() || i->second != j->second;
        };
        for (auto& [tag, stale] : a_stale)
            if (changed(tag)) stale = true;
        if (a_job && changed(a_jobStudy)) a_job->solutionOld = true;
    }
    // A plot changed: drawn again.
    if (a.results != b.results && !a_plotGroup.isEmpty() && a_view->show() == GraphicsView::Show::Results) {
        if (a_model.find(a_plotGroup)) {
            QString why;
            showPlotGroup(a_plotGroup, &why);
        } else {
            a_plotGroup.clear();
            showGeometry();
        }
    }
}

std::shared_ptr<ParameterScope> MultiphysicsDoc::parameters() const
{
    if (a_paramsStale || !a_params) {
        a_params = evaluateParameters(a_model);
        a_paramsStale = false;
    }
    return a_params;
}

// ------------------------------------------------------------------ Building

const GeometryBuild& MultiphysicsDoc::geometry()
{
    if (a_geometryStale) buildGeometry();
    return a_geometry;
}

const GeometryBuild* MultiphysicsDoc::geometryWithoutWaiting(QString* pending)
{
    // (A process flow's waited for here held the call - fem_describe a whole
    // anneal, 9.1 s, and after a stop built it all again.)
    if (!a_geometryStale) return &a_geometry;
    if (!slowGeometry(a_model) && !a_build && !a_closed) {
        buildNow(nullptr);
        return &a_geometry;
    }
    if (pending)
        *pending = geometryBeingBuilt() ? tr("being built in the background, %1 (fem_build waits for it)").arg(jobProgress())
                                        : tr("not built (fem_build builds it)");
    return nullptr;
}

QString MultiphysicsDoc::geometryAfterChange()
{
    if (!a_geometryStale) return a_geometry.ok() ? QString() : geometryError();
    if (!slowGeometry(a_model) && !a_build && !a_closed) {
        QString why;
        buildNow(&why);
        return why;
    }
    // (A process flow's in the background, as the window builds it after a
    // change: not waited for.)
    if (!a_closed && !geometryBeingBuilt()) requestGeometry();
    return tr("being built in the background (fem_build waits for it)");
}

bool MultiphysicsDoc::buildGeometry(QString* error)
{
    if (!slowGeometry(a_model) && !a_build && !a_closed) return buildNow(error);
    // A process flow's: on a thread of its own, waited for with the window
    // going on - one of the model as it is (a build of it at work already,
    // that one; one stopped for a newer model, again).
    for (;;) {
        if (a_closed) {
            if (error) *error = tr("the model was closed");
            return false;
        }
        std::shared_ptr<Job> job = a_build;
        if (!(job && job->whole && job->geometryRevision == a_geometryRevision && !job->cancel)) {
            if (job) {
                // (Something else at work: after it - which may have built
                // the model as it is.)
                if (!waitForBuildSlot()) {
                    if (error) *error = tr("the model was closed");
                    return false;
                }
                if (!a_geometryStale && a_builtRevision == a_geometryRevision) break;
            }
            startBuild();
            job = a_build;
            if (!job) continue;
        }
        if (!waitFor(job)) {
            if (error) *error = tr("the model was closed");
            return false;
        }
        if (job->superseded) continue;
        if (job->cancel) {
            if (error) *error = tr("cancelled");
            return false;
        }
        if (!a_geometryStale) break;
    }
    const bool ok = a_geometry.ok();
    if (!ok && error) *error = geometryError();
    return ok;
}

bool MultiphysicsDoc::workAwaited() const
{
    return a_build != nullptr && std::any_of(a_afterBuild.cbegin(), a_afterBuild.cend(), [](const Awaiting& a) { return a.work; });
}

quint64 MultiphysicsDoc::askFor(const std::function<void(quint64)>& work)
{
    if (isBusy()) return 0;
    const quint64 number = ++a_works;
    emit workAsked(number);
    work(number);
    return number;
}

// Nothing begun for \a number, for \a why: that is how it ended, kept before
// anybody is told - who waited for it, or behind it, reads its end at once.
void MultiphysicsDoc::refuse(quint64 number, const QString& why)
{
    a_lastError = why;
    keepEnd(number, why);
    emit stateChanged();
}

void MultiphysicsDoc::keepEnd(quint64 number, const QString& error)
{
    if (number == 0) return;
    std::erase_if(a_ends, [number](const auto& end) { return end.first == number; });
    a_ends.emplace_back(number, error);
    // (Those that ended first go, long read: not the lowest numbers - a long
    //  solve's end went as it was kept, 64 edits' geometries made meanwhile.)
    if (a_ends.size() > 64) a_ends.erase(a_ends.begin());
}

// Why the geometry asked for is not there.
QString MultiphysicsDoc::notBuilt() const
{
    return a_geometryStale ? tr("the geometry was not built: cancelled") : geometryError();
}

quint64 MultiphysicsDoc::askGeometry()
{
    const quint64 number = ++a_works;
    emit workAsked(number);
    requestGeometryFor(number, true, geometryAlone(number, {}));
    return number;
}

void MultiphysicsDoc::requestGeometry(std::function<void(bool)> then)
{
    const quint64 number = then ? ++a_works : 0;
    if (number != 0) emit workAsked(number);
    requestGeometryFor(number, false, then ? geometryAlone(number, std::move(then)) : nullptr);
}

// What was asked for is the geometry alone: its end is that build's, not what an
// earlier solve came to (errorOf()).
std::function<void(bool)> MultiphysicsDoc::geometryAlone(quint64 number, std::function<void(bool)> then)
{
    return [this, number, then = std::move(then)](bool built) {
        keepEnd(number, built ? QString() : notBuilt());
        if (then) then(built);
    };
}

void MultiphysicsDoc::requestGeometryFor(quint64 number, bool work, std::function<void(bool)> then)
{
    if (a_closed) {
        if (then) then(false);
        return;
    }
    if (!slowGeometry(a_model) && !a_build) {
        QString why;
        const bool built = buildNow(&why);
        if (then) then(built);
        return;
    }
    if (then) a_afterBuild.push_back({number, work, std::move(then)});
    // (Being built as the model is: that one. Something else at work: after it.)
    if (a_build && a_build->whole && a_build->geometryRevision == a_geometryRevision && !a_build->cancel) return;
    if (a_build) {
        a_buildWanted = true;
        return;
    }
    startBuild();
}

bool MultiphysicsDoc::buildNow(QString* error)
{
    a_geometryTimer->stop();
    const std::shared_ptr<ParameterScope> ps = parameters();
    for (auto it = ps->errors.cbegin(); it != ps->errors.cend(); ++it) say(tr("Parameter %1: %2").arg(it.key(), it.value()), true);
    QElapsedTimer timer;
    timer.start();
    const GeometryBuild built = qucs_s::fem::buildGeometry(a_model, *ps);
    a_builtRevision = a_geometryRevision;
    return installGeometry(built, timer.elapsed(), error);
}

bool MultiphysicsDoc::installGeometry(const GeometryBuild& built, qint64 ms, QString* error)
{
    a_geometry = built;
    a_geometryStale = false;
    a_meshStale = true;
    a_locator.reset();
    for (auto it = a_geometry.warnings.cbegin(); it != a_geometry.warnings.cend(); ++it) {
        const Node* n = a_model.find(it.key());
        say(tr("%1: %2").arg(n ? n->name() : it.key(), it.value()));
    }
    bool ok = a_geometry.ok();
    if (!ok) {
        const QString why = geometryError();
        say(tr("The geometry stopped at %1").arg(why), true);
        if (error) *error = why;
    } else {
        const Topology& t = *a_geometry.topology;
        say(tr("Geometry: %1 domains, %2 boundaries, %3 points (%4 ms)")
                .arg(t.domains.size())
                .arg(t.boundaries.size())
                .arg(t.points.size())
                .arg(ms));
    }
    showTopology(a_geometry.topology);
    if (a_view->show() == GraphicsView::Show::Mesh) a_view->setMesh(nullptr);
    watchFiles();
    updateState();
    updateHighlight();
    return ok;
}

QString MultiphysicsDoc::geometryError() const
{
    if (a_geometry.failedAt.isEmpty()) return a_geometry.topology ? QString() : tr("the geometry is not built");
    const Node* n = a_model.find(a_geometry.failedAt);
    return tr("%1: %2").arg(n ? n->name() : a_geometry.failedAt, a_geometry.errors.value(a_geometry.failedAt));
}

bool MultiphysicsDoc::currentGeometry(QString* error)
{
    if (a_geometryStale) return buildGeometry(error);
    if (a_geometry.ok()) return true;
    if (error) *error = geometryError();
    return false;
}

void MultiphysicsDoc::watchFiles()
{
    const QStringList now = a_watcher->files();
    QStringList wanted;
    for (const QString& f : a_geometry.files)
        if (QFileInfo::exists(f)) wanted << f;
    for (const QString& f : now)
        if (!wanted.contains(f)) a_watcher->removePath(f);
    for (const QString& f : wanted)
        if (!now.contains(f)) a_watcher->addPath(f);
}

void MultiphysicsDoc::startJob(quint64 number, const QString& what, std::function<void(Job&)> work, std::function<void(Job&)> done)
{
    if (a_job || a_closed) return;
    a_lastError.clear();
    a_lastWarnings.clear();
    auto job = std::make_shared<Job>();
    job->number = number;
    job->what = what;
    job->done = std::move(done);
    job->model = a_model;
    job->parameters = parameters();
    job->topology = a_geometry.topology;
    job->mesh = a_meshStale ? nullptr : a_mesh;
    a_job = job;
    a_progress->setValue(0);
    static_cast<StageLabel*>(a_stage)->setStage(what);
    launch(job, std::move(work));
    updateState();
    emit stateChanged();
}

void MultiphysicsDoc::launch(const std::shared_ptr<Job>& job, std::function<void(Job&)> work)
{
    job->thread = QThread::create([job, work] { work(*job); });
    // (A main thread's stack, 8 MB: a worker's 512 kB on macOS. The
    // material library's expressions, compiled by recursion on its first
    // solve there, overflowed it under the sanitizers.)
    job->thread->setStackSize(8u << 20);
    connect(job->thread, &QThread::finished, this, [this, job] {
        if (job == a_job) jobFinished();
        else if (job == a_build) buildFinished();
    });
    job->started.start();
    a_progressTimer->start();
    job->thread->start();
}

void MultiphysicsDoc::jobFinished()
{
    std::shared_ptr<Job> job = a_job;
    a_job.reset();
    if (!a_build) {
        a_progressTimer->stop();
        a_progressRow->hide();
    }
    if (!job) return;
    job->ended = true;
    job->thread->deleteLater();
    for (const QString& w : job->warnings) say(w);
    a_lastWarnings = job->run.warnings;
    if (!job->error.isEmpty()) {
        a_lastError = job->error;
        say(job->error, true);
    }
    if (job->done) job->done(*job);
    keepEnd(job->number, a_lastError.isEmpty() ? job->nothingFound : a_lastError);
    // (The model's geometry changed while it worked: built now.)
    if (a_geometryStale && !a_build) a_geometryTimer->start();
    updateState();
    const QPointer<MultiphysicsDoc> self(this);
    emit stateChanged();
    // (What was asked for with it: begun once those waiting for it have read
    //  what it came to.)
    while (self && !a_closed && !a_job && !a_afterJob.empty()) {
        const std::function<void()> next = a_afterJob.front().second;
        a_afterJob.erase(a_afterJob.begin());
        next();
    }
}

void MultiphysicsDoc::startBuild()
{
    if (a_closed) return;
    a_geometryTimer->stop();
    a_buildWanted = false;
    auto job = std::make_shared<Job>();
    job->what = tr("Building the geometry");
    job->whole = true;
    job->model = a_model;
    job->parameters = parameters();
    job->geometryRevision = a_geometryRevision;
    job->revision = a_revision;
    for (auto it = job->parameters->errors.cbegin(); it != job->parameters->errors.cend(); ++it)
        say(tr("Parameter %1: %2").arg(it.key(), it.value()), true);
    a_build = job;
    a_buildWhole = true;
    if (!a_job) {
        a_progress->setValue(0);
        static_cast<StageLabel*>(a_stage)->setStage(job->what);
    }
    launch(job, [](Job& j) {
        QElapsedTimer timer;
        timer.start();
        const Progress told = j.progress(0, 1);
        j.geometry = qucs_s::fem::buildGeometry(j.model, *j.parameters, {}, [&told](double f, const QString& what) {
            return told(f, QCoreApplication::translate("MultiphysicsDoc", "Building the geometry: %1").arg(what));
        });
        j.ms = timer.elapsed();
    });
    updateState();
    emit stateChanged();
}

std::shared_ptr<MultiphysicsDoc::Job> MultiphysicsDoc::startStep(const QString& tag, bool solution, std::optional<double> x)
{
    const Node* n = a_model.find(tag);
    const QString name = n ? n->name() : tag;
    auto job = std::make_shared<Job>();
    job->what = tr("Building up to %1").arg(name);
    job->upTo = tag;
    job->solution = solution;
    job->x = x;
    startAside(job, [name](Job& j) {
        const Progress told = j.progress(0, 1);
        const Progress said = [&told, &name](double f, const QString& what) {
            return told(f, QCoreApplication::translate("MultiphysicsDoc", "Up to %1: %2").arg(name, what));
        };
        if (j.solution) j.stepSolution = qucs_s::fem::processSolution(j.model, j.parameters, j.upTo, j.x, &j.error, said);
        else j.geometry = qucs_s::fem::buildGeometry(j.model, *j.parameters, j.upTo, said);
    });
    return job;
}

void MultiphysicsDoc::startAside(const std::shared_ptr<Job>& job, std::function<void(Job&)> work)
{
    // (Its tab closed: not started - it ends at once, cancelled.)
    if (a_closed) {
        job->cancel = true;
        job->ended = true;
        return;
    }
    // (Of the model as it is; in the background slot, beside the job.)
    job->model = a_model;
    job->model.fileName = getDocName();
    job->parameters = parameters();
    job->geometryRevision = a_geometryRevision;
    job->revision = a_revision;
    a_build = job;
    a_buildWhole = false;
    if (!a_job) {
        a_progress->setValue(0);
        static_cast<StageLabel*>(a_stage)->setStage(job->what);
    }
    launch(job, std::move(work));
    updateState();
    emit stateChanged();
}

bool MultiphysicsDoc::waitForBuildSlot()
{
    while (a_build) {
        const std::shared_ptr<Job> job = a_build;
        if (!waitFor(job)) return false;
    }
    return true;
}

namespace {

/// A wait under way: counted (a model closed meanwhile is deleted once
/// none is), its end letting a closed model go.
struct Waiting {
    int& count;
    QPointer<MultiphysicsDoc> doc;
    Waiting(int& c, MultiphysicsDoc* d) : count(c), doc(d) { ++count; }
    ~Waiting()
    {
        if (doc && --count == 0 && doc->closedWhenFree()) doc->deleteLater();
    }
};

} // namespace

bool MultiphysicsDoc::waitFor(const std::shared_ptr<Job>& job)
{
    // (The window goes on meanwhile; this is not deleted under it - its tab
    // closed, closeWhenFree.)
    const Waiting waiting(a_waiting, this);
    QPointer<MultiphysicsDoc> self(this);
    QEventLoop loop;
    connect(this, &MultiphysicsDoc::stateChanged, &loop, [&loop, job] {
        if (job->ended) loop.quit();
    });
    connect(this, &QObject::destroyed, &loop, &QEventLoop::quit);
    const misc::ErrorCapture::Waiting users;
    while (self && !job->ended) loop.exec();
    return !self.isNull();
}

void MultiphysicsDoc::buildFinished()
{
    std::shared_ptr<Job> job = a_build;
    a_build.reset();
    if (!a_job) {
        a_progressTimer->stop();
        a_progressRow->hide();
    }
    if (!job) return;
    job->ended = true;
    job->thread->deleteLater();
    // (What was asked for before a stop went with it, the model changed since or
    //  not. What was asked for after it waits for a build of its own: it was
    //  dropped with the rest.)
    const auto kept = std::stable_partition(a_afterBuild.begin(), a_afterBuild.end(), [](const Awaiting& a) { return a.stopped; });
    const std::vector<Awaiting> stopped(std::make_move_iterator(a_afterBuild.begin()), std::make_move_iterator(kept));
    a_afterBuild.erase(a_afterBuild.begin(), kept);
    const auto tell = [this](const std::vector<Awaiting>& those, bool built) {
        // (The first told may begin its work, or say that it has none, and who
        //  waits for the others looks at once: how each ended, where there is
        //  no geometry; or that it is still to begin.)
        for (const Awaiting& a : those) {
            if (built) a_toBegin.push_back(a.number);
            else keepEnd(a.number, notBuilt());
        }
        for (const Awaiting& a : those) {
            if (built) std::erase(a_toBegin, a.number);
            a.then(built);
        }
    };
    if (job->whole) {
        if (job->superseded) {
            // (For a newer model: built for it, what waits waiting on.)
            a_buildWanted = true;
        } else if (job->cancel) {
            say(a_buildWanted ? tr("The geometry's build was cancelled; it is built again for what was asked for since.")
                              : tr("The geometry's build was cancelled: Build Geometry builds it, as does a change of the model."), true);
        } else {
            QString why;
            a_builtRevision = job->geometryRevision;
            const bool ok = installGeometry(job->geometry, job->ms, &why);
            if (job->geometryRevision != a_geometryRevision) {
                // (The model changed as it was built, not stopped in time.)
                a_geometryStale = true;
                a_buildWanted = true;
            } else {
                tell(std::exchange(a_afterBuild, {}), ok);
            }
        }
    } else if (job->done) {
        job->done(*job);
    }
    tell(stopped, false);
    // What was asked meanwhile: the geometry, else a step shown.
    if (a_closed) {
    } else if (!a_build && a_buildWanted) {
        startBuild();
    } else if (!a_build && !a_stepWanted.isEmpty()) {
        const QString tag = std::exchange(a_stepWanted, QString());
        if (a_model.find(tag)) showStep(tag, a_stepWantedFocused);
    }
    updateState();
    emit stateChanged();
}

quint64 MultiphysicsDoc::buildMesh()
{
    return askFor([this](quint64 number) { buildMeshAs(number); });
}

void MultiphysicsDoc::buildMeshAs(quint64 number)
{
    if (a_job) {
        a_afterJob.emplace_back(number, [this, number] { buildMeshAs(number); });
        return;
    }
    // (A process flow's geometry built first, in the background: meshed
    // once it is.)
    if (a_geometryStale && (slowGeometry(a_model) || a_build)) {
        a_lastError.clear();
        say(tr("Meshing once the geometry is built…"));
        requestGeometryFor(number, true, [this, number](bool built) {
            if (built) return buildMeshAs(number);
            refuse(number, notBuilt());
        });
        return;
    }
    if (a_geometryStale) {
        QString why;
        if (!buildGeometry(&why)) {
            return refuse(number, why);
        }
    }
    if (!a_geometry.ok()) {
        const QString why = tr("the geometry did not build");
        say(why, true);
        return refuse(number, why);
    }
    say(tr("Meshing…"));
    a_jobMeshes = true;
    a_jobStudy.clear();
    startJob(number, tr("Meshing"), [](Job& job) {
        QElapsedTimer timer;
        timer.start();
        const MeshBuild m = qucs_s::fem::buildMesh(job.model, *job.parameters, job.topology, job.progress(0, 1));
        job.mesh = m.mesh;
        job.error = m.mesh ? QString() : QCoreApplication::translate("MultiphysicsDoc", "The mesh failed: %1").arg(m.error);
        job.warnings = m.warnings;
        job.run.warnings = m.warnings;   // (lastWarnings: fem_build's answer's)
        if (m.mesh)
            job.warnings << QCoreApplication::translate("MultiphysicsDoc", "Mesh: %1 triangles, %2 nodes; smallest angle %3°, mean quality %4 (%5 ms)")
                                .arg(m.mesh->triangles.size())
                                .arg(m.mesh->nodes.size())
                                .arg(m.mesh->minAngle, 0, 'f', 1)
                                .arg(m.mesh->meanQuality, 0, 'f', 3)
                                .arg(timer.elapsed());
    }, [this](Job& job) {
        if (!job.mesh) return;
        a_mesh = job.mesh;
        a_meshStale = job.meshOld;
        a_locator.reset();
        if (!job.meshOld) return showMesh();
        say(tr("The model was changed while it was meshed: the mesh is of it as it was. Build Mesh again."));
        showGeometry();
    });
}

QString MultiphysicsDoc::studyTag(const QString& study) const
{
    if (!study.isEmpty()) return study;
    const std::vector<const Node*> studies = a_model.studies();
    return studies.empty() ? QString() : studies.front()->tag;
}

quint64 MultiphysicsDoc::compute(const QString& study)
{
    return askFor([this, study](quint64 number) { computeAs(number, study); });
}

void MultiphysicsDoc::computeAs(quint64 number, const QString& study)
{
    if (a_job) {
        a_afterJob.emplace_back(number, [this, number, study] { computeAs(number, study); });
        return;
    }
    const QString tag = studyTag(study);
    if (tag.isEmpty()) {
        const QString why = tr("The model has no study: add one (the model's menu).");
        say(why, true);
        return refuse(number, why);
    }
    // (A process flow's geometry built first, in the background: computed
    // once it is.)
    if (a_geometryStale && (slowGeometry(a_model) || a_build)) {
        a_lastError.clear();
        const Node* node = a_model.find(tag);
        say(tr("Computing %1 once the geometry is built…").arg(node ? node->name() : tag));
        requestGeometryFor(number, true, [this, number, study](bool built) {
            if (built) return computeAs(number, study);
            refuse(number, notBuilt());
        });
        return;
    }
    if (a_geometryStale || (!a_geometry.ok() && !slowGeometry(a_model))) {
        QString why;
        if (!buildGeometry(&why)) {
            return refuse(number, why);
        }
    }
    if (!a_geometry.ok()) {
        const QString why = geometryError();
        say(tr("The geometry stopped at %1").arg(why), true);
        return refuse(number, why);
    }
    const Node* node = a_model.find(tag);
    say(tr("Computing %1…").arg(node ? node->name() : tag));
    const bool meshIt = a_meshStale || !a_mesh;
    a_jobMeshes = meshIt;
    a_jobStudy = tag;
    // (A sweep stopped before, nothing changed since: on from where it
    // stopped, its points kept.)
    std::vector<std::shared_ptr<qucs_s::fem::Solution>> resume;
    if (const auto it = a_solutions.find(tag); !meshIt && it != a_solutions.end() && it->second && !it->second->stopped.isEmpty()) {
        const auto stale = a_stale.find(tag);
        if (stale != a_stale.end() && !stale->second) resume = it->second->solutions;
    }
    startJob(number, tr("Computing"), [meshIt, tag, resume](Job& job) {
        job.study = tag;
        // (Its mesh made first when it is old: runStudy makes it.)
        job.run = runStudy(job.model, job.parameters, job.topology, meshIt ? nullptr : job.mesh, tag, job.progress(0, 1), resume);
        job.meshIt = meshIt;
        job.warnings << job.run.warnings;
        if (!job.run.ok())
            job.error = QCoreApplication::translate("MultiphysicsDoc", "The study failed: %1").arg(job.run.error);
    }, [this](Job& job) {
        if (job.meshIt && job.run.mesh) {
            a_mesh = job.run.mesh;
            a_meshStale = job.meshOld;
            a_locator.reset();
        }
        if (!job.run.ok()) return;
        auto set = std::make_shared<SolutionSet>();
        set->solutions = job.run.solutions;
        set->swept = job.run.swept;
        set->stopped = job.run.stopped;
        a_solutions[job.study] = set;
        a_stale[job.study] = job.solutionOld;
        if (job.solutionOld) say(tr("The model was changed while it was solved: the solution is of it as it was. Compute again."));
        a_solvedAt[job.study] = QDateTime::currentDateTime();
        for (const QString& line : job.run.log) say(line);
        if (set->solutions.size() > 1) say(tr("Swept %1: %2 solutions").arg(set->swept.join(QLatin1String(", "))).arg(set->solutions.size()));
        // (Stopped before its last point: its points kept, said as an error.)
        if (!set->stopped.isEmpty()) say(set->stopped, true);
        addDefaultPlots(job.study);
        evaluateAll(job.study);
        // Its first plot group shown.
        for (const Node& g : a_model.results().children)
            if (g.type == QLatin1String("plotgroup") && g.enabled
                && (g.text(QStringLiteral("study")) == job.study || (g.text(QStringLiteral("study")).isEmpty() && studyTag({}) == job.study))) {
                QString why;
                if (!showPlotGroup(g.tag, &why)) say(why, true);
                break;
            }
    });
}

// ------------------------------------------------------------------ Optimization

QString MultiphysicsDoc::optimizing() const
{
    return a_job ? a_jobOptimization : QString();
}

void MultiphysicsDoc::takeOptimizationRows(Job& job)
{
    std::vector<OptimizationRow> rows;
    QStringList lines, columns;
    {
        std::lock_guard<std::mutex> lock(job.mutex);
        rows.swap(job.optimizationRows);
        lines.swap(job.optimizationLines);
        columns = job.optimizationColumns;
    }
    for (const QString& line : std::as_const(lines)) say(line);
    for (const OptimizationRow& row : rows) a_optimizationPage->addRow(row, columns);
}

quint64 MultiphysicsDoc::optimize(const QString& tag)
{
    return askFor([this, tag](quint64 number) { optimizeAs(number, tag); });
}

void MultiphysicsDoc::optimizeAs(quint64 number, const QString& tag)
{
    if (a_job) {
        a_afterJob.emplace_back(number, [this, number, tag] { optimizeAs(number, tag); });
        return;
    }
    const Node* found = optimizationNode(a_model, tag);
    if (!found) {
        const QString none = tag.isEmpty() ? tr("The model has no optimization: add one (the menu of its Optimization node).") : tr("There is no optimization %1.").arg(tag);
        say(none, true);
        return refuse(number, none);
    }
    const QString opt = found->tag;
    // What cannot be run, said at once: no geometry built, no job.
    QString why;
    if (!optimizationPlan(a_model, *found, *parameters(), &why)) {
        say(why, true);
        OptimizationResult failed;
        failed.error = why;
        a_shownOptimization = opt;
        updateOptimizationPage();
        a_optimizationPage->showResult(found->name(), failed, false);
        a_pageShows = QJsonObject();
        showOptimizationPage();
        return refuse(number, why);
    }
    // (A process flow's geometry built first, in the background.)
    if (a_geometryStale && (slowGeometry(a_model) || a_build)) {
        a_lastError.clear();
        say(tr("Running %1 once the geometry is built…").arg(found->name()));
        requestGeometryFor(number, true, [this, number, opt](bool built) {
            if (built) return optimizeAs(number, opt);
            refuse(number, notBuilt());
        });
        return;
    }
    // (A geometry that does not build as the model stands is not the end of
    // it: each candidate builds its own where its values shape it.)
    if (a_geometryStale) {
        QString ignored;
        buildGeometry(&ignored);
    }
    say(tr("Running %1…").arg(found->name()));
    a_shownOptimization = opt;
    updateOptimizationPage();
    a_optimizationPage->beginRun(found->name());
    a_pageShows = QJsonObject();
    showOptimizationPage();
    a_jobMeshes = false;
    a_jobStudy.clear();
    a_jobOptimization = opt;
    const bool built = a_geometry.ok();
    startJob(number, tr("Optimizing"), [opt, built](Job& job) {
        OptimizationListener listener;
        listener.row = [&job](const OptimizationRow& row, const QStringList& columns) {
            std::lock_guard<std::mutex> lock(job.mutex);
            job.optimizationRows.push_back(row);
            job.optimizationColumns = columns;
        };
        listener.line = [&job](const QString& line) {
            std::lock_guard<std::mutex> lock(job.mutex);
            job.optimizationLines << line;
        };
        job.optimization = runOptimization(job.model, opt, job.parameters, built ? job.topology : nullptr, built ? job.mesh : nullptr, job.progress(0, 1), listener);
    }, [this, opt](Job& job) {
        takeOptimizationRows(job);
        a_jobOptimization.clear();
        const OptimizationResult& result = job.optimization;
        const Node* now = a_model.find(opt);
        const QString name = now ? now->name() : opt;
        if (!result.error.isEmpty()) {
            a_lastError = result.error;
            say(tr("%1 could not be run: %2").arg(name, result.error), true);
            if (now) a_optimizationPage->showResult(name, result, false);
            a_pageShows = QJsonObject();
            return;
        }
        // Kept in its node, a step of Undo, saved with the model. (The run's own
        // edit, as a schematic's optimum written into its block.)
        if (now) {
            const quint64 editor = QucsDoc::editor();
            QucsDoc::setEditor(QucsDoc::kSimulation);
            editNode(opt, [&result](Node& n) { n.props.insert(QStringLiteral("result"), result.toJson()); }, tr("Optimization Result"));
            QucsDoc::setEditor(editor);
        }
        // (A result like any other, but of no solve: in the list of jobs it failed.)
        if (result.status == qucs_s::optimization::statusWord(qucs_s::optimization::SearchStatus::NoSolve)) job.nothingFound = tr("%1: %2").arg(name, result.summary);
        say(tr("%1: %2").arg(name, result.summary));
        for (const QString& note : result.notes) say(note);
        // (What is said of the best values, each in a line.)
        QStringList best;
        for (const OptimizationResult::Value& v : result.parameters) best << QStringLiteral("%1 = %2").arg(v.name, v.text);
        if (!best.isEmpty()) say(tr("Best: %1").arg(best.join(QLatin1String(", "))));
        updateOptimizationPage();
        showOptimizationPage();
    });
}

std::optional<OptimizationResult> MultiphysicsDoc::optimizationResult(const QString& tag) const
{
    const Node* node = optimizationNode(a_model, tag);
    if (!node) return std::nullopt;
    const QJsonValue kept = node->value(QStringLiteral("result"));
    if (!kept.isObject() || kept.toObject().isEmpty()) return std::nullopt;
    return OptimizationResult::fromJson(kept.toObject());
}

bool MultiphysicsDoc::optimizationStale(const QString& tag) const
{
    const Node* node = optimizationNode(a_model, tag);
    if (!node) return false;
    const std::optional<OptimizationResult> r = optimizationResult(node->tag);
    return r && r->setup != optimizationSetup(a_model, *node);
}

bool MultiphysicsDoc::applyOptimum(const QString& tag, int point, QStringList* written, QString* error)
{
    QString local;
    QString& why = error ? *error : local;
    const Node* node = optimizationNode(a_model, tag);
    if (!node) {
        why = tag.isEmpty() ? tr("The model has no optimization.") : tr("There is no optimization %1.").arg(tag);
        return false;
    }
    Model m = a_model;
    QStringList said;
    QString note;
    if (!qucs_s::fem::applyOptimum(m, *m.find(node->tag), point, &said, &note)) {
        why = note;
        return false;
    }
    setModel(m, tr("Apply Optimum of %1").arg(node->name()));
    say(tr("Written in: %1").arg(said.join(QLatin1String(", "))));
    if (!note.isEmpty()) say(note);
    if (written) *written = said;
    return true;
}

void MultiphysicsDoc::showOptimizationPage()
{
    a_bottom->setCurrentWidget(a_optimizationPage);
    // (Room for its tables: the pane's first height is for a line or two.)
    const QList<int> sizes = a_splitter->sizes();
    constexpr int room = 280;
    if (sizes.size() == 2 && sizes[1] < room && sizes[0] + sizes[1] > 2 * room) a_splitter->setSizes({sizes[0] + sizes[1] - room, room});
}

void MultiphysicsDoc::updateOptimizationPage()
{
    const std::vector<const Node*> nodes = optimizationNodes(a_model);
    // A tab of its own only where there is something to show.
    const int at = a_bottom->indexOf(a_optimizationPage);
    if (nodes.empty()) {
        if (at >= 0) a_bottom->removeTab(at);
        a_optimizationPage->hide();
        a_shownOptimization.clear();
        return;
    }
    if (at < 0) a_bottom->addTab(a_optimizationPage, tr("Optimization"));
    const Node* shown = a_model.find(a_shownOptimization);
    if (!shown || shown->type != QLatin1String("optimization")) {
        shown = nodes.front();
        a_shownOptimization = shown->tag;
    }
    // (A run under way shows its own, as it goes.)
    if (!a_jobOptimization.isEmpty()) {
        a_pageShows = QJsonObject();
        return;
    }
    // (Every edit of the model comes by here: a long history's table drawn again
    // only for a result, a name or an age of its own.)
    const std::optional<OptimizationResult> r = optimizationResult(shown->tag);
    const bool old = r && r->setup != optimizationSetup(a_model, *shown);
    const QJsonObject now{{QStringLiteral("name"), shown->name()}, {QStringLiteral("old"), old}, {QStringLiteral("result"), shown->value(QStringLiteral("result"))}};
    if (now == a_pageShows) return;
    a_pageShows = now;
    if (r) a_optimizationPage->showResult(shown->name(), *r, old);
    else a_optimizationPage->showNothing(shown->name());
}

// ------------------------------------------------------------- Mesh convergence

QString MultiphysicsDoc::converging() const
{
    return a_job ? a_jobConvergence : QString();
}

void MultiphysicsDoc::takeConvergenceRows(Job& job)
{
    std::vector<ConvergenceRow> rows;
    QStringList lines, columns, points;
    {
        std::lock_guard<std::mutex> lock(job.mutex);
        rows.swap(job.convergenceRows);
        lines.swap(job.convergenceLines);
        columns = job.convergenceColumns;
        points = job.convergencePoints;
    }
    for (const ConvergenceRow& row : rows) a_convergencePage->addRow(row, columns, points);
    for (const QString& line : lines) say(line);
}

quint64 MultiphysicsDoc::converge(const QString& tag, const QJsonObject& settings, bool create)
{
    return askFor([this, tag, settings, create](quint64 number) { convergeAs(number, tag, settings, create); });
}

void MultiphysicsDoc::convergeAs(quint64 number, const QString& tag, const QJsonObject& settings, bool create)
{
    if (a_job) {
        a_afterJob.emplace_back(number, [this, number, tag, settings, create] { convergeAs(number, tag, settings, create); });
        return;
    }
    // The model the run is of: the node with the settings asked for this run (made,
    // where it is to be), written into the model with the result alone - a refused
    // or failed run leaves the node as it was (the review of 063142f, B2: a call's
    // "study": "nosuch" stayed, and every call after it failed).
    Model runModel = a_model;
    Node* node = nullptr;
    Node made;
    if (create) {
        made = runModel.make(QStringLiteral("convergence"));
        for (auto it = settings.begin(); it != settings.end(); ++it) made.props.insert(it.key(), it.value());
        QString why;
        node = runModel.add(runModel.root.tag, made, -1, &why);
        if (!node) {
            a_convergenceError = why;
            say(why, true);
            return refuse(number, why);
        }
        made = *node;
    } else if (const Node* found = convergenceNode(runModel, tag)) {
        node = runModel.find(found->tag);
        for (auto it = settings.begin(); it != settings.end(); ++it) node->props.insert(it.key(), it.value());
    }
    if (!node) {
        a_convergenceError = tag.isEmpty() ? tr("The model has no mesh convergence check: add one (the menu of its Mesh Convergence node).")
                                           : tr("There is no mesh convergence check %1.").arg(tag);
        say(a_convergenceError, true);
        return refuse(number, a_convergenceError);
    }
    const QString check = node->tag;
    const QString name = node->name();
    const QJsonObject asked = node->props;
    // What cannot be run, said at once: no job.
    QString why;
    if (!convergencePlan(runModel, *node, *parameters(), &why)) {
        a_convergenceError = why;
        say(why, true);
        if (!create) {
            ConvergenceResult failed;
            failed.error = why;
            a_shownConvergence = check;
            updateConvergencePage();
            a_convergencePage->showResult(name, failed, false, false);
            a_convergenceShows = QJsonObject();
            showConvergencePage();
        }
        return refuse(number, why);
    }
    // (A process flow's geometry built first, in the background.)
    if (a_geometryStale && (slowGeometry(a_model) || a_build)) {
        a_lastError.clear();
        say(tr("Running %1 once the geometry is built…").arg(name));
        requestGeometryFor(number, true, [this, number, tag, settings, create](bool built) {
            if (built) return convergeAs(number, tag, settings, create);
            a_convergenceError = notBuilt();
            refuse(number, a_convergenceError);
        });
        return;
    }
    if (a_geometryStale) {
        QString ignored;
        buildGeometry(&ignored);
    }
    say(tr("Running %1…").arg(name));
    a_convergenceError.clear();
    if (!create) {
        a_shownConvergence = check;
        updateConvergencePage();
    }
    a_convergencePage->beginRun(name);
    a_convergenceShows = QJsonObject();
    if (a_bottom->indexOf(a_convergencePage) < 0) a_bottom->addTab(a_convergencePage, tr("Mesh Convergence"));
    showConvergencePage();
    a_jobMeshes = false;
    a_jobStudy.clear();
    a_jobConvergence = check;
    const bool built = a_geometry.ok();
    startJob(number, tr("Checking mesh convergence"), [check, built, runModel](Job& job) {
        ConvergenceListener listener;
        listener.row = [&job](const ConvergenceRow& row, const QStringList& columns, const QStringList& points) {
            std::lock_guard<std::mutex> lock(job.mutex);
            job.convergenceRows.push_back(row);
            job.convergenceColumns = columns;
            job.convergencePoints = points;
        };
        listener.line = [&job](const QString& line) {
            std::lock_guard<std::mutex> lock(job.mutex);
            job.convergenceLines << line;
        };
        // (The model's own mesh where it is built: the check starts from it.)
        job.convergence = runConvergence(runModel, check, job.parameters, built ? job.topology : nullptr, built ? job.mesh : nullptr, job.progress(0, 1), listener);
    }, [this, check, name, asked, create, made](Job& job) {
        takeConvergenceRows(job);
        a_jobConvergence.clear();
        const ConvergenceResult& result = job.convergence;
        if (!result.error.isEmpty()) {
            a_lastError = result.error;
            a_convergenceError = result.error;
            say(tr("%1 could not be run: %2").arg(name, result.error), true);
            a_convergencePage->showResult(name, result, false, false);
            a_convergenceShows = QJsonObject();
            return;
        }
        a_refined[check] = result.mesh;
        // Kept in its node with the settings it ran with, one step of Undo, saved
        // with the model (the run's own edit, as an optimization's result).
        const quint64 editor = QucsDoc::editor();
        QucsDoc::setEditor(QucsDoc::kSimulation);
        if (create && !a_model.find(check)) {
            Model m = a_model;
            Node n = made;
            n.props.insert(QStringLiteral("result"), result.toJson());
            QString why;
            if (m.add(m.root.tag, n, -1, &why)) setModel(m, tr("Mesh Convergence Result"));
            else say(why, true);
        } else if (a_model.find(check)) {
            editNode(check, [&result, &asked](Node& n) {
                for (auto it = asked.begin(); it != asked.end(); ++it) n.props.insert(it.key(), it.value());
                n.props.insert(QStringLiteral("result"), result.toJson());
            }, tr("Mesh Convergence Result"));
        }
        QucsDoc::setEditor(editor);
        a_shownConvergence = check;
        say(tr("%1: %2").arg(name, result.summary), !result.converged);
        a_convergenceShows = QJsonObject();
        updateConvergencePage();
        showConvergencePage();
    });
}

std::optional<ConvergenceResult> MultiphysicsDoc::convergenceResult(const QString& tag) const
{
    const Node* node = convergenceNode(a_model, tag);
    if (!node) return std::nullopt;
    const QJsonValue kept = node->value(QStringLiteral("result"));
    if (!kept.isObject() || kept.toObject().isEmpty()) return std::nullopt;
    return ConvergenceResult::fromJson(kept.toObject());
}

bool MultiphysicsDoc::convergenceStale(const QString& tag) const
{
    const Node* node = convergenceNode(a_model, tag);
    if (!node) return false;
    const std::optional<ConvergenceResult> r = convergenceResult(node->tag);
    return r && r->setup != convergenceSetup(a_model, *node);
}

bool MultiphysicsDoc::keepRefinedMesh(const QString& tag, QString* error)
{
    QString local;
    QString& why = error ? *error : local;
    const Node* node = convergenceNode(a_model, tag);
    if (!node) {
        why = tag.isEmpty() ? tr("The model has no mesh convergence check.") : tr("There is no mesh convergence check %1.").arg(tag);
        return false;
    }
    if (convergenceStale(node->tag)) {
        why = tr("%1's result is of the model before a change: run it again first.").arg(node->name());
        return false;
    }
    Model m = a_model;
    if (!qucs_s::fem::keepRefinedMesh(m, *m.find(node->tag), &why)) return false;
    setModel(m, tr("Keep Refined Mesh of %1").arg(node->name()));
    say(tr("The refined mesh's sizes are kept in the mesh node (Adapted Sizes): Build Mesh builds about that mesh."));
    return true;
}

std::shared_ptr<const Mesh> MultiphysicsDoc::refinedMesh(const QString& tag) const
{
    const Node* node = convergenceNode(a_model, tag);
    if (!node) return nullptr;
    const auto it = a_refined.find(node->tag);
    return it != a_refined.end() ? it->second : nullptr;
}

bool MultiphysicsDoc::showRefinedMesh(const QString& tag, QString* error)
{
    const std::shared_ptr<const Mesh> mesh = refinedMesh(tag);
    if (!mesh) {
        if (error) *error = tr("No refined mesh in memory: it is not kept with the model. Run the check again to see it.");
        return false;
    }
    showTopology(mesh->topology);
    a_view->setMesh(mesh);
    a_view->setShow(GraphicsView::Show::Mesh);
    say(tr("The refined mesh: %1 triangles (the model's own mesh is as it was: Build Mesh shows it).").arg(QLocale().toString(qlonglong(mesh->triangles.size()))));
    return true;
}

QString MultiphysicsDoc::checkMeshConvergence()
{
    if (a_model.is3D()) {
        say(tr("A 3D model's mesh is not checked this way."), true);
        return QString();
    }
    const Node* found = convergenceNode(a_model, a_shownConvergence);
    if (!found) {
        // One added, its first value one the solution has.
        Model m = a_model;
        Node n = m.make(QStringLiteral("convergence"));
        const std::shared_ptr<Solution> solved = solution();
        // (Appended: a QJsonArray braced round one array is a copy of it, not a
        // list of one.)
        QJsonArray rows;
        rows.append(convergenceValueRow(solved.get(), {}));
        n.props.insert(QStringLiteral("values"), rows);
        QString why;
        Node* added = m.add(m.root.tag, n, -1, &why);
        if (!added) {
            say(why, true);
            return QString();
        }
        const QString tag = added->tag;
        setModel(m, tr("Add Mesh Convergence"));
        a_shownConvergence = tag;
        updateConvergencePage();
        showConvergencePage();
        found = a_model.find(tag);
    }
    if (!found) return QString();
    const QString tag = found->tag;
    a_shownConvergence = tag;
    bool any = false;
    for (const QJsonValue& r : found->value(QStringLiteral("values")).toArray()) any = any || !r.toArray().at(0).toString().trimmed().isEmpty();
    if (any) converge(tag);
    else {
        updateConvergencePage();
        showConvergencePage();
        say(tr("%1: give it a value to watch (es.C11, ec.R, emw.neff, a Derived Values node's), then Run.").arg(found->name()));
    }
    return tag;
}

void MultiphysicsDoc::showConvergencePage()
{
    a_bottom->setCurrentWidget(a_convergencePage);
    const QList<int> sizes = a_splitter->sizes();
    constexpr int room = 280;
    if (sizes.size() == 2 && sizes[1] < room && sizes[0] + sizes[1] > 2 * room) a_splitter->setSizes({sizes[0] + sizes[1] - room, room});
}

void MultiphysicsDoc::updateConvergencePage()
{
    const std::vector<const Node*> nodes = convergenceNodes(a_model);
    const int at = a_bottom->indexOf(a_convergencePage);
    if (nodes.empty()) {
        if (at >= 0) a_bottom->removeTab(at);
        a_convergencePage->hide();
        a_shownConvergence.clear();
        return;
    }
    if (at < 0) a_bottom->addTab(a_convergencePage, tr("Mesh Convergence"));
    const Node* shown = a_model.find(a_shownConvergence);
    if (!shown || shown->type != QLatin1String("convergence")) {
        shown = nodes.front();
        a_shownConvergence = shown->tag;
    }
    // (A run under way shows its own, as it goes.)
    if (!a_jobConvergence.isEmpty()) {
        a_convergenceShows = QJsonObject();
        return;
    }
    const std::optional<ConvergenceResult> r = convergenceResult(shown->tag);
    const bool old = r && r->setup != convergenceSetup(a_model, *shown);
    const bool mesh = refinedMesh(shown->tag) != nullptr;
    const QJsonObject now{{QStringLiteral("name"), shown->name()}, {QStringLiteral("old"), old}, {QStringLiteral("mesh"), mesh}, {QStringLiteral("result"), shown->value(QStringLiteral("result"))}};
    if (now == a_convergenceShows) return;
    a_convergenceShows = now;
    if (r) a_convergencePage->showResult(shown->name(), *r, old, mesh);
    else a_convergencePage->showNothing(shown->name());
}

void MultiphysicsDoc::clearSolutions()
{
    a_solutions.clear();
    a_stale.clear();
    a_solvedAt.clear();
    a_scene.reset();
    a_plotGroup.clear();
    a_table->setRowCount(0);
    showGeometry();
    say(tr("The solutions are cleared."));
    updateState();
    emit stateChanged();
}

std::shared_ptr<Solution> MultiphysicsDoc::solution(const QString& study) const
{
    auto it = a_solutions.find(studyTag(study));
    return it == a_solutions.end() || it->second->solutions.empty() ? nullptr : it->second->solutions.back();
}

std::shared_ptr<SolutionSet> MultiphysicsDoc::solutions(const QString& study) const
{
    auto it = a_solutions.find(studyTag(study));
    if (it != a_solutions.end()) return it->second;
    // (A process flow's step: its state as a solution - here, not waited
    // for in the background: this is asked while the panel's form is made,
    // as the model changes. The tools and the panel's plots ask
    // processSolutions(), which is.)
    if (!study.isEmpty() && qucs_s::fem::processFlowOf(a_model, study)) return stepSolutions(study, {}, nullptr, false);
    return nullptr;
}

QString MultiphysicsDoc::makeProcessPlot(const QString& tag, const ProcessPlot& plot, QString* error)
{
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return QString();
    };
    QString why;
    const std::shared_ptr<SolutionSet> set = processSolutions(tag, plot.x, &why);
    if (!set) return fail(why);
    const Solution& sol = *set->solutions.front();
    const Node* flow = qucs_s::fem::processFlowOf(a_model, tag);
    // (Its state was built in the background: the step gone meanwhile.)
    if (!flow || !a_model.find(tag)) return fail(tr("there is no step %1 now").arg(tag));
    const QString stepName = a_model.find(tag)->name();
    Model m = a_model;
    if (!plot.profile) {
        Node g = m.make(QStringLiteral("plotgroup"));
        const QString expression = plot.expression.isEmpty() ? flow->tag + QStringLiteral(".net") : plot.expression;
        g.label = plot.title.isEmpty() ? tr("%1 after %2").arg(expression, stepName) : plot.title;
        g.props.insert(QStringLiteral("study"), tag);
        Node sfc = m.make(QStringLiteral("surface"));
        sfc.tag += QStringLiteral("_") + g.tag;
        sfc.props.insert(QStringLiteral("expression"), expression);
        sfc.props.insert(QStringLiteral("unit"), plot.unit.isEmpty() ? QStringLiteral("1/cm^3") : plot.unit);
        sfc.props.insert(QStringLiteral("colors"), plot.colors.isEmpty() ? QStringLiteral("coolwarm") : plot.colors);
        g.children.push_back(sfc);
        Node* added = m.add(m.results().tag, g);
        if (!added) return fail(tr("the plot group could not be added"));
        const QString gtag = added->tag;
        setModel(m, tr("Add %1").arg(g.label));
        return gtag;
    }
    // Down x from the top: each species', all of it (and active).
    const double unit = sol.mesh().unitScale;
    const double x = plot.x ? *plot.x : sol.global(flow->tag + QStringLiteral(".x")).value_or(0) / unit;
    const QRectF b = sol.topology().bounds;
    const double top = b.y() + b.height();
    const double depth = plot.depth ? *plot.depth : std::min(b.height(), 1e-6 / unit);
    QStringList species = plot.species;
    if (species.isEmpty())
        for (const qucs_s::fem::Variable& v : sol.variables())
            if (v.name.startsWith(flow->tag + QLatin1Char('.')) && v.description.endsWith(QLatin1String(", all of it")))
                species << v.name.mid(flow->tag.size() + 1);
    if (species.isEmpty()) return fail(tr("%1 leaves no dopants to plot").arg(stepName));
    Node cl = m.make(QStringLiteral("cutline"));
    cl.label = tr("Down x = %1").arg(qucs_s::fem::formatNumber(x, 4));
    cl.props.insert(QStringLiteral("start"), QJsonArray{qucs_s::fem::formatNumber(x, 12), qucs_s::fem::formatNumber(top, 12)});
    cl.props.insert(QStringLiteral("end"), QJsonArray{qucs_s::fem::formatNumber(x, 12), qucs_s::fem::formatNumber(top - depth, 12)});
    cl.props.insert(QStringLiteral("points"), 400);
    Node* clAdded = m.add(m.results().tag, cl);
    if (!clAdded) return fail(tr("the cut line could not be added"));
    const QString clTag = clAdded->tag;
    Node g = m.make(QStringLiteral("plotgroup1d"));
    g.label = plot.title.isEmpty() ? tr("Profile after %1").arg(stepName) : plot.title;
    g.props.insert(QStringLiteral("study"), tag);
    g.props.insert(QStringLiteral("ylog"), true);
    for (const QString& sp : species)
        for (int a = 0; a < (plot.active ? 2 : 1); ++a) {
            Node lg = m.make(QStringLiteral("linegraph"));
            lg.tag += QStringLiteral("_") + g.tag + QString::number(g.children.size());
            lg.props.insert(QStringLiteral("data"), clTag);
            lg.props.insert(QStringLiteral("expression"), flow->tag + QLatin1Char('.') + sp + (a == 1 ? QStringLiteral("_a") : QString()));
            lg.props.insert(QStringLiteral("unit"), QStringLiteral("1/cm^3"));
            lg.props.insert(QStringLiteral("xaxis"), QStringLiteral("arc"));
            g.children.push_back(lg);
        }
    Node* added = m.add(m.results().tag, g);
    if (!added) return fail(tr("the plot group could not be added"));
    const QString gtag = added->tag;
    setModel(m, tr("Add %1").arg(g.label));
    return gtag;
}

std::shared_ptr<SolutionSet> MultiphysicsDoc::processSolutions(const QString& tag, std::optional<double> x, QString* error) const
{
    return stepSolutions(tag, x, error, true);
}

std::shared_ptr<SolutionSet> MultiphysicsDoc::stepSolutions(const QString& tag, std::optional<double> x, QString* error, bool background) const
{
    // (One for each step, its column's values found again at each x asked.)
    if (auto it = a_processSolutions.find(tag); it != a_processSolutions.end()) {
        qucs_s::fem::setProcessColumn(*it->second->solutions.front(), x);
        return it->second;
    }
    QString why;
    std::shared_ptr<Solution> s;
    if (!background || !slowGeometry(a_model)) {
        s = qucs_s::fem::processSolution(a_model, parameters(), tag, x, &why);
    } else {
        // (Its flow run, and meshed, in the background, waited for with the
        // window going on - again when the model changed under it. Its
        // cache is the model's, logically const.)
        auto* self = const_cast<MultiphysicsDoc*>(this);
        for (;;) {
            if (!self->waitForBuildSlot()) {
                if (error) *error = tr("the model was closed");
                return nullptr;
            }
            const std::shared_ptr<Job> job = self->startStep(tag, true, x);
            if (!self->waitFor(job)) {
                if (error) *error = tr("the model was closed");
                return nullptr;
            }
            if (job->superseded) {
                if (!a_model.find(tag)) {
                    if (error) *error = tr("there is no step %1 now").arg(tag);
                    return nullptr;
                }
                continue;
            }
            if (job->cancel) {
                if (error) *error = tr("cancelled");
                return nullptr;
            }
            s = job->stepSolution;
            why = job->error;
            break;
        }
    }
    if (!s) {
        if (error) *error = why;
        return nullptr;
    }
    auto set = std::make_shared<SolutionSet>();
    set->solutions.push_back(s);
    a_processSolutions[tag] = set;
    return set;
}

bool MultiphysicsDoc::solutionStale(const QString& study) const
{
    auto it = a_stale.find(studyTag(study));
    return it != a_stale.end() && it->second;
}

QDateTime MultiphysicsDoc::solvedAt(const QString& study) const
{
    auto it = a_solvedAt.find(studyTag(study));
    return it != a_solvedAt.end() ? it->second : QDateTime();
}

bool MultiphysicsDoc::waitForJob(int ms)
{
    if (!isBusy() && !a_build) return true;
    // (A geometry built in the background, and what waits for it - a mesh,
    // a study - started as it ends: waited for too.)
    const Waiting waiting(a_waiting, this);
    QPointer<MultiphysicsDoc> self(this);
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    connect(this, &MultiphysicsDoc::stateChanged, &loop, [this, &loop] {
        if (!isBusy() && !a_build) loop.quit();
    });
    connect(this, &QObject::destroyed, &loop, &QEventLoop::quit);
    timeout.start(ms);
    const misc::ErrorCapture::Waiting users;
    while (self && (isBusy() || a_build) && timeout.isActive()) loop.exec();
    return self && !isBusy() && !a_build;
}

void MultiphysicsDoc::whenJobEnds(int ms, std::function<void(bool ended)> then, bool runningNow)
{
    if (!isBusy() && !a_build) {
        then(true);
        return;
    }
    // (Those running now alone: fem_stop's - it waited for a solve another
    // call started as the stopped one ended, and said it stopped once that
    // was solved.)
    std::function<bool()> over = [this] { return !isBusy() && !a_build; };
    if (runningNow) {
        const std::weak_ptr<Job> job = a_job, build = a_build;
        over = [job, build] {
            const std::shared_ptr<Job> j = job.lock(), b = build.lock();
            return (!j || j->ended) && (!b || b->ended);
        };
    }
    // (Who waits for the model to be free is told last: it begins work of its
    //  own then, and who waited for the work that ended has still to read how -
    //  a solve that failed was answered as solved, with the solution before.)
    whenOver(over, ms, std::move(then), !runningNow);
}

bool MultiphysicsDoc::worksOn(quint64 number) const
{
    if (number == 0) return false;
    return (a_job && a_job->number == number)
           || std::find(a_toBegin.cbegin(), a_toBegin.cend(), number) != a_toBegin.cend()
           || std::any_of(a_afterBuild.cbegin(), a_afterBuild.cend(), [number](const Awaiting& a) { return a.number == number; })
           || std::any_of(a_afterJob.cbegin(), a_afterJob.cend(), [number](const auto& a) { return a.first == number; });
}

quint64 MultiphysicsDoc::buildAskedBy() const
{
    if (!a_build) return 0;
    const auto first = std::find_if(a_afterBuild.cbegin(), a_afterBuild.cend(), [](const Awaiting& a) { return !a.stopped; });
    return first != a_afterBuild.cend() ? first->number : 0;
}

quint64 MultiphysicsDoc::workNumber() const
{
    if (a_job) return a_job->number;
    if (!buildAwaited()) return 0;
    const auto work = std::find_if(a_afterBuild.cbegin(), a_afterBuild.cend(), [](const Awaiting& a) { return a.work; });
    return (work != a_afterBuild.cend() ? *work : a_afterBuild.front()).number;
}

void MultiphysicsDoc::whenWorkEnds(quint64 number, int ms, std::function<void(bool ended)> then)
{
    if (!worksOn(number)) return then(true);
    whenOver([this, number] { return !worksOn(number); }, ms, std::move(then));
}

QString MultiphysicsDoc::errorOf(quint64 number) const
{
    const auto end = std::find_if(a_ends.cbegin(), a_ends.cend(), [number](const auto& e) { return e.first == number; });
    return end != a_ends.cend() ? end->second : QString();
}

bool MultiphysicsDoc::stopWork(quint64 number, bool forAll)
{
    if (!worksOn(number)) return false;
    if (a_job && a_job->number == number) {
        ++a_stops;
        a_job->cancel = true;
        say(tr("Cancelling…"));
        return true;
    }
    // (The geometry built for it alone: that build.)
    if (!a_job && a_build && a_build->whole && number == workNumber() && (forAll || a_afterBuild.size() == 1)) {
        ++a_stops;
        cancelBuild();
        return true;
    }
    std::erase_if(a_afterBuild, [number](const Awaiting& a) { return a.number == number; });
    std::erase_if(a_afterJob, [number](const auto& a) { return a.first == number; });
    return false;
}

void MultiphysicsDoc::whenOver(const std::function<bool()>& over, int ms, std::function<void(bool ended)> then, bool last)
{
    // (Not a loop of its own, as waitForJob's: a tool waiting so held back
    // every call begun after it, and was held back by them - a call sent to
    // the background answered only once each of those had.)
    struct State {
        std::function<void(bool)> then;
        QPointer<MultiphysicsDoc> doc;
        QMetaObject::Connection changed;
        QPointer<QTimer> timer;
        quint64 id = 0;
        bool done = false;
    };
    auto st = std::make_shared<State>();
    st->then = std::move(then);
    st->doc = this;
    st->id = ++a_jobWaitIds;
    ++a_waiting;
    const auto end = [st](bool ended) {
        if (st->done) return;
        st->done = true;
        QObject::disconnect(st->changed);
        if (st->timer) st->timer->deleteLater();
        const std::function<void(bool)> told = std::move(st->then);
        told(ended && st->doc);
        // (Read again: the answer may have closed it - the client gone, the
        // application quits, closing every document -.)
        if (MultiphysicsDoc* doc = st->doc) {
            doc->a_jobWaits.erase(st->id);
            if (--doc->a_waiting == 0 && doc->closedWhenFree()) doc->deleteLater();
        }
    };
    // The model deleted first (the window closed): told it went, from the
    // event loop once it has.
    a_jobWaits.emplace(st->id, [st] {
        if (st->done) return;
        st->done = true;
        QObject::disconnect(st->changed);
        st->doc = nullptr;
        QTimer::singleShot(0, QCoreApplication::instance(), [told = std::move(st->then)] { told(false); });
    });
    auto* timer = new QTimer(this);
    st->timer = timer;
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, [end] { end(false); });
    st->changed = connect(this, &MultiphysicsDoc::stateChanged, this, [over, end] {
        if (over()) end(true);
    }, last ? Qt::QueuedConnection : Qt::AutoConnection);
    timer->start(std::max(1, ms));
}

QString MultiphysicsDoc::jobProgress() const
{
    const std::shared_ptr<Job> job = a_job ? a_job : a_build;
    if (!job) return QString();
    QString stage;
    {
        std::lock_guard<std::mutex> lock(job->mutex);
        stage = job->stage.isEmpty() ? job->what : job->stage;
    }
    return tr("%1 % - %2").arg(int(std::floor(100 * job->fraction.load()))).arg(stage);
}

double MultiphysicsDoc::jobFraction() const
{
    const std::shared_ptr<Job> job = a_job ? a_job : a_build;
    return job ? job->fraction.load() : -1;
}

void MultiphysicsDoc::closeWhenFree()
{
    // (Its work stopped - a process flow at its next time step -, none
    // started; deleted as the last wait ends.)
    a_closed = true;
    ++a_stops;
    a_geometryTimer->stop();
    a_afterBuild.clear();
    a_afterJob.clear();
    a_buildWanted = false;
    a_stepWanted.clear();
    for (const std::shared_ptr<Job>& job : {a_job, a_build})
        if (job) job->cancel = true;
    if (a_waiting == 0) deleteLater();
}

void MultiphysicsDoc::cancelJob()
{
    if (a_job || a_build) ++a_stops;
    a_afterJob.clear();
    if (a_job) {
        a_job->cancel = true;
        say(tr("Cancelling…"));
    } else if (a_build) {
        cancelBuild();
    }
}

void MultiphysicsDoc::cancelBuild()
{
    a_build->cancel = true;
    // (And the build waiting to start - a change's, on the timer, one
    // wanted after this, this one's for a model changed since -: a stop
    // stops the building. It started again a moment after, as the
    // change's.)
    a_build->superseded = false;
    a_geometryTimer->stop();
    a_buildWanted = false;
    for (Awaiting& a : a_afterBuild) a.stopped = true;
    say(tr("Cancelling…"));
}

void MultiphysicsDoc::say(const QString& text, bool error)
{
    const QString stamp = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    a_messages << (error ? QStringLiteral("Error: ") : QString()) + text;
    if (a_messages.size() > 500) a_messages.removeFirst();
    const QString escaped = text.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"));
    a_log->appendHtml(error ? QStringLiteral("<span style='color:#c62828'>%1 %2</span>").arg(stamp, escaped)
                            : QStringLiteral("<span>%1 %2</span>").arg(stamp, escaped));
    if (error) a_bottom->setCurrentWidget(a_log);
}

void MultiphysicsDoc::updateState()
{
    const bool busy = isBusy();
    a_buildGeometry->setEnabled(!busy);
    a_buildMesh->setEnabled(!busy);
    a_compute->setEnabled(!busy);
    a_optimize->setEnabled(!busy);
    a_optimize->setVisible(!optimizationNodes(a_model).empty());
    QString banner;
    const QString shownStudy = a_plotGroup.isEmpty() ? QString() : [this] {
        const Node* g = a_model.find(a_plotGroup);
        return g ? studyTag(g->text(QStringLiteral("study"))) : QString();
    }();
    if (a_view->show() == GraphicsView::Show::Results && !shownStudy.isEmpty() && solutionStale(shownStudy))
        banner = tr("The model changed since this solution was computed: Compute again to see it as it is.");
    a_banner->setText(banner);
    a_banner->setVisible(!banner.isEmpty());
    a_showBox->blockSignals(true);
    a_showBox->setCurrentIndex(int(a_view->show()));
    a_showBox->blockSignals(false);
}

// ------------------------------------------------------------------ What is shown

void MultiphysicsDoc::showGeometry()
{
    a_viewPartial = false;
    showTopology(a_geometry.topology);
    a_view->setShow(GraphicsView::Show::Geometry);
    updateState();
    updateHighlight();
}

qucs_s::fem::GeometryBuild MultiphysicsDoc::showBuiltUpTo(const QString& tag, QString* error)
{
    if (!slowGeometry(a_model)) {
        const std::shared_ptr<ParameterScope> ps = parameters();
        return presentStep(tag, qucs_s::fem::buildGeometry(a_model, *ps, tag), error);
    }
    // (A process flow's: in the background, waited for - again when the
    // model changed under it.)
    for (;;) {
        if (!waitForBuildSlot()) return {};
        const std::shared_ptr<Job> job = startStep(tag, false, {});
        if (!waitFor(job)) return {};
        if (job->superseded && a_model.find(tag)) continue;
        if (job->cancel) {
            if (error) *error = job->superseded ? tr("there is no step %1 now").arg(tag) : tr("cancelled");
            return {};
        }
        return presentStep(tag, job->geometry, error);
    }
}

void MultiphysicsDoc::showStep(const QString& tag, bool whileFocused)
{
    if (a_closed) return;
    if (!slowGeometry(a_model)) {
        showBuiltUpTo(tag);
        return;
    }
    // (Another step on its way: stopped for this one. The geometry at work:
    // this after it.)
    if (a_build) {
        if (a_build->preview && a_build->upTo != tag) {
            a_build->superseded = true;
            a_build->cancel = true;
        }
        a_stepWanted = tag;
        a_stepWantedFocused = whileFocused;
        return;
    }
    const std::shared_ptr<Job> job = startStep(tag, false, {});
    job->preview = true;
    job->done = [this, tag, whileFocused](Job& j) {
        if (whileFocused && a_focus != tag) return;
        if (j.superseded) {
            // (The model changed: built again, if it is still wanted.)
            if (a_model.find(tag) && a_stepWanted.isEmpty()) {
                a_stepWanted = tag;
                a_stepWantedFocused = whileFocused;
            }
            return;
        }
        if (j.cancel) {
            say(tr("Building up to %1 was cancelled.").arg(a_model.find(tag) ? a_model.find(tag)->name() : tag), true);
            return;
        }
        presentStep(tag, j.geometry, nullptr);
    };
}

qucs_s::fem::GeometryBuild MultiphysicsDoc::presentStep(const QString& tag, const GeometryBuild& partial, QString* error)
{
    const Node* n = a_model.find(tag);
    const QString name = n ? n->name() : tag;
    if (!partial.ok()) {
        const Node* at = a_model.find(partial.failedAt);
        const QString why = tr("%1: %2").arg(at ? at->name() : partial.failedAt, partial.errors.value(partial.failedAt));
        say(tr("Up to %1, it stopped at %2").arg(name, why), true);
        if (error) *error = why;
        return partial;
    }
    // (A step's said; the view the state then - the next build shows the
    // whole again.)
    for (const ProcessStepReport& s : partial.processSteps)
        if (s.tag == tag) say(tr("After %1: %2").arg(name, s.said));
    showTopology(partial.topology);
    a_view->setShow(GraphicsView::Show::Geometry);
    a_viewPartial = true;
    updateState();
    return partial;
}

void MultiphysicsDoc::showMesh()
{
    showTopology(a_geometry.topology);
    a_view->setMesh(a_meshStale ? nullptr : a_mesh);
    a_view->setShow(a_meshStale || !a_mesh ? GraphicsView::Show::Geometry : GraphicsView::Show::Mesh);
    if (a_meshStale || !a_mesh) say(tr("No mesh yet: Build Mesh."));
    updateState();
    updateHighlight();
}

void MultiphysicsDoc::fillPlotBox()
{
    const QString current = a_plotBox->currentData().toString();
    a_plotBox->blockSignals(true);
    a_plotBox->clear();
    for (const Node& g : a_model.results().children)
        if (g.type == QLatin1String("plotgroup") || g.type == QLatin1String("plotgroup1d")) a_plotBox->addItem(g.name(), g.tag);
    const int at = a_plotBox->findData(a_plotGroup.isEmpty() ? current : a_plotGroup);
    if (at >= 0) a_plotBox->setCurrentIndex(at);
    a_plotBox->blockSignals(false);
    a_plotBox->setVisible(a_plotBox->count() > 0);
}

bool MultiphysicsDoc::showPlotGroup(const QString& tag, QString* error)
{
    const Node* g = a_model.find(tag);
    if (g && g->type == QLatin1String("plotgroup1d")) return !showGraphs(tag, error).isEmpty();
    if (!g || g->type != QLatin1String("plotgroup")) {
        if (error) {
            QStringList groups;
            for (const Node& n : a_model.results().children)
                if (n.type == QLatin1String("plotgroup") || n.type == QLatin1String("plotgroup1d")) groups << QStringLiteral("%1 (%2)").arg(n.tag, n.name());
            *error = g ? tr("%1 is %2, not a plot group (the plot groups: %3)").arg(tag, g->name(), groups.join(QLatin1String(", ")))
                       : tr("there is no plot group %1 (the plot groups: %2)").arg(tag, groups.isEmpty() ? tr("none") : groups.join(QLatin1String(", ")));
        }
        return false;
    }
    const QString study = studyTag(g->text(QStringLiteral("study")));
    const std::shared_ptr<SolutionSet> set = solutions(study);
    if (!set || set->solutions.empty()) {
        if (error) *error = tr("%1: its study is not computed yet - Compute it").arg(g->name());
        return false;
    }
    // The solution it shows: its time and parameter value.
    QString asked;
    const std::vector<Instance> chosen = instances(*set, false, g->integer(QStringLiteral("point")), g->text(QStringLiteral("time")),
                                                     g->text(QStringLiteral("frequency")), g->integer(QStringLiteral("mode")), &asked);
    if (chosen.empty()) {
        if (error) *error = asked.isEmpty() ? tr("%1: no solution to show").arg(g->name()) : tr("%1: its %2").arg(g->name(), asked);
        return false;
    }
    Solution* sol = select(*set, chosen.front());
    const QString label = chosen.front().label;
    auto scene = std::make_shared<PlotScene>();
    scene->title = g->text(QStringLiteral("title")).isEmpty() ? g->name() : g->text(QStringLiteral("title"));
    const QRectF region = sol->topology().bounds;
    const QColor ink = palette().color(QPalette::Text);
    // Its plots moved by a displacement.
    std::optional<Deformation> deformation;
    for (const Node& p : g->children)
        if (p.type == QLatin1String("deformation") && p.enabled) {
            Deformation d;
            d.x = p.text(QStringLiteral("x"));
            d.y = p.text(QStringLiteral("y"));
            d.scale.reset();
            if (p.text(QStringLiteral("scaling")) == QLatin1String("manual"))
                d.scale = evaluateConstant(p.text(QStringLiteral("scale")), sol->parameters().scope, Dim()).value_or(1);
            deformation = d;
        }
    Deformation* deform = deformation ? &*deformation : nullptr;
    for (const Node& p : g->children) {
        if (!p.enabled) continue;
        if (p.type == QLatin1String("surface")) {
            const QString expr = p.text(QStringLiteral("expression"));
            const QString smoothing = p.text(QStringLiteral("smoothing"));
            scene->values = surfaceData(*sol, expr, p.text(QStringLiteral("unit")), deform,
                                        smoothing == QLatin1String("none")         ? Smoothing::None
                                        : smoothing == QLatin1String("everywhere") ? Smoothing::Everywhere
                                                                                   : Smoothing::Domains);
            if (!scene->values.error.isEmpty()) {
                scene->problems << tr("%1: %2").arg(p.name(), scene->values.error);
                continue;
            }
            if (!scene->values.warning.isEmpty()) scene->problems << tr("%1: %2").arg(p.name(), scene->values.warning);
            scene->surface = true;
            scene->colors = p.text(QStringLiteral("colors"));
            {
                QString why;
                const QString opacity = p.text(QStringLiteral("opacity")).trimmed();
                const std::optional<double> o = evaluateConstant(opacity.isEmpty() ? QStringLiteral("1") : opacity, sol->parameters().scope, Dim(), &why);
                if (!o) scene->problems << tr("%1's opacity: %2").arg(p.name(), why);
                scene->opacity = o ? std::clamp(*o, 0.0, 1.0) : 1.0;
            }
            scene->min = scene->values.min;
            scene->max = scene->values.max;
            if (p.text(QStringLiteral("range")) == QLatin1String("manual")) {
                const std::optional<double> lo = evaluateConstant(p.text(QStringLiteral("min")), sol->parameters().scope, Dim());
                const std::optional<double> hi = evaluateConstant(p.text(QStringLiteral("max")), sol->parameters().scope, Dim());
                if (lo && hi && *hi > *lo) {
                    scene->min = *lo;
                    scene->max = *hi;
                }
            }
            const QString unit = scene->values.unit.name.isEmpty() ? dimName(scene->values.dim) : scene->values.unit.name;
            scene->surfaceLabel = scene->values.dim.isNone() && scene->values.unit.name.isEmpty() ? expr : tr("%1 (%2)").arg(expr, unit);
            if (scene->title == g->name()) scene->title = tr("%1: %2").arg(g->name(), scene->surfaceLabel);
        } else if (p.type == QLatin1String("contour")) {
            const SurfaceData values = surfaceData(*sol, p.text(QStringLiteral("expression")), p.text(QStringLiteral("unit")), deform);
            if (!values.error.isEmpty()) {
                scene->problems << tr("%1: %2").arg(p.name(), values.error);
                continue;
            }
            PlotScene::Contours c;
            c.data = contourData(values, p.integer(QStringLiteral("levels")));
            c.colors = p.text(QStringLiteral("colors"));
            c.color = colorOf(p.text(QStringLiteral("color")), ink);
            if (c.color == QColor(Qt::black) && qucs_s::ink::isDark(palette().color(QPalette::Base))) c.color = ink;
            c.min = values.min;
            c.max = values.max;
            scene->contours.push_back(c);
        } else if (p.type == QLatin1String("arrow")) {
            const QStringList n = p.pair(QStringLiteral("points"));
            const int nx = std::clamp(n.value(0).toInt(), 1, 200), ny = std::clamp(n.value(1).toInt(), 1, 200);
            PlotScene::Arrows a;
            a.data = arrowData(*sol, p.text(QStringLiteral("x")), p.text(QStringLiteral("y")), region, nx, ny);
            if (!a.data.error.isEmpty()) {
                scene->problems << tr("%1: %2").arg(p.name(), a.data.error);
                continue;
            }
            a.color = colorOf(p.text(QStringLiteral("color")), ink);
            if (a.color == QColor(Qt::black) && qucs_s::ink::isDark(palette().color(QPalette::Base))) a.color = ink;
            a.normalized = p.text(QStringLiteral("scaling")) == QLatin1String("normalized");
            a.spacing = std::min(region.width() / nx, region.height() / ny);
            scene->arrows.push_back(a);
        } else if (p.type == QLatin1String("meshplot")) {
            scene->mesh = true;
            // (Read with the parameters.)
            QString why;
            scene->quality = qucs_s::fem::flagIn(p, QStringLiteral("quality"), parameters()->scope, &why);
            if (!why.isEmpty()) scene->problems << tr("%1: %2").arg(p.name(), why);
        } else if (p.type == QLatin1String("rayplot")) {
            const QString tag = p.text(QStringLiteral("physics"));
            const Field* rf = nullptr;
            for (const Field& f : sol->fields())
                if (f.type == QLatin1String("rays") && (tag.isEmpty() || f.tag == tag) && !rf) rf = &f;
            if (!rf) {
                scene->problems << tr("%1: there is no geometrical optics %2 solved").arg(p.name(), tag);
                continue;
            }
            PlotScene::Rays r;
            r.by = p.text(QStringLiteral("by"));
            r.colors = p.text(QStringLiteral("colors"));
            r.single = colorOf(p.text(QStringLiteral("color")), QColor(Qt::red));
            const double unit = sol->mesh().unitScale;
            double most = 0;
            int releases = 1;
            for (const qucs_s::fem::RayPath& path : qucs_s::fem::rayPaths(*rf)) {
                std::vector<QPointF> pts;
                std::vector<double> power;
                for (const auto& pt : path.points) {
                    pts.emplace_back(pt[0] / unit, pt[1] / unit);
                    power.push_back(pt[2]);
                    most = std::max(most, pt[2]);
                }
                r.paths.push_back(std::move(pts));
                r.power.push_back(std::move(power));
                r.lambda.push_back(path.lambda);
                r.release.push_back(path.index);
                releases = std::max(releases, path.index);
            }
            r.min = r.by == QLatin1String("release") ? 1 : 0;
            r.max = r.by == QLatin1String("release") ? releases : most;
            scene->rays.push_back(std::move(r));
        }
    }
    if (!label.isEmpty()) scene->title += QStringLiteral(" - ") + label;
    if (deform && deform->used != 0) scene->title += tr(" (deformed %1×)").arg(formatNumber(deform->used, 3));
    if (solutionStale(study)) scene->title += tr(" (an old solution)");
    a_scene = scene;
    a_plotGroup = tag;
    a_instanceLabel = label;
    showTopology(sol->meshPtr()->topology);
    a_view->setMesh(sol->meshPtr());
    a_view->setPlot(scene);
    a_view->setShow(GraphicsView::Show::Results);
    a_locator.reset();
    fillPlotBox();
    fillInstanceBox();
    updateState();
    updateHighlight();
    return true;
}

void MultiphysicsDoc::fillInstanceBox()
{
    a_instanceBox->blockSignals(true);
    a_instanceBox->clear();
    const Node* g = a_plotGroup.isEmpty() ? nullptr : a_model.find(a_plotGroup);
    const std::shared_ptr<SolutionSet> set = g ? solutions(g->text(QStringLiteral("study"))) : nullptr;
    if (set && a_view->show() == GraphicsView::Show::Results) {
        const std::vector<Instance> all = instances(*set, true);
        if (all.size() > 1)
            for (const Instance& in : all) {
                // (Its settings: the point from 1, the time in seconds or the
                // frequency in Hz.)
                const QString time = in.snapshot >= 0 ? QString::number(in.time, 'g', 17) : QString();
                const bool f = set->solutions[std::size_t(in.point)]->frequencyDomain;
                a_instanceBox->addItem(in.label, QStringList{QString::number(in.point + 1), time,
                                                             f ? QStringLiteral("frequency") : QStringLiteral("time"), QString::number(in.mode)});
                if (in.label == a_instanceLabel) a_instanceBox->setCurrentIndex(a_instanceBox->count() - 1);
            }
    }
    a_instanceBox->blockSignals(false);
    a_instanceBox->setVisible(a_instanceBox->count() > 1);
}

void MultiphysicsDoc::focusNode(const QString& tag)
{
    a_focus = tag;
    const Node* n = a_model.find(tag);
    if (n) {
        const NodeKind* k = n->kind();
        const QString group = k ? k->group : QString();
        if (n->type == QLatin1String("plotgroup")) {
            QString why;
            if (!showPlotGroup(tag, &why)) {
                say(why);
                showGeometry();
            }
        } else if (group == QLatin1String("plot")) {
            int at = -1;
            Model copy = a_model;
            if (Node* parent = copy.parentOf(tag, &at)) {
                QString why;
                if (!showPlotGroup(parent->tag, &why)) say(why);
            }
        } else if (n->type == QLatin1String("mesh") || group == QLatin1String("mesh")) {
            showMesh();
        } else if (group == QLatin1String("process")) {
            // A process step: the structure as it leaves it (a flow's built
            // in the background, shown if it is still the one chosen).
            showStep(tag, true);
        } else if (group == QLatin1String("derived")) {
            if (a_view->show() != GraphicsView::Show::Results) showGeometry();
            evaluate(tag);
            a_bottom->setCurrentWidget(a_table);
        } else if (n->type == QLatin1String("optimization")) {
            a_shownOptimization = tag;
            updateOptimizationPage();
            showOptimizationPage();
        } else if (n->type == QLatin1String("convergence")) {
            a_shownConvergence = tag;
            updateConvergencePage();
            showConvergencePage();
        } else if ((a_view->show() != GraphicsView::Show::Geometry || a_viewPartial)
                   && (group == QLatin1String("geometry") || group == QLatin1String("material") || group == QLatin1String("physics")
                       || group == QLatin1String("es") || group == QLatin1String("ec") || group == QLatin1String("ht")
                       || group == QLatin1String("selection") || n->type == QLatin1String("geometry")
                       || n->type == QLatin1String("materials"))) {
            showGeometry();
        }
    }
    updateHighlight();
    emit focusChanged(tag);
}

void MultiphysicsDoc::updateHighlight()
{
    const Node* n = a_model.find(a_focus);
    std::shared_ptr<const Topology> topology = a_view->topology();
    if (!n || !topology) {
        a_view->setHighlight(Level::None, {});
        a_view->setPickLevel(Level::None);
        a_view->setMarks({});
        return;
    }
    // A point source: where it is.
    QVector<QPointF> marks;
    if (n->type == QLatin1String("waves/dipole") || n->type == QLatin1String("waves/linecurrent")) {
        Expression::Options inUnit;
        inUnit.lengthUnit = topology->unitScale;
        inUnit.numbersAreLengths = true;
        const QStringList at = n->pair(QStringLiteral("position"));
        const Expression x = Expression::compile(at.value(0), parameters()->scope, inUnit);
        const Expression y = Expression::compile(at.value(1), parameters()->scope, inUnit);
        if (x.isValid() && x.isConstant() && y.isValid() && y.isConstant()) marks << QPointF(x.constant(), y.constant());
    }
    a_view->setMarks(marks);
    const NodeKind* k = n->kind();
    Level level = k ? k->selection : Level::None;
    QJsonObject rule = n->selection();
    if (n->props.contains(QStringLiteral("level")) || (k && k->property(QStringLiteral("level"))))
        if (k && k->property(QStringLiteral("selection"))) level = levelOf(n->text(QStringLiteral("level")));
    if (k && k->group == QLatin1String("geometry") && !n->label.isEmpty() && topology->objectNames.contains(n->label)) {
        // A geometry feature: its object's domains.
        level = Level::Domain;
        rule = QJsonObject{{QStringLiteral("objects"), QJsonArray{n->label}}};
    }
    if (!k || !k->property(QStringLiteral("selection"))) {
        if (!(k && k->group == QLatin1String("geometry"))) level = Level::None;
    }
    // A process step: its region's domains; a flow (a step) of a layout:
    // a click shows where on it.
    bool probe = false;
    if (k && k->group == QLatin1String("process")) {
        level = Level::None;
        if (processStepMakesRegion(n->type) && topology->objectNames.contains(n->label.isEmpty() ? n->tag : n->label)) {
            level = Level::Domain;
            rule = QJsonObject{{QStringLiteral("only"), QJsonArray{n->label.isEmpty() ? n->tag : n->label}}};
        }
        int at = -1;
        const Node* flow = a_model.parentOf(n->tag, &at);
        probe = flow && !flow->text(QStringLiteral("file")).trimmed().isEmpty();
    } else if (n->type == QLatin1String("process")) {
        probe = !n->text(QStringLiteral("file")).trimmed().isEmpty();
    }
    QVector<int> picked;
    if (level != Level::None) {
        QString why;
        picked = resolveSelection(*topology, a_model, level, rule, &why);
    }
    a_view->setHighlight(level, picked);
    const bool pickable = a_picking && k && k->property(QStringLiteral("selection")) && level != Level::None;
    a_view->setPickLevel(probe ? Level::Domain : pickable ? level : Level::None);
}

std::optional<QLineF> MultiphysicsDoc::flowCut(const Node& flow) const
{
    if (flow.text(QStringLiteral("file")).trimmed().isEmpty()) return std::nullopt;
    const std::shared_ptr<ParameterScope> ps = const_cast<MultiphysicsDoc*>(this)->parameters();
    Expression::Options options;
    options.lengthUnit = 1e-6;
    options.numbersAreLengths = true;
    auto um = [&](const QString& text) -> std::optional<double> {
        const Expression e = Expression::compile(text, ps->scope, options);
        if (!e.isValid() || !e.isConstant()) return std::nullopt;
        return e.constant();
    };
    const QStringList a = flow.pair(QStringLiteral("start")), b = flow.pair(QStringLiteral("end"));
    const auto x0 = um(a.value(0)), y0 = um(a.value(1)), x1 = um(b.value(0)), y1 = um(b.value(1));
    if (!x0 || !y0 || !x1 || !y1) return std::nullopt;
    return QLineF(*x0, *y0, *x1, *y1);
}

LayoutDoc* MultiphysicsDoc::flowLayout(const QString& flowTag, QString* error)
{
    auto fail = [&](const QString& why) -> LayoutDoc* {
        if (error) *error = why;
        return nullptr;
    };
    const Node* flow = a_model.find(flowTag);
    if (!flow || flow->type != QLatin1String("process")) return fail(tr("there is no process flow %1").arg(flowTag));
    QString file = flow->text(QStringLiteral("file")).trimmed();
    if (file.isEmpty()) return fail(tr("%1 has no layout: its window is typed in").arg(flow->name()));
    if (QFileInfo(file).isRelative()) {
        if (getDocName().isEmpty()) return fail(tr("%1 is relative to the model's folder: save the model first").arg(file));
        file = QFileInfo(getDocName()).absoluteDir().absoluteFilePath(file);
    }
    if (a_App == nullptr) return fail(tr("no window"));
    QucsDoc* d = a_App->findDoc(file);
    if (d == nullptr) {
        const QString here = getDocName();
        if (!a_App->gotoPage(file)) return fail(tr("%1 could not be opened").arg(QFileInfo(file).fileName()));
        d = a_App->findDoc(file);
        if (!here.isEmpty()) a_App->gotoPage(here);
    }
    auto* layout = dynamic_cast<LayoutDoc*>(d);
    return layout ? layout : fail(tr("%1 is not a layout").arg(QFileInfo(file).fileName()));
}

bool MultiphysicsDoc::cutAlongRuler(const QString& flowTag, QString* error)
{
    const Node* flow = a_model.find(flowTag);
    if (!flow || flow->type != QLatin1String("process")) {
        if (error) *error = tr("there is no process flow %1").arg(flowTag);
        return false;
    }
    // Its layout's tab; with none, a layout open in front.
    LayoutDoc* layout = nullptr;
    if (!flow->text(QStringLiteral("file")).trimmed().isEmpty()) layout = flowLayout(flowTag, error);
    if (!layout && a_App)
        for (QucsDoc* d : a_App->allDocuments())
            if (auto* l = dynamic_cast<LayoutDoc*>(d)) {
                layout = l;
                break;
            }
    if (!layout) {
        if (error) *error = tr("no layout is open: open one and draw a ruler across it");
        return false;
    }
    if (layout->view()->rulers().isEmpty()) {
        if (error) *error = tr("%1 has no ruler: draw one across it (its Ruler tool)").arg(QFileInfo(layout->getDocName()).fileName());
        return false;
    }
    const QLineF cut = layout->view()->rulers().last();
    QString file = QFileInfo(layout->getDocName()).absoluteFilePath();
    if (!getDocName().isEmpty()) {
        const QString relative = QFileInfo(getDocName()).absoluteDir().relativeFilePath(file);
        if (!relative.startsWith(QLatin1String(".."))) file = relative;
    }
    const QString cell = layout->shownCellName();
    auto num = [](double v) { return formatNumber(v, 12); };
    return editNode(flowTag, [file, cell, cut, &num](Node& node) {
        node.props.insert(QStringLiteral("file"), file);
        node.props.insert(QStringLiteral("cell"), cell);
        node.props.insert(QStringLiteral("start"), QJsonArray{num(cut.x1()), num(cut.y1())});
        node.props.insert(QStringLiteral("end"), QJsonArray{num(cut.x2()), num(cut.y2())});
    }, tr("Cut along the ruler"), error);
}

bool MultiphysicsDoc::showMaskInLayout(const QString& stepTag, QString* error)
{
    int at = -1;
    const Node* step = a_model.find(stepTag);
    const Node* flow = a_model.parentOf(stepTag, &at);
    if (!step || !flow || flow->type != QLatin1String("process") || step->text(QStringLiteral("mask")) != QLatin1String("layer")) {
        if (error) *error = tr("%1's mask is not a layout's layer").arg(step ? step->name() : stepTag);
        return false;
    }
    LayoutDoc* layout = flowLayout(flow->tag, error);
    if (!layout) return false;
    LayoutLayer key;
    if (!layoutLayerNamed(step->text(QStringLiteral("layer")), layout->getDocName(), &key)) {
        if (error) *error = tr("%1 is not a layer of %2").arg(step->text(QStringLiteral("layer")), QFileInfo(layout->getDocName()).fileName());
        return false;
    }
    if (!layout->showLayerAlone(qucs_s::layout::LayerKey{key.layer, key.datatype}, flowCut(*flow).value_or(QLineF()))) {
        if (error) *error = tr("%1 has no layer %2").arg(QFileInfo(layout->getDocName()).fileName(), key.text());
        return false;
    }
    if (a_App) a_App->gotoPage(layout->getDocName());
    return true;
}

int MultiphysicsDoc::makeFlowMaterials(const QString& flowTag)
{
    const Node* flow = a_model.find(flowTag);
    if (!flow) return 0;
    Model m = a_model;
    const QList<Node> made = processMaterialNodes(m, *flow);
    int changed = 0;
    for (const Node& n : made) {
        // (A material of the model of that library entry, on regions by
        // name: those added to it - not a second one.)
        Node* same = nullptr;
        for (Node& mat : m.materials().children)
            if (mat.selection().contains(QStringLiteral("only"))
                && ((!n.text(QStringLiteral("library")).isEmpty() && mat.text(QStringLiteral("library")) == n.text(QStringLiteral("library")))
                    || (n.text(QStringLiteral("library")).isEmpty() && !n.label.isEmpty() && mat.label == n.label)))
                same = &mat;
        if (same) {
            QJsonArray only = same->selection().value(QStringLiteral("only")).toArray();
            for (const QJsonValue& v : n.selection().value(QStringLiteral("only")).toArray())
                if (!only.contains(v)) only.append(v);
            same->props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), only}});
        } else {
            m.add(m.materials().tag, n);
        }
        ++changed;
    }
    if (changed > 0) setModel(m, tr("Materials of %1").arg(flow->name()));
    return changed;
}

void MultiphysicsDoc::setPicking(bool pick)
{
    a_picking = pick;
    updateHighlight();
}

void MultiphysicsDoc::picked(Level level, int entity)
{
    if (entity < 0 || a_focus.isEmpty()) return;
    const Node* n = a_model.find(a_focus);
    std::shared_ptr<const Topology> topology = a_view->topology();
    if (!n || !topology) return;
    // A process flow's (a step's): the point clicked shown on its layout,
    // along the cut - the shape there selected.
    if (n->type == QLatin1String("process") || (n->kind() && n->kind()->group == QLatin1String("process"))) {
        int at = -1;
        const Node* flow = n->type == QLatin1String("process") ? n : a_model.parentOf(a_focus, &at);
        if (flow == nullptr) return;
        const std::optional<QLineF> cut = flowCut(*flow);
        QString why;
        LayoutDoc* layout = cut ? flowLayout(flow->tag, &why) : nullptr;
        if (!layout) {
            if (!why.isEmpty()) say(why);
            return;
        }
        // x along the cut from its start (or its middle), the model's unit.
        const double um = topology->unitScale / 1e-6;
        const double shift = flow->text(QStringLiteral("origin")) == QLatin1String("center") ? cut->length() / 2 : 0;
        const double t = a_lastPointer.x() * um + shift;
        const QPointF p = cut->pointAt(std::clamp(t / cut->length(), 0.0, 1.0));
        layout->probe(p, *cut);
        say(tr("x = %1 µm along the cut: (%2, %3) µm in the layout").arg(formatNumber(t, 6), formatNumber(p.x(), 6), formatNumber(p.y(), 6)));
        if (a_App) a_App->gotoPage(layout->getDocName());
        return;
    }
    // The selection as numbers, the one clicked in or out.
    QString why;
    QVector<int> now = resolveSelection(*topology, a_model, level, n->selection(), &why);
    if (now.contains(entity)) now.removeAll(entity);
    else now.append(entity);
    std::sort(now.begin(), now.end());
    QJsonArray numbers;
    for (int e : now) numbers.append(e + 1);
    const QString what = levelName(level);
    editNode(a_focus, [numbers](Node& node) { node.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), numbers}}); },
             tr("Pick %1 %2").arg(what).arg(entity + 1));
}

DerivedResult MultiphysicsDoc::evaluate(const QString& tag)
{
    DerivedResult out;
    const Node* n = a_model.find(tag);
    if (!n) {
        out.error = tr("there is no node %1").arg(tag);
        return out;
    }
    const QString asked = n->text(QStringLiteral("study"));
    std::shared_ptr<SolutionSet> set = solutions(asked);
    if (!set || set->solutions.empty()) {
        out.error = tr("%1: its study is not computed yet").arg(n->name());
        return out;
    }
    // At each solution it asks for: each output time, each parameter value.
    // (Chosen: at each, the mode its step chose; automatic: so where a step
    // chose one.)
    const QString which = n->text(QStringLiteral("solutions"));
    const bool all = which != QLatin1String("selected");
    auto evaluateIn = [n, all, which](const SolutionSet& in) {
        const int mode = all ? modesAsked(in, which) : 0;
        DerivedResult r;
        // (A global's rows at each output - time, frequency, photon energy,
        // mode - of a point, to give it once for the point where it is the
        // same at each: a spectrum's qw.Eb at its 301 energies.)
        struct Row {
            int point;
            QString name;
            int index;
        };
        std::vector<Row> rows;
        std::vector<Instance> each = instances(in, all, 0, {}, {}, mode);
        // (A whole run's value - Harmonics, of all its times -: once a point,
        // named by it. It was listed at each output time, 4941 values of
        // which fem_solve showed the last 40, H1 and H2 not among them.)
        if (n->type == QLatin1String("harmonics")) {
            std::vector<Instance> once;
            for (const Instance& at : each)
                if (once.empty() || once.back().point != at.point) once.push_back(at);
                else once.back() = at;
            for (Instance& at : once) at.label = std::size_t(at.point) < in.solutions.size() && in.solutions.size() > 1 ? in.solutions[std::size_t(at.point)]->label : QString();
            each = once;
        }
        std::vector<DerivedResult> ones(each.size());
        std::vector<char> found(each.size(), 0);
        for (std::size_t i = 0; i < each.size(); ++i)
            if (Solution* sol = select(in, each[i])) {
                ones[i] = evaluateDerived(*sol, *n);
                found[i] = 1;
            }
        // (A perturbation along a sweep: its phase and VπL from the first point.)
        if (n->type == QLatin1String("perturbation")) perturbationAlongSweep(in, each, *n, ones);
        for (std::size_t i = 0; i < each.size(); ++i) {
            if (!found[i]) continue;
            const Instance& at = each[i];
            const DerivedResult& one = ones[i];
            for (DerivedValue v : one.values) {
                if (n->type == QLatin1String("global") && at.snapshot >= 0) rows.push_back({at.point, v.name, int(r.values.size())});
                if (!at.label.isEmpty()) v.name = at.label + QStringLiteral(": ") + v.name;
                r.values << v;
            }
            if (r.note.isEmpty()) r.note = one.note;
            if (r.error.isEmpty() && !one.error.isEmpty()) r.error = at.label.isEmpty() ? one.error : at.label + QStringLiteral(": ") + one.error;
        }
        std::map<std::pair<int, QString>, std::vector<int>> byPoint;
        for (const Row& row : rows) byPoint[{row.point, row.name}].push_back(row.index);
        std::vector<char> dropped(std::size_t(r.values.size()), 0);
        bool once = false;
        for (const auto& [key, indices] : byPoint) {
            if (indices.size() < 2) continue;
            bool same = true;
            for (int k : indices) same = same && r.values[k].value == r.values[indices.front()].value;
            if (!same) continue;
            const QString label = std::size_t(key.first) < in.solutions.size() ? in.solutions[std::size_t(key.first)]->label : QString();
            r.values[indices.front()].name = label.isEmpty() ? key.second : label + QStringLiteral(": ") + key.second;
            for (std::size_t k = 1; k < indices.size(); ++k) dropped[std::size_t(indices[k])] = 1;
            once = true;
        }
        if (once) {
            QList<DerivedValue> kept;
            for (int k = 0; k < r.values.size(); ++k)
                if (!dropped[std::size_t(k)]) kept << r.values[k];
            r.values = kept;
            if (r.note.isEmpty()) r.note = tr("a value the same at each output of a point (each time, frequency, photon energy or mode) is given once for the point");
        }
        return r;
    };
    out = evaluateIn(*set);
    // No study given and the first has not what it reads (a mode's emw.neff):
    // the first computed study that has.
    if (asked.trimmed().isEmpty() && out.values.isEmpty() && out.error.contains(QLatin1String("is not a parameter, a variable or a function"))) {
        const QString first = studyTag(QString());
        bool found = false;
        for (const Node* st : a_model.studies()) {
            if (st->tag == first) continue;
            const std::shared_ptr<SolutionSet> other = solutions(st->tag);
            if (!other || other->solutions.empty()) continue;
            DerivedResult r = evaluateIn(*other);
            if (!r.values.isEmpty() && r.error.isEmpty()) {
                out = r;
                out.note = tr("of %1: the first study has not what it reads").arg(st->name());
                found = true;
                break;
            }
        }
        if (!found) {
            const Node* st = a_model.find(first);
            out.error += tr(" (in %1, the first study: give it its Study)").arg(st ? st->name() : first);
        }
    }
    // Its rows in the table, in place of its last.
    for (int r = a_table->rowCount() - 1; r >= 0; --r)
        if (a_table->item(r, 0) && a_table->item(r, 0)->data(Qt::UserRole).toString() == tag) a_table->removeRow(r);
    for (const DerivedValue& v : out.values) {
        const int r = a_table->rowCount();
        a_table->insertRow(r);
        auto* name = new QTableWidgetItem(n->name());
        name->setData(Qt::UserRole, tag);
        a_table->setItem(r, 0, name);
        a_table->setItem(r, 1, new QTableWidgetItem(v.name));
        a_table->setItem(r, 2, new QTableWidgetItem(v.text));
    }
    if (!out.error.isEmpty()) say(tr("%1: %2").arg(n->name(), out.error), out.values.isEmpty());
    else if (!out.note.isEmpty()) say(tr("%1: %2").arg(n->name(), out.note));
    a_table->resizeColumnsToContents();
    return out;
}

namespace {

/// A coordinate of the geometry: an expression in its unit (a plain number
/// is one), of the parameters.
std::optional<double> coordinate(const QJsonValue& v, const Solution& s, QString* why)
{
    const QString text = v.isDouble() ? formatNumber(v.toDouble(), 15) : v.toString();
    Expression::Options options;
    options.lengthUnit = s.topology().unitScale;
    options.numbersAreLengths = true;
    const Expression e = Expression::compile(text, s.parameters().scope, options);
    if (!e.isValid() || !e.isConstant()) {
        *why = QCoreApplication::translate("MultiphysicsDoc", "the coordinate %1: %2").arg(text, e.isValid() ? QCoreApplication::translate("MultiphysicsDoc", "not a constant") : e.error());
        return std::nullopt;
    }
    return e.constant();
}

} // namespace

QString MultiphysicsDoc::showGraphs(const QString& tag, QString* error, bool open, QStringList* removed, QStringList* kept)
{
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return QString();
    };
    const Node* g = a_model.find(tag);
    if (!g || g->type != QLatin1String("plotgroup1d")) return fail(tr("there is no 1D plot group %1").arg(tag));
    const std::shared_ptr<SolutionSet> set = solutions(g->text(QStringLiteral("study")));
    if (!set || set->solutions.empty()) return fail(tr("%1: its study is not computed yet - Compute it").arg(g->name()));
    // One point locator a mesh, not one a point and a solution: a study in
    // time has every snapshot on one mesh. (The solutions held by set
    // while it is drawn.)
    std::unordered_map<const Mesh*, std::unique_ptr<Locator>> locators;
    auto locatorOf = [&locators](const Solution& s) -> const Locator& {
        std::unique_ptr<Locator>& l = locators[&s.mesh()];
        if (!l) l = std::make_unique<Locator>(s.mesh());
        return *l;
    };
    using qucs_s::dataset::Variable;
    QList<Variable> vars;
    QSet<QString> names;
    QStringList traces;
    auto unique = [&](const QString& wanted) {
        const QString base = qucs_s::dataimport::safeName(wanted);
        QString n = base;
        for (int i = 2; names.contains(n); ++i) n = base + QLatin1Char('_') + QString::number(i);
        names.insert(n);
        return n;
    };
    // What the graphs run over: the output times or frequencies, the modes,
    // the sweep (stored the time or the mode the faster) - each axis of more
    // than one value: one of one says nothing, and a data display drawing
    // over it draws nothing (a sweep's C-V curve at its one frequency).
    // (A mode analysis's chosen mode alone, where asked - or, automatic,
    // where its step chose one: no axis of modes then.)
    const int modeAsked = modesAsked(*set, g->text(QStringLiteral("modes")));
    const std::vector<Instance> every = instances(*set, true, 0, {}, {}, modeAsked);
    QStringList outer;
    // Each variable's unit as its values are written - an axis's own (eV, a
    // band's k in 1/nm as qw.k is shown, s, Hz, a sweep's parameter's SI
    // one), a trace's as its graph shows it - said in the dataset.
    QJsonObject unitsOf;
    enum class Axis { Steps, Frequency, Mode, Sweep };   // (Steps: the output times, frequencies, energies)
    QList<Axis> kinds;
    const Solution& first = *set->solutions.front();
    bool modesEven = false;
    if (first.modeAnalysis && first.snapshotCount() > 0) {
        // Modes at each frequency: the mode faster, when each frequency has
        // as many.
        QList<double> frequencies;
        QMap<double, int> counts;
        for (int k = 0; k < first.snapshotCount(); ++k) {
            const double f = first.snapshotFrequency(k);
            if (!frequencies.contains(f)) frequencies << f;
            ++counts[f];
        }
        const int perFrequency = counts.isEmpty() ? 0 : modeAsked < 0 ? 1 : counts.first();
        modesEven = true;
        for (int c : counts) modesEven = modesEven && (modeAsked < 0 || c == perFrequency);
        if (modesEven) {
            if (perFrequency > 1) {
                Variable m;
                m.name = unique(first.quantumStates ? QStringLiteral("state") : QStringLiteral("mode"));
                m.independent = true;
                for (int k = 1; k <= perFrequency; ++k) m.re << k;
                outer << m.name;
                kinds << Axis::Mode;
                vars << m;
            }
            if (frequencies.size() > 1) {
                Variable f;
                f.name = unique(QStringLiteral("frequency"));
                f.independent = true;
                for (double v : frequencies) f.re << v;
                unitsOf.insert(f.name, QStringLiteral("Hz"));
                outer << f.name;
                kinds << Axis::Frequency;
                vars << f;
            }
        }
    }
    if (first.snapshotCount() > 1 && !modesEven) {
        Variable t;
        // (A spectrum's by the photon's energy in eV, or its wavelength.)
        const int photon = first.frequencyDomain ? first.photonAxis : 0;
        t.name = unique(first.modeAnalysis ? QStringLiteral("solution")
                        : photon == 1     ? QStringLiteral("photon_energy")
                        : photon == 2     ? QStringLiteral("wavelength")
                        : photon == 3     ? QStringLiteral("k")
                                          : first.snapshotName());
        t.independent = true;
        for (int k = 0; k < first.snapshotCount(); ++k) {
            const double f = first.snapshotValue(k);
            t.re << (first.modeAnalysis ? double(k + 1)
                     : photon == 1      ? 6.62607015e-34 * f / 1.602176634e-19
                     : photon == 2      ? (f > 0 ? 299792458.0 / f : 0)
                     : photon == 3      ? f * 1e-9   // (1/nm, as qw.k)
                                        : f);
        }
        if (!first.modeAnalysis)
            unitsOf.insert(t.name, photon == 1                ? QStringLiteral("eV")
                                   : photon == 2              ? QStringLiteral("m")
                                   : photon == 3              ? QStringLiteral("1/nm")
                                   : first.frequencyDomain    ? QStringLiteral("Hz")
                                   : first.biasAxis           ? QStringLiteral("V")
                                                              : QStringLiteral("s"));
        outer << t.name;
        kinds << (first.modeAnalysis ? Axis::Mode : Axis::Steps);   // (modes found unevenly: an index)
        vars << t;
    }
    if (set->solutions.size() > 1) {
        // The sweep's axes: each parameter of more than one value, by its
        // name - of all their combinations (the last the faster) an axis
        // each, I_C over V_CE a curve per V_BE; of one parameter changing,
        // its own (V_CE, a V_BE of one value beside it). Of several changing
        // together (specified combinations): an index.
        const std::size_t count = set->solutions.size();
        struct Along {
            QString name;
            QList<double> values;   // each once, as first met
            std::size_t stride = 1;
        };
        QList<Along> changing;
        for (const QString& name : set->swept) {
            Along a{name, {}, 1};
            for (const auto& s : set->solutions) {
                const double v = s->sweptValues.value(name);
                if (!a.values.contains(v)) a.values << v;
            }
            if (a.values.size() > 1) changing << a;
        }
        bool grid = !changing.isEmpty();
        if (changing.size() == 1) {
            changing.front().values.clear();
            for (const auto& s : set->solutions) changing.front().values << s->sweptValues.value(changing.front().name);
        } else {
            std::size_t stride = 1;
            for (auto a = changing.rbegin(); a != changing.rend(); ++a) {
                a->stride = stride;
                stride *= std::size_t(a->values.size());
            }
            grid = grid && stride == count;
            for (std::size_t i = 0; grid && i < count; ++i)
                for (const Along& a : changing)
                    if (set->solutions[i]->sweptValues.value(a.name) != a.values.at(qsizetype(i / a.stride % std::size_t(a.values.size())))) grid = false;
        }
        if (grid) {
            for (auto a = changing.crbegin(); a != changing.crend(); ++a) {
                Variable p;
                p.name = unique(a->name);
                p.independent = true;
                for (double v : a->values) p.re << v;
                const QString u = dimName(first.parameters().dims.value(a->name));
                if (u != QLatin1String("1")) unitsOf.insert(p.name, u);
                outer << p.name;
                kinds << Axis::Sweep;
                vars << p;
            }
        } else {
            Variable p;
            p.name = unique(QStringLiteral("sweep"));
            p.independent = true;
            for (std::size_t i = 0; i < count; ++i) p.re << double(i + 1);
            outer << p.name;
            kinds << Axis::Sweep;
            vars << p;
        }
    }
    // The axes must span what is written. A mode analysis finds the modes
    // it finds: where a sweep's point kept fewer of them - one below
    // cutoff, one outside the polarization or the loss asked for - the
    // grid of its axes is short of the values, and five values were
    // written under a header saying three; which value was which mode then
    // moved with the run. Where the axes do not
    // fit, or the modes are not the same in number at every frequency, the
    // values go against their own number with the frequency, the mode and
    // the parameters swept written beside them - so the header says what
    // is there, in the order it is there.
    QString uneven;
    {
        std::size_t spanned = 1;
        for (const QString& name : std::as_const(outer))
            for (const Variable& v : vars)
                if (v.independent && v.name == name) spanned *= std::size_t(std::max<qsizetype>(v.re.size(), 0));
        const bool unevenModes = first.modeAnalysis && first.snapshotCount() > 0 && !modesEven;
        if (!outer.isEmpty() && (spanned != every.size() || unevenModes)) {
            if (spanned != every.size())
                uneven = tr("its %1 solutions do not fill the axes %2 (%3 values): each is written against its own number")
                             .arg(every.size())
                             .arg(outer.join(QLatin1String(" x ")))
                             .arg(spanned);
            else
                uneven = tr("the modes found are not the same in number at every frequency: each solution is written against its "
                            "own number");
            vars.clear();
            names.clear();
            outer.clear();
            kinds.clear();
            unitsOf = QJsonObject();
            Variable index;
            index.name = unique(QStringLiteral("solution"));
            index.independent = true;
            for (std::size_t i = 0; i < every.size(); ++i) index.re << double(i + 1);
            outer << index.name;
            kinds << Axis::Steps;
            vars << index;
            // What each of them is, over that number.
            const auto column = [&](const QString& name, const QString& unit, const std::function<double(const Instance&)>& value) {
                Variable v;
                v.name = unique(name);
                v.dependencies = outer;
                for (const Instance& in : every) v.re << value(in);
                if (!unit.isEmpty() && unit != QLatin1String("1")) unitsOf.insert(v.name, unit);
                vars << v;
            };
            if (first.snapshotCount() > 0)
                column(first.snapshotName(),
                       first.frequencyDomain ? QStringLiteral("Hz") : first.biasAxis ? QStringLiteral("V") : QStringLiteral("s"),
                       [](const Instance& in) { return in.time; });
            if (first.modeAnalysis)
                column(first.quantumStates ? QStringLiteral("state") : QStringLiteral("mode"), QString(),
                       [](const Instance& in) { return double(in.mode); });
            for (const QString& swept : set->swept)
                column(swept, dimName(first.parameters().dims.value(swept)), [&set, &swept](const Instance& in) {
                    return set->solutions[std::size_t(in.point)]->sweptValues.value(swept);
                });
        }
    }
    // The order a global's and a point's are shown in, a data display drawing
    // over the first: the sweep, a mode analysis's frequencies, a frequency
    // step's, the modes last - an index against the bias, a curve per mode;
    // C against the voltage, a curve per frequency. A transient's times and
    // a spectrum's energies first, read over their own axis (a curve per
    // parameter value). The plot group's Plot against may choose otherwise.
    QList<int> order;
    {
        const QString against = g->text(QStringLiteral("against"));
        const bool ownAxis = !first.frequencyDomain || first.photonAxis > 0;
        auto rank = [&](Axis a) {
            if (against == QLatin1String("steps")) return a == Axis::Steps ? 0 : a == Axis::Frequency ? 1 : a == Axis::Mode ? 2 : 3;
            if (against != QLatin1String("sweep") && ownAxis) return a == Axis::Steps ? 0 : a == Axis::Sweep ? 1 : a == Axis::Frequency ? 2 : 3;
            return a == Axis::Sweep ? 0 : a == Axis::Frequency ? 1 : a == Axis::Steps ? 2 : 3;
        };
        for (int i = 0; i < int(outer.size()); ++i) order << i;
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return rank(kinds[a]) < rank(kinds[b]); });
    }
    // (Of one solution at rest: an index of one.)
    auto outerOrIndex = [&]() {
        if (!outer.isEmpty()) return outer;
        if (!names.contains(QStringLiteral("solution"))) {
            Variable i;
            i.name = unique(QStringLiteral("solution"));
            i.independent = true;
            i.re << 1;
            vars << i;
        }
        return QStringList{QStringLiteral("solution")};
    };
    QString asked;
    const std::vector<Instance> chosen = instances(*set, false, g->integer(QStringLiteral("point")), g->text(QStringLiteral("time")),
                                                     g->text(QStringLiteral("frequency")), g->integer(QStringLiteral("mode")), &asked);
    QStringList problems;
    if (!uneven.isEmpty()) problems << uneven;
    if (!asked.isEmpty()) problems << tr("%1: its %2").arg(g->name(), asked);
    // Against a global (x): its one axis's values each solution's value of
    // it - a laser's light against its current, not its voltage.
    if (const QString xText = g->text(QStringLiteral("x")).trimmed(); !xText.isEmpty()) {
        // (An x that does not read is the plot's error: it was drawn against
        // its axis, said in the messages alone - the update check of 110e8b9.)
        if (outer.size() != 1)
            return fail(tr("%1: its x (%2) takes the place of its one axis - it has %3").arg(g->name(), xText).arg(outer.size()));
        {
            QVector<double> xs;
            QString unit;
            for (const Instance& in : every) {
                Solution* sol = select(*set, in);
                const Expression e = Expression::compile(xText, sol->scope());
                if (!e.isValid() || !e.isConstant())
                    return fail(tr("%1: its x, %2, is %3").arg(g->name(), xText, e.isValid() ? tr("not a global - a value of each solution") : e.error()));
                QString unitWhy;
                const DisplayUnit du = displayUnitOf(*sol, xText, g->text(QStringLiteral("xunit")), e.dim(), &unitWhy);
                if (!unitWhy.isEmpty()) return fail(tr("%1: its x's unit: %2").arg(g->name(), unitWhy));
                xs << (e.constant() - du.offset) / du.scale;
                if (unit.isEmpty()) unit = du.name.isEmpty() ? dimName(e.dim()) : du.name;
            }
            for (Variable& v : vars)
                if (v.name == outer.front() && xs.size() == v.re.size()) {
                    const QString name = unique(xText);
                    unitsOf.remove(v.name);
                    unitsOf.insert(name, unit);
                    v.name = name;
                    v.re = xs;
                    outer.front() = name;
                }
        }
    }
    // The y axis's words: each trace's name and unit - "semi.Ckk (pF)", a
    // label's own as it says it ("Loss (dB/cm)"); none when no trace has a
    // unit (each then named in its colour, as before).
    QStringList axisWords;
    bool anyUnit = false;
    auto axisWord = [&](const QString& name, const QString& unit) {
        const QString u = unit.trimmed() == QLatin1String("1") ? QString() : unit.trimmed();
        anyUnit = anyUnit || !u.isEmpty();
        const bool told = name.contains(QLatin1Char('(') + u + QLatin1Char(')')) || name.contains(QLatin1Char('[') + u + QLatin1Char(']'));
        axisWords << (u.isEmpty() || told ? name : name + QStringLiteral(" (") + u + QLatin1Char(')'));
    };
    for (const Node& graph : g->children) {
        if (!graph.enabled) continue;
        const QString unitText = graph.text(QStringLiteral("unit"));
        const QString label = graph.label.trimmed();
        if (graph.type == QLatin1String("globalgraph")) {
            // (qw.Ev*: each of its family of globals, as the first solution has them.)
            const QStringList exprs = expandFamilies(graph.text(QStringLiteral("expression")).split(QLatin1Char(';'), Qt::SkipEmptyParts),
                                                     every.empty() ? nullptr : select(*set, every.front()));
            const QStringList deps = outerOrIndex();
            for (const QString& raw : exprs) {
                // (name = expression: the variable's name; else a graph's
                // own label, of one expression.)
                NamedExpression item = namedExpression(raw);
                if (item.name == item.expression && !graph.label.trimmed().isEmpty() && exprs.size() == 1) item.name = graph.label.trimmed();
                const bool named = item.name != item.expression;
                const QString text = item.expression;
                // A Derived Values node: each of its values (tag), or one (tag.name).
                const Node* derivedNode = a_model.find(text.section(QLatin1Char('.'), 0, 0));
                if (derivedNode && derivedNode->kind() && derivedNode->kind()->group == QLatin1String("derived")) {
                    const QString only = text.section(QLatin1Char('.'), 1);
                    QMap<QString, Variable> byName;
                    QMap<QString, QString> unitOf;
                    QStringList order;
                    // (A Perturbation's phase and VπL along the sweep: of all its points.)
                    std::vector<DerivedResult> results;
                    for (const Instance& in : every) results.push_back(evaluateDerived(*select(*set, in), *derivedNode));
                    if (derivedNode->type == QLatin1String("perturbation")) perturbationAlongSweep(*set, every, *derivedNode, results);
                    for (const Instance& in : every) {
                        const DerivedResult& r = results[std::size_t(&in - &every.front())];
                        if (!r.error.isEmpty()) problems << tr("%1: %2").arg(derivedNode->name(), r.error);
                        QSet<QString> seen;
                        for (const DerivedValue& dv : r.values) {
                            if (!only.isEmpty() && dv.name != only) continue;
                            if (!byName.contains(dv.name)) {
                                Variable v;
                                v.name = unique(named && !only.isEmpty() ? item.name : dv.name);
                                v.dependencies = deps;
                                for (int k = 0; k < int(&in - &every.front()); ++k) v.re << std::numeric_limits<double>::quiet_NaN();
                                byName.insert(dv.name, v);
                                order << dv.name;
                            }
                            const DisplayUnit du = displayUnit(unitText, dv.dim);
                            if (!unitOf.contains(dv.name)) unitOf.insert(dv.name, du.name.isEmpty() ? dimName(dv.dim) : du.name);
                            byName[dv.name].re << (dv.value - du.offset) / du.scale;
                            seen.insert(dv.name);
                        }
                        for (const QString& n : order)
                            if (!seen.contains(n)) byName[n].re << std::numeric_limits<double>::quiet_NaN();
                    }
                    if (order.isEmpty()) problems << tr("%1 has no value %2").arg(derivedNode->name(), only);
                    for (const QString& n : order) {
                        vars << byName[n];
                        traces << byName[n].name;
                        unitsOf.insert(byName[n].name, unitOf.value(n));
                        axisWord(named && !only.isEmpty() && item.name == label ? label : byName[n].name, unitOf.value(n));
                    }
                    continue;
                }
                Variable v;
                v.name = unique(item.name);
                v.dependencies = deps;
                QString unitShown;
                bool unitKnown = false;
                for (const Instance& in : every) {
                    Solution* sol = select(*set, in);
                    const Expression e = Expression::compile(text, sol->scope());
                    double value = std::numeric_limits<double>::quiet_NaN();
                    if (!e.isValid()) problems << tr("%1: %2").arg(text, e.error());
                    else if (!e.isConstant()) problems << tr("%1 varies over the model: a Point Graph shows it at a point").arg(text);
                    else {
                        const DisplayUnit du = displayUnitOf(*sol, text, unitText, e.dim());
                        value = (e.constant() - du.offset) / du.scale;
                        if (!unitKnown) {
                            unitKnown = true;
                            unitShown = du.name.isEmpty() ? dimName(e.dim()) : du.name;
                            // (Of a global in a unit its dimension cannot say -
                            // emw.loss/100, dB/cm -: no SI unit to say.)
                            if (du.name.isEmpty())
                                for (const qucs_s::fem::Variable& gv : sol->globals())
                                    if (!gv.unit.isEmpty() && text.contains(gv.name)) unitShown.clear();
                        }
                    }
                    v.re << value;
                }
                vars << v;
                traces << v.name;
                unitsOf.insert(v.name, unitShown);
                axisWord(!label.isEmpty() && item.name == label ? label : v.name, unitShown);
            }
        } else if (graph.type == QLatin1String("pointgraph") || graph.type == QLatin1String("linegraph")) {
            const Node* data = a_model.find(graph.text(QStringLiteral("data")));
            const bool line = graph.type == QLatin1String("linegraph");
            if (!data || data->type != QLatin1String(line ? "cutline" : "cutpoint")) {
                problems << tr("%1: choose its dataset, a %2").arg(graph.name(), line ? tr("Cut Line 2D") : tr("Cut Point 2D"));
                continue;
            }
            const QString text = graph.text(QStringLiteral("expression"));
            const bool all = !line || graph.text(QStringLiteral("solutions")) != QLatin1String("selected");
            const std::vector<Instance>& over = all ? every : chosen;
            if (line) {
                QString why;
                const QStringList a = data->pair(QStringLiteral("start")), b = data->pair(QStringLiteral("end"));
                const int count = std::clamp(data->integer(QStringLiteral("points")), 2, 100000);
                Variable axis;
                const QString xaxis = graph.text(QStringLiteral("xaxis"));
                axis.name = unique(xaxis == QLatin1String("x") ? QStringLiteral("x") : xaxis == QLatin1String("y") ? QStringLiteral("y") : QStringLiteral("s_") + data->tag);
                axis.independent = true;
                Variable v;
                v.name = unique(label.isEmpty() ? text : label);
                v.dependencies = QStringList{axis.name} + (all ? outer : QStringList());
                bool axisMade = false;
                QString unitShown;
                for (const Instance& in : over) {
                    Solution* sol = select(*set, in);
                    const std::optional<double> x0 = coordinate(a.value(0), *sol, &why), y0 = coordinate(a.value(1), *sol, &why);
                    const std::optional<double> x1 = coordinate(b.value(0), *sol, &why), y1 = coordinate(b.value(1), *sol, &why);
                    if (!x0 || !y0 || !x1 || !y1) {
                        problems << tr("%1: %2").arg(data->name(), why);
                        break;
                    }
                    const LineData ld = lineData(*sol, locatorOf(*sol), text, {*x0, *y0}, {*x1, *y1}, count);
                    if (!ld.error.isEmpty()) {
                        problems << tr("%1: %2").arg(text, ld.error);
                        break;
                    }
                    if (!axisMade) {
                        for (int i = 0; i < count; ++i)
                            axis.re << (xaxis == QLatin1String("x")   ? ld.points[std::size_t(i)].x() * sol->topology().unitScale
                                        : xaxis == QLatin1String("y") ? ld.points[std::size_t(i)].y() * sol->topology().unitScale
                                                                      : ld.along[std::size_t(i)]);
                        axisMade = true;
                    }
                    const DisplayUnit du = displayUnit(unitText, ld.dim);
                    if (unitShown.isEmpty()) unitShown = du.name.isEmpty() ? dimName(ld.dim) : du.name;
                    for (double value : ld.values) v.re << (value - du.offset) / du.scale;
                }
                if (!axisMade) continue;
                vars << axis << v;
                traces << v.name;
                unitsOf.insert(axis.name, QStringLiteral("m"));
                unitsOf.insert(v.name, unitShown);
                axisWord(label.isEmpty() ? v.name : label, unitShown);
            } else {
                // Each point's value over the solutions.
                const QJsonArray points = data->value(QStringLiteral("coordinates")).toArray();
                const QStringList deps = outerOrIndex();
                int index = 0;
                for (const QJsonValue& pv : points) {
                    ++index;
                    Variable v;
                    const QString base = label.isEmpty() ? text : label;
                    v.name = unique(points.size() > 1 ? base + QStringLiteral("_") + QString::number(index) : base);
                    v.dependencies = deps;
                    QString unitShown;
                    for (const Instance& in : every) {
                        Solution* sol = select(*set, in);
                        QString why;
                        const std::optional<double> x = coordinate(pv.toArray().at(0), *sol, &why), y = coordinate(pv.toArray().at(1), *sol, &why);
                        double value = std::numeric_limits<double>::quiet_NaN();
                        Dim dim;
                        if (x && y) {
                            if (const std::optional<double> got = evaluateAt(*sol, locatorOf(*sol), text, {*x, *y}, &why, &dim)) {
                                const DisplayUnit du = displayUnit(unitText, dim);
                                value = (*got - du.offset) / du.scale;
                                if (unitShown.isEmpty()) unitShown = du.name.isEmpty() ? dimName(dim) : du.name;
                            }
                        }
                        if (std::isnan(value) && !why.isEmpty() && problems.size() < 10) problems << why;
                        v.re << value;
                    }
                    vars << v;
                    traces << v.name;
                    unitsOf.insert(v.name, unitShown);
                    axisWord(points.size() == 1 && !label.isEmpty() ? label : v.name, unitShown);
                }
            }
        }
    }
    // The globals' and the points' over their axes as shown (stored the time
    // or mode the faster).
    QStringList shown;
    for (int i : order) shown << outer[i];
    if (shown != outer) {
        QList<qsizetype> sizes;
        for (const QString& name : outer)
            for (const Variable& v : vars)
                if (v.independent && v.name == name) sizes << v.re.size();
        for (Variable& v : vars) {
            if (v.independent || v.dependencies != outer) continue;
            v.re = reordered(v.re, sizes, order);
            if (!v.im.isEmpty()) v.im = reordered(v.im, sizes, order);
            v.dependencies = shown;
        }
    }
    problems.removeDuplicates();
    if (traces.isEmpty()) return fail(problems.isEmpty() ? tr("%1 has no graph: add a Line Graph, a Global or a Point Graph").arg(g->name())
                                                         : problems.join(QLatin1String("; ")));
    for (const QString& p : problems) say(tr("%1: %2").arg(g->name(), p), true);
    // Beside the model (in the cache while it is not saved).
    QString base;
    if (getDocName().isEmpty()) {
        const QString dir = misc::cacheDir() + QStringLiteral("/multiphysics");
        QDir().mkpath(dir);
        base = dir + QStringLiteral("/untitled");
    } else {
        const QFileInfo fi(getDocName());
        base = fi.absoluteDir().filePath(fi.completeBaseName());
    }
    const QString dat = base + QLatin1Char('_') + tag + QStringLiteral(".dat");
    const QString dpl = base + QLatin1Char('_') + tag + QStringLiteral(".dpl");
    qucs_s::dataimport::Data data;
    data.variables = vars;
    qucs_s::dataimport::Origin origin;
    origin.source = getDocName().isEmpty() ? tr("(a model not saved)") : getDocName();
    origin.format = tr("Qucs-S multiphysics model");
    origin.imported = QDateTime::currentDateTime();
    // (A dimensionless trace's "1" said as none.)
    for (auto it = unitsOf.begin(); it != unitsOf.end(); ++it)
        if (it.value().toString() == QLatin1String("1")) it.value() = QString();
    origin.units = unitsOf;
    QString why;
    if (!qucs_s::dataimport::writeDataset(dat, data, origin, &why)) return fail(why);
    say(tr("%1: %2 written (%3)").arg(g->name(), QFileInfo(dat).fileName(), traces.join(QLatin1String(", "))));
    if (open && a_App != nullptr) {
        const QString title = g->text(QStringLiteral("title")).isEmpty() ? g->name() : g->text(QStringLiteral("title"));
        // The x axis: the first trace's first axis, with its unit ("k (1/nm)").
        QString xWords;
        for (const Variable& v : vars)
            if (!v.independent && v.name == traces.front() && !v.dependencies.isEmpty()) {
                const QString u = unitsOf.value(v.dependencies.front()).toString();
                if (!u.isEmpty()) xWords = v.dependencies.front() + QStringLiteral(" (") + u + QLatin1Char(')');
            }
        // (Its own display: its diagram of other traces replaced; the y axis
        // said in the traces' units.)
        const bool rect = g->text(QStringLiteral("diagram")) == QLatin1String("rect");
        // (A flag given as an expression of the parameters: read with them -
        // it was false here.)
        QString ylogWhy;
        const bool ylog = rect && qucs_s::fem::flagIn(*g, QStringLiteral("ylog"), parameters()->scope, &ylogWhy);
        if (!ylogWhy.isEmpty()) return fail(ylogWhy);
        QStringList gone, theirs;
        const QString shown = a_App->showPythonDisplay(QJsonObject{{QStringLiteral("display"), dpl},
                                                                   {QStringLiteral("dataset"), dat},
                                                                   {QStringLiteral("traces"), QJsonArray::fromStringList(traces)},
                                                                   {QStringLiteral("type"), g->text(QStringLiteral("diagram"))},
                                                                   {QStringLiteral("title"), title},
                                                                   {QStringLiteral("replace"), true},
                                                                   {QStringLiteral("ylabel"), rect && anyUnit ? axisWords.join(QLatin1String(", ")) : QString()},
                                                                   {QStringLiteral("xlabel"), rect ? xWords : QString()},
                                                                   {QStringLiteral("ylog"), ylog}},
                                                       &gone, &theirs);
        if (!shown.isEmpty()) return fail(shown);
        if (!gone.isEmpty()) say(tr("%1: its display's diagrams of traces its dataset no longer has removed: %2").arg(g->name(), gone.join(QLatin1String("; "))));
        if (!theirs.isEmpty()) say(tr("%1: %2").arg(g->name(), theirs.join(QLatin1String("; "))));
        if (removed != nullptr) *removed = gone;
        if (kept != nullptr) *kept = theirs;
        // Its diagram kept: the display saved as it is now.
        for (QucsDoc* d : a_App->allDocuments())
            if (QFileInfo(d->getDocName()) == QFileInfo(dpl) && d->getDocChanged()) d->save();
    }
    return dpl;
}

QString MultiphysicsDoc::plotMaterial(const qucs_s::fem::Node& material, const QStringList& keys, const qucs_s::fem::MaterialSweep& sweep,
                                      QString* error)
{
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return QString();
    };
    const std::shared_ptr<qucs_s::fem::ParameterScope> parameters = qucs_s::fem::evaluateParameters(a_model);
    const qucs_s::fem::MaterialCurves curves = qucs_s::fem::materialCurves(material, keys, sweep, parameters->scope);
    if (!curves.error.isEmpty()) return fail(curves.error);
    if (curves.curves.empty()) return fail(tr("%1 has none of these properties").arg(material.name()));
    using qucs_s::dataset::Variable;
    QList<Variable> vars;
    Variable axis;
    axis.name = curves.variable;
    axis.independent = true;
    for (double v : curves.at) axis.re << v;
    vars << axis;
    QStringList traces;
    QJsonObject unitsOf{{curves.variable, curves.unit}};
    for (const qucs_s::fem::MaterialCurve& c : curves.curves) {
        Variable y;
        y.name = c.name();
        y.dependencies = QStringList{curves.variable};
        for (double v : c.values) y.re << v;
        vars << y;
        traces << c.name();
        unitsOf.insert(c.name(), c.unit);
    }
    // Beside the model (in the cache while it is not saved).
    QString base;
    if (getDocName().isEmpty()) {
        const QString dir = misc::cacheDir() + QStringLiteral("/multiphysics");
        QDir().mkpath(dir);
        base = dir + QStringLiteral("/untitled");
    } else {
        const QFileInfo fi(getDocName());
        base = fi.absoluteDir().filePath(fi.completeBaseName());
    }
    const QString name = qucs_s::dataimport::safeName(material.name());
    const QString dat = base + QStringLiteral("_material_") + name + QLatin1Char('_') + curves.variable + QStringLiteral(".dat");
    const QString dpl = base + QStringLiteral("_material_") + name + QLatin1Char('_') + curves.variable + QStringLiteral(".dpl");
    qucs_s::dataimport::Data data;
    data.variables = vars;
    qucs_s::dataimport::Origin origin;
    origin.source = material.name();
    origin.format = tr("Qucs-S material properties");
    origin.imported = QDateTime::currentDateTime();
    origin.units = unitsOf;
    QString why;
    if (!qucs_s::dataimport::writeDataset(dat, data, origin, &why)) return fail(why);
    say(tr("%1: its %2 against %3 written (%4)").arg(material.name(), traces.join(QStringLiteral(", ")), curves.variable, QFileInfo(dat).fileName()));
    for (const QString& n : curves.notes) say(n);
    if (a_App != nullptr) {
        QStringList units;
        for (const qucs_s::fem::MaterialCurve& c : curves.curves)
            if (!c.unit.isEmpty() && !units.contains(c.unit)) units << c.unit;
        const QString x = curves.unit.isEmpty() ? curves.variable : QStringLiteral("%1 (%2)").arg(curves.variable, curves.unit);
        const QString shown = a_App->showPythonDisplay(QJsonObject{{QStringLiteral("display"), dpl},
                                                                   {QStringLiteral("dataset"), dat},
                                                                   {QStringLiteral("traces"), QJsonArray::fromStringList(traces)},
                                                                   {QStringLiteral("type"), QStringLiteral("rect")},
                                                                   {QStringLiteral("title"), material.name()},
                                                                   {QStringLiteral("replace"), true},
                                                                   {QStringLiteral("ylabel"), units.join(QStringLiteral(", "))},
                                                                   {QStringLiteral("xlabel"), x},
                                                                   {QStringLiteral("xlog"), sweep.log}});
        if (!shown.isEmpty()) return fail(shown);
    }
    return dpl;
}

void MultiphysicsDoc::evaluateAll(const QString& study)
{
    const Node* derived = a_model.results().child(QStringLiteral("derived"));
    if (!derived) return;
    for (const Node& d : derived->children)
        if (d.enabled && studyTag(d.text(QStringLiteral("study"))) == study) evaluate(d.tag);
}

QString MultiphysicsDoc::runExport(const QString& tag, QString* error, const std::function<QString(const QString&)>& beforeWrite)
{
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        say(why, true);
        return QString();
    };
    const Node* n = a_model.find(tag);
    if (!n || !n->kind() || n->kind()->group != QLatin1String("export")) return fail(tr("there is no export %1").arg(tag));
    // (A Lumerical script is the model's, not a study's results: none need be computed.)
    const bool lumerical = n->type.startsWith(QLatin1String("lumerical"));
    ExportText out;
    if (!lumerical) {
        const std::shared_ptr<SolutionSet> set = solutions(n->text(QStringLiteral("study")));
        if (!set || set->solutions.empty()) return fail(tr("%1: its study is not computed yet - Compute it").arg(n->name()));
        out = exportText(a_model, *set, *n, QStringLiteral(PACKAGE_VERSION));
    } else {
        out.suffix = QStringLiteral("lsf");
    }
    if (!out.error.isEmpty()) return fail(tr("%1: %2").arg(n->name(), out.error));
    // Where it says, else beside the model (in the cache while it is not
    // saved): model_tag, a Qucs subcircuit by its name (as a Subcircuit part
    // names its file).
    QString path = n->text(QStringLiteral("file")).trimmed();
    if (path.isEmpty()) {
        QString dir, base;
        if (getDocName().isEmpty()) {
            dir = misc::cacheDir() + QStringLiteral("/multiphysics");
            QDir().mkpath(dir);
            base = QStringLiteral("untitled");
        } else {
            dir = QFileInfo(getDocName()).absolutePath();
            base = QFileInfo(getDocName()).completeBaseName();
        }
        const QString name = n->text(QStringLiteral("name")).trimmed();
        path = QDir(dir).filePath(out.suffix == QLatin1String("sch") && !name.isEmpty() ? name + QStringLiteral(".sch")
                                                                                         : base + QLatin1Char('_') + tag + QLatin1Char('.') + out.suffix);
    } else if (QFileInfo(path).isRelative()) {
        if (getDocName().isEmpty()) return fail(tr("%1: %2 is relative to the model's folder - save the model first").arg(n->name(), path));
        path = QFileInfo(getDocName()).absoluteDir().absoluteFilePath(path);
    }
    if (lumerical) {
        // The script names the project it saves as itself (beside it).
        Model m = a_model;
        m.fileName = getDocName();
        const QString base = QFileInfo(path).completeBaseName();
        LumericalScript ls;
        if (!slowGeometry(a_model)) {
            ls = lumericalScript(m, *n, base, QStringLiteral(PACKAGE_VERSION));
        } else {
            // (A process flow's geometry and its mesh built for it: in the
            // background, waited for - again when the model changed.)
            for (;;) {
                if (!waitForBuildSlot()) return QString();
                n = a_model.find(tag);
                if (!n) return fail(tr("there is no export %1 now").arg(tag));
                auto job = std::make_shared<Job>();
                job->what = tr("Exporting %1").arg(n->name());
                auto made = std::make_shared<LumericalScript>();
                startAside(job, [node = *n, base, made](Job& j) {
                    const Progress told = j.progress(0, 1);
                    const QString name = node.name();
                    *made = lumericalScript(j.model, node, base, QStringLiteral(PACKAGE_VERSION), [&told, &name](double f, const QString& what) {
                        return told(f, QCoreApplication::translate("MultiphysicsDoc", "Exporting %1: %2").arg(name, what));
                    });
                });
                if (!waitFor(job)) return QString();
                n = a_model.find(tag);
                if (!n) return fail(tr("there is no export %1 now").arg(tag));
                if (job->superseded) continue;
                if (job->cancel) return fail(tr("%1: cancelled").arg(n->name()));
                ls = *made;
                break;
            }
        }
        if (!ls.error.isEmpty()) return fail(tr("%1: %2").arg(n->name(), ls.error));
        out.text = ls.text;
        out.summary = ls.summary;
        for (const QString& note : ls.notes) say(tr("%1: %2").arg(n->name(), note));
    }
    QString text = out.text;
    if (out.suffix == QLatin1String("sch")) {
        // A schematic's dataset and display are named as it is (Qucs asks
        // otherwise).
        const QString base = QFileInfo(path).completeBaseName();
        static const QRegularExpression names(QStringLiteral("<(DataSet|DataDisplay|Script)=[^>]*\\.(dat|dpl|m)>"));
        text.replace(names, QStringLiteral("<\\1=") + base + QStringLiteral(".\\2>"));
    }
    if (beforeWrite)
        if (const QString no = beforeWrite(path); !no.isEmpty()) return fail(no);
    // Its folder made if it is not there - as the folder of a model that
    // has no file is: an export whose file was "fields/E.csv" only said
    // that the file could not be written, and the folder had to be made
    // outside Qucs-S before the call would go through.
    if (const QString folder = QFileInfo(path).absolutePath(); !folder.isEmpty() && !QFileInfo(folder).isDir())
        if (!QDir().mkpath(folder))
            return fail(tr("%1: the folder %2 cannot be made, so %3 is not written")
                            .arg(n->name(), QDir::toNativeSeparators(folder), QFileInfo(path).fileName()));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(out.data.isEmpty() ? text.toUtf8() : out.data) < 0 || !file.commit())
        return fail(tr("%1: %2 cannot be written: %3").arg(n->name(), QDir::toNativeSeparators(path), file.errorString()));
    if (!out.coordinates.isEmpty()) {
        // (A grid's coordinates beside it: <file>_xy.npy.)
        const QFileInfo fi(path);
        QSaveFile xy(fi.absoluteDir().filePath(fi.completeBaseName() + QStringLiteral("_xy.npy")));
        if (!xy.open(QIODevice::WriteOnly) || xy.write(out.coordinates) < 0 || !xy.commit())
            return fail(tr("%1: %2 cannot be written: %3").arg(n->name(), QDir::toNativeSeparators(xy.fileName()), xy.errorString()));
    }
    say(tr("%1: %2 written - %3").arg(n->name(), QFileInfo(path).fileName(), out.summary));
    return path;
}

QString MultiphysicsDoc::exportModeProfile(const QString& tag, const QString& path, QString* error)
{
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        say(why, true);
        return QString();
    };
    const Node* pg = a_model.find(tag);
    if (!pg || pg->type != QLatin1String("plotgroup")) return fail(tr("there is no 2D plot group %1").arg(tag));
    // (The mode analysis: the model's first.)
    QString physics;
    for (const Node* p : a_model.physics())
        if (p->type == QLatin1String("modes") && physics.isEmpty()) physics = p->tag;
    if (physics.isEmpty()) return fail(tr("the model has no Electromagnetic Waves, Mode Analysis"));
    const std::shared_ptr<SolutionSet> set = solutions(pg->text(QStringLiteral("study")));
    if (!set || set->solutions.empty()) return fail(tr("%1: its study is not computed yet - Compute it").arg(pg->name()));
    Node node = a_model.make(QStringLiteral("modeprofile"));
    node.props.insert(QStringLiteral("physics"), QJsonArray{physics});
    node.props.insert(QStringLiteral("solutions"), QStringLiteral("selected"));
    for (const char* key : {"study", "point", "frequency", "mode"})
        if (pg->props.contains(QLatin1String(key))) node.props.insert(QLatin1String(key), pg->props.value(QLatin1String(key)));
    const QString suffix = QFileInfo(path).suffix().toLower();
    node.props.insert(QStringLiteral("format"), suffix == QLatin1String("npz") || suffix == QLatin1String("csv") ? suffix : QStringLiteral("mat"));
    const ExportText out = exportText(a_model, *set, node, QStringLiteral(PACKAGE_VERSION));
    if (!out.error.isEmpty()) return fail(tr("%1: %2").arg(pg->name(), out.error));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(out.data.isEmpty() ? out.text.toUtf8() : out.data) < 0 || !file.commit())
        return fail(tr("%1 cannot be written: %2").arg(QDir::toNativeSeparators(path), file.errorString()));
    say(tr("%1: %2 written - %3").arg(pg->name(), QFileInfo(path).fileName(), out.summary));
    return out.summary;
}

bool MultiphysicsDoc::copyPart(const QString& tag, QString* error)
{
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return false;
    };
    const Node* n = a_model.find(tag);
    if (!n || n->type != QLatin1String("qucspart")) return fail(tr("there is no Qucs Subcircuit (RLCG) node %1").arg(tag));
    const std::shared_ptr<SolutionSet> set = solutions(n->text(QStringLiteral("study")));
    if (!set || set->solutions.empty()) return fail(tr("%1: its study is not computed yet - Compute it").arg(n->name()));
    const Node* line = a_model.find(n->text(QStringLiteral("line")));
    if (!line || line->type != QLatin1String("lineparams")) return fail(tr("%1: choose its Line Parameters node").arg(n->name()));
    QString asked;
    const std::vector<Instance> chosen = instances(*set, false, n->integer(QStringLiteral("point")), QString(), n->text(QStringLiteral("frequency")), 0, &asked);
    Solution* s = chosen.empty() ? nullptr : select(*set, chosen.front());
    if (!asked.isEmpty()) return fail(tr("%1: its %2").arg(n->name(), asked));
    if (!s) return fail(tr("%1: nothing is solved").arg(n->name()));
    const std::optional<double> length = evaluateConstant(n->text(QStringLiteral("length")), s->parameters().scope, Dim::length());
    if (lineTerminals(*line).size() > 1) {
        // A symmetric pair: a coupled line part.
        const CoupledLines c = coupledLines(*s, *line);
        if (!c.error.isEmpty()) return fail(tr("%1: %2").arg(n->name(), c.error));
        if (!length || !(*length > 0)) return fail(tr("%1: its length must be more than 0").arg(n->name()));
        QString why;
        const QString clip = qucsCoupledSchematic(c, *length, QStringLiteral(PACKAGE_VERSION), n->tag, &why, true);
        if (clip.isEmpty()) return fail(tr("%1: %2").arg(n->name(), why));
        QApplication::clipboard()->setText(clip);
        say(tr("%1: a coupled line part of %2 copied - paste it into a schematic").arg(n->name(), formatQuantity(*length, Dim::length())));
        return true;
    }
    const LineRLGC l = lineRLGC(*s, *line);
    if (!l.error.isEmpty()) return fail(tr("%1: %2").arg(n->name(), l.error));
    if (!length || !(*length > 0)) return fail(tr("%1: its length must be more than 0").arg(n->name()));
    QApplication::clipboard()->setText(qucsLineSchematic(l, *length, QStringLiteral(PACKAGE_VERSION), n->tag, true));
    say(tr("%1: an RLCG part of %2 copied - paste it into a schematic").arg(n->name(), formatQuantity(*length, Dim::length())));
    return true;
}

void MultiphysicsDoc::addDefaultPlots(const QString& study)
{
    // None for a study with plot groups - 1D ones too: the user's (they
    // were made beside its own: the check of a4ff84a, 6.3).
    for (const Node& g : a_model.results().children)
        if ((g.type == QLatin1String("plotgroup") || g.type == QLatin1String("plotgroup1d")) && studyTag(g.text(QStringLiteral("study"))) == study)
            return;
    const std::shared_ptr<Solution> sol = solution(study);
    if (!sol) return;
    Model m = a_model;
    // One of each: a group (a cut line) of a name the results have - another
    // study's defaults, of the same physics - not made again; each study
    // solved made them all again, three of each (6.3).
    const auto have = [&m](const QString& type, const QString& label) -> const Node* {
        for (const Node& n : m.results().children)
            if (n.type == type && n.label == label) return &n;
        return nullptr;
    };
    const auto place = [&m, &have](const Node& n) {
        if (have(n.type, n.label) == nullptr) m.add(m.results().tag, n);
    };
    auto group = [&](const QString& title) {
        Node g = m.make(QStringLiteral("plotgroup"));
        g.label = title;
        g.props.insert(QStringLiteral("study"), study);
        return g;
    };
    auto plot = [&](Node& g, const QString& type, std::initializer_list<std::pair<const char*, QJsonValue>> props) {
        Node p = m.make(type);
        for (const auto& [k, v] : props) p.props.insert(QString::fromLatin1(k), v);
        // (tags unique among the new ones too)
        p.tag = p.tag + QLatin1Char('_') + g.tag;
        g.children.push_back(p);
    };
    for (const Field& f : sol->fields()) {
        if (!f.solved) continue;
        const QString t = f.tag;
        if (f.type == QLatin1String("electrostatics") || f.type == QLatin1String("currents")) {
            Node g = group(tr("Electric Potential (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".V")}});
            plot(g, QStringLiteral("contour"), {{"expression", t + QStringLiteral(".V")}, {"levels", 15}});
            place(g);
            const bool es = f.type == QLatin1String("electrostatics");
            Node g2 = group(es ? tr("Electric Field (%1)").arg(t) : tr("Current Density (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + (es ? QStringLiteral(".normE") : QStringLiteral(".normJ"))}});
            plot(g2, QStringLiteral("arrow"), {{"x", t + (es ? QStringLiteral(".Ex") : QStringLiteral(".Jx"))},
                                               {"y", t + (es ? QStringLiteral(".Ey") : QStringLiteral(".Jy"))},
                                               {"scaling", QStringLiteral("normalized")}});
            place(g2);
        } else if (f.type == QLatin1String("heat")) {
            Node g = group(tr("Temperature (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".T")}, {"colors", QStringLiteral("thermal")}});
            plot(g, QStringLiteral("contour"), {{"expression", t + QStringLiteral(".T")}, {"levels", 12}});
            place(g);
            Node g2 = group(tr("Heat Flux (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normq")}, {"colors", QStringLiteral("thermal")}});
            plot(g2, QStringLiteral("arrow"), {{"x", t + QStringLiteral(".qx")}, {"y", t + QStringLiteral(".qy")}, {"scaling", QStringLiteral("normalized")}});
            place(g2);
        } else if (f.type == QLatin1String("species")) {
            Node g = group(tr("Concentration (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".c")}});
            plot(g, QStringLiteral("contour"), {{"expression", t + QStringLiteral(".c")}, {"levels", 12}});
            place(g);
            Node g2 = group(tr("Total Flux (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normtflux")}});
            plot(g2, QStringLiteral("arrow"), {{"x", t + QStringLiteral(".tfluxx")}, {"y", t + QStringLiteral(".tfluxy")}, {"scaling", QStringLiteral("normalized")}});
            place(g2);
        } else if (f.type == QLatin1String("solid")) {
            // Its stress and displacement, drawn where it has moved.
            const bool axi = sol->axisymmetric();
            Node g = group(tr("Stress (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".mises")}, {"unit", QStringLiteral("MPa")}});
            plot(g, QStringLiteral("deformation"), {{"x", t + QStringLiteral(".u")}, {"y", t + QStringLiteral(".v")}});
            place(g);
            Node g2 = group(tr("Displacement (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".disp")}, {"colors", QStringLiteral("viridis")}});
            plot(g2, QStringLiteral("deformation"), {{"x", t + QStringLiteral(".u")}, {"y", t + QStringLiteral(".v")}});
            place(g2);
            Q_UNUSED(axi);
        } else if (f.type == QLatin1String("flow")) {
            // Its speed with the velocity's direction; its pressure.
            Node g = group(tr("Velocity (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".U")}, {"colors", QStringLiteral("rainbow")}});
            plot(g, QStringLiteral("arrow"), {{"x", t + QStringLiteral(".u")}, {"y", t + QStringLiteral(".v")}, {"scaling", QStringLiteral("normalized")},
                                              {"color", QStringLiteral("white")}});
            place(g);
            Node g2 = group(tr("Pressure (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".p")}, {"colors", QStringLiteral("coolwarm")}});
            plot(g2, QStringLiteral("contour"), {{"expression", t + QStringLiteral(".p")}, {"levels", 15}});
            place(g2);
        } else if (f.type == QLatin1String("acoustics")) {
            // Its pressure in phase (the wave), its level.
            Node g = group(tr("Acoustic Pressure (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".p")}, {"colors", QStringLiteral("coolwarm")}});
            place(g);
            Node g2 = group(tr("Sound Pressure Level (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".Lp")}, {"colors", QStringLiteral("rainbow")}});
            plot(g2, QStringLiteral("contour"), {{"expression", t + QStringLiteral(".Lp")}, {"levels", 12}});
            place(g2);
        } else if (f.type == QLatin1String("modes")) {
            // A mode's electric field (its transverse part as arrows) and the
            // power it carries.
            Node g = group(tr("Electric Field (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normE")}, {"colors", QStringLiteral("rainbow")}});
            plot(g, QStringLiteral("arrow"), {{"x", t + QStringLiteral(".Ex")}, {"y", t + QStringLiteral(".Ey")}, {"scaling", QStringLiteral("normalized")}});
            place(g);
            Node g2 = group(tr("Power Flow (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".Sz")}, {"colors", QStringLiteral("thermal")}});
            place(g2);
        } else if (f.type == QLatin1String("resonator")) {
            // A resonant mode's electric field (its size; no arrows - not
            // wanted), and its part round the axis.
            Node g = group(tr("Electric Field (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normE")}, {"colors", QStringLiteral("rainbow")}});
            place(g);
            Node g2 = group(tr("Azimuthal Field (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".Ephi")}, {"colors", QStringLiteral("coolwarm")}});
            place(g2);
        } else if (f.type == QLatin1String("semiconductor")) {
            // The potential with the current's direction; the carriers on a
            // logarithmic scale (per cm³).
            Node g = group(tr("Electric Potential (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".V")}});
            plot(g, QStringLiteral("arrow"), {{"x", t + QStringLiteral(".Jx")}, {"y", t + QStringLiteral(".Jy")}, {"scaling", QStringLiteral("normalized")},
                                              {"color", QStringLiteral("white")}});
            place(g);
            for (const auto& [carrier, title] : {std::pair{QStringLiteral(".n"), tr("Electron Concentration (%1)")},
                                                 std::pair{QStringLiteral(".p"), tr("Hole Concentration (%1)")}}) {
                Node gc = group(title.arg(t));
                plot(gc, QStringLiteral("surface"), {{"expression", QStringLiteral("log10(%1%2*1[cm^3])").arg(t, carrier)}, {"colors", QStringLiteral("viridis")}});
                place(gc);
            }
        } else if (f.type == QLatin1String("nernstplanck")) {
            // Each species' concentration and its flux; the potential.
            for (int k = 0; k + 1 < int(f.components.size()); ++k) {
                const QString c = f.components[k];
                Node g = group(tr("Concentration of %1 (%2)").arg(c, t));
                plot(g, QStringLiteral("surface"), {{"expression", t + QLatin1Char('.') + c}});
                plot(g, QStringLiteral("arrow"), {{"x", t + QStringLiteral(".Jx_") + c}, {"y", t + QStringLiteral(".Jy_") + c},
                                                  {"scaling", QStringLiteral("normalized")}});
                place(g);
            }
            Node g = group(tr("Electric Potential (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".V")}});
            plot(g, QStringLiteral("contour"), {{"expression", t + QStringLiteral(".V")}, {"levels", 15}});
            place(g);
        } else if (f.type == QLatin1String("pde")) {
            // Each variable: over the domains, or (1D) along its line.
            // (Its variables before their rates, u then ut, when it has them.)
            int vars = int(f.components.size());
            if (vars % 2 == 0) {
                bool rates = vars > 0;
                for (int k = 0; k < vars / 2; ++k) rates = rates && f.components[vars / 2 + k] == f.components[k] + QLatin1Char('t');
                if (rates) vars /= 2;
            }
            const bool line = f.fixed && !f.fixed->empty() && (*f.fixed)[0] == 1;
            if (line && have(QStringLiteral("plotgroup1d"), tr("Solution (%1)").arg(t)) == nullptr) {
                const double u = sol->mesh().unitScale;
                Node cut = m.make(QStringLiteral("cutline"));
                cut.label = tr("Along the Line (%1)").arg(t);
                auto num = [](double v) { return formatNumber(v, 12); };
                cut.props.insert(QStringLiteral("start"), QJsonArray{num((*f.fixed)[1] / u), num((*f.fixed)[2] / u)});
                cut.props.insert(QStringLiteral("end"), QJsonArray{num((*f.fixed)[3] / u), num((*f.fixed)[4] / u)});
                cut.props.insert(QStringLiteral("points"), 500);
                // (One of that name there: its graphs along it.)
                if (const Node* was = have(cut.type, cut.label)) cut.tag = was->tag;
                else place(cut);
                Node g = m.make(QStringLiteral("plotgroup1d"));
                g.label = tr("Solution (%1)").arg(t);
                g.props.insert(QStringLiteral("study"), study);
                for (int c = 0; c < vars && c < f.components.size(); ++c)
                    plot(g, QStringLiteral("linegraph"), {{"data", cut.tag}, {"expression", t + QLatin1Char('.') + f.components[c]},
                                                          {"solutions", QStringLiteral("all")}});
                place(g);
            } else if (!line)
                for (int c = 0; c < vars && c < f.components.size(); ++c) {
                    const QString e = t + QLatin1Char('.') + f.components[c];
                    Node g = group(tr("%1 (%2)").arg(f.components[c], t));
                    plot(g, QStringLiteral("surface"), {{"expression", e}});
                    plot(g, QStringLiteral("contour"), {{"expression", e}, {"levels", 12}});
                    place(g);
                }
        } else if (f.type == QLatin1String("quantum")) {
            // The states' probability densities; along the growth axis a band
            // diagram - the band edges with each state's level and |ψ|² on it.
            // (Of the carriers it solves.)
            const Node* physics = m.find(t);
            const bool electrons = !physics || qucs_s::fem::flagIn(*physics, QStringLiteral("electrons"), parameters()->scope);
            const bool heavy = !physics || qucs_s::fem::flagIn(*physics, QStringLiteral("heavy"), parameters()->scope);
            for (const auto& [carrier, title] : {std::pair{QStringLiteral(".P_e"), tr("Electron Probability (%1)")},
                                                 std::pair{QStringLiteral(".P_hh"), tr("Heavy Hole Probability (%1)")}}) {
                if (!(carrier == QLatin1String(".P_e") ? electrons : heavy)) continue;
                Node g = group(title.arg(t));
                plot(g, QStringLiteral("surface"), {{"expression", t + carrier}, {"colors", QStringLiteral("viridis")}});
                place(g);
            }
            if ((!sol->frequencyDomain || sol->modeAnalysis) && have(QStringLiteral("plotgroup1d"), tr("Band Diagram (%1)").arg(t)) == nullptr) {
                // The line: the 1D physics' own; in 2D through its middle.
                const bool alongX = f.fixed && f.fixed->size() > 1 && (*f.fixed)[1] == 0;
                QPointF a, b;
                if (f.fixed && f.fixed->size() > 5 && (*f.fixed)[0] == 1) {
                    const double u = sol->mesh().unitScale;
                    a = QPointF((*f.fixed)[2], (*f.fixed)[3]) / u;
                    b = QPointF((*f.fixed)[4], (*f.fixed)[5]) / u;
                } else {
                    QRectF box;
                    for (std::size_t d = 0; d < f.domains.size(); ++d)
                        if (f.domains[d]) box = box.isNull() ? sol->topology().domains[d].bounds : box.united(sol->topology().domains[d].bounds);
                    a = alongX ? QPointF(box.left(), box.center().y()) : QPointF(box.center().x(), box.top());
                    b = alongX ? QPointF(box.right(), box.center().y()) : QPointF(box.center().x(), box.bottom());
                }
                Node line = m.make(QStringLiteral("cutline"));
                line.label = tr("Growth Axis (%1)").arg(t);
                auto num = [](double v) { return formatNumber(v, 12); };
                line.props.insert(QStringLiteral("start"), QJsonArray{num(a.x()), num(a.y())});
                line.props.insert(QStringLiteral("end"), QJsonArray{num(b.x()), num(b.y())});
                line.props.insert(QStringLiteral("points"), 1000);
                // (One of that name there: the band diagram along it.)
                if (const Node* was = have(line.type, line.label)) line.tag = was->tag;
                else place(line);
                Node g = m.make(QStringLiteral("plotgroup1d"));
                g.label = tr("Band Diagram (%1)").arg(t);
                g.props.insert(QStringLiteral("study"), study);
                const QString axis = alongX ? QStringLiteral("x") : QStringLiteral("y");
                for (const auto& [what, all] : {std::pair{QStringLiteral(".Ec"), false}, std::pair{QStringLiteral(".Ev"), false},
                                                std::pair{QStringLiteral(".wave_e"), true}, std::pair{QStringLiteral(".wave_hh"), true}}) {
                    if ((what == QLatin1String(".wave_e") && !electrons) || (what == QLatin1String(".wave_hh") && !heavy)) continue;
                    plot(g, QStringLiteral("linegraph"), {{"data", line.tag}, {"expression", t + what}, {"unit", QStringLiteral("eV")},
                                                          {"xaxis", axis}, {"solutions", all ? QStringLiteral("all") : QStringLiteral("selected")}});
                }
                place(g);
            }
        } else if (f.type == QLatin1String("rays")) {
            Node g = group(tr("Ray Trajectories (%1)").arg(t));
            plot(g, QStringLiteral("rayplot"), {{"physics", t}});
            place(g);
            if (sol->global(t + QStringLiteral(".Pabs")).value_or(0) > 0) {
                Node g2 = group(tr("Absorbed Power (%1)").arg(t));
                plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".Q")}, {"colors", QStringLiteral("thermal")}});
                plot(g2, QStringLiteral("rayplot"), {{"physics", t}, {"by", QStringLiteral("single")}, {"color", QStringLiteral("white")}});
                place(g2);
            }
        } else if (f.type == QLatin1String("waves")) {
            Node g = group(tr("Field (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QLatin1Char('.') + f.variable}, {"colors", QStringLiteral("coolwarm")}});
            place(g);
            Node g2 = group(tr("Electric Field Norm (%1)").arg(t));
            plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normE")}});
            place(g2);
        } else if (f.type == QLatin1String("magnetic")) {
            // Its flux density, the field lines (A's contours; about an axis
            // the flux function's), and where currents flow.
            const bool axi = sol->axisymmetric();
            Node g = group(tr("Magnetic Flux Density (%1)").arg(t));
            plot(g, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normB")}, {"colors", QStringLiteral("viridis")}});
            plot(g, QStringLiteral("contour"), {{"expression", t + (axi ? QStringLiteral(".psi") : QStringLiteral(".") + f.variable)},
                                                {"levels", 20}});
            place(g);
            if (!f.terminals.empty() || sol->frequencyDomain) {
                Node g2 = group(tr("Current Density (%1)").arg(t));
                plot(g2, QStringLiteral("surface"), {{"expression", t + QStringLiteral(".normJ")}, {"colors", QStringLiteral("thermal")}});
                place(g2);
            }
        }
    }
    // In time, or swept: the chief globals over it, as a graph.
    const std::shared_ptr<SolutionSet> set = solutions(study);
    if (set && (sol->snapshotCount() > 1 || set->solutions.size() > 1)) {
        QStringList globals;
        bool perCm = false;   // (a quantum spectrum's absorption or gain)
        for (const Field& f : sol->fields()) {
            if (!f.solved) continue;
            const QString t = f.tag + QLatin1Char('.');
            QStringList chief = {t + QStringLiteral("Tmax"), t + QStringLiteral("C11"), t + QStringLiteral("R"), t + QStringLiteral("P"),
                                 t + QStringLiteral("dmax")};
            if (f.type == QLatin1String("magnetic")) {
                chief.clear();
                if (!f.terminals.empty()) chief << t + QStringLiteral("L_") + f.terminals.front().name;
                chief << t + QStringLiteral("W");
            } else if (f.type == QLatin1String("flow")) {
                // Its largest speed; the flows through its inlets, outlets
                // and fans.
                chief = {t + QStringLiteral("Umax")};
                for (const Variable& g : sol->globals())
                    if (g.name.startsWith(t + QStringLiteral("Q_"))) chief << g.name;
            } else if (f.type == QLatin1String("acoustics")) {
                chief = {t + QStringLiteral("pmax"), t + QStringLiteral("Pout")};
            } else if (f.type == QLatin1String("modes")) {
                chief = {t + QStringLiteral("neff")};
            } else if (f.type == QLatin1String("resonator")) {
                chief = {t + QStringLiteral("lambda0"), t + QStringLiteral("Q")};
            } else if (f.type == QLatin1String("semiconductor")) {
                // Its first contact's current (its capacitance in frequency).
                chief.clear();
                for (const Field::Terminal& term : f.terminals) {
                    if (sol->frequencyDomain) {
                        const QString c = term.name.size() == 1 ? t + QStringLiteral("C") + term.name + term.name
                                                                : t + QStringLiteral("C_") + term.name + QLatin1Char('_') + term.name;
                        chief << c;
                    }
                    chief << t + QStringLiteral("I_") + term.name;
                }
            } else if (f.type == QLatin1String("pde")) {
                // Its eigenvalues.
                chief = {t + QStringLiteral("lambda")};
            } else if (f.type == QLatin1String("quantum")) {
                // The states' energies; a spectrum's absorption (gain); the
                // valence bands' E(k) (they were given a spectrum's: 6.3).
                if (sol->frequencyDomain && sol->photonAxis == 3) {
                    globals << t + QStringLiteral("Ev*");
                    continue;
                }
                const bool spectrum = sol->frequencyDomain && !sol->modeAnalysis;
                const bool gain = sol->global(t + QStringLiteral("dF")).has_value();
                globals << (spectrum ? (gain ? t + QStringLiteral("gTE; ") + t + QStringLiteral("gTM") : t + QStringLiteral("alphaTE; ") + t + QStringLiteral("alphaTM"))
                                     : t + QStringLiteral("E_e; ") + t + QStringLiteral("E_hh; ") + t + QStringLiteral("E_lh"));
                perCm = perCm || spectrum;
                continue;
            } else if (f.type == QLatin1String("rays")) {
                chief = {t + QStringLiteral("Pabs"), t + QStringLiteral("Pin")};
            } else if (f.type == QLatin1String("waves")) {
                // Each port's S-parameters from the first, in dB.
                chief.clear();
                QStringList sp;
                for (const Field::Terminal& a : f.terminals) {
                    const QString b = f.terminals.front().name;
                    sp << (a.name.size() == 1 && b.size() == 1 ? t + QStringLiteral("S") + a.name + b + QStringLiteral("dB")
                                                               : t + QStringLiteral("S_") + a.name + QLatin1Char('_') + b + QStringLiteral("dB"));
                }
                if (!sp.isEmpty() && sol->global(sp.front())) {
                    globals << sp.join(QLatin1String("; "));
                    continue;
                }
            }
            for (const QString& name : chief)
                if (sol->global(name)) {
                    globals << name;
                    break;
                }
        }
        if (!globals.isEmpty()) {
            Node g = m.make(QStringLiteral("plotgroup1d"));
            g.label = sol->snapshotCount() > 1 ? (sol->quantumStates  ? tr("The States")
                                                  : sol->modeAnalysis ? tr("The Modes")
                                                  : sol->photonAxis == 3 ? tr("The Valence Bands")
                                                  : sol->photonAxis > 0 ? tr("The Spectrum")
                                                  : sol->frequencyDomain ? tr("Over Frequency")
                                                                          : tr("Over Time"))
                                               : tr("Over the Sweep");
            g.props.insert(QStringLiteral("study"), study);
            if (sol->photonAxis == 3) plot(g, QStringLiteral("globalgraph"), {{"expression", globals.join(QLatin1String("; "))}, {"unit", QStringLiteral("eV")}});
            // (A spectrum's absorption or gain in 1/cm, as the panel and the
            // plots made by hand show it - its data were in 1/m, 100 times
            // another's.)
            else if (perCm && globals.size() == 1) plot(g, QStringLiteral("globalgraph"), {{"expression", globals.join(QLatin1String("; "))}, {"unit", QStringLiteral("1/cm")}});
            else plot(g, QStringLiteral("globalgraph"), {{"expression", globals.join(QLatin1String("; "))}});
            place(g);
        }
        // A line's characteristic impedance and losses over frequency.
        if (sol->frequencyDomain && sol->snapshotCount() > 1)
            for (const Node& d : m.results().child(QStringLiteral("derived"))->children)
                if (d.type == QLatin1String("lineparams") && d.text(QStringLiteral("method")) == QLatin1String("rlgc")
                    && studyTag(d.text(QStringLiteral("study"))) == study) {
                    // (Coupled lines: each mode's.)
                    QStringList modes = {QString()};
                    if (lineTerminals(d).size() > 1) {
                        modes.clear();
                        for (const LineMode& lm : coupledLines(*sol, d).modes) modes << QLatin1Char('_') + lm.name;
                    }
                    for (const auto& [label, value] : {std::pair{tr("Z0 (%1)").arg(d.tag), QStringLiteral(".Z0")},
                                                       std::pair{tr("Attenuation (%1)").arg(d.tag), QStringLiteral(".alpha")}}) {
                        QStringList expressions;
                        for (const QString& mode : modes) expressions << d.tag + value + mode;
                        if (modes.isEmpty()) continue;
                        Node g = m.make(QStringLiteral("plotgroup1d"));
                        g.label = label;
                        g.props.insert(QStringLiteral("study"), study);
                        plot(g, QStringLiteral("globalgraph"), {{"expression", expressions.join(QLatin1String("; "))}});
                        place(g);
                    }
                }
    }
    // (Made by the solve, not the user: a model as saved stays so - written
    // again over it on disk, it is read again.)
    const bool clean = a_undo->isClean();
    setModel(m, tr("Default Plots"));
    if (clean) a_undo->setClean();
}

void MultiphysicsDoc::pointerMoved(QPointF point, bool inside)
{
    if (inside) a_lastPointer = point;
    if (!inside) {
        a_pointerSaid.clear();
        showStatus();
        return;
    }
    std::shared_ptr<const Topology> t = a_view->topology();
    QString text = tr("x = %1, y = %2 %3").arg(formatNumber(point.x(), 6), formatNumber(point.y(), 6), unitName());
    if (t) {
        const int d = t->domainAt(point);
        if (d >= 0) text += tr("   domain %1 (%2)").arg(d + 1).arg(t->objectNames.value(t->domains[std::size_t(d)].owner));
    }
    if (const ShownValues shown = shownValues()) {
        if (const std::optional<double> v = shown.at(point)) text += QStringLiteral("   %1 = %2").arg(shown.expression, shown.said(*v));
    }
    a_pointerSaid = text;
    showStatus();
}

void MultiphysicsDoc::showStatus()
{
    const QString ruler = rulerSaid();
    if (ruler.isEmpty()) a_status->setText(a_pointerSaid);
    else if (a_pointerSaid.isEmpty()) a_status->setText(ruler);
    else a_status->setText(tr("%1 - %2").arg(ruler, a_pointerSaid));
}

QString MultiphysicsDoc::rulerSaid() const
{
    if (a_view->rulers().isEmpty()) return QString();
    const QLineF r = a_view->rulers().last();
    const QPointF d = r.p2() - r.p1();
    return tr("Ruler: %1 (dx %2, dy %3) from %4, %5 to %6, %7")
        .arg(a_view->rulerText(r), formatNumber(d.x(), 6), formatNumber(d.y(), 6), formatNumber(r.p1().x(), 6), formatNumber(r.p1().y(), 6),
             formatNumber(r.p2().x(), 6), formatNumber(r.p2().y(), 6));
}

QString MultiphysicsDoc::unitName() const
{
    return a_view->unitName();
}

ShownValues MultiphysicsDoc::shownValues()
{
    // The color map shown: its plot group's surface plot, read on the
    // solution the group shows (its point, time, frequency, mode).
    ShownValues out;
    if (a_view->show() != GraphicsView::Show::Results || !a_scene || !a_scene->surface || a_plotGroup.isEmpty()) return out;
    const Node* g = a_model.find(a_plotGroup);
    if (!g) return out;
    const std::shared_ptr<SolutionSet> set = solutions(g->text(QStringLiteral("study")));
    if (!set) return out;
    const std::vector<Instance> chosen = instances(*set, false, g->integer(QStringLiteral("point")), g->text(QStringLiteral("time")),
                                                   g->text(QStringLiteral("frequency")), g->integer(QStringLiteral("mode")));
    Solution* sol = chosen.empty() ? nullptr : select(*set, chosen.front());
    const Node* surface = nullptr;
    for (const Node& p : g->children)
        if (p.type == QLatin1String("surface") && p.enabled) surface = &p;
    if (!sol || !surface) return out;
    if (!a_locator) a_locator = std::make_unique<Locator>(sol->mesh());
    const QString expression = surface->text(QStringLiteral("expression"));
    const QString unit = surface->text(QStringLiteral("unit"));
    out.expression = expression;
    // (The set held while the values are read: the solution is its.)
    auto dim = std::make_shared<Dim>();
    out.at = [this, set, sol, expression, dim](QPointF at) -> std::optional<double> {
        QString why;
        return evaluateAt(*sol, *a_locator, expression, at, &why, dim.get());
    };
    out.said = [unit, dim](double v) {
        const DisplayUnit du = displayUnit(unit, *dim);
        return du.name.isEmpty() ? formatQuantity(v, *dim) : formatNumber((v - du.offset) / du.scale, 5) + QLatin1Char(' ') + du.name;
    };
    return out;
}

void MultiphysicsDoc::updatePen()
{
    const qucs_s::markup::Drawing& d = a_view->drawing();
    const int n = int(d.strokes().size());
    a_penButton->setDrawingState(d.canUndo(), n, n);
}

QJsonArray MultiphysicsDoc::readDrawing(bool points)
{
    std::shared_ptr<const Topology> t = a_view->topology();
    return readModelStrokes(t.get(), a_view->drawing().on(GraphicsView::penPart()), points, shownValues());
}

QString MultiphysicsDoc::drawingSentences(int most)
{
    const QString unit = unitName();
    return modelSentences(readDrawing(true), unit.isEmpty() ? tr("the geometry's unit") : unit, most);
}

void MultiphysicsDoc::setDrawn(const GraphicsView::Drawn& drawn)
{
    a_view->setDrawn(drawn);
    // (The menu's checks kept as given, without telling it again.)
    for (auto [action, on] : {std::pair{a_drawVertices, drawn.vertices}, std::pair{a_drawEdges, drawn.edges},
                              std::pair{a_drawMeshNodes, drawn.meshNodes}, std::pair{a_drawMeshEdges, drawn.meshEdges}}) {
        const QSignalBlocker quiet(action);
        action->setChecked(on);
    }
}

bool MultiphysicsDoc::exportImage(const QString& path, QString* error)
{
    const QImage image = a_view->picture();
    if (!image.save(path, "PNG")) {
        if (error) *error = tr("Cannot write %1").arg(path);
        return false;
    }
    return true;
}
