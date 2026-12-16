/*
 * multiphysics3ddoc.cpp - a 3D multiphysics model in a tab: its file, its
 *                         Undo, its geometry, mesh and solution made in the
 *                         background, the 3D view of them
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "multiphysics3ddoc.h"

#include "dataimport.h"
#include "elidedlabel.h"
#include "fem3_cad.h"
#include "fem3_export.h"
#include "fem3_results.h"
#include "ink.h"
#include "layoutdoc.h"
#include "misc.h"
#include "multiphysicsview.h"
#include "qucs.h"
#include "settings.h"

#include <QActionGroup>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMap>
#include <QMenu>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPrinter>
#include <QProgressBar>
#include <QPushButton>
#include <QFileDialog>
#include <QMessageBox>
#include <QBuffer>
#include <QColorDialog>
#include <QSaveFile>
#include <QSlider>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QSignalBlocker>
#include <QUndoCommand>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>

using namespace qucs_s::fem;

namespace {

// How long a closed tab waits for its job to stop when told to.
constexpr int kJobStopMs = 2000;

class ModelCommand3 : public QUndoCommand
{
public:
    ModelCommand3(std::function<void(const Model&)> apply, Model before, Model after, const QString& what)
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

/// What the geometry is made of (the parameters, the unit, the features),
/// and what the mesh is made of besides (its node, the selections).
struct Parts {
    QByteArray geometry, mesh;
    QByteArray solved;   // all a solve reads: the model but its results, title and description
};

void clearVisibility(Node& n)
{
    n.visibility.clear();
    for (Node& c : n.children) clearVisibility(c);
}

Parts partsOf(const Model& model)
{
    // (What the view draws of each part is the view's alone: hidden, a part
    // is built, meshed and solved as before.)
    Model m = model;
    clearVisibility(m.root);
    QJsonObject o = m.toObject();
    // (Nor its colours: a geometry object's, a material's.)
    o.insert(QStringLiteral("components"), Model::withoutAppearance(o.value(QStringLiteral("components")).toArray()));
    const QJsonObject c = o.value(QStringLiteral("components")).toArray().at(0).toObject();
    Parts p;
    p.geometry = compact(o.value(QStringLiteral("parameters"))) + compact(o.value(QStringLiteral("functions")))
                 + compact(c.value(QStringLiteral("unit"))) + compact(c.value(QStringLiteral("geometry")));
    p.mesh = compact(c.value(QStringLiteral("mesh"))) + compact(c.value(QStringLiteral("selections")));
    QJsonObject solved = o;
    for (const char* key : {"results", "title", "description"}) solved.remove(QLatin1String(key));
    p.solved = QJsonDocument(solved).toJson(QJsonDocument::Compact);
    return p;
}

const QColor Highlight(31, 111, 235);

} // namespace

struct Multiphysics3DDoc::Job {
    bool mesh = false;                       ///< a mesh asked (its geometry first, when none given)
    bool solve = false;                      ///< a solve asked (its mesh first, when none given)
    QList<quint64> numbers;                  ///< of what it was asked for, the first its own (worksOn())
    std::shared_ptr<const Mesh3> givenMesh;  ///< the mesh a solve is on (none: made by it)
    StudyRun3 study;
    QString studyTag;                        ///< the study solved (empty: the first)
    SolveAsked3 asked;                       ///< its solver, the memory limit, whether forced past it
    std::vector<Estimate3> estimates;        ///< a mesh's, made without a solve
    Model model;
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<Topology3> topology;     ///< the geometry a mesh is of (given: not built again)
    GeometryBuild3 geometry;
    bool built = false;                      ///< the geometry built by it
    Mesh3Build meshBuild;
    quint64 revision = 0;
    std::atomic<bool> cancel{false};
    std::atomic<int> permille{0};
    /// What the solve is doing, as its progress last told (the physics and
    /// its phase: "Stationary: Magnetic Fields: factorizing, …"), for the
    /// stage line and fem_describe's "at work".
    mutable std::mutex whatLock;
    QString what;
    QString doing() const
    {
        std::lock_guard<std::mutex> lock(whatLock);
        return what;
    }
    QThread* thread = nullptr;
    QElapsedTimer started;
};

double Multiphysics3DDoc::memoryLimit()
{
    const QVariant v = QucsSettingsFile().value(QStringLiteral("Multiphysics3D/memoryLimitGB"));
    bool ok = false;
    const double gb = v.toDouble(&ok);
    if (v.isValid() && ok && gb >= 0) return gb * 1024.0 * 1048576.0;
    return physicalMemory() / 2;
}

void Multiphysics3DDoc::setMemoryLimitGB(double gb)
{
    QucsSettingsFile s;
    if (gb < 0) s.remove(QStringLiteral("Multiphysics3D/memoryLimitGB"));
    else s.setValue(QStringLiteral("Multiphysics3D/memoryLimitGB"), gb);
}

QColor Multiphysics3DDoc::domainColor(int domain)
{
    static const QColor palette[] = {QColor(160, 196, 232), QColor(240, 196, 140), QColor(170, 214, 160), QColor(226, 160, 170),
                                     QColor(196, 176, 226), QColor(232, 220, 150), QColor(150, 210, 210), QColor(222, 180, 150),
                                     QColor(186, 200, 160), QColor(214, 170, 214), QColor(170, 186, 214), QColor(200, 200, 200)};
    if (domain < 0) return QColor(190, 190, 190);
    return palette[domain % int(std::size(palette))];
}

const std::vector<QColor>& Multiphysics3DDoc::ownColors(const Topology3* topology) const
{
    static const std::vector<QColor> none;
    if (!topology) return none;
    if (topology != a_colorsOf || a_revision != a_colorsRevision || a_ownColors.size() != topology->domains.size()) {
        a_ownColors.clear();
        for (const QString& name : domainColors3(*topology, a_model)) {
            const QColor c = name.isEmpty() ? QColor() : QColor::fromString(name);
            a_ownColors.push_back(c.isValid() ? c : QColor());
        }
        a_colorsOf = topology;
        a_colorsRevision = a_revision;
    }
    return a_ownColors;
}

QColor Multiphysics3DDoc::drawnColor(const Topology3* topology, int domain) const
{
    if (domain >= 0) {
        const std::vector<QColor>& own = ownColors(topology);
        if (domain < int(own.size()) && own[std::size_t(domain)].isValid()) return own[std::size_t(domain)];
    }
    return domainColor(domain);
}

Multiphysics3DDoc::Multiphysics3DDoc(QucsApp* app, const QString& name) : QFrame(), QucsDoc(app, name)
{
    setObjectName(QStringLiteral("Multiphysics3DDoc"));
    a_model = Model::blank3d();
    a_model.fileName = name;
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
    a_geometryTimer->setInterval(150);
    connect(a_geometryTimer, &QTimer::timeout, this, [this] {
        if (a_geometryStale) requestGeometry();
    });
    a_progressTimer = new QTimer(this);
    a_progressTimer->setInterval(100);
    connect(a_progressTimer, &QTimer::timeout, this, [this] {
        if (!a_job) return;
        a_progress->setValue(a_job->permille.load());
        // (A solve's stage: what it is doing, as last told.)
        if (a_job->solve)
            if (const QString what = a_job->doing(); !what.isEmpty()) a_stage->setText(tr("Solving: %1").arg(what));
        // (Its row shown once the job has taken a quarter of a second: a
        // geometry built in a millisecond does not flash it up and away, the
        // view jumping with it.)
        if (a_progressRow->isHidden() && a_job->started.elapsed() >= 250) a_progressRow->show();
    });
    // A drawing or a layout the geometry reads, changed: built again.
    a_watcher = new QFileSystemWatcher(this);
    connect(a_watcher, &QFileSystemWatcher::fileChanged, this, [this](const QString& path) {
        if (QFileInfo::exists(path) && !a_watcher->files().contains(path)) a_watcher->addPath(path);   // (written anew)
        say(tr("%1 changed: the geometry is built again").arg(QFileInfo(path).fileName()));
        ++a_revision;
        ++a_solvedRevision;
        a_geometryStale = true;
        a_meshStale = true;
        a_geometryTimer->start();
        updateState();
    });
    buildUi();
    if (app != nullptr) connect(this, SIGNAL(signalFileChanged(bool)), app, SLOT(slotFileChanged(bool)));
    updateScene(true);
}

Multiphysics3DDoc::~Multiphysics3DDoc()
{
    a_closed = true;
    // (Its undo stack goes with it, emitting its changes: not to this, half
    // gone, nor to the window.)
    disconnect(a_undo, nullptr, this, nullptr);
    // (Nor do its widgets reach it as they go, after this: QWidget's own
    // destructor sends the focus elsewhere as the tab's page goes, and the
    // plot's expression field, losing it, finished its editing - whose slot
    // set the plot on this, half gone: a crash on Cocoa, SIGSEGV in
    // Expression::compile, found 12 November.)
    for (QObject* child : findChildren<QObject*>()) disconnect(child, nullptr, this, nullptr);
    bool ended = true;
    if (a_job && a_job->thread) {
        a_job->cancel = true;
        // (A build that does not ask whether it is to stop - a geometry
        // feature's loop - is not waited for past a moment: closing the tab
        // waited for ever. Left to end on its
        // own: the thread holds the job, all it reads, and deletes itself.)
        if (a_job->thread->wait(QDeadlineTimer(kJobStopMs))) {
            delete a_job->thread;
        } else {
            ended = false;
            QThread* left = a_job->thread;
            QObject::connect(left, &QThread::finished, left, &QObject::deleteLater);
            if (left->isFinished()) left->deleteLater();
        }
        a_job->thread = nullptr;
    }
    // (Calls waiting for its work told whether it ended - after it has gone:
    // their pointers to it null by then. A job left running is not ended:
    // fem_stop said "stopped" of a multigrid solve that ran on for its hour.)
    for (const auto& w : a_waiting) QTimer::singleShot(0, qApp, [then = w->then, ended] { then(ended); });
    a_waiting.clear();
}

void Multiphysics3DDoc::buildUi()
{
    auto* all = new QVBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(0);
    auto* bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("multiphysics3dToolbar"));
    // Two rows: what is built, solved and shown; under it where the view
    // looks from, its cut and what it draws of each part. The work going on
    // in a third row below them, while there is some.
    QHBoxLayout* row = new QHBoxLayout(bar);
    row->setContentsMargins(6, 3, 6, 1);
    row->setSpacing(4);
    auto button = [&](const QString& text, const QString& tip, const char* name) {
        auto* b = new QToolButton(row->parentWidget());
        b->setText(text);
        b->setToolTip(tip);
        b->setObjectName(QString::fromLatin1(name));
        b->setToolButtonStyle(Qt::ToolButtonTextOnly);
        b->setAutoRaise(true);
        row->addWidget(b);
        return b;
    };
    a_buildGeometry = button(tr("Build Geometry"), tr("Build the solids and make them one (Form Union)"), "mp3BuildGeometry");
    a_buildMesh = button(tr("Build Mesh"), tr("Mesh the geometry: its plan's triangles swept through each slab as prisms"), "mp3BuildMesh");
    connect(a_buildGeometry, &QToolButton::clicked, this, [this] {
        showGeometry();
        requestGeometry();
    });
    connect(a_buildMesh, &QToolButton::clicked, this, &Multiphysics3DDoc::buildMesh);
    a_compute = button(tr("Compute"), tr("Solve the model's study (its geometry and mesh first, where they changed)"), "mp3Compute");
    connect(a_compute, &QToolButton::clicked, this, [this] { compute(); });
    // The geometry and the mesh as built, to other tools' formats.
    a_exportButton = button(tr("Export"), tr("Write the geometry (STEP, STL, OBJ) or the mesh (Gmsh, Abaqus, Nastran) as built to a file"),
                            "mp3Export");
    a_exportButton->setPopupMode(QToolButton::InstantPopup);
    a_exportButton->setText(tr("Export") + QStringLiteral(" \u25BE"));
    a_exportButton->setAccessibleName(tr("Export"));
    a_exportButton->setStyleSheet(QStringLiteral("QToolButton#mp3Export::menu-indicator { image: none; width: 0px; }"));
    {
        auto* menu = new QMenu(a_exportButton);
        menu->setObjectName(QStringLiteral("mp3ExportMenu"));
        struct Format {
            const char* key;
            QString text, filter, suffix;
            bool mesh;
        };
        const Format formats[] = {
            {"step", tr("Geometry as STEP…"), tr("STEP (*.step *.stp)"), QStringLiteral("step"), false},
            {"stl", tr("Geometry as STL…"), tr("STL (*.stl)"), QStringLiteral("stl"), false},
            {"obj", tr("Geometry as OBJ…"), tr("Wavefront OBJ (*.obj)"), QStringLiteral("obj"), false},
            {"msh", tr("Mesh as Gmsh MSH…"), tr("Gmsh mesh (*.msh)"), QStringLiteral("msh"), true},
            {"inp", tr("Mesh as Abaqus INP…"), tr("Abaqus input (*.inp)"), QStringLiteral("inp"), true},
            {"bdf", tr("Mesh as Nastran BDF…"), tr("Nastran bulk data (*.bdf *.nas)"), QStringLiteral("bdf"), true},
        };
        bool meshes = false;
        for (const Format& f : formats) {
            if (f.mesh && !meshes) {
                menu->addSeparator();
                meshes = true;
            }
            const QString key = QString::fromLatin1(f.key), filter = f.filter, suffix = f.suffix;
            QAction* a = menu->addAction(f.text, this, [this, key, filter, suffix] {
                const InADialog inADialog(this);   // (not freed under its own dialog)
                const QFileInfo model(getDocName());
                const QString start = (model.fileName().isEmpty() ? QDir::home().absoluteFilePath(QStringLiteral("model"))
                                                                  : model.absoluteDir().absoluteFilePath(model.completeBaseName()))
                                      + QLatin1Char('.') + suffix;
                const QString path = QFileDialog::getSaveFileName(this, tr("Export"), start, filter + tr(";;All files (*)"));
                if (path.isEmpty()) return;
                const QString why = exportTo(path, key);
                if (!why.isEmpty()) QMessageBox::warning(this, tr("Export"), why);
            });
            a->setObjectName(QStringLiteral("mp3Export_") + key);
        }
        // (What is shown, animated: an animated PNG.)
        menu->addSeparator();
        QAction* animation = menu->addAction(tr("Animation as APNG…"), this, [this] {
            const InADialog inADialog(this);   // (not freed under its own dialog)
            const QFileInfo model(getDocName());
            const QString start = (model.fileName().isEmpty() ? QDir::home().absoluteFilePath(QStringLiteral("animation"))
                                                              : model.absoluteDir().absoluteFilePath(model.completeBaseName()))
                                  + QStringLiteral(".png");
            const QString path = QFileDialog::getSaveFileName(this, tr("Export Animation"), start, tr("Animated PNG (*.png *.apng);;All files (*)"));
            if (path.isEmpty()) return;
            const QString why = exportAnimation(path);
            if (!why.isEmpty()) QMessageBox::warning(this, tr("Export Animation"), why);
        });
        animation->setObjectName(QStringLiteral("mp3Export_animation"));
        a_exportButton->setMenu(menu);
    }
    row->addSpacing(8);
    row->addWidget(new QLabel(tr("Show:"), bar));
    a_showBox = new QComboBox(bar);
    a_showBox->setObjectName(QStringLiteral("mp3Show"));
    a_showBox->addItems({tr("Geometry"), tr("Mesh"), tr("Solution")});
    row->addWidget(a_showBox);
    connect(a_showBox, &QComboBox::activated, this, [this](int index) {
        // (After the three: the model's 3D plot groups, by their tags.)
        const QString group = a_showBox->itemData(index).toString();
        if (!group.isEmpty()) showPlotGroup(group);
        else if (index == 2) showSolution();
        else if (index == 1) showMesh();
        else showGeometry();
    });
    row->addWidget(new QLabel(tr("Plot:"), bar));
    a_plotBox = new QComboBox(bar);
    a_plotBox->setObjectName(QStringLiteral("mp3Plot"));
    a_plotBox->setEditable(true);
    a_plotBox->setMinimumContentsLength(10);
    a_plotBox->setToolTip(tr("What the solution is coloured by: a variable (ht.T, es.normE, ec.Qrh, solid.mises...) or an expression of them. "
                             "With a plot group shown, what it colours by - another expression shows the solution by that"));
    a_plotBox->setEnabled(false);
    row->addWidget(a_plotBox);
    connect(a_plotBox, &QComboBox::activated, this, [this](int) { setPlotExpression(a_plotBox->currentText()); });
    connect(a_plotBox->lineEdit(), &QLineEdit::editingFinished, this, [this] { setPlotExpression(a_plotBox->currentText()); });
    // (A solution in time: which of its output times is shown.)
    a_timeLabel = new QLabel(tr("Time:"), bar);
    a_timeLabel->setObjectName(QStringLiteral("mp3TimeLabel"));
    row->addWidget(a_timeLabel);
    a_timeBox = new QComboBox(bar);
    a_timeBox->setObjectName(QStringLiteral("mp3Time"));
    a_timeBox->setToolTip(tr("The output time shown: the fields, the plot and the globals at that time"));
    row->addWidget(a_timeBox);
    connect(a_timeBox, &QComboBox::activated, this, [this](int index) { setShownTime(index); });
    a_timeLabel->hide();
    a_timeBox->hide();
    // (A sweep: which of its points is shown.)
    a_pointLabel = new QLabel(tr("Point:"), bar);
    row->addWidget(a_pointLabel);
    a_pointBox = new QComboBox(bar);
    a_pointBox->setObjectName(QStringLiteral("mp3Point"));
    a_pointBox->setToolTip(tr("The point of the sweep shown: its parameters' values"));
    row->addWidget(a_pointBox);
    connect(a_pointBox, &QComboBox::activated, this, [this](int index) { setShownPoint(index); });
    a_pointLabel->hide();
    a_pointBox->hide();
    row->addStretch(1);
    all->addWidget(bar);
    auto* viewBar = new QWidget(this);
    viewBar->setObjectName(QStringLiteral("multiphysics3dViewBar"));
    row = new QHBoxLayout(viewBar);
    row->setContentsMargins(6, 1, 6, 3);
    row->setSpacing(4);
    struct Preset {
        const char* name;
        QString text, tip;
        View3D::Preset preset;
    };
    const Preset presets[] = {{"mp3Top", tr("Top"), tr("Look down from above (along -z)"), View3D::Preset::Top},
                              {"mp3Front", tr("Front"), tr("Look from the front (along +y)"), View3D::Preset::Front},
                              {"mp3Side", tr("Side"), tr("Look from the right (along -x)"), View3D::Preset::Side},
                              {"mp3Iso", tr("Iso"), tr("Look from the front right, above"), View3D::Preset::Iso}};
    for (const Preset& p : presets) {
        QToolButton* b = button(p.text, p.tip, p.name);
        const View3D::Preset which = p.preset;
        connect(b, &QToolButton::clicked, this, [this, which] { a_view->viewFrom(which); });
    }
    QToolButton* fit = button(tr("Fit"), tr("Frame the whole model (View All)"), "mp3Fit");
    connect(fit, &QToolButton::clicked, this, [this] { a_view->fit(); });
    row->addSpacing(8);
    row->addWidget(new QLabel(tr("Cut:"), viewBar));
    a_clipBox = new QComboBox(viewBar);
    a_clipBox->setObjectName(QStringLiteral("mp3Clip"));
    a_clipBox->addItem(tr("None"), -1);
    a_clipBox->addItem(QStringLiteral("x"), 0);
    a_clipBox->addItem(QStringLiteral("y"), 1);
    a_clipBox->addItem(QStringLiteral("z"), 2);
    a_clipBox->setToolTip(tr("Cut away what lies beyond a plane across x, y or z, to see inside"));
    row->addWidget(a_clipBox);
    a_clipSlider = new QSlider(Qt::Horizontal, viewBar);
    a_clipSlider->setObjectName(QStringLiteral("mp3ClipAt"));
    a_clipSlider->setRange(0, 100);
    a_clipSlider->setValue(50);
    a_clipSlider->setMinimumWidth(60);
    a_clipSlider->setMaximumWidth(120);
    a_clipSlider->setEnabled(false);
    a_clipSlider->setToolTip(tr("Where the cut is, across the model's extent"));
    row->addWidget(a_clipSlider);
    auto clip = [this] {
        const int axis = a_clipBox->currentData().toInt();
        a_clipSlider->setEnabled(axis >= 0);
        a_view->setClip(axis, a_clipSlider->value() / 100.0);
        // (A solution's slice at the cut.)
        if (a_show == Show::Solution) updateScene();
    };
    connect(a_clipBox, &QComboBox::activated, this, clip);
    connect(a_clipSlider, &QSlider::valueChanged, this, clip);
    // What it draws of the part chosen in the tree: as the tree's menu has it.
    row->addSpacing(8);
    a_visibilityButton = button(tr("Visibility"), tr("How the view draws the part chosen in the tree: shown, hidden, its frame alone or see-through"),
                                "mp3Visibility");
    a_visibilityButton->setPopupMode(QToolButton::InstantPopup);
    // (Its arrow in its text, in the theme's colour and with room of its own:
    // a style draws its indicator over a text button's last letters.)
    a_visibilityButton->setText(tr("Visibility") + QStringLiteral(" \u25BE"));
    a_visibilityButton->setAccessibleName(tr("Visibility"));
    a_visibilityButton->setStyleSheet(QStringLiteral("QToolButton#mp3Visibility::menu-indicator { image: none; width: 0px; }"));
    {
        auto* menu = new QMenu(a_visibilityButton);
        menu->setObjectName(QStringLiteral("mp3VisibilityMenu"));
        // (Nothing chosen that is a part: said first - the button open, not
        // greyed as if it were broken.)
        a_visibilityHint = menu->addAction(tr("Choose a part first: a solid's feature or a material, in the tree or the view"));
        a_visibilityHint->setObjectName(QStringLiteral("mp3VisibilityHint"));
        a_visibilityHint->setEnabled(false);
        // (None checked where the node chosen is not a part.)
        auto* group = new QActionGroup(menu);
        group->setExclusionPolicy(QActionGroup::ExclusionPolicy::ExclusiveOptional);
        auto add = [&](const QString& text, const char* name, Visibility v) {
            QAction* a = menu->addAction(text, this, [this, v] {
                setVisibility(a_focus, v);
                updateVisibilityButton();   // (drawn so already: its check kept)
            });
            a->setObjectName(QString::fromLatin1(name));
            a->setCheckable(true);
            group->addAction(a);
            return a;
        };
        a_showAction = add(tr("Show"), "mp3VisibilityShow", Visibility::Shown);
        a_hideAction = add(tr("Hide"), "mp3VisibilityHide", Visibility::Hidden);
        a_frameAction = add(tr("Frame Only"), "mp3VisibilityFrame", Visibility::Frame);
        a_transparentAction = add(tr("Transparent"), "mp3VisibilityTransparent", Visibility::Transparent);
        menu->addSeparator();
        a_showAllAction = menu->addAction(tr("Show All"), this, [this] { showAllParts(); });
        a_showAllAction->setObjectName(QStringLiteral("mp3VisibilityShowAll"));
        a_visibilityButton->setMenu(menu);
    }
    // What it draws besides the faces: the geometry's vertices and edges, the
    // mesh's nodes.
    a_drawButton = button(tr("Draw"), tr("What the view draws besides the faces: the geometry's vertices and edges, the mesh's nodes"), "mp3Draw");
    a_drawButton->setPopupMode(QToolButton::InstantPopup);
    a_drawButton->setText(tr("Draw") + QStringLiteral(" \u25BE"));
    a_drawButton->setAccessibleName(tr("Draw"));
    a_drawButton->setStyleSheet(QStringLiteral("QToolButton#mp3Draw::menu-indicator { image: none; width: 0px; }"));
    {
        auto* menu = new QMenu(a_drawButton);
        menu->setObjectName(QStringLiteral("mp3DrawMenu"));
        auto add = [&](const QString& text, const char* name, bool on) {
            QAction* a = menu->addAction(text);
            a->setObjectName(QString::fromLatin1(name));
            a->setCheckable(true);
            a->setChecked(on);
            connect(a, &QAction::toggled, this, [this] {
                setDrawn(a_drawVerticesAction->isChecked(), a_drawEdgesAction->isChecked(), a_drawNodesAction->isChecked());
            });
            return a;
        };
        a_drawVerticesAction = add(tr("Vertices"), "mp3DrawVertices", a_drawVertices);
        a_drawEdgesAction = add(tr("Edges"), "mp3DrawEdges", a_drawEdges);
        a_drawNodesAction = add(tr("Mesh Nodes"), "mp3DrawNodes", a_drawNodes);
        // (The camera: near parts larger, as the view's own menu sets it.)
        menu->addSeparator();
        a_perspectiveAction = menu->addAction(tr("Perspective"));
        a_perspectiveAction->setObjectName(QStringLiteral("mp3Perspective"));
        a_perspectiveAction->setCheckable(true);
        a_perspectiveAction->setToolTip(tr("A perspective camera, near parts drawn larger; else orthographic"));
        a_drawButton->setMenu(menu);
    }
    // Play: what is shown animated - a frequency domain's solid through its
    // cycle, else its snapshots in turn.
    a_playButton = button(tr("Play"), tr("Animate what is shown: a frequency domain's solid through its cycle, else its output times in turn"),
                          "mp3Play");
    a_playButton->setCheckable(true);
    a_playButton->setEnabled(false);
    connect(a_playButton, &QToolButton::toggled, this, [this](bool on) {
        if (on != playing()) play(on);
    });
    a_animTimer = new QTimer(this);
    connect(a_animTimer, &QTimer::timeout, this, [this] {
        if (!a_anim.active || a_anim.frames <= 0) return;
        showAnimationFrame((a_anim.frame + 1) % a_anim.frames);
    });
    row->addStretch(1);
    // At the right: the pen, as the other viewers have it - what the user
    // draws over the model, laid on its faces, Claude reads (its menu: the
    // arrow beside it).
    a_penButton = new qucs_s::markup::PenButton(tr("Model"), viewBar);
    a_penButton->setObjectName(QStringLiteral("mp3Pen"));
    a_penButton->setAutoRaise(true);
    a_penButton->setProperty("layoutTool", true);
    row->addWidget(a_penButton);
    // Right of it the ruler, as the 2D tab has it.
    a_rulerButton = new QToolButton(viewBar);
    a_rulerButton->setIcon(LayoutDoc::toolIcon(LayoutDoc::ToolIcon::Ruler));
    a_rulerButton->setToolTip(tr("Ruler: drag to measure - from the top, the front or the side in the screen's plane, turned between points "
                                 "of the model -, snapped to corners and edges and to a slice's borders (Shift: along x, y or z; Escape clears)"));
    a_rulerButton->setAccessibleName(tr("Ruler"));
    a_rulerButton->setObjectName(QStringLiteral("mp3Ruler"));
    LayoutDoc::makeToolButton(a_rulerButton);
    a_rulerButton->setCheckable(true);
    row->addWidget(a_rulerButton);
    restylePen();
    all->addWidget(viewBar);
    updateVisibilityButton();
    // The work going on, in a row of its own below, as the 2D tab has it:
    // its stage as whole as the window's width allows - cut at its end, whole
    // in its tool tip -, its bar and Cancel. (Beside the view's buttons a
    // solve's stage pushed the row and the window wider.) Shown too for a
    // solution of the model as it was before an edit, its stage alone.
    a_progressRow = new QWidget(this);
    a_progressRow->setObjectName(QStringLiteral("mp3ProgressRow"));
    row = new QHBoxLayout(a_progressRow);
    row->setContentsMargins(8, 0, 6, 3);
    row->setSpacing(6);
    a_stage = new ElidedLabel(a_progressRow);
    a_stage->setObjectName(QStringLiteral("mp3Stage"));
    a_stage->setTextFormat(Qt::PlainText);
    row->addWidget(a_stage, 1);
    a_progress = new QProgressBar(a_progressRow);
    a_progress->setObjectName(QStringLiteral("mp3Progress"));
    a_progress->setRange(0, 1000);
    a_progress->setFixedWidth(160);
    a_progress->setTextVisible(true);
    row->addWidget(a_progress);
    a_cancel = new QPushButton(tr("Cancel"), a_progressRow);
    a_cancel->setObjectName(QStringLiteral("mp3Cancel"));
    a_cancel->setToolTip(tr("Stop the work going on"));
    connect(a_cancel, &QPushButton::clicked, this, &Multiphysics3DDoc::cancel);
    row->addWidget(a_cancel);
    a_progress->hide();
    a_cancel->hide();
    a_progressRow->hide();
    all->addWidget(a_progressRow);

    auto* split = new QSplitter(Qt::Vertical, this);
    split->setObjectName(QStringLiteral("mp3Splitter"));
    a_view = new View3D(split);
    connect(a_perspectiveAction, &QAction::toggled, a_view, &View3D::setPerspective);
    connect(a_view, &View3D::perspectiveChanged, a_perspectiveAction, &QAction::setChecked);
    // The pen taken up and put down; its menu's undo and clearing (one part:
    // the model, through its geometry, mesh and results).
    connect(a_penButton, &QToolButton::toggled, a_view, &View3D::setPenActive);
    connect(a_view, &View3D::penActiveChanged, this, [this](bool on) {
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
    connect(a_view, &View3D::drawingChanged, this, &Multiphysics3DDoc::updatePen);
    updatePen();
    // The ruler taken up and put down (the pen put down with it, and it
    // with the pen).
    connect(a_rulerButton, &QToolButton::toggled, a_view, &View3D::setRulerActive);
    connect(a_view, &View3D::rulerActiveChanged, this, [this](bool on) {
        const QSignalBlocker block(a_rulerButton);
        a_rulerButton->setChecked(on);
        // (A plot group's slices: their borders drawn while it is up.)
        if (a_show == Show::Plot) updateScene();
    });
    // Below it the messages, and the derived values' table beside them once
    // one is evaluated.
    auto* below = new QSplitter(Qt::Horizontal, split);
    below->setObjectName(QStringLiteral("mp3Below"));
    a_notes = new QPlainTextEdit(below);
    a_notes->setObjectName(QStringLiteral("mp3Messages"));
    a_notes->setReadOnly(true);
    a_notes->setMaximumBlockCount(500);
    a_table = new QTableWidget(0, 3, below);
    a_table->setObjectName(QStringLiteral("mp3Table"));
    a_table->setHorizontalHeaderLabels({tr("Node"), tr("Value of"), tr("Value")});
    a_table->verticalHeader()->hide();
    a_table->horizontalHeader()->setStretchLastSection(true);
    a_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    a_table->hide();
    below->addWidget(a_notes);
    below->addWidget(a_table);
    split->addWidget(a_view);
    split->addWidget(below);
    split->setStretchFactor(0, 5);
    split->setStretchFactor(1, 1);
    split->setSizes({600, 110});
    all->addWidget(split, 1);
}

void Multiphysics3DDoc::changeEvent(QEvent* event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::PaletteChange) updateScene();
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
        QTimer::singleShot(0, this, &Multiphysics3DDoc::restylePen);   // (once the palette has settled)
}

void Multiphysics3DDoc::restylePen()
{
    // The 2D tab's pen (and the ruler beside it) as it is drawn, padded
    // evenly and room kept for its arrow: without a sheet of its own the
    // platform's style laid it out, its icon off the middle (and Qt's macOS
    // style drew it unlike every other viewer's pen).
    const QString sheet = LayoutDoc::toolButtonRules(palette());
    for (QToolButton* b : {static_cast<QToolButton*>(a_penButton), a_rulerButton})
        if (b != nullptr && b->styleSheet() != sheet) b->setStyleSheet(sheet);
}

// ------------------------------------------------------------------ QucsDoc

void Multiphysics3DDoc::setName(const QString& name)
{
    a_DocName = name;
    a_model.fileName = name;
    emit stateChanged();
}

bool Multiphysics3DDoc::load()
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
    if (!m->is3D()) {
        misc::reportError(tr("Cannot read %1:\nit is a 2D model - Multiphysics opens it, not Multiphysics 3D").arg(a_DocName));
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
    a_firstShown = false;
    requestGeometry();
    return true;
}

bool Multiphysics3DDoc::reload()
{
    const QFileInfo asRead(a_DocName);
    QFile file(a_DocName);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QString why;
    std::optional<Model> m = Model::fromJson(file.readAll(), &why);
    if (!m || !m->is3D()) return false;
    a_readNotes = why;
    m->fileName = a_DocName;
    a_undo->clear();   // (its steps were of the model as it was)
    applyModel(*m, true);
    setDocChanged(false);
    emit signalFileChanged(false);
    stampedAs(asRead);
    say(tr("Read again: %1 changed on disk").arg(QFileInfo(a_DocName).fileName()));
    requestGeometry();
    return true;
}

bool Multiphysics3DDoc::writeTo(const QString& path)
{
    const QByteArray bytes = a_model.toJson();
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

int Multiphysics3DDoc::save()
{
    if (!writeTo(a_DocName)) {
        misc::reportError(tr("Cannot write %1").arg(a_DocName));
        return -1;
    }
    a_model.fileName = a_DocName;
    a_undo->setClean();
    setDocChanged(false);
    emit signalFileChanged(false);
    stampedFromFile();
    return 0;
}

void Multiphysics3DDoc::print(QPrinter*, QPainter* painter, bool, bool)
{
    const QImage image = a_view->picture(2);
    const QRect page = painter->viewport();
    const QSize fitted = image.size().scaled(page.size(), Qt::KeepAspectRatio);
    painter->drawImage(QRect(page.topLeft(), fitted), image);
}

void Multiphysics3DDoc::becomeCurrent(bool)
{
    if (a_App != nullptr) {
        a_App->undo->setEnabled(a_undo->canUndo());
        a_App->redo->setEnabled(a_undo->canRedo());
    }
}

double Multiphysics3DDoc::zoomBy(double factor)
{
    a_view->zoomBy(factor);
    return a_view->scale();
}

void Multiphysics3DDoc::showAll()
{
    a_view->fit();
}

void Multiphysics3DDoc::zoomToSelection()
{
    a_view->fit();
}

void Multiphysics3DDoc::showNoZoom()
{
    a_view->fit();
}

void Multiphysics3DDoc::undo()
{
    a_undo->undo();
}

void Multiphysics3DDoc::redo()
{
    a_undo->redo();
}

// ------------------------------------------------------------------ The model

bool Multiphysics3DDoc::setModel(const Model& model, const QString& what)
{
    if (model.toObject() == a_model.toObject()) return false;
    const Model before = a_model;
    applyModel(model);
    QPointer<Multiphysics3DDoc> self = this;
    a_undo->push(new ModelCommand3([self](const Model& m) {
        if (self) self->applyModel(m);
    }, before, model, what));
    return true;
}

bool Multiphysics3DDoc::editNode(const QString& tag, const std::function<void(Node&)>& change, const QString& what, QString* error)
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

std::shared_ptr<ParameterScope> Multiphysics3DDoc::parameters() const
{
    if (!a_parameters || a_parametersRevision != a_revision) {
        a_parameters = evaluateParameters(a_model);
        a_parametersRevision = a_revision;
    }
    return a_parameters;
}

void Multiphysics3DDoc::applyModel(const Model& model, bool read)
{
    endAnimation();
    const Parts before = partsOf(a_model), after = partsOf(model);
    a_model = model;
    a_model.fileName = a_DocName;
    ++a_revision;
    const bool geometry = read || before.geometry != after.geometry;
    // (Its results alone changed - a derived value, a plot added -: the
    // solution is of the model as it is still.)
    if (read || before.solved != after.solved) {
        ++a_solvedRevision;
        if (a_solution) a_solutionStale = true;
    }
    if (geometry) {
        a_geometryStale = true;
        a_meshStale = true;
        a_geometryTimer->start();
    } else if (before.mesh != after.mesh) {
        a_meshStale = true;
        if (a_show == Show::Mesh) showGeometry();
    }
    // (Read from its file: what was solved is of another model.)
    if (read) {
        a_solution.reset();
        a_solutions.clear();
        a_plotCache = {};
        fillPointChoices();
        fillTimeChoices();
        if (a_show == Show::Solution) a_show = Show::Geometry;
    }
    if (!a_focus.isEmpty() && !a_model.find(a_focus)) a_focus.clear();
    fillShowChoices();
    // (Its plot group gone, or no longer one: its solution shown.)
    if (a_show == Show::Plot) {
        const Node* g = a_model.find(a_plotGroup);
        if (!g || g->type != QLatin1String("plotgroup3d")) a_show = a_solution ? Show::Solution : Show::Geometry;
    }
    updateHighlight();
    updateScene();
    updateVisibilityButton();
    emit modelChanged();
    updateState();
}

void Multiphysics3DDoc::say(const QString& text, bool error)
{
    a_messages << text;
    if (a_notes) {
        if (error) a_notes->appendHtml(QStringLiteral("<span style='color:#c62828'>%1</span>").arg(text.toHtmlEscaped()));
        else a_notes->appendPlainText(text);
    }
}

// ------------------------------------------------------------------ Geometry and mesh

bool Multiphysics3DDoc::geometryBeingBuilt() const
{
    return a_job && (a_job->built || !a_job->topology);
}

bool Multiphysics3DDoc::meshBeingMade() const
{
    return a_job && (a_job->mesh || (a_job->solve && !a_job->givenMesh));
}

bool Multiphysics3DDoc::solving() const
{
    return a_job && a_job->solve;
}

bool Multiphysics3DDoc::meshing() const
{
    return a_job && a_job->mesh && !a_job->solve;
}

quint64 Multiphysics3DDoc::askFor(QList<quint64>& wanted, bool mesh, bool solve)
{
    const quint64 number = ++a_works;
    emit workAsked(number);
    if (a_job) wanted << number;
    else startJob(mesh, solve, {number});
    return number;
}

quint64 Multiphysics3DDoc::compute(const QString& study, const QString& solver, bool force)
{
    endAnimation();
    if (a_closed) return 0;
    a_study = study;
    a_asked.solver = solver;
    a_asked.force = force;
    return askFor(a_solveWanted, false, true);
}

quint64 Multiphysics3DDoc::requestGeometry()
{
    a_geometryTimer->stop();
    return a_closed ? 0 : askFor(a_geometryWanted, false, false);
}

quint64 Multiphysics3DDoc::buildMesh()
{
    return a_closed ? 0 : askFor(a_meshWanted, true, false);
}

void Multiphysics3DDoc::cancel()
{
    ++a_stops;
    a_geometryWanted.clear();
    a_meshWanted.clear();
    a_solveWanted.clear();
    if (a_job) a_job->cancel = true;
}

bool Multiphysics3DDoc::idle() const
{
    return !a_job && !a_geometryTimer->isActive() && a_geometryWanted.isEmpty() && a_meshWanted.isEmpty() && a_solveWanted.isEmpty();
}

bool Multiphysics3DDoc::worksOn(quint64 number) const
{
    return number != 0
           && ((a_job && a_job->numbers.contains(number)) || a_geometryWanted.contains(number) || a_meshWanted.contains(number) || a_solveWanted.contains(number));
}

quint64 Multiphysics3DDoc::workNumber() const
{
    return a_job && !a_job->numbers.isEmpty() ? a_job->numbers.first() : 0;
}

bool Multiphysics3DDoc::stopWork(quint64 number, bool forAll)
{
    if (!worksOn(number)) return false;
    for (QList<quint64>* wanted : {&a_geometryWanted, &a_meshWanted, &a_solveWanted}) wanted->removeAll(number);
    if (!a_job || !a_job->numbers.contains(number)) return false;
    if (a_job->numbers.size() > 1 && !forAll) {
        a_job->numbers.removeAll(number);
        return false;
    }
    ++a_stops;
    a_job->cancel = true;
    return true;
}

QString Multiphysics3DDoc::jobProgress() const
{
    if (!a_job) return {};
    // (A solve's: the physics and its phase as last told - "Solving, 64 %"
    // alone was said for most of an hour.)
    const QString what = a_job->solve ? a_job->doing() : QString();
    const QString stage = what.isEmpty() ? a_stage->text() : tr("Solving: %1").arg(what);
    return tr("%1, %2 %").arg(stage).arg(a_job->permille.load() / 10);
}

double Multiphysics3DDoc::jobFraction() const
{
    return a_job ? a_job->permille.load() / 1000.0 : -1;
}

void Multiphysics3DDoc::whenJobEnds(int ms, std::function<void(bool)> then, bool runningNow)
{
    if (!runningNow) return wait([this] { return idle(); }, ms, std::move(then));
    wait([this, job = std::weak_ptr<Job>(a_job)] { return !a_job || a_job != job.lock(); }, ms, std::move(then));
}

void Multiphysics3DDoc::whenWorkEnds(quint64 number, int ms, std::function<void(bool)> then)
{
    wait([this, number] { return !worksOn(number); }, ms, std::move(then));
}

void Multiphysics3DDoc::wait(std::function<bool()> over, int ms, std::function<void(bool)> then)
{
    if (a_closed) {
        QTimer::singleShot(0, qApp, [then] { then(false); });
        return;
    }
    if (over()) {
        then(true);
        return;
    }
    auto w = std::make_shared<Waiting>();
    w->then = std::move(then);
    w->over = std::move(over);
    w->timer = new QTimer(this);
    w->timer->setSingleShot(true);
    connect(w->timer, &QTimer::timeout, this, [this, w] {
        a_waiting.erase(std::remove(a_waiting.begin(), a_waiting.end(), w), a_waiting.end());
        w->timer->deleteLater();
        w->then(false);
    });
    w->timer->start(std::max(1, ms));
    a_waiting.push_back(w);
}

void Multiphysics3DDoc::wakeWaiting()
{
    std::vector<std::shared_ptr<Waiting>> ready;
    std::erase_if(a_waiting, [&ready](const std::shared_ptr<Waiting>& w) {
        if (!w->over()) return false;
        ready.push_back(w);
        return true;
    });
    for (const auto& w : ready) {
        w->timer->stop();
        w->timer->deleteLater();
    }
    for (const auto& w : ready) w->then(true);
}

QThread* Multiphysics3DDoc::jobThread() const
{
    return a_job ? a_job->thread : nullptr;
}

bool Multiphysics3DDoc::waitForIdle(int ms)
{
    // (In an event loop that sleeps, woken as the model's state moves: a
    //  loop of processEvents never slept.)
    misc::waitWhile([this] { return !idle(); }, ms, [this](QObject* context, const std::function<void()>& look) {
        connect(this, &Multiphysics3DDoc::stateChanged, context, look, Qt::QueuedConnection);
    });
    return idle();
}

void Multiphysics3DDoc::startJob(bool mesh, bool solve, const QList<quint64>& numbers)
{
    // (The change the timer waits to build is in this one. Over before the
    //  timer was, nobody was told that the model was idle.)
    a_geometryTimer->stop();
    auto job = std::make_shared<Job>();
    job->mesh = mesh;
    job->solve = solve;
    job->numbers = numbers;
    job->studyTag = a_study;
    job->asked = a_asked;
    job->asked.limit = memoryLimit();
    job->model = a_model;
    job->parameters = parameters();
    job->revision = a_solvedRevision;
    if (!a_geometryStale && a_geometry.ok()) job->topology = a_geometry.topology;
    if (solve && job->topology && a_mesh && !a_meshStale) job->givenMesh = a_mesh;
    a_job = job;
    a_stage->setText(solve ? tr("Solving") : mesh ? tr("Building the mesh") : tr("Building the geometry"));
    a_progress->setValue(0);
    a_stage->show();
    a_progress->show();
    a_cancel->show();
    // (Its row: at once where a stale solution's note has it shown, else once
    // the job has taken a quarter of a second.)
    job->thread = QThread::create([job] {
        // (Out of memory in this thread: a failed job, said - uncaught, it
        // aborted Qucs-S, every document with it.)
        try {
            if (!job->topology) {
                job->geometry = buildGeometry3(job->model, *job->parameters);
                job->built = true;
                if (!job->geometry.ok() || job->cancel) return;
                job->topology = job->geometry.topology;
            }
            // (A solve's mesh made first, where it has none: its first part.)
            const double meshShare = job->solve ? 0.3 : 1.0;
            if ((job->mesh || job->solve) && !job->givenMesh) {
                // (Held to the limit a solve is, unless a solve is forced past
                // it - a mesh alone not, whatever the last solve asked.)
                job->meshBuild = buildMesh3(job->model, *job->parameters, job->topology, [job, meshShare](double fraction, const QString&) {
                    job->permille = int(1000 * meshShare * fraction);
                    return !job->cancel.load();
                }, job->solve && job->asked.force ? 0.0 : job->asked.limit);
                if (!job->meshBuild.mesh || job->cancel) return;
                job->givenMesh = job->meshBuild.mesh;
                // (A mesh made alone: what a solve on it would hold and take.)
                if (!job->solve) job->estimates = estimate3(job->model, job->givenMesh);
            }
            if (job->solve)
                job->study = runStudy3(
                    job->model, job->parameters, job->topology, job->givenMesh, job->studyTag,
                    [job, meshShare](double fraction, const QString& what) {
                        job->permille = int(1000 * (meshShare + (1 - meshShare) * fraction));
                        {
                            std::lock_guard<std::mutex> lock(job->whatLock);
                            job->what = what;
                        }
                        return !job->cancel.load();
                    },
                    job->asked);
        } catch (const std::bad_alloc&) {
            const QString why = Multiphysics3DDoc::tr("there was not memory enough for it");
            if (!job->topology) {
                job->built = true;
                job->geometry.failedAt = job->model.geometry().tag;
                job->geometry.errors.insert(job->geometry.failedAt, why);
            } else if ((job->mesh || job->solve) && !job->givenMesh) {
                job->meshBuild.mesh.reset();
                job->meshBuild.error = why;
            } else {
                job->study.error = why;
            }
        }
    });
    // (A main thread's stack: the expressions compile by recursion.)
    job->thread->setStackSize(8u << 20);
    connect(job->thread, &QThread::finished, this, [this, job] {
        if (job == a_job) jobFinished();
    });
    job->started.start();
    a_progressTimer->start();
    job->thread->start();
    updateState();
}

void Multiphysics3DDoc::jobFinished()
{
    std::shared_ptr<Job> job = a_job;
    a_job.reset();
    a_progressTimer->stop();
    a_progressRow->hide();
    a_progress->hide();
    a_cancel->hide();
    if (!job) return;
    job->thread->deleteLater();
    job->thread = nullptr;
    const bool current = job->revision == a_solvedRevision;
    bool fit = false;
    if (job->cancel) {
        say(tr("Stopped"));
    } else if (current) {
        if (job->built) {
            a_geometry = job->geometry;
            a_geometryStale = false;
            watchFiles();
            const QList<QString> tags = a_geometry.errors.keys() + a_geometry.warnings.keys();
            for (const QString& tag : a_geometry.errors.keys()) {
                const Node* n = a_model.find(tag);
                say(tr("%1: %2").arg(n ? n->name() : tag, a_geometry.errors.value(tag)), true);
            }
            for (const QString& tag : a_geometry.warnings.keys()) {
                const Node* n = a_model.find(tag);
                say(tr("%1: %2").arg(n ? n->name() : tag, a_geometry.warnings.value(tag)));
            }
            if (a_geometry.ok() && a_geometry.topology) {
                const Topology3& t = *a_geometry.topology;
                say(tr("Geometry: %1 domains, %2 faces, %3 edges, %4 points (%5 ms)")
                        .arg(t.domains.size())
                        .arg(t.faces.size())
                        .arg(t.edges.size())
                        .arg(t.points.size())
                        .arg(job->started.elapsed()));
            }
            fit = !a_firstShown && a_geometry.topology && !a_geometry.topology->domains.empty();
        }
        if (job->mesh || (job->solve && job->meshBuild.mesh)) {
            for (const QString& w : job->meshBuild.warnings) say(tr("Mesh: %1").arg(w));
            if (job->meshBuild.mesh) {
                a_mesh = job->meshBuild.mesh;
                a_meshStale = false;
                const Mesh3& m = *a_mesh;
                const QString plans = m.byBand() ? tr("%1 plan triangles in %2 bands,").arg(QLocale().toString(qlonglong(m.planTriangles()))).arg(m.bands.size())
                                                 : tr("the plan's %1 triangles").arg(QLocale().toString(qlonglong(m.planTriangles())));
                say(tr("Mesh: %1 prisms, %2 nodes (%3 through %4 layers); its smallest angle %5°, its worst stretch %6 (%7 ms)")
                        .arg(QLocale().toString(qlonglong(m.prisms.size())), QLocale().toString(qlonglong(m.nodes.size())), plans)
                        .arg(m.heights.size() > 1 ? int(m.heights.size()) - 1 : 0)
                        .arg(m.minAngle, 0, 'f', 1)
                        .arg(m.maxStretch, 0, 'g', 3)
                        .arg(job->started.elapsed()));
                // What a solve on it would hold and take, and the limit.
                if (!job->solve) {
                    a_estimates = job->estimates;
                    for (const Estimate3& e : a_estimates) say(tr("Estimated: %1").arg(estimateText(e)));
                    const double limit = memoryLimit();
                    if (const QString past = pastTheLimit(a_estimates, limit); !past.isEmpty()) say(tr("Past the limit: %1").arg(past), true);
                    else if (limit > 0 && !a_estimates.empty())
                        say(tr("Within the memory limit of %1 (Multiphysics 3D > Settings)").arg(bytesText(limit)));
                }
                if (!job->solve) a_show = Show::Mesh;
            } else if (!job->built || job->geometry.ok()) {
                say(tr("Mesh: %1").arg(job->meshBuild.error.isEmpty() ? tr("not made") : job->meshBuild.error), true);
            }
        }
        if (job->solve) {
            if (job->built && !job->geometry.ok()) say(tr("Not solved: the geometry is not built"), true);
            else if (!job->givenMesh) {
                if (job->meshBuild.error.isEmpty() && !job->meshBuild.mesh) say(tr("Not solved: there is no mesh"), true);
            } else {
                if (!job->study.estimates.empty()) a_estimates = job->study.estimates;
                sayFinished(job->study, job->started.elapsed());
            }
        }
    } else if (job->solve) {
        say(tr("Not solved: the model changed while it was - Compute again"), true);
    }
    if (fit) a_firstShown = true;
    updateHighlight();
    updateScene(fit);
    // What was asked meanwhile, or the model changed under it.
    const bool geometryAgain = !a_geometryWanted.isEmpty() || (a_geometryStale && !job->cancel);
    const bool meshAgain = !a_meshWanted.isEmpty();
    const bool solveAgain = !a_solveWanted.isEmpty();
    // (One job for all: a solve makes the mesh, a mesh the geometry. It is
    //  the solve's first, then the mesh's.)
    const QList<quint64> numbers = std::exchange(a_solveWanted, {}) + std::exchange(a_meshWanted, {}) + std::exchange(a_geometryWanted, {});
    if (solveAgain) startJob(false, true, numbers);
    else if (meshAgain) startJob(true, false, numbers);
    else if (geometryAgain) startJob(false, false, numbers);
    updateState();
    wakeWaiting();
}

void Multiphysics3DDoc::watchFiles()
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

void Multiphysics3DDoc::updateState()
{
    int shown = a_show == Show::Solution ? 2 : a_show == Show::Mesh ? 1 : 0;
    if (a_show == Show::Plot) {
        const int at = a_showBox->findData(a_plotGroup);
        shown = at >= 0 ? at : 2;
    }
    a_showBox->setCurrentIndex(shown);
    a_plotBox->setEnabled(a_solution != nullptr);
    // (A solution shown as it was before an edit: said beside the bar.)
    if (!a_job) {
        const bool stale = (a_show == Show::Solution || a_show == Show::Plot) && a_solution && a_solutionStale;
        a_stage->setText(stale ? tr("The solution is of the model before its last change: Compute again") : QString());
        a_stage->setVisible(stale);
        a_progressRow->setVisible(stale);
    }
    emit stateChanged();
}

// ------------------------------------------------------------------ What is shown

void Multiphysics3DDoc::showGeometry()
{
    endAnimation();
    a_show = Show::Geometry;
    updateScene();
    updateState();
}

void Multiphysics3DDoc::showMesh()
{
    endAnimation();
    if (!a_mesh || a_meshStale) {
        say(tr("No mesh of the model as it is: Build Mesh first"), true);
        a_show = Show::Geometry;
        updateState();
        return;
    }
    a_show = Show::Mesh;
    updateScene();
    updateState();
}

void Multiphysics3DDoc::fillShowChoices()
{
    if (!a_showBox) return;
    QStringList names, tags;
    for (const Node& c : a_model.results().children)
        if (c.type == QLatin1String("plotgroup3d")) {
            names << c.name();
            tags << c.tag;
        }
    // (Made again where the groups changed alone: a choice open stays.)
    bool same = a_showBox->count() == 3 + names.size();
    for (int i = 0; same && i < names.size(); ++i)
        same = a_showBox->itemText(3 + i) == names[i] && a_showBox->itemData(3 + i).toString() == tags[i];
    if (same) return;
    while (a_showBox->count() > 3) a_showBox->removeItem(3);
    for (int i = 0; i < names.size(); ++i) a_showBox->addItem(names[i], tags[i]);
}

bool Multiphysics3DDoc::showPlotGroup(const QString& tag, QString* error)
{
    endAnimation();
    auto fail = [this, error](const QString& why) {
        if (error) *error = why;
        say(why, true);
        updateState();
        return false;
    };
    const Node* g = a_model.find(tag);
    if (!g || g->type != QLatin1String("plotgroup3d")) return fail(tr("there is no 3D plot group %1").arg(tag));
    if (!a_solution) return fail(tr("%1: not solved yet - Compute first").arg(g->name()));
    a_plotGroup = tag;
    a_show = Show::Plot;
    updateScene();
    updateState();
    return true;
}

namespace {

/// What field \a f is shown by: its variable - a magnetic field's |B|, its
/// potential A a vector of no value of its own; a flow's speed.
QString shownVariable(const Field3& f)
{
    return f.tag + QLatin1Char('.')
           + (f.type == QLatin1String("magnetic") ? QStringLiteral("normB") : f.type == QLatin1String("flow") ? QStringLiteral("U") : f.variable);
}

/// The expression plot group \a g colours by: its first coloured plot's.
QString groupExpression(const Node& g)
{
    for (const Node& p : g.children)
        if (p.enabled
            && (p.type == QLatin1String("surface") || p.type == QLatin1String("slice") || p.type == QLatin1String("isosurface")))
            return p.text(QStringLiteral("expression")).trimmed();
    return {};
}

} // namespace

void Multiphysics3DDoc::addDefaultPlots()
{
    if (!a_solution) return;
    Model m = a_model;
    std::map<QString, double> heights;
    for (const Solution3::Optics& o : a_solution->optics)
        if (std::isfinite(o.planeHeight)) heights[o.physics] = o.planeHeight;
    if (addDefaultPlots(m, a_solution->fields(), heights)) setModel(m, tr("Default Plots"));
}

bool Multiphysics3DDoc::addDefaultPlots(Model& m, const std::vector<Field3>& fields, const std::map<QString, double>& planeHeights)
{
    for (const Node& c : m.results().children)
        if (c.type == QLatin1String("plotgroup3d")) return false;
    // Each physics: its variable on the boundaries, and on a slice through the
    // middle across x alone (a surface, opaque, would hide it).
    const QString results = m.results().tag;
    bool any = false;
    // One pair a physics, of its first field: a full-wave solve's fields are
    // normE, Ex, Ey and Ez, and four pairs of one name each ("Electromagnetic
    // Waves, Frequency Domain (ewfd)") read as made again at each plot.
    QSet<QString> done;
    for (const Field3& f : fields) {
        if (done.contains(f.tag)) continue;
        done.insert(f.tag);
        const Node* physics = m.find(f.tag);
        const QString name = physics && physics->kind() ? physics->kind()->title : f.type;
        const QString variable = shownVariable(f);
        if (f.type == QLatin1String("rays")) {
            // Its rays, by wavelength; where the media absorbed some, that
            // power's density on the boundaries with the rays over it.
            const QString t = f.tag;
            Node g = m.make(QStringLiteral("plotgroup3d"));
            g.label = tr("Ray Trajectories (%1)").arg(t);
            if (const Node* added = m.add(results, g)) {
                Node rays = m.make(QStringLiteral("rayplot"));
                rays.props.insert(QStringLiteral("physics"), t);
                m.add(added->tag, rays);
                any = true;
            }
            const bool absorbed = std::any_of(f.values.begin(), f.values.end(), [](double v) { return v > 0; });
            if (absorbed) {
                Node g2 = m.make(QStringLiteral("plotgroup3d"));
                g2.label = tr("Absorbed Power (%1)").arg(t);
                if (const Node* added = m.add(results, g2)) {
                    Node plot = m.make(QStringLiteral("surface"));
                    plot.props.insert(QStringLiteral("expression"), t + QStringLiteral(".Q"));
                    plot.props.insert(QStringLiteral("colors"), QStringLiteral("thermal"));
                    m.add(added->tag, plot);
                    Node rays = m.make(QStringLiteral("rayplot"));
                    rays.props.insert(QStringLiteral("physics"), t);
                    rays.props.insert(QStringLiteral("by"), QStringLiteral("single"));
                    rays.props.insert(QStringLiteral("color"), QStringLiteral("white"));
                    m.add(added->tag, rays);
                }
            }
            continue;
        }
        if (f.type == QLatin1String("solid")) {
            // Its stress and displacement on its boundaries, drawn where it
            // has moved (as the plane's are). A frequency domain's: the peak
            // of its von Mises over a cycle and its amplitude, drawn deformed
            // where it moves most - what is coloured and what is drawn
            // agreeing at a resonance, a quarter cycle out of phase.
            const QString t = f.tag;
            const bool harmonic = harmonicLayout(f);
            const std::pair<QString, QString> two[2] = {
                {tr("Stress (%1)").arg(t), t + (harmonic ? QStringLiteral(".misespeak") : QStringLiteral(".mises"))},
                {tr("Displacement (%1)").arg(t), t + QStringLiteral(".disp")}};
            for (const auto& [label, expression] : two) {
                Node g = m.make(QStringLiteral("plotgroup3d"));
                g.label = label;
                if (harmonic) g.props.insert(QStringLiteral("phasemode"), QStringLiteral("largest"));
                const Node* added = m.add(results, g);
                if (!added) continue;
                const QString group = added->tag;
                Node plot = m.make(QStringLiteral("surface"));
                plot.props.insert(QStringLiteral("expression"), expression);
                if (expression.contains(QLatin1String(".mises"))) plot.props.insert(QStringLiteral("unit"), QStringLiteral("MPa"));
                else plot.props.insert(QStringLiteral("colors"), QStringLiteral("viridis"));
                m.add(group, plot);
                Node moved = m.make(QStringLiteral("deformation"));
                moved.props.insert(QStringLiteral("x"), t + QStringLiteral(".u"));
                moved.props.insert(QStringLiteral("y"), t + QStringLiteral(".v"));
                moved.props.insert(QStringLiteral("z"), t + QStringLiteral(".w"));
                m.add(group, moved);
                any = true;
            }
            continue;
        }
        if (f.type == QLatin1String("acoustics")) {
            // Its pressure on its boundaries and a slice across x - a
            // frequency domain's where it is largest over a cycle -, and its
            // sound pressure level on them.
            const QString t = f.tag;
            const bool harmonic = harmonicLayout(f);
            const std::pair<QString, QString> two[2] = {{tr("Acoustic Pressure (%1)").arg(t), t + QStringLiteral(".p")},
                                                         {tr("Sound Pressure Level (%1)").arg(t), t + QStringLiteral(".Lp")}};
            for (const auto& [label, expression] : two) {
                Node g = m.make(QStringLiteral("plotgroup3d"));
                g.label = label;
                if (harmonic && expression.endsWith(QLatin1String(".p"))) g.props.insert(QStringLiteral("phasemode"), QStringLiteral("largest"));
                const Node* added = m.add(results, g);
                if (!added) continue;
                for (const QString type : {QStringLiteral("surface"), QStringLiteral("slice")}) {
                    Node plot = m.make(type);
                    plot.props.insert(QStringLiteral("expression"), expression);
                    if (expression.endsWith(QLatin1String(".p"))) plot.props.insert(QStringLiteral("colors"), QStringLiteral("coolwarm"));
                    if (type == QLatin1String("slice")) plot.props.insert(QStringLiteral("plane"), QStringLiteral("x"));
                    m.add(added->tag, plot);
                }
                any = true;
            }
            continue;
        }
        if (f.type == QLatin1String("flow")) {
            // Its speed on a slice with streamlines from its boundaries; its
            // pressure on them.
            const QString t = f.tag;
            Node g = m.make(QStringLiteral("plotgroup3d"));
            g.label = tr("Velocity (%1)").arg(t);
            if (const Node* added = m.add(results, g)) {
                Node slice = m.make(QStringLiteral("slice"));
                slice.props.insert(QStringLiteral("expression"), t + QStringLiteral(".U"));
                slice.props.insert(QStringLiteral("colors"), QStringLiteral("rainbow"));
                m.add(added->tag, slice);
                Node lines = m.make(QStringLiteral("streamline"));
                lines.props.insert(QStringLiteral("x"), t + QStringLiteral(".u"));
                lines.props.insert(QStringLiteral("y"), t + QStringLiteral(".v"));
                lines.props.insert(QStringLiteral("z"), t + QStringLiteral(".w"));
                m.add(added->tag, lines);
                any = true;
            }
            Node g2 = m.make(QStringLiteral("plotgroup3d"));
            g2.label = tr("Pressure (%1)").arg(t);
            if (const Node* added = m.add(results, g2)) {
                Node plot = m.make(QStringLiteral("surface"));
                plot.props.insert(QStringLiteral("expression"), t + QStringLiteral(".p"));
                plot.props.insert(QStringLiteral("colors"), QStringLiteral("coolwarm"));
                m.add(added->tag, plot);
                any = true;
            }
            continue;
        }
        for (const QString type : {QStringLiteral("surface"), QStringLiteral("slice")}) {
            Node g = m.make(QStringLiteral("plotgroup3d"));
            g.label = type == QLatin1String("surface") ? tr("%1 (%2)").arg(name, f.tag) : tr("%1, slice (%2)").arg(name, f.tag);
            const Node* added = m.add(results, g);
            if (!added) continue;
            Node plot = m.make(type);
            plot.props.insert(QStringLiteral("expression"), variable);
            if (type == QLatin1String("slice")) plot.props.insert(QStringLiteral("plane"), QStringLiteral("x"));
            m.add(added->tag, plot);
            any = true;
        }
        // A 2.5D solve's field in the plan: across z where its reference
        // slab mode is largest (the core's middle), as a varFDTD user looks
        // at it - |E| there the plan's field times X there.
        if (f.type == QLatin1String("waves25")) {
            Node g = m.make(QStringLiteral("plotgroup3d"));
            g.label = tr("%1, in the plan (%2)").arg(name, f.tag);
            if (const Node* added = m.add(results, g)) {
                Node plot = m.make(QStringLiteral("slice"));
                plot.props.insert(QStringLiteral("expression"), variable);
                plot.props.insert(QStringLiteral("plane"), QStringLiteral("z"));
                const auto at = planeHeights.find(f.tag);
                if (at != planeHeights.end() && std::isfinite(at->second)) {
                    plot.props.insert(QStringLiteral("entry"), QStringLiteral("values"));
                    plot.props.insert(QStringLiteral("at"), QString::number(at->second, 'g', 12));
                }
                m.add(added->tag, plot);
            }
        }
    }
    return any;
}

void Multiphysics3DDoc::showSolution()
{
    endAnimation();
    if (!a_solution) {
        say(tr("Not solved yet: Compute first"), true);
        updateState();
        return;
    }
    a_show = Show::Solution;
    updateScene();
    updateState();
}

QString Multiphysics3DDoc::plotExpression() const
{
    if (!a_plot.isEmpty()) return a_plot;
    if (a_solution && !a_solution->fields().empty()) return shownVariable(a_solution->fields().front());
    return {};
}

void Multiphysics3DDoc::setPlotExpression(const QString& text)
{
    const QString t = text.trimmed();
    // (What was typed taken: the box follows what is shown again.)
    if (a_plotBox && a_plotBox->lineEdit()) a_plotBox->lineEdit()->setModified(false);
    // (A plot group shown: the box says what it colours by - left as it is,
    // nothing changed; another expression, the solution shown by it - one
    // that does not read said, the group shown still.)
    if (a_show == Show::Plot) {
        const Node* g = a_model.find(a_plotGroup);
        if (t.isEmpty() || (g && t == groupExpression(*g))) return;
        if (a_solution) {
            const Expression e = Expression::compile(t, a_solution->scope());
            if (!e.isValid()) {
                say(tr("Plot %1: %2").arg(t, e.error()), true);
                if (g && a_plotBox) a_plotBox->setEditText(groupExpression(*g));
                return;
            }
        }
        a_plot = t;
        showSolution();
        return;
    }
    if (t == a_plot) return;
    a_plot = t;
    if (a_solution && !t.isEmpty()) {
        const Expression e = Expression::compile(t, a_solution->scope());
        if (!e.isValid()) say(tr("Plot %1: %2").arg(t, e.error()), true);
    }
    if (a_plotBox && a_plotBox->currentText() != plotExpression()) a_plotBox->setEditText(plotExpression());
    if (a_show == Show::Solution) updateScene();
}

void Multiphysics3DDoc::fillPlotChoices()
{
    if (!a_plotBox || !a_solution) return;
    const QString now = plotExpression();
    a_plotBox->clear();
    for (const Field3& f : a_solution->fields()) {
        const QString p = f.tag + QLatin1Char('.');
        if (f.type == QLatin1String("solid")) {
            for (const char* v : {"disp", "mises", "u", "v", "w", "Ws"}) a_plotBox->addItem(p + QString::fromLatin1(v));
            if (harmonicLayout(f)) a_plotBox->addItem(p + QStringLiteral("misespeak"));
            continue;
        }
        if (f.type == QLatin1String("semiconductor")) {
            for (const char* v : {"V", "n", "p", "Ndop", "normE", "normJ", "Ec", "R"}) a_plotBox->addItem(p + QString::fromLatin1(v));
            continue;
        }
        if (f.type == QLatin1String("magnetic")) {
            for (const char* v : {"normB", "Bx", "By", "Bz", "normH", "Wm", "Az"}) a_plotBox->addItem(p + QString::fromLatin1(v));
            continue;
        }
        if (f.type == QLatin1String("flow")) {
            for (const char* v : {"U", "p", "u", "v", "w", "vort"}) a_plotBox->addItem(p + QString::fromLatin1(v));
            continue;
        }
        if (f.type == QLatin1String("acoustics")) {
            for (const char* v : {"p", "pabs", "Lp", "p_im", "vabs", "normI"}) a_plotBox->addItem(p + QString::fromLatin1(v));
            continue;
        }
        a_plotBox->addItem(p + f.variable);
        if (f.type == QLatin1String("heat")) a_plotBox->addItem(p + QStringLiteral("normq"));
        else if (f.type == QLatin1String("electrostatics")) {
            a_plotBox->addItem(p + QStringLiteral("normE"));
            a_plotBox->addItem(p + QStringLiteral("normD"));
        } else if (f.type == QLatin1String("currents")) {
            a_plotBox->addItem(p + QStringLiteral("normJ"));
            a_plotBox->addItem(p + QStringLiteral("Qrh"));
            a_plotBox->addItem(p + QStringLiteral("normE"));
        }
    }
    // (What was plotted kept, where the solution still reads it.)
    if (!a_plot.isEmpty() && !Expression::compile(a_plot, a_solution->scope()).isValid()) a_plot.clear();
    a_plotBox->setEditText(a_plot.isEmpty() ? plotExpression() : now);
}

QString Multiphysics3DDoc::showSpectrum(bool open, QString* error)
{
    auto fail = [error](const QString& why) {
        if (error) *error = why;
        return QString();
    };
    if (!a_solution || !a_solution->spectral || a_solution->optics.empty()) return fail(tr("no light is solved over wavelengths (an eigenmode expansion or a full-wave solve)"));
    const Solution3::Optics& o = a_solution->optics.front();
    if (o.results.size() < 2) return fail(o.rf ? tr("%1 is solved at one frequency: a spectrum wants two or more").arg(o.physics)
                                               : tr("%1 is solved at one wavelength: a spectrum wants two or more").arg(o.physics));
    // By wavelength, rising - an RF solve's by frequency.
    std::vector<int> order(o.results.size());
    for (std::size_t k = 0; k < order.size(); ++k) order[k] = int(k);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return o.rf ? o.results[std::size_t(a)].frequency < o.results[std::size_t(b)].frequency
                    : o.results[std::size_t(a)].frequency > o.results[std::size_t(b)].frequency;
    });
    const int N = int(o.results.front().portModes.size());
    const QString axis = o.rf ? QStringLiteral("frequency") : QStringLiteral("lambda");
    qucs_s::dataset::Variable lambda;
    lambda.name = axis;
    lambda.independent = true;
    for (int k : order) lambda.re << (o.rf ? o.results[std::size_t(k)].frequency : 299792458.0 / o.results[std::size_t(k)].frequency);
    QList<qucs_s::dataset::Variable> vars{lambda};
    QJsonObject units{{axis, o.rf ? QStringLiteral("Hz") : QStringLiteral("m")}};
    QStringList traces;
    int first = -1;
    for (int j = 0; j < N; ++j) {
        if (!o.device.ports[std::size_t(o.results.front().portModes[std::size_t(j)].port)].excite) continue;
        if (first < 0) first = j;
        for (int i = 0; i < N; ++i) {
            const QString base = N <= 9 ? QStringLiteral("S%1%2").arg(i + 1).arg(j + 1) : QStringLiteral("S_%1_%2").arg(i + 1).arg(j + 1);
            qucs_s::dataset::Variable dB, arg;
            dB.name = base + QStringLiteral("dB");
            arg.name = base + QStringLiteral("_arg");
            dB.dependencies = arg.dependencies = QStringList{axis};
            for (int k : order) {
                const std::complex<double> v = o.results[std::size_t(k)].S(i, j);
                dB.re << 10 * std::log10(std::max(std::norm(v), 1e-300));
                arg.re << std::arg(v) * 180 / M_PI;
            }
            units.insert(dB.name, QStringLiteral("dB"));
            units.insert(arg.name, QStringLiteral("deg"));
            if (j == first) traces << dB.name;
            vars << dB << arg;
        }
    }
    for (int i = 0; i < N; ++i) {
        qucs_s::dataset::Variable n;
        const EmeResult::PortMode& pm = o.results.front().portModes[std::size_t(i)];
        if (o.device.ports[std::size_t(pm.port)].lumped) continue;
        n.name = QStringLiteral("neff_%1_%2").arg(o.device.ports[std::size_t(pm.port)].name, pm.label);
        n.dependencies = QStringList{axis};
        for (int k : order) n.re << o.results[std::size_t(k)].portModes[std::size_t(i)].neff.real();
        vars << n;
    }
    if (traces.isEmpty()) return fail(tr("%1 feeds no port mode").arg(o.physics));
    QString base;
    if (getDocName().isEmpty()) {
        const QString dir = misc::cacheDir() + QStringLiteral("/multiphysics3d");
        QDir().mkpath(dir);
        base = dir + QStringLiteral("/untitled");
    } else {
        const QFileInfo fi(getDocName());
        base = fi.absoluteDir().filePath(fi.completeBaseName());
    }
    const QString dat = base + QStringLiteral("_spectrum.dat"), dpl = base + QStringLiteral("_spectrum.dpl");
    qucs_s::dataimport::Data data;
    data.variables = vars;
    qucs_s::dataimport::Origin origin;
    origin.source = getDocName().isEmpty() ? tr("(a model not saved)") : getDocName();
    origin.format = tr("Qucs-S multiphysics 3D model");
    origin.imported = QDateTime::currentDateTime();
    origin.units = units;
    QString why;
    if (!qucs_s::dataimport::writeDataset(dat, data, origin, &why)) return fail(why);
    say(o.rf ? tr("Spectrum: %1 written (each S-parameter's |S| in dB and phase, against the frequency)").arg(QFileInfo(dat).fileName())
             : tr("Spectrum: %1 written (each S-parameter's |S|² in dB and phase, each port mode's index, against the wavelength)").arg(QFileInfo(dat).fileName()));
    if (open && a_App != nullptr) {
        const QString shown = a_App->showPythonDisplay(QJsonObject{{QStringLiteral("display"), dpl},
                                                                   {QStringLiteral("dataset"), dat},
                                                                   {QStringLiteral("traces"), QJsonArray::fromStringList(traces)},
                                                                   {QStringLiteral("type"), QStringLiteral("rect")},
                                                                   {QStringLiteral("title"), o.rf ? tr("%1: S of port %2 fed").arg(o.physics).arg(first + 1)
                                                                                                  : tr("%1: |S|² of port mode %2 fed").arg(o.physics).arg(first + 1)},
                                                                   {QStringLiteral("replace"), true},
                                                                   {QStringLiteral("ylabel"), o.rf ? tr("|S| (dB)") : tr("|S|² (dB)")},
                                                                   {QStringLiteral("xlabel"), o.rf ? tr("frequency (Hz)") : tr("lambda (m)")}});
        if (!shown.isEmpty()) return fail(shown);
        for (QucsDoc* d : a_App->allDocuments())
            if (QFileInfo(d->getDocName()) == QFileInfo(dpl) && d->getDocChanged()) d->save();
    }
    return dat;
}

void Multiphysics3DDoc::fillTimeChoices()
{
    if (!a_timeBox) return;
    a_timeBox->clear();
    // (In time, its output times; over wavelengths, its wavelengths; of an
    // Eigenfrequency step, its modes' frequencies - each snapshot as its own
    // step kept it, a study's steps of more than one kind each theirs.)
    const int n = a_solution ? a_solution->snapshotCount() : 0;
    const bool spectral = n > 0 && a_solution->spectral;
    int modes = 0, frequencies = 0, rests = 0;
    for (int i = 0; i < n; ++i) {
        if (a_solution->snapshotMode(i)) ++modes;
        else if (a_solution->snapshotFrequencyDomain(i)) ++frequencies;
        else if (a_solution->snapshotAtRest(i)) ++rests;
    }
    const bool inTime = n > 0 && (a_solution->timeDependent || spectral || modes > 0 || frequencies > 0);
    a_timeLabel->setVisible(inTime);
    a_timeBox->setVisible(inTime);
    if (!inTime) return;
    // (An RF solve's spectral snapshots in Hz.)
    const bool hertz = spectral && a_solution->inHertz;
    // (Steps of more than one kind: each item saying its own.)
    // (A spectrum's with a step at rest's after it: mixed too.)
    // (A spectrum's with a Frequency Domain step of other physics: mixed too
    // - that step's frequencies in Hz, not as the spectrum's.)
    const bool mixed = rests > 0 || (spectral && frequencies > 0) || (!spectral && modes < n && frequencies < n && modes + frequencies > 0);
    a_timeLabel->setText(mixed              ? tr("Solution:")
                         : hertz            ? tr("Frequency:")
                         : spectral         ? tr("Wavelength:")
                         : modes == n       ? tr("Eigenfrequency:")
                         : frequencies == n ? tr("Frequency:")
                                            : tr("Time:"));
    for (int i = 0; i < n; ++i) {
        const QString f = formatQuantity(a_solution->snapshotFrequency(i), Dim::of(0, 0, -1));
        // (A step at rest's among modes or frequencies, not in time: said so,
        // not "0 s".)
        a_timeBox->addItem(a_solution->snapshotAtRest(i)                   ? tr("at rest")
                           : spectral && a_solution->snapshotFrequencyDomain(i) ? f
                           : hertz                                            ? f
                           : spectral ? formatQuantity(299792458.0 / a_solution->snapshotFrequency(i), Dim::length())
                           : a_solution->snapshotMode(i) ? (mixed ? tr("mode %1: %2") : tr("%1: %2")).arg(a_solution->snapshotModeNumber(i)).arg(f)
                           : a_solution->snapshotFrequencyDomain(i) ? f
                           : a_solution->timeDependent ? formatQuantity(a_solution->snapshotTime(i), Dim::of(0, 0, 1))
                                                       : tr("at rest"));
    }
    a_timeBox->setCurrentIndex(a_solution->selected());
}

DerivedResult Multiphysics3DDoc::evaluate(const QString& tag)
{
    DerivedResult out;
    const Node* n = a_model.find(tag);
    static const QStringList derived = {QStringLiteral("global"), QStringLiteral("integral"), QStringLiteral("average"), QStringLiteral("maximum"),
                                        QStringLiteral("minimum"), QStringLiteral("pointeval")};
    if (!n || !derived.contains(n->type)) {
        out.error = n ? tr("%1 is not a derived value that a 3D model evaluates").arg(n->name()) : tr("there is no node %1").arg(tag);
        return out;
    }
    if (a_solutions.empty()) {
        out.error = tr("%1: the model is not computed yet - Compute first").arg(n->name());
        say(out.error, true);
        return out;
    }
    // At each output time and point it asks for, or at the one shown; that
    // one shown again after.
    const int shown = shownTime();
    std::vector<Instance3> each;
    if (n->text(QStringLiteral("solutions")) != QLatin1String("selected")) {
        each = instances3(a_solutions, true);
    } else {
        Instance3 at;
        at.point = std::max(0, shownPoint());
        at.snapshot = shown;
        each.push_back(at);
    }
    for (const Instance3& at : each) {
        Solution3* s = select3(a_solutions, at);
        if (!s) continue;
        const DerivedResult one = evaluateDerived3(*s, *n);
        for (DerivedValue v : one.values) {
            if (!at.label.isEmpty()) v.name = at.label + QStringLiteral(": ") + v.name;
            out.values << v;
        }
        if (out.error.isEmpty() && !one.error.isEmpty()) out.error = at.label.isEmpty() ? one.error : at.label + QStringLiteral(": ") + one.error;
        if (out.note.isEmpty()) out.note = one.note;
    }
    for (const auto& s : a_solutions)
        if (s->snapshotCount() > 0) s->select(s->endSnapshot());
    if (a_solution && shown >= 0) a_solution->select(shown);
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
    a_table->setVisible(a_table->rowCount() > 0);
    a_table->resizeColumnsToContents();
    for (const DerivedValue& v : out.values) say(tr("%1: %2 = %3").arg(n->name(), v.name, v.text));
    if (!out.error.isEmpty()) say(tr("%1: %2").arg(n->name(), out.error), out.values.isEmpty());
    else if (!out.note.isEmpty()) say(tr("%1: %2").arg(n->name(), out.note));
    return out;
}

QString Multiphysics3DDoc::runExport(const QString& tag, QString* error, const std::function<QString(const QString&)>& beforeWrite)
{
    auto fail = [this, error](const QString& why) {
        if (error) *error = why;
        say(why, true);
        return QString();
    };
    const Node* n = a_model.find(tag);
    if (!n || !n->kind() || n->kind()->group != QLatin1String("export")) return fail(tr("there is no export %1").arg(tag));
    if (a_solutions.empty()) return fail(tr("%1: the model is not computed yet - Compute first").arg(n->name()));
    // Where: its File (relative to the model's folder), else beside the
    // model (in the cache while it has no file) as model_tag.
    QString path = n->text(QStringLiteral("file")).trimmed();
    QString dir, base;
    if (path.isEmpty()) {
        if (getDocName().isEmpty()) {
            dir = misc::cacheDir() + QStringLiteral("/multiphysics3d");
            QDir().mkpath(dir);
            base = QStringLiteral("untitled_") + tag;
        } else {
            dir = QFileInfo(getDocName()).absolutePath();
            base = QFileInfo(getDocName()).completeBaseName() + QLatin1Char('_') + tag;
        }
    } else {
        if (QFileInfo(path).isRelative()) {
            if (getDocName().isEmpty()) return fail(tr("%1: %2 is relative to the model's folder - save the model first").arg(n->name(), path));
            path = QFileInfo(getDocName()).absoluteDir().absoluteFilePath(path);
        }
        dir = QFileInfo(path).absolutePath();
        base = QFileInfo(path).completeBaseName();
    }
    const int shown = shownTime();
    const Export3 out = export3(a_solutions, *n, base);
    for (const auto& s : a_solutions)
        if (s->snapshotCount() > 0) s->select(s->endSnapshot());
    if (a_solution && shown >= 0) a_solution->select(shown);
    if (!out.main.error.isEmpty()) return fail(tr("%1: %2").arg(n->name(), out.main.error));
    if (path.isEmpty()) path = QDir(dir).filePath(base + QLatin1Char('.') + out.main.suffix);
    if (!QFileInfo(dir).isDir() && !QDir().mkpath(dir))
        return fail(tr("%1: the folder %2 cannot be made, so %3 is not written").arg(n->name(), QDir::toNativeSeparators(dir), QFileInfo(path).fileName()));
    auto write = [&fail, &beforeWrite, n](const QString& to, const QByteArray& bytes) {
        if (beforeWrite)
            if (const QString no = beforeWrite(to); !no.isEmpty()) {
                fail(no);
                return false;
            }
        QSaveFile file(to);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) < 0 || !file.commit()) {
            fail(tr("%1: %2 cannot be written: %3").arg(n->name(), QDir::toNativeSeparators(to), file.errorString()));
            return false;
        }
        return true;
    };
    if (!write(path, out.main.data.isEmpty() ? out.main.text.toUtf8() : out.main.data)) return QString();
    if (!out.main.coordinates.isEmpty() && !write(QDir(dir).filePath(base + QStringLiteral("_xy.npy")), out.main.coordinates)) return QString();
    for (const auto& [end, bytes] : out.parts)
        if (!write(QDir(dir).filePath(base + end), bytes)) return QString();
    say(tr("%1: %2 written - %3").arg(n->name(), QFileInfo(path).fileName(), out.main.summary));
    return path;
}

void Multiphysics3DDoc::fillPointChoices()
{
    if (!a_pointBox) return;
    a_pointBox->clear();
    const bool swept = a_solutions.size() > 1;
    a_pointLabel->setVisible(swept);
    a_pointBox->setVisible(swept);
    if (!swept) return;
    for (const auto& s : a_solutions) a_pointBox->addItem(s->label);
    a_pointBox->setCurrentIndex(shownPoint());
}

int Multiphysics3DDoc::shownPoint() const
{
    for (std::size_t i = 0; i < a_solutions.size(); ++i)
        if (a_solutions[i] == a_solution) return int(i);
    return -1;
}

void Multiphysics3DDoc::setShownPoint(int index)
{
    endAnimation();
    if (index < 0 || index >= int(a_solutions.size()) || a_solutions[std::size_t(index)] == a_solution) return;
    // (The output time shown kept, where the point has it.)
    const int time = shownTime();
    a_solution = a_solutions[std::size_t(index)];
    if (time >= 0 && time < a_solution->snapshotCount()) a_solution->select(time);
    if (a_pointBox && a_pointBox->currentIndex() != index) a_pointBox->setCurrentIndex(index);
    fillTimeChoices();
    if (a_show == Show::Solution) updateScene();
    emit stateChanged();
}

int Multiphysics3DDoc::shownTime() const
{
    return a_solution && a_solution->snapshotCount() > 0 ? a_solution->selected() : -1;
}

void Multiphysics3DDoc::setShownTime(int index)
{
    endAnimation();
    if (!a_solution || a_solution->snapshotCount() == 0) return;
    a_solution->select(index);
    if (a_timeBox && a_timeBox->currentIndex() != a_solution->selected()) a_timeBox->setCurrentIndex(a_solution->selected());
    if (a_show == Show::Solution) updateScene();
    emit stateChanged();
}

QStringList Multiphysics3DDoc::opticsSummary(const Solution3::Optics& o)
{
    QStringList lines;
    if (o.results.empty()) return lines;
    const EmeResult& r = o.results.back();
    QStringList modes;
    for (int i = 0; i < int(r.portModes.size()); ++i) {
        const EmePort& port = o.device.ports[std::size_t(r.portModes[std::size_t(i)].port)];
        if (port.lumped) modes << tr("%1: lumped port %2 (%3)").arg(i + 1).arg(port.name, formatQuantity(port.impedance, Dim::resistance()));
        else
            modes << tr("%1: port %2 %3 (neff %4)")
                         .arg(i + 1)
                         .arg(port.name, r.portModes[std::size_t(i)].label, formatNumber(r.portModes[std::size_t(i)].neff.real(), 6));
    }
    lines << tr("%1, its S-parameter ports - %2").arg(o.physics, modes.join(QLatin1String("; ")));
    for (int j = 0; j < int(r.portModes.size()); ++j) {
        if (!o.device.ports[std::size_t(r.portModes[std::size_t(j)].port)].excite) continue;
        QStringList row;
        for (int i = 0; i < int(r.portModes.size()); ++i)
            row << (o.rf ? QStringLiteral("S%1%2 %3 dB %4°").arg(i + 1).arg(j + 1).arg(formatNumber(10 * std::log10(std::norm(r.S(i, j))), 4),
                                                                         formatNumber(std::arg(r.S(i, j)) * 180 / M_PI, 4))
                         : QStringLiteral("S%1%2 %3 dB").arg(i + 1).arg(j + 1).arg(formatNumber(10 * std::log10(std::norm(r.S(i, j))), 4)));
        // (Its balance where its solver gave one: read past the list's end,
        // a 2.5D solve's left empty, it crashed the app.)
        if (j < int(r.balance.size()))
            lines << tr("  fed %1: %2; out %3 %").arg(j + 1).arg(row.join(QLatin1String(", ")), formatNumber(100 * r.balance[std::size_t(j)], 5));
        else
            lines << tr("  fed %1: %2").arg(j + 1).arg(row.join(QLatin1String(", ")));
    }
    return lines;
}

void Multiphysics3DDoc::sayFinished(const StudyRun3& r, qint64 ms)
{
    for (const QString& line : r.log) say(line);
    if (!r.ok()) {
        say(tr("Not solved: %1").arg(r.error), true);
        return;
    }
    // (A sweep's points each a solution: the last shown.)
    a_solutions = r.solutions;
    a_solution = r.solutions.back();
    a_solutionStale = false;
    for (const QString& w : r.warnings) say(tr("Warning: %1").arg(w));
    if (!r.stopped.isEmpty()) say(r.stopped, true);
    if (a_solutions.size() > 1) say(tr("%1 points of %2: %3, the last, shown").arg(a_solutions.size()).arg(r.swept.join(QLatin1String(", ")), a_solution->label));
    // (Its output times alone; where it ends past them - on a mode, a
    // Frequency Domain step's, a step at rest's -, the globals beneath that
    // one's, said.)
    if (const std::vector<int> times = a_solution->outputTimes(); a_solution->timeDependent && !times.empty()) {
        const QString end = studyEnd3(*a_solution);
        if (end.isEmpty())
            say(tr("At t = %1, the last of %2 output times:").arg(formatQuantity(a_solution->snapshotTime(times.back()), Dim::of(0, 0, 1))).arg(times.size()));
        else
            say(tr("%1 output times, %2 to %3; at the study's end, %4:")
                    .arg(times.size())
                    .arg(formatQuantity(a_solution->snapshotTime(times.front()), Dim::of(0, 0, 1)),
                         formatQuantity(a_solution->snapshotTime(times.back()), Dim::of(0, 0, 1)), end));
    }
    if (a_solution->spectral && !a_solution->optics.empty()) {
        // An eigenmode expansion's or a full-wave solve's: its ports' modes
        // and |S|² in dB at the last wavelength, a row a fed port mode - not every global (five of
        // each S-parameter). (Its wavelengths alone counted: a step at
        // rest's after them is none, its 0 Hz not the last, nor a Frequency
        // Domain step's of other physics; where the study ends at rest,
        // said.)
        int spectra = 0, last = -1;
        for (int i = 0; i < a_solution->snapshotCount(); ++i)
            if (!a_solution->snapshotAtRest(i) && !a_solution->snapshotFrequencyDomain(i) && !a_solution->snapshotMode(i)) {
                ++spectra;
                last = i;
            }
        // (Where it ends past them - at rest, on a Frequency Domain step's of
        // other physics, the one shown -: said.)
        const int ending = a_solution->endSnapshot();
        const QString end = a_solution->snapshotAtRest(ending) ? tr(" - the study ends on its step at rest")
                            : a_solution->snapshotFrequencyDomain(ending)
                                ? tr(" - the study ends on its Frequency Domain step's %1").arg(formatQuantity(a_solution->snapshotFrequency(ending), Dim::of(0, 0, -1)))
                                : QString();
        const double f = last >= 0 ? a_solution->snapshotFrequency(last) : a_solution->frequency();
        // (One alone: not "the last of 1".)
        const QString at = a_solution->inHertz ? formatQuantity(f, Dim::of(0, 0, -1)) : formatQuantity(299792458.0 / f, Dim::length());
        if (spectra == 1) say((a_solution->inHertz ? tr("At %1, its one frequency%2:") : tr("At λ = %1, its one wavelength%2:")).arg(at, end));
        else say((a_solution->inHertz ? tr("At %1, the last of %2 frequencies%3:") : tr("At λ = %1, the last of %2 wavelengths%3:")).arg(at).arg(spectra).arg(end));
        for (const Solution3::Optics& o : a_solution->optics)
            for (const QString& line : opticsSummary(o)) say(line);
        if (a_solution->optics.front().rf)
            say(tr("Each is a global at each frequency (%1.S21, %1.S21dB, %1.S21_arg, %1.Zin_1, %1.VSWR_1, %1.L): a Derived Values node's "
                   "Global Evaluation lists them over the frequencies, a Touchstone export writes the whole S-matrix")
                    .arg(a_solution->optics.front().physics));
        else
            say(tr("Each is a global at each wavelength (%1.S21, %1.S21dB, %1.S21_arg, %1.neff_1_TE0, %1.T): a Derived Values node's Global "
                   "Evaluation lists them over the wavelengths, a Touchstone export writes the whole S-matrix")
                    .arg(a_solution->optics.front().physics));
        // Two wavelengths or more: the spectra's dataset written (shown by
        // Plot Spectrum).
        if (spectra > 1) showSpectrum(false);
    } else
        for (const Variable& g : a_solution->globals())
            say(tr("%1 = %2%3").arg(g.name, a_solution->globalText(g.name),
                                    g.description.isEmpty() ? QString() : QStringLiteral(" (") + g.description + QLatin1Char(')')));
    say(tr("Shown: %1 (%2 ms in all)").arg(plotExpression()).arg(ms));
    fillPlotChoices();
    fillPointChoices();
    fillTimeChoices();
    if (a_show != Show::Plot) a_show = Show::Solution;
    addDefaultPlots();
}

void Multiphysics3DDoc::focusNode(const QString& tag)
{
    if (tag == a_focus) return;
    a_focus = tag;
    updateHighlight();
    updateScene();
    updateVisibilityButton();
}

// ------------------------------------------------------------------ What is drawn of each part

QString Multiphysics3DDoc::visibilityName(Visibility v)
{
    return v == Visibility::Hidden        ? QStringLiteral("hidden")
           : v == Visibility::Frame       ? QStringLiteral("frame")
           : v == Visibility::Transparent ? QStringLiteral("transparent")
                                          : QString();
}

Multiphysics3DDoc::Visibility Multiphysics3DDoc::visibilityOf(const QString& name)
{
    if (name == QLatin1String("hidden")) return Visibility::Hidden;
    if (name == QLatin1String("frame")) return Visibility::Frame;
    if (name == QLatin1String("transparent")) return Visibility::Transparent;
    return Visibility::Shown;
}

namespace {

/// Hidden below its frame below see-through below shown: of two, the lesser
/// drawn.
int drawnRank(Multiphysics3DDoc::Visibility v)
{
    using V = Multiphysics3DDoc::Visibility;
    return v == V::Hidden ? 0 : v == V::Frame ? 1 : v == V::Transparent ? 2 : 3;
}

Multiphysics3DDoc::Visibility leastDrawn(Multiphysics3DDoc::Visibility a, Multiphysics3DDoc::Visibility b)
{
    return drawnRank(a) <= drawnRank(b) ? a : b;
}

bool hideable(const Node& n)
{
    const NodeKind* k = n.kind();
    if (!k) return false;
    if (k->group == QLatin1String("geometry")) return n.type != QLatin1String("form union");
    return k->group == QLatin1String("material");
}

void eachNode(const Node& n, const std::function<void(const Node&)>& f)
{
    f(n);
    for (const Node& c : n.children) eachNode(c, f);
}

} // namespace

bool Multiphysics3DDoc::canHide(const Model& model, const QString& tag)
{
    const Node* n = model.find(tag);
    if (!n || !hideable(*n)) return false;
    // (Under the geometry or the materials: not a material of a physics'.)
    for (const Node* under : {&model.geometry(), &model.materials()}) {
        bool found = false;
        eachNode(*under, [&](const Node& c) { found = found || &c == n; });
        if (found) return true;
    }
    return false;
}

Multiphysics3DDoc::Visibility Multiphysics3DDoc::visibility(const QString& tag) const
{
    const Node* n = a_model.find(tag);
    return n && canHide(tag) ? visibilityOf(n->visibility) : Visibility::Shown;
}

bool Multiphysics3DDoc::setVisibility(const QString& tag, Visibility v)
{
    if (!canHide(tag) || visibility(tag) == v) return false;
    const Node* n = a_model.find(tag);
    const QString what = v == Visibility::Hidden        ? tr("Hide %1")
                         : v == Visibility::Frame       ? tr("Frame Only %1")
                         : v == Visibility::Transparent ? tr("Transparent %1")
                                                        : tr("Show %1");
    return editNode(tag, [name = visibilityName(v)](Node& node) { node.visibility = name; }, what.arg(n->name()));
}

bool Multiphysics3DDoc::anyHidden() const
{
    bool any = false;
    eachNode(a_model.root, [&any](const Node& n) { any = any || !n.visibility.isEmpty(); });
    return any;
}

bool Multiphysics3DDoc::showAllParts()
{
    if (!anyHidden()) return false;
    Model m = a_model;
    clearVisibility(m.root);
    return setModel(m, tr("Show All"));
}

std::vector<Multiphysics3DDoc::Visibility> Multiphysics3DDoc::domainVisibilities(const Topology3& t) const
{
    std::vector<Visibility> out(t.domains.size(), Visibility::Shown);
    // The features hidden or framed, by name - a solid's own, or its
    // group's (an extrude's, a stack's) -, as a feature's solids are
    // chosen.
    QHash<QString, Visibility> byName;
    eachNode(a_model.geometry(), [&byName](const Node& n) {
        if (n.visibility.isEmpty() || !hideable(n)) return;
        const QString name = n.label.isEmpty() ? n.tag : n.label;
        byName[name] = leastDrawn(byName.value(name, Visibility::Shown), visibilityOf(n.visibility));
    });
    if (!byName.isEmpty()) {
        std::vector<Visibility> solid(std::size_t(t.objectNames.size()), Visibility::Shown);
        for (int i = 0; i < t.objectNames.size(); ++i)
            solid[std::size_t(i)] = leastDrawn(byName.value(t.objectNames.at(i), Visibility::Shown),
                                               byName.value(t.objectGroups.value(i), Visibility::Shown));
        // A domain as the solid it is of: the smallest that holds it (the
        // core in its cladding the core's).
        for (std::size_t d = 0; d < t.domains.size(); ++d) {
            const int owner = t.domains[d].owner;
            if (owner >= 0 && owner < int(solid.size())) out[d] = solid[std::size_t(owner)];
        }
    }
    for (const Node& m : a_model.materials().children) {
        if (m.visibility.isEmpty() || !hideable(m)) continue;
        const Visibility v = visibilityOf(m.visibility);
        for (int d : resolveSelection3(t, a_model, Level::Domain, m.selection()))
            if (d >= 0 && d < int(out.size())) out[std::size_t(d)] = leastDrawn(out[std::size_t(d)], v);
    }
    return out;
}

void Multiphysics3DDoc::updateVisibilityButton()
{
    if (!a_visibilityButton) return;
    const bool can = canHide(a_focus);
    const Visibility v = visibility(a_focus);
    for (QAction* a : {a_showAction, a_hideAction, a_frameAction, a_transparentAction}) a->setEnabled(can);
    a_showAction->setChecked(can && v == Visibility::Shown);
    a_hideAction->setChecked(can && v == Visibility::Hidden);
    a_frameAction->setChecked(can && v == Visibility::Frame);
    a_transparentAction->setChecked(can && v == Visibility::Transparent);
    a_showAllAction->setEnabled(anyHidden());
    a_visibilityHint->setVisible(!can);
    const Node* n = a_model.find(a_focus);
    a_visibilityButton->setToolTip(can && n ? tr("How the view draws %1: shown, hidden, its frame alone or see-through").arg(n->name())
                                            : tr("Choose a part first - a solid's feature or a material, in the tree or the view -: the view "
                                                 "draws it shown, hidden, its frame alone or see-through"));
}

void Multiphysics3DDoc::updateHighlight()
{
    a_highlightLevel = Level::None;
    a_highlighted.clear();
    const Node* n = a_model.find(a_focus);
    const Topology3* t = a_geometry.topology.get();
    if (!n || !t || t->domains.empty()) return;
    const NodeKind* k = n->kind();
    if (!k) return;
    if (k->property(QStringLiteral("selection"))) {
        Level level = k->selection;
        if (k->property(QStringLiteral("level"))) level = levelOf(n->text(QStringLiteral("level")));
        if (level == Level::None) level = Level::Domain;
        a_highlighted = resolveSelection3(*t, a_model, level, n->selection());
        a_highlightLevel = level;
    } else if (k->group == QLatin1String("geometry") && n->type != QLatin1String("form union")) {
        // A feature's solids: those of its name, or of its group (an
        // extrude's, a stack's).
        const QString name = n->label.isEmpty() ? n->tag : n->label;
        QSet<int> solids;
        for (int i = 0; i < t->objectNames.size(); ++i)
            if (t->objectNames.at(i) == name || t->objectGroups.value(i) == name) solids.insert(i);
        if (solids.isEmpty()) return;
        // The domains it owns - it the smallest solid that holds them -, as
        // Hide hides them and a material on it follows: the oxide's chosen
        // lights its cladding, not the core in it. One that owns none - all of it under others - lights what it
        // covers, so choosing it still shows where it is.
        for (int d = 0; d < int(t->domains.size()); ++d)
            if (solids.contains(t->domains[std::size_t(d)].owner)) a_highlighted << d;
        if (a_highlighted.isEmpty())
            for (int d = 0; d < int(t->domains.size()); ++d)
                if (t->domains[std::size_t(d)].objects.intersects(solids)) a_highlighted << d;
        a_highlightLevel = Level::Domain;
    }
}

namespace {

/// \a v's colour between \a lo and \a hi on \a table: grey where it is
/// not finite.
QColor colourIn(const std::vector<QRgb>& table, double lo, double hi, double v)
{
    if (!std::isfinite(v)) return QColor(190, 190, 190);
    const double u = hi > lo ? (v - lo) / (hi - lo) : 0.5;
    return QColor::fromRgb(table[std::size_t(std::clamp(int(u * double(table.size() - 1) + 0.5), 0, int(table.size()) - 1))]);
}

/// A legend's ends \a lo and \a hi (SI), as read: nought where an end is
/// rounding's noise against the range (6e-15 MPa of 2.9e+05), and both in
/// their SI unit, prefixed, where the unit asked would write either far out
/// (287.3 GPa, not 2.8728e+05 MPa) - \a said then that unit, for the title,
/// else the unit asked's (none: the SI unit's).
std::pair<QString, QString> legendEnds(double lo, double hi, const Dim& dim, const DisplayUnit& unit, QString* said)
{
    const double size = std::max(std::abs(lo), std::abs(hi));
    double ends[2] = {lo, hi};
    bool far = false;
    for (double& v : ends) {
        if (std::abs(v) <= 1e-9 * size) v = 0;
        if (!unit.name.isEmpty() && unit.offset == 0 && unit.scale > 0 && v != 0 && !unitName(dim).isEmpty()) {
            const double asked = std::abs(v / unit.scale);
            far = far || asked >= 1e4 || asked < 1e-3;
        }
    }
    if (said) *said = far || unit.name.isEmpty() ? unitName(dim) : unit.name;
    if (far) return {formatQuantity(ends[0], dim), formatQuantity(ends[1], dim)};
    return {shown(ends[0], dim, unit), shown(ends[1], dim, unit)};
}

/// The numbers of a list - "1, 2", "range(0, 0.5, 2)", "linspace(...)" -:
/// lengths in the geometry's unit (\a lengths, a unit of length given
/// changed into it), else values in \a unit (given in it), SI out.
std::vector<double> numbersOf(const QString& text, const Scope& scope, bool lengths, double unitScale, const DisplayUnit& unit, QString* why)
{
    Dim dim;
    const std::optional<std::vector<double>> listed = valueList(text, scope, &dim, why);
    if (!listed) return {};
    std::vector<double> out = *listed;
    for (double& v : out) {
        if (lengths) v = dim.isNone() ? v : v / unitScale;
        else if (dim.isNone() && !unit.name.isEmpty()) v = v * unit.scale + unit.offset;
    }
    return out;
}

/// A face's quality: a floor's triangle's, 4√3 A/(a² + b² + c²); a wall's
/// height over its width or the other way, the smaller - 1 at best.
double faceQuality(const Mesh3& m, const Mesh3::Face& f)
{
    auto at = [&m](int k) { return m.nodes[std::size_t(k)]; };
    auto length = [](const Vec3& a, const Vec3& b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); };
    if (f.quad) {
        const double w = length(at(f.nodes[0]), at(f.nodes[1])), h = length(at(f.nodes[1]), at(f.nodes[2]));
        return w > 0 && h > 0 ? std::min(w, h) / std::max(w, h) : 0;
    }
    const Vec3 a = at(f.nodes[0]), b = at(f.nodes[1]), c = at(f.nodes[2]);
    const double ab = length(a, b), bc = length(b, c), ca = length(c, a);
    const double area = 0.5 * std::abs((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x));
    const double sum = ab * ab + bc * bc + ca * ca;
    return sum > 0 ? 4 * std::sqrt(3.0) * area / sum : 0;
}

/// A slice's outline, as drawn (\a corners, each triangle's, \a domains its
/// domain): the edges of its triangles no other has, and those between
/// two of different domains - its domains' borders. (Corners matched to a
/// billionth of \a size: a prism's cut and its neighbour's meet there.)
std::vector<std::array<Vec3, 2>> sliceOutline(const std::vector<std::array<Vec3, 3>>& corners, const std::vector<int>& domains, double size)
{
    const double grain = 1e-9 * std::max(size, 1e-300);
    struct Key {
        long long a[6];
        bool operator<(const Key& o) const { return std::lexicographical_compare(a, a + 6, o.a, o.a + 6); }
    };
    const auto keyOf = [grain](const Vec3& p, const Vec3& q) {
        long long u[3] = {std::llround(p.x / grain), std::llround(p.y / grain), std::llround(p.z / grain)};
        long long v[3] = {std::llround(q.x / grain), std::llround(q.y / grain), std::llround(q.z / grain)};
        if (std::lexicographical_compare(v, v + 3, u, u + 3)) std::swap(u, v);
        return Key{{u[0], u[1], u[2], v[0], v[1], v[2]}};
    };
    struct Seen {
        std::array<Vec3, 2> edge;
        int domain = -1, count = 0;
        bool border = false;
    };
    std::map<Key, Seen> edges;
    for (std::size_t i = 0; i < corners.size(); ++i)
        for (int k = 0; k < 3; ++k) {
            const Vec3& p = corners[i][std::size_t(k)];
            const Vec3& q = corners[i][std::size_t((k + 1) % 3)];
            Seen& e = edges[keyOf(p, q)];
            if (e.count == 0) {
                e.edge = {p, q};
                e.domain = domains[i];
            } else if (e.domain != domains[i]) {
                e.border = true;
            }
            ++e.count;
        }
    std::vector<std::array<Vec3, 2>> out;
    for (const auto& [key, e] : edges)
        if (e.count == 1 || e.border) out.push_back(e.edge);
    return out;
}

} // namespace

void Multiphysics3DDoc::plotGroupScene(const Node& g, Solution3& solution, View3D::Scene& scene, View3D::Legend& legend, int* clipAxis,
                                       double* clipShare)
{
    a_plotProblems.clear();
    // Its solution: the group's point and time, else the tab's.
    Solution3* sol = &solution;
    const int point = g.integer(QStringLiteral("point"));
    if (point > 0 && point <= int(a_solutions.size())) sol = a_solutions[std::size_t(point) - 1].get();
    const int before = sol->selected();
    const QString time = g.text(QStringLiteral("time")).trimmed();
    const bool animated = a_anim.active && a_anim.kind != Animation::None;
    if (animated && a_anim.kind == Animation::Snapshots) {
        // (An animation's frame: its snapshot, the group's own time aside.)
        sol->select(a_anim.frame);
    } else if (!time.isEmpty() && sol->snapshotCount() > 0) {
        QString why;
        if (const std::optional<double> t = evaluateConstant(time, sol->parameters().scope, Dim::of(0, 0, 1), &why)) sol->select(sol->snapshotAt(*t));
        else a_plotProblems << tr("%1's time: %2").arg(g.name(), why);
    }
    const Mesh3& m = sol->mesh();
    const Topology3* t = m.topology.get();
    const Box3 box = t ? t->bounds : Box3();
    const double k = m.unitScale;
    // Its phase: a frequency domain's solid or sound read at one moment of
    // its cycle - as given (degrees), or where its first such field is
    // largest.
    const double phaseBefore = sol->phase();
    double phase = 0;
    bool harmonicField = false;
    for (int i = 0; i < int(sol->fields().size()); ++i)
        if (const Field3& fi = sol->fields()[std::size_t(i)];
            (fi.type == QLatin1String("solid") || fi.type == QLatin1String("acoustics")) && harmonicLayout(fi)) {
            harmonicField = true;
            if (g.text(QStringLiteral("phasemode")) == QLatin1String("largest")) phase = largestPhase(*sol, i);
            break;
        }
    if (g.text(QStringLiteral("phasemode")) != QLatin1String("largest")) {
        QString why;
        const QString text = g.text(QStringLiteral("phase")).trimmed();
        if (!text.isEmpty()) {
            if (const std::optional<double> v = evaluateConstant(text, sol->parameters().scope, Dim(), &why)) phase = *v * M_PI / 180;
            else a_plotProblems << tr("%1's phase: %2").arg(g.name(), why);
        }
    }
    // (An animation's frame: its phase through the cycle.)
    const bool animatedPhase = animated && a_anim.kind == Animation::Phase;
    if (animatedPhase) phase = a_anim.phase;
    sol->setPhase(phase);
    // Its clip: the axis, where across the model.
    const QString clip = g.text(QStringLiteral("clip"));
    *clipAxis = clip == QLatin1String("x") ? 0 : clip == QLatin1String("y") ? 1 : clip == QLatin1String("z") ? 2 : -1;
    double clipAt = 0;
    if (*clipAxis >= 0) {
        Expression::Options options;
        options.lengthUnit = k;
        options.numbersAreLengths = true;
        const Expression at = Expression::compile(g.text(QStringLiteral("clipat")), sol->parameters().scope, options);
        clipAt = at.isValid() && at.isConstant() ? at.constant() : 0;
        const double lo = *clipAxis == 0 ? box.x0 : *clipAxis == 1 ? box.y0 : box.z0, hi = *clipAxis == 0 ? box.x1 : *clipAxis == 1 ? box.y1 : box.z1;
        *clipShare = hi > lo ? std::clamp((clipAt - lo) / (hi - lo), 0.0, 1.0) : 0.5;
    }
    // The first coloured plot: the legend's, and the clip's cut face.
    struct Coloured {
        Expression e;
        QString text;
        DisplayUnit unit;
        const std::vector<QRgb>* table = nullptr;
        double lo = 0, hi = 0;
    };
    std::optional<Coloured> first;
    // (A streamline plot's after it: a second legend.)
    std::optional<Coloured> lineColours;
    // (A ray plot's by power or release: its own.)
    std::optional<View3D::Legend> rayLegend;
    // A coloured plot's range: its values', or its own given.
    auto rangeOf = [this, &sol](const Node& p, const DisplayUnit& unit, const std::vector<double>& values) {
        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
        for (double v : values)
            if (std::isfinite(v)) {
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        // (Animated: the widest of its frames'.)
        if (lo <= hi) animatedRange(p.tag, lo, hi);
        if (p.text(QStringLiteral("range")) == QLatin1String("manual")) {
            const std::optional<double> a = evaluateConstant(p.text(QStringLiteral("min")), sol->parameters().scope, Dim());
            const std::optional<double> b = evaluateConstant(p.text(QStringLiteral("max")), sol->parameters().scope, Dim());
            if (a) lo = unit.name.isEmpty() ? *a : *a * unit.scale + unit.offset;
            if (b) hi = unit.name.isEmpty() ? *b : *b * unit.scale + unit.offset;
        }
        if (!(hi >= lo)) lo = hi = 0;
        return std::make_pair(lo, hi);
    };
    const QColor text = palette().color(QPalette::Text);
    // Its plots drawn where the solid has moved: a Deformation's
    // displacement, scaled.
    std::optional<Deformation3> deformation;
    QString drawnBy;
    for (const Node& p : g.children)
        if (p.enabled && p.type == QLatin1String("deformation")) {
            // (One a group: a later one's over an earlier one's, said.)
            if (!drawnBy.isEmpty()) a_plotProblems << tr("%1: only one Deformation a group is drawn - %2 left out").arg(p.name(), drawnBy);
            drawnBy = p.name();
            const std::array<Expression, 3> u{Expression::compile(p.text(QStringLiteral("x")), sol->scope()),
                                              Expression::compile(p.text(QStringLiteral("y")), sol->scope()),
                                              Expression::compile(p.text(QStringLiteral("z")), sol->scope())};
            std::optional<double> scale;
            if (p.text(QStringLiteral("scaling")) == QLatin1String("manual"))
                scale = evaluateConstant(p.text(QStringLiteral("scale")), sol->parameters().scope, Dim()).value_or(1);
            // (An eigenmode animated: its shape - read at rest, scaled as it
            // is - swung through the cycle, nought where cos φ is.)
            const bool swung = animatedPhase && sol->snapshotMode(sol->selected());
            if (swung) sol->setPhase(0);
            Deformation3 d = deformation3(*sol, u, scale);
            if (swung) {
                sol->setPhase(phase);
                const double c = std::cos(a_anim.phase);
                d.used *= std::abs(c) < 1e-12 ? 0.0 : c;
            } else if (animated && !scale && d.largest > 0) {
                // (Any other animation, scaled automatically: one scale over
                // its frames, its largest displacement's - each frame fitted
                // on its own would cancel the motion it shows.)
                double lo = 0, largest = d.largest;
                animatedRange(p.tag + QStringLiteral(" deformation"), lo, largest);
                if (largest > 0) d.used *= d.largest / largest;
            }
            if (!d.error.isEmpty()) a_plotProblems << tr("%1: %2").arg(p.name(), d.error);
            else deformation = std::move(d);
        }
    const Deformation3* def = deformation && deformation->used != 0 ? &*deformation : nullptr;
    auto nodeAt = [&m, def](int n) { return def ? def->node(m, n) : m.nodes[std::size_t(n)]; };
    auto moved = [&m, def](const auto& st, int k) {
        return def ? def->at(m, st.prism, st.ref[std::size_t(k)], st.p[std::size_t(k)]) : st.p[std::size_t(k)];
    };
    auto movedTriangle = [&moved](const auto& st) { return std::array<Vec3, 3>{moved(st, 0), moved(st, 1), moved(st, 2)}; };
    for (const Node& p : g.children) {
        if (!p.enabled) continue;
        const QString type = p.type;
        if (type == QLatin1String("meshplot")) {
            const bool quality = p.flag(QStringLiteral("quality"));
            const std::vector<QRgb>& table = colorTable(QStringLiteral("rainbow"));
            for (const Mesh3::Face& f : m.faces) {
                const Topology3::Face* tf = t && f.face >= 0 && f.face < int(t->faces.size()) ? &t->faces[std::size_t(f.face)] : nullptr;
                const QColor colour = quality ? colourIn(table, 0, 1, faceQuality(m, f)) : drawnColor(t, tf ? std::max(tf->back, tf->front) : -1);
                const Vec3 a = nodeAt(f.nodes[0]), b = nodeAt(f.nodes[1]), c = nodeAt(f.nodes[2]);
                scene.triangles.push_back({{a, b, c}, colour, f.face});
                if (f.quad) scene.triangles.push_back({{a, c, nodeAt(f.nodes[3])}, colour, f.face});
                const int n = f.quad ? 4 : 3;
                for (int i = 0; i < n; ++i)
                    scene.lines.push_back({nodeAt(f.nodes[std::size_t(i)]), nodeAt(f.nodes[std::size_t((i + 1) % n)]), text, 1, -1});
            }
            if (quality && !legend.shown) {
                legend.title = tr("Mesh quality");
                legend.low = QStringLiteral("0");
                legend.high = QStringLiteral("1");
                legend.table = table;
                legend.shown = true;
            }
            continue;
        }
        if (type == QLatin1String("arrowvolume")) {
            const std::array<Expression, 3> v{Expression::compile(p.text(QStringLiteral("x")), sol->scope()),
                                              Expression::compile(p.text(QStringLiteral("y")), sol->scope()),
                                              Expression::compile(p.text(QStringLiteral("z")), sol->scope())};
            bool ok = true;
            for (const Expression& e : v)
                if (!e.isValid()) {
                    a_plotProblems << tr("%1: %2").arg(p.name(), e.error());
                    ok = false;
                    break;
                }
            if (!ok) continue;
            const int nx = std::max(1, p.integer(QStringLiteral("nx"))), ny = std::max(1, p.integer(QStringLiteral("ny"))),
                      nz = std::max(1, p.integer(QStringLiteral("nz")));
            const std::vector<Arrow3> arrows = arrows3(*sol, v, box, nx, ny, nz);
            const double cell = std::min({(box.x1 - box.x0) / nx, (box.y1 - box.y0) / ny, (box.z1 - box.z0) / nz});
            double longest = 0;
            for (const Arrow3& a : arrows) longest = std::max(longest, std::sqrt(a.v.x * a.v.x + a.v.y * a.v.y + a.v.z * a.v.z));
            const bool normalized = p.text(QStringLiteral("scaling")) == QLatin1String("normalized");
            QColor colour(p.text(QStringLiteral("color")));
            if (!colour.isValid()) colour = text;
            for (const Arrow3& a : arrows) {
                const double norm = std::sqrt(a.v.x * a.v.x + a.v.y * a.v.y + a.v.z * a.v.z);
                if (!(norm > 0) || !(longest > 0)) continue;
                const double length = 0.9 * cell * (normalized ? 1 : norm / longest);
                const Vec3 d{a.v.x / norm, a.v.y / norm, a.v.z / norm};
                const Vec3 at = def ? def->at(m, a.prism, a.ref, a.at) : a.at;
                const Vec3 tip{at.x + length * d.x, at.y + length * d.y, at.z + length * d.z};
                scene.lines.push_back({at, tip, colour, 1.5f, -1});
                // Its head: two strokes back from the tip, across it.
                Vec3 across{-d.y, d.x, 0};
                if (std::abs(d.z) > 0.9) across = Vec3{1, 0, 0};
                const double an = std::sqrt(across.x * across.x + across.y * across.y + across.z * across.z);
                across = Vec3{across.x / an, across.y / an, across.z / an};
                const double h = 0.3 * length;
                for (double side : {1.0, -1.0})
                    scene.lines.push_back({tip, Vec3{tip.x - h * d.x + side * 0.5 * h * across.x, tip.y - h * d.y + side * 0.5 * h * across.y,
                                                     tip.z - h * d.z + side * 0.5 * h * across.z},
                                           colour, 1.5f, -1});
            }
            continue;
        }
        if (type == QLatin1String("rayplot")) {
            // A geometrical optics' traced rays, each a polyline coloured by
            // its wavelength, its power along it, its release, or one colour.
            const QString tag = p.text(QStringLiteral("physics"));
            const Field3* rf = nullptr;
            for (const Field3& f : sol->fields())
                if (f.type == QLatin1String("rays") && (tag.isEmpty() || f.tag == tag) && !rf) rf = &f;
            if (!rf) {
                a_plotProblems << tr("%1: there is no geometrical optics %2 solved").arg(p.name(), tag);
                continue;
            }
            PlotScene::Rays r;
            r.by = p.text(QStringLiteral("by"));
            r.colors = p.text(QStringLiteral("colors")).isEmpty() ? QStringLiteral("rainbow") : p.text(QStringLiteral("colors"));
            r.single = QColor(p.text(QStringLiteral("color")));
            if (!r.single.isValid()) r.single = QColor(Qt::red);
            const std::vector<RayPath3> paths = rayPaths3(*rf);
            double most = 0;
            int releases = 1;
            for (const RayPath3& path : paths) {
                std::vector<double> power;
                for (const auto& pt : path.points) {
                    power.push_back(pt[3]);
                    most = std::max(most, pt[3]);
                }
                r.power.push_back(std::move(power));
                r.lambda.push_back(path.lambda);
                r.release.push_back(path.index);
                releases = std::max(releases, path.index);
            }
            r.min = r.by == QLatin1String("release") ? 1 : 0;
            r.max = r.by == QLatin1String("release") ? releases : most;
            const double unit = m.unitScale > 0 ? m.unitScale : 1;
            // (Two pixels wide: over the geometry's edges.)
            const float width = 2;
            for (std::size_t k = 0; k < paths.size(); ++k)
                for (std::size_t i = 0; i + 1 < paths[k].points.size(); ++i) {
                    const auto& a = paths[k].points[i];
                    const auto& b = paths[k].points[i + 1];
                    scene.lines.push_back({Vec3{a[0] / unit, a[1] / unit, a[2] / unit}, Vec3{b[0] / unit, b[1] / unit, b[2] / unit},
                                           GraphicsView::rayColor(r, k, i), width, -1});
                }
            if (paths.empty()) a_plotProblems << tr("%1: %2 traced no ray").arg(p.name(), rf->tag);
            // (Coloured by power or release: a legend of their own.)
            if ((r.by == QLatin1String("power") || r.by == QLatin1String("release")) && !rayLegend) {
                View3D::Legend l;
                l.low = formatNumber(r.min, 3);
                l.high = formatNumber(r.max, 3);
                l.title = r.by == QLatin1String("power") ? tr("power (W)") : tr("release");
                l.table = colorTable(r.colors);
                l.shown = true;
                rayLegend = std::move(l);
            }
            continue;
        }
        if (type == QLatin1String("streamline")) {
            const std::array<QString, 3> texts{p.text(QStringLiteral("x")), p.text(QStringLiteral("y")), p.text(QStringLiteral("z"))};
            const std::array<Expression, 3> v{Expression::compile(texts[0], sol->scope()), Expression::compile(texts[1], sol->scope()),
                                              Expression::compile(texts[2], sol->scope())};
            bool ok = true;
            for (const Expression& e : v)
                if (!e.isValid()) {
                    a_plotProblems << tr("%1: %2").arg(p.name(), e.error());
                    ok = false;
                    break;
                }
            if (!ok) continue;
            // Its starting points: over boundaries, or along a line.
            const int count = std::clamp(p.integer(QStringLiteral("count")), 1, 500);
            std::vector<Seed3> seeds;
            if (p.text(QStringLiteral("positioning")) == QLatin1String("line")) {
                std::array<Vec3, 2> ends;
                for (int i = 0; i < 2 && ok; ++i) {
                    const QStringList parts = p.text(i == 0 ? QStringLiteral("start") : QStringLiteral("end")).split(QLatin1Char(','));
                    double c[3] = {0, 0, 0};
                    ok = parts.size() == 3;
                    for (int j = 0; j < 3 && ok; ++j) {
                        const std::optional<double> x = evaluateConstant(parts[j].trimmed(), sol->parameters().scope, Dim());
                        ok = x.has_value();
                        if (ok) c[j] = *x;
                    }
                    ends[std::size_t(i)] = Vec3{c[0], c[1], c[2]};
                }
                if (!ok) {
                    a_plotProblems << tr("%1: its line's ends are x, y, z each (numbers or parameters, in the geometry's unit)").arg(p.name());
                    continue;
                }
                seeds = seedsOnLine(ends[0], ends[1], count);
            } else if (t) {
                seeds = seedsOnFaces(m, resolveSelection3(*t, a_model, Level::Boundary, p.selection()), count);
            }
            // Coloured by the field's magnitude, an expression, or one colour.
            const QString by = p.text(QStringLiteral("by"));
            const QString colourText = by == QLatin1String("expression")
                                           ? p.text(QStringLiteral("expression"))
                                           : QStringLiteral("sqrt((%1)*(%1) + (%2)*(%2) + (%3)*(%3))").arg(texts[0], texts[1], texts[2]);
            const Expression colourExpr = Expression::compile(colourText, sol->scope());
            if (by != QLatin1String("single") && !colourExpr.isValid()) {
                a_plotProblems << tr("%1: %2").arg(p.name(), colourExpr.error());
                continue;
            }
            const int direction = p.text(QStringLiteral("direction")) == QLatin1String("forward")    ? 1
                                  : p.text(QStringLiteral("direction")) == QLatin1String("backward") ? -1
                                                                                                     : 0;
            const std::vector<Streamline3> lines = streamlines3(*sol, v, seeds, direction, colourExpr);
            if (lines.empty()) {
                a_plotProblems << tr("%1: no streamline - none of its %2 starting points is where its field is defined and not nought")
                                      .arg(p.name())
                                      .arg(seeds.size());
                continue;
            }
            QString warning;
            const DisplayUnit unit = by == QLatin1String("expression") ? displayUnit(p.text(QStringLiteral("unit")), colourExpr.dim(), &warning)
                                                                       : displayUnit(QString(), colourExpr.dim(), &warning);
            if (!warning.isEmpty()) a_plotProblems << tr("%1: %2").arg(p.name(), warning);
            const QString tableName = p.text(QStringLiteral("colors")).isEmpty() ? QStringLiteral("rainbow") : p.text(QStringLiteral("colors"));
            const std::vector<QRgb>& table = colorTable(tableName);
            std::vector<double> values;
            for (const Streamline3& l : lines) values.insert(values.end(), l.value.begin(), l.value.end());
            double lo = 0, hi = 0;
            if (by != QLatin1String("single")) std::tie(lo, hi) = rangeOf(p, unit, values);
            QColor single(p.text(QStringLiteral("color")));
            if (!single.isValid()) single = text;
            const float width = float(std::clamp(p.integer(QStringLiteral("width")), 1, 8));
            for (const Streamline3& l : lines)
                for (std::size_t i = 0; i + 1 < l.points.size(); ++i) {
                    const Vec3 a = def ? def->at(m, l.prism[i], l.ref[i], l.points[i]) : l.points[i];
                    const Vec3 b = def ? def->at(m, l.prism[i + 1], l.ref[i + 1], l.points[i + 1]) : l.points[i + 1];
                    const QColor colour = by == QLatin1String("single") ? single : colourIn(table, lo, hi, 0.5 * (l.value[i] + l.value[i + 1]));
                    scene.lines.push_back({a, b, colour, width, -1});
                }
            // (Its colours the legend's - or, after another coloured plot,
            // a legend of their own under it.)
            if (by != QLatin1String("single")) {
                Coloured c{colourExpr, by == QLatin1String("expression") ? colourText : QStringLiteral("|(%1, %2, %3)|").arg(texts[0], texts[1], texts[2]),
                           unit, &table, lo, hi};
                if (!first) first = std::move(c);
                else if (!lineColours) lineColours = std::move(c);
            }
            continue;
        }
        if (type != QLatin1String("surface") && type != QLatin1String("slice") && type != QLatin1String("isosurface")) continue;
        const QString what = p.text(QStringLiteral("expression"));
        const Expression e = Expression::compile(what, sol->scope());
        if (!e.isValid()) {
            a_plotProblems << tr("%1: %2").arg(p.name(), e.error());
            continue;
        }
        QString warning;
        const DisplayUnit unit = displayUnit(p.text(QStringLiteral("unit")), e.dim(), &warning);
        if (!warning.isEmpty()) a_plotProblems << tr("%1: %2").arg(p.name(), warning);
        const QString tableName = p.text(QStringLiteral("colors")).isEmpty() ? QStringLiteral("rainbow") : p.text(QStringLiteral("colors"));
        const std::vector<QRgb>& table = colorTable(tableName);
        double lo = 0, hi = 0;
        if (type == QLatin1String("surface")) {
            // (See-through by its opacity: what is behind seen through it.)
            const QString opacityText = p.text(QStringLiteral("opacity")).trimmed();
            QString why;
            const std::optional<double> opacityValue =
                evaluateConstant(opacityText.isEmpty() ? QStringLiteral("1") : opacityText, sol->parameters().scope, Dim(), &why);
            if (!opacityValue) a_plotProblems << tr("%1's opacity: %2").arg(p.name(), why);
            const float opacity = float(opacityValue ? std::clamp(*opacityValue, 0.0, 1.0) : 1.0);
            const std::vector<double> nodal = nodalValues(*sol, e);
            std::vector<double> on;
            for (const Mesh3::Face& f : m.faces)
                for (int i = 0; i < (f.quad ? 4 : 3); ++i) on.push_back(nodal[std::size_t(f.nodes[std::size_t(i)])]);
            std::tie(lo, hi) = rangeOf(p, unit, on);
            for (const Mesh3::Face& f : m.faces) {
                const int n0 = f.nodes[0], n1 = f.nodes[1], n2 = f.nodes[2];
                View3D::Triangle a{{nodeAt(n0), nodeAt(n1), nodeAt(n2)}, QColor(), f.face};
                a.shaded = true;
                a.colors = {colourIn(table, lo, hi, nodal[std::size_t(n0)]), colourIn(table, lo, hi, nodal[std::size_t(n1)]),
                            colourIn(table, lo, hi, nodal[std::size_t(n2)])};
                a.opacity = opacity;
                scene.triangles.push_back(a);
                if (f.quad) {
                    const int n3 = f.nodes[3];
                    View3D::Triangle b{{nodeAt(n0), nodeAt(n2), nodeAt(n3)}, QColor(), f.face};
                    b.shaded = true;
                    b.colors = {colourIn(table, lo, hi, nodal[std::size_t(n0)]), colourIn(table, lo, hi, nodal[std::size_t(n2)]),
                                colourIn(table, lo, hi, nodal[std::size_t(n3)])};
                    b.opacity = opacity;
                    scene.triangles.push_back(b);
                }
            }
        } else if (type == QLatin1String("slice")) {
            std::vector<SliceTriangle> cut;
            // (Where each plane's triangles begin: each has its own outline.)
            std::vector<std::size_t> planes{0};
            const QString plane = p.text(QStringLiteral("plane"));
            if (plane == QLatin1String("normal")) {
                auto triple = [&sol](const QString& text, Vec3 fallback) {
                    const QStringList parts = text.split(QLatin1Char(','));
                    if (parts.size() != 3) return fallback;
                    double c[3];
                    for (int i = 0; i < 3; ++i) {
                        const std::optional<double> v = evaluateConstant(parts[i].trimmed(), sol->parameters().scope, Dim());
                        if (!v) return fallback;
                        c[i] = *v;
                    }
                    return Vec3{c[0], c[1], c[2]};
                };
                cut = slicePlane(*sol, e, triple(p.text(QStringLiteral("origin")), Vec3{}), triple(p.text(QStringLiteral("normal")), Vec3{0, 0, 1}));
            } else {
                const int axis = plane == QLatin1String("x") ? 0 : plane == QLatin1String("y") ? 1 : 2;
                const double a0 = axis == 0 ? box.x0 : axis == 1 ? box.y0 : box.z0, a1 = axis == 0 ? box.x1 : axis == 1 ? box.y1 : box.z1;
                std::vector<double> at;
                if (p.text(QStringLiteral("entry")) == QLatin1String("values")) {
                    QString why;
                    at = numbersOf(p.text(QStringLiteral("at")), sol->parameters().scope, true, k, unit, &why);
                    if (!why.isEmpty()) a_plotProblems << tr("%1: %2").arg(p.name(), why);
                } else {
                    const int n = std::clamp(p.integer(QStringLiteral("count")), 1, 100);
                    for (int i = 0; i < n; ++i) at.push_back(a0 + (i + 0.5) * (a1 - a0) / n);
                }
                // (A place given twice is one slice: drawn once, its outline
                // its own - two alike would hide each other's edges.)
                std::vector<double> done;
                for (double c : at) {
                    if (std::find(done.begin(), done.end(), c) != done.end()) continue;
                    done.push_back(c);
                    const std::vector<SliceTriangle> one = slice(*sol, e, axis, c);
                    cut.insert(cut.end(), one.begin(), one.end());
                    planes.push_back(cut.size());
                }
            }
            std::vector<double> on;
            for (const SliceTriangle& st : cut) on.insert(on.end(), st.value.begin(), st.value.end());
            std::tie(lo, hi) = rangeOf(p, unit, on);
            std::vector<std::array<Vec3, 3>> drawn;
            std::vector<int> domains;
            for (const SliceTriangle& st : cut) {
                View3D::Triangle c{movedTriangle(st), QColor(), -1};
                c.shaded = true;
                c.colors = {colourIn(table, lo, hi, st.value[0]), colourIn(table, lo, hi, st.value[1]), colourIn(table, lo, hi, st.value[2])};
                drawn.push_back(c.p);
                domains.push_back(st.domain);
                scene.triangles.push_back(c);
            }
            // (Each plane's outline and its domains' borders, for the ruler.)
            if (planes.back() != cut.size()) planes.push_back(cut.size());
            for (std::size_t i = 0; i + 1 < planes.size(); ++i) {
                const auto from = std::ptrdiff_t(planes[i]), to = std::ptrdiff_t(planes[i + 1]);
                const std::vector<std::array<Vec3, 2>> outline =
                    sliceOutline({drawn.begin() + from, drawn.begin() + to}, {domains.begin() + from, domains.begin() + to}, box.diagonal());
                scene.outlines.insert(scene.outlines.end(), outline.begin(), outline.end());
            }
        } else {
            const std::vector<double> nodal = nodalValues(*sol, e);
            std::tie(lo, hi) = rangeOf(p, unit, nodal);
            std::vector<double> levels;
            if (p.text(QStringLiteral("entry")) == QLatin1String("values")) {
                QString why;
                levels = numbersOf(p.text(QStringLiteral("values")), sol->parameters().scope, false, k, unit, &why);
                if (!why.isEmpty()) a_plotProblems << tr("%1: %2").arg(p.name(), why);
            } else {
                const int n = std::clamp(p.integer(QStringLiteral("levels")), 1, 100);
                for (int i = 0; i < n; ++i) levels.push_back(lo + (i + 1) * (hi - lo) / (n + 1));
            }
            for (const IsoTriangle& it : isosurfaces(*sol, nodal, levels)) {
                const QColor colour = colourIn(table, lo, hi, levels[std::size_t(it.level)]);
                scene.triangles.push_back({movedTriangle(it), colour, -1});
            }
        }
        if (!first) first = Coloured{e, what, unit, &table, lo, hi};
    }
    if (first) {
        QString said;
        std::tie(legend.low, legend.high) = legendEnds(first->lo, first->hi, first->e.dim(), first->unit, &said);
        legend.title = said.isEmpty() ? first->text : QStringLiteral("%1 (%2)").arg(first->text, said);
        legend.table = *first->table;
        legend.shown = true;
        if (lineColours) {
            View3D::Legend more;
            QString unit;
            std::tie(more.low, more.high) = legendEnds(lineColours->lo, lineColours->hi, lineColours->e.dim(), lineColours->unit, &unit);
            more.title = unit.isEmpty() ? lineColours->text : QStringLiteral("%1 (%2)").arg(lineColours->text, unit);
            more.table = *lineColours->table;
            more.shown = true;
            legend.more.push_back(std::move(more));
        }
        a_plotRange = {first->lo, first->hi};
        if (!def) {
            std::shared_ptr<Solution3> held = sol == a_solution.get() ? a_solution : nullptr;
            for (const std::shared_ptr<Solution3>& one : a_solutions)
                if (one.get() == sol) held = one;
            a_shown = Shown{held, sol->selected(), sol->phase(), first->text, first->e, first->unit};
        }
        if (def) legend.title += tr(" (deformed %1×)").arg(formatNumber(def->used, 3));
        if ((harmonicField || animatedPhase) && (phase != 0 || animatedPhase || g.text(QStringLiteral("phasemode")) == QLatin1String("largest")))
            legend.title += tr(" at φ = %1°").arg(formatNumber(phase * 180 / M_PI, 3));
        // The clip's cut face, as the first coloured plot is.
        if (*clipAxis >= 0)
            for (const SliceTriangle& st : slice(*sol, first->e, *clipAxis, clipAt)) {
                View3D::Triangle c{movedTriangle(st), QColor(), -1};
                c.shaded = true;
                c.colors = {colourIn(*first->table, first->lo, first->hi, st.value[0]), colourIn(*first->table, first->lo, first->hi, st.value[1]),
                            colourIn(*first->table, first->lo, first->hi, st.value[2])};
                scene.triangles.push_back(c);
            }
    }
    if (rayLegend) {
        if (legend.shown) legend.more.push_back(std::move(*rayLegend));
        else legend = std::move(*rayLegend);
    }
    if (t) {
        // The geometry's edges where it is at rest: faint under a deformed
        // plot, its outline before it moved.
        const bool dark = qucs_s::ink::isDark(palette().color(QPalette::Base));
        const QColor edge = def ? (dark ? QColor(120, 125, 132) : QColor(150, 154, 160)) : dark ? QColor(220, 225, 232) : QColor(40, 44, 52);
        for (int e = 0; e < int(t->edges.size()); ++e) {
            const std::vector<Vec3> line = t->edgePolyline(e);
            for (std::size_t i = 0; i + 1 < line.size(); ++i) scene.lines.push_back({line[i], line[i + 1], edge, 1, e});
        }
        // With the ruler up, the slices' outlines and their domains' borders
        // drawn too: what its ends snap to, seen.
        if (a_view->rulerActive()) {
            const QColor border = dark ? QColor(220, 225, 232) : QColor(40, 44, 52);
            for (const auto& o : scene.outlines) scene.lines.push_back({o[0], o[1], border, 1, -1});
        }
        scene.bounds = t->bounds;
        if (def)
            for (int n = 0; n < int(m.nodes.size()); ++n) {
                const Vec3 x = def->node(m, n);
                scene.bounds.x0 = std::min(scene.bounds.x0, x.x);
                scene.bounds.x1 = std::max(scene.bounds.x1, x.x);
                scene.bounds.y0 = std::min(scene.bounds.y0, x.y);
                scene.bounds.y1 = std::max(scene.bounds.y1, x.y);
                scene.bounds.z0 = std::min(scene.bounds.z0, x.z);
                scene.bounds.z1 = std::max(scene.bounds.z1, x.z);
            }
    }
    sol->setPhase(phaseBefore);
    if (sol->selected() != before && before >= 0) sol->select(before);
}

// ------------------------------------------------------------------ Animation

namespace {

quint32 crc32Of(const QByteArray& bytes)
{
    static quint32 table[256];
    static const bool made = [] {
        for (quint32 n = 0; n < 256; ++n) {
            quint32 c = n;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
        return true;
    }();
    Q_UNUSED(made);
    quint32 c = 0xFFFFFFFFu;
    for (char b : bytes) c = table[(c ^ quint8(b)) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void putU32(QByteArray& to, quint32 v)
{
    to.append(char(v >> 24)).append(char(v >> 16)).append(char(v >> 8)).append(char(v));
}

quint32 u32At(const QByteArray& from, qsizetype at)
{
    return (quint32(quint8(from[at])) << 24) | (quint32(quint8(from[at + 1])) << 16) | (quint32(quint8(from[at + 2])) << 8) | quint32(quint8(from[at + 3]));
}

void putU16(QByteArray& to, quint16 v)
{
    to.append(char(v >> 8)).append(char(v));
}

/// A PNG chunk: its length, type, data and CRC.
QByteArray chunk(const char* type, const QByteArray& data)
{
    QByteArray body(type, 4);
    body += data;
    QByteArray out;
    putU32(out, quint32(data.size()));
    out += body;
    putU32(out, crc32Of(body));
    return out;
}

struct PngChunk {
    QByteArray type, data;
};

/// \a png's chunks, or none where it is not a PNG.
std::vector<PngChunk> chunksOf(const QByteArray& png)
{
    std::vector<PngChunk> out;
    if (!png.startsWith("\x89PNG\r\n\x1a\n")) return out;
    qsizetype at = 8;
    while (at + 12 <= png.size()) {
        const quint32 n = u32At(png, at);
        if (at + 12 + qsizetype(n) > png.size()) return {};
        out.push_back({png.mid(at + 4, 4), png.mid(at + 8, qsizetype(n))});
        at += 12 + qsizetype(n);
    }
    return out;
}

} // namespace

QByteArray Multiphysics3DDoc::apngOf(const std::vector<QImage>& frames, int delayMs, QString* error)
{
    // Each frame a PNG of its own; the first's IHDR and IDAT the default
    // image (frame 0), the others' IDAT as fdAT, each after its fcTL.
    QByteArray out("\x89PNG\r\n\x1a\n", 8);
    QByteArray ihdr;
    std::vector<std::vector<PngChunk>> each;
    for (const QImage& f : frames) {
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        if (!f.convertToFormat(QImage::Format_RGB32).save(&buffer, "PNG")) {
            if (error) *error = tr("a frame could not be written as a PNG");
            return {};
        }
        each.push_back(chunksOf(png));
        if (each.back().empty() || each.back().front().type != "IHDR") {
            if (error) *error = tr("a frame could not be written as a PNG");
            return {};
        }
        if (ihdr.isEmpty()) ihdr = each.back().front().data;
        else if (each.back().front().data != ihdr) {
            if (error) *error = tr("the frames are not all of one size");
            return {};
        }
    }
    if (each.empty()) {
        if (error) *error = tr("no frames");
        return {};
    }
    out += chunk("IHDR", ihdr);
    QByteArray actl;
    putU32(actl, quint32(each.size()));
    putU32(actl, 0);   // (played over and over)
    out += chunk("acTL", actl);
    const quint32 width = u32At(ihdr, 0), height = u32At(ihdr, 4);
    quint32 sequence = 0;
    for (std::size_t i = 0; i < each.size(); ++i) {
        QByteArray fctl;
        putU32(fctl, sequence++);
        putU32(fctl, width);
        putU32(fctl, height);
        putU32(fctl, 0);
        putU32(fctl, 0);
        putU16(fctl, quint16(std::clamp(delayMs, 1, 65535)));
        putU16(fctl, 1000);
        fctl.append(char(0)).append(char(0));   // (none disposed, its pixels its own)
        out += chunk("fcTL", fctl);
        for (const PngChunk& c : each[i]) {
            if (c.type != "IDAT") continue;
            if (i == 0) {
                out += chunk("IDAT", c.data);
            } else {
                QByteArray fdat;
                putU32(fdat, sequence++);
                fdat += c.data;
                out += chunk("fdAT", fdat);
            }
        }
    }
    out += chunk("IEND", QByteArray());
    return out;
}

Solution3* Multiphysics3DDoc::animatedSolution() const
{
    if (!a_solution) return nullptr;
    if (a_show == Show::Plot) {
        const Node* g = a_model.find(a_plotGroup);
        if (!g) return nullptr;
        const int point = g->integer(QStringLiteral("point"));
        if (point > 0 && point <= int(a_solutions.size())) return a_solutions[std::size_t(point) - 1].get();
        return a_solution.get();
    }
    return a_show == Show::Solution ? a_solution.get() : nullptr;
}

Multiphysics3DDoc::Animation Multiphysics3DDoc::animationKind() const
{
    const Solution3* sol = animatedSolution();
    if (!sol) return Animation::None;
    // A frequency domain's solid or sound: its cycle; an eigenmode's
    // Deformation: its shape swung through it (the snapshot shown a mode - a
    // step at rest's after the modes animated as snapshots).
    for (const Field3& f : sol->fields())
        if ((f.type == QLatin1String("solid") || f.type == QLatin1String("acoustics")) && harmonicLayout(f)) return Animation::Phase;
    if (sol->snapshotMode(sol->selected()) && a_show == Show::Plot)
        if (const Node* g = a_model.find(a_plotGroup))
            for (const Node& p : g->children)
                if (p.enabled && p.type == QLatin1String("deformation")) return Animation::Phase;
    return sol->snapshotCount() > 1 ? Animation::Snapshots : Animation::None;
}

int Multiphysics3DDoc::animationFrames() const
{
    switch (animationKind()) {
    case Animation::Phase: return 24;
    case Animation::Snapshots: return animatedSolution()->snapshotCount();
    case Animation::None: break;
    }
    return 0;
}

void Multiphysics3DDoc::animatedRange(const QString& key, double& lo, double& hi)
{
    if (!a_anim.active || !std::isfinite(lo) || !std::isfinite(hi)) return;
    const auto it = a_anim.ranges.find(key);
    if (a_anim.collecting) {
        if (it == a_anim.ranges.end()) a_anim.ranges[key] = {lo, hi};
        else it->second = {std::min(it->second.first, lo), std::max(it->second.second, hi)};
    } else if (it != a_anim.ranges.end()) {
        lo = it->second.first;
        hi = it->second.second;
    }
}

bool Multiphysics3DDoc::showAnimationFrame(int frame)
{
    if (!a_anim.active) {
        // Begun: what it animates, and each plot's range over its frames.
        const Animation kind = animationKind();
        if (kind == Animation::None) return false;
        a_anim = AnimationState();
        a_anim.kind = kind;
        a_anim.frames = animationFrames();
        a_anim.active = true;
        a_anim.collecting = true;
        for (int k = 0; k < a_anim.frames; ++k) {
            a_anim.frame = k;
            a_anim.phase = 2 * M_PI * k / a_anim.frames;
            updateScene();
        }
        a_anim.collecting = false;
    }
    a_anim.frame = std::clamp(frame, 0, std::max(0, a_anim.frames - 1));
    a_anim.phase = 2 * M_PI * a_anim.frame / std::max(1, a_anim.frames);
    updateScene();
    return true;
}

void Multiphysics3DDoc::endAnimation()
{
    if (a_animTimer) a_animTimer->stop();
    if (a_playButton && a_playButton->isChecked()) {
        const QSignalBlocker block(a_playButton);
        a_playButton->setChecked(false);
        a_playButton->setText(tr("Play"));
    }
    if (!a_anim.active) return;
    a_anim = AnimationState();
    updateScene();
}

bool Multiphysics3DDoc::playing() const
{
    return a_animTimer && a_animTimer->isActive();
}

void Multiphysics3DDoc::play(bool on)
{
    if (!on) {
        endAnimation();
        return;
    }
    if (!showAnimationFrame(0)) {
        say(tr("Nothing to animate: a plot group or the solution of a frequency domain's solid, an eigenmode's Deformation, or a "
               "study with output times, frequencies or modes"),
            true);
        endAnimation();
        return;
    }
    // (A cycle in two seconds; snapshots ten a second.)
    a_animTimer->start(a_anim.kind == Animation::Phase ? 2000 / std::max(1, a_anim.frames) : 100);
    if (a_playButton) {
        const QSignalBlocker block(a_playButton);
        a_playButton->setChecked(true);
        a_playButton->setText(tr("Pause"));
    }
}

void Multiphysics3DDoc::updatePlayButton()
{
    if (!a_playButton) return;
    const Animation kind = animationKind();
    a_playButton->setEnabled(kind != Animation::None);
    a_playButton->setToolTip(kind == Animation::Phase       ? tr("Animate the solid through its cycle (24 frames)")
                             : kind == Animation::Snapshots ? tr("Animate its %1 snapshots in turn").arg(animationFrames())
                                                            : tr("Animate what is shown: a frequency domain's solid through its cycle, an "
                                                                 "eigenmode's Deformation, or a solution's output times in turn"));
}

QString Multiphysics3DDoc::exportAnimation(const QString& path, int frames)
{
    const Animation kind = animationKind();
    if (kind == Animation::None)
        return tr("Nothing to animate: show a plot group or the solution of a frequency domain's solid, an eigenmode with a Deformation, "
                  "or a study with output times, frequencies or modes");
    const bool wasPlaying = playing();
    endAnimation();
    // (Its own frames a cycle; each snapshot once.)
    a_anim.kind = kind;
    a_anim.frames = kind == Animation::Phase ? std::clamp(frames > 0 ? frames : 24, 2, 360) : animationFrames();
    a_anim.active = true;
    a_anim.collecting = true;
    for (int k = 0; k < a_anim.frames; ++k) {
        a_anim.frame = k;
        a_anim.phase = 2 * M_PI * k / a_anim.frames;
        updateScene();
    }
    a_anim.collecting = false;
    std::vector<QImage> pictures;
    for (int k = 0; k < a_anim.frames; ++k) {
        a_anim.frame = k;
        a_anim.phase = 2 * M_PI * k / a_anim.frames;
        updateScene();
        pictures.push_back(a_view->picture());
    }
    const int delay = kind == Animation::Phase ? 2000 / a_anim.frames : 100;
    const int count = a_anim.frames;
    endAnimation();
    if (wasPlaying) play(true);
    QString why;
    const QByteArray data = apngOf(pictures, delay, &why);
    if (data.isEmpty()) return tr("The animation could not be made: %1").arg(why);
    // (Its folder made if it is not there - only now, the animation made.)
    if (const QString folder = QFileInfo(path).absolutePath(); !QFileInfo(folder).isDir() && !QDir().mkpath(folder))
        return tr("%1 could not be written: the folder %2 cannot be made").arg(QDir::toNativeSeparators(path), QDir::toNativeSeparators(folder));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
        return tr("%1 could not be written: %2").arg(QDir::toNativeSeparators(path), file.errorString());
    say(tr("Animation: %1 written, %2 frames").arg(QFileInfo(path).fileName()).arg(count));
    return QString();
}

QString Multiphysics3DDoc::exportTo(const QString& path, const QString& format) const
{
    using namespace qucs_s::fem;
    QByteArray data;
    const bool mesh = format == QLatin1String("msh") || format == QLatin1String("inp") || format == QLatin1String("bdf");
    if (mesh) {
        if (!a_mesh || a_meshStale) return tr("Build the mesh first: the mesh as built is exported.");
        data = format == QLatin1String("msh") ? mshOf(*a_mesh) : format == QLatin1String("inp") ? inpOf(*a_mesh) : bdfOf(*a_mesh);
    } else {
        const Topology3* t = a_geometry.topology.get();
        if (!t || t->domains.empty() || a_geometryStale) return tr("Build the geometry first: the geometry as built is exported.");
        const std::vector<DomainShell> shells = domainShells(*t);
        if (format == QLatin1String("step")) data = stepOf(shells, *t, QFileInfo(path).completeBaseName());
        else if (format == QLatin1String("stl") || format == QLatin1String("stlbinary")) data = stlOf(shells, t->unitScale, format == QLatin1String("stlbinary"));
        else if (format == QLatin1String("obj")) data = objOf(shells, *t);
        else return tr("%1 is not a format the geometry is exported to (step, stl, stlbinary, obj; msh, inp, bdf the mesh)").arg(format);
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
        return tr("%1 could not be written: %2").arg(QDir::toNativeSeparators(path), file.errorString());
    return QString();
}

void Multiphysics3DDoc::setDrawn(bool vertices, bool edges, bool nodes)
{
    if (vertices == a_drawVertices && edges == a_drawEdges && nodes == a_drawNodes) return;
    a_drawVertices = vertices;
    a_drawEdges = edges;
    a_drawNodes = nodes;
    // (The menu's checks kept as given, without telling it again.)
    for (auto [action, on] : {std::pair{a_drawVerticesAction, vertices}, std::pair{a_drawEdgesAction, edges}, std::pair{a_drawNodesAction, nodes}})
        if (action && action->isChecked() != on) {
            const QSignalBlocker quiet(action);
            action->setChecked(on);
        }
    updateScene();
}

void Multiphysics3DDoc::updateScene(bool fit)
{
    if (!a_view) return;
    // (The tab's Cut; a plot group's own clip below, where it has none.)
    if (a_clipBox) a_view->setClip(a_clipBox->currentData().toInt(), a_clipSlider->value() / 100.0);
    int groupClip = -1;
    View3D::Scene scene;
    View3D::Legend legend;
    a_shown.reset();
    const Topology3* t = a_geometry.topology.get();
    const QColor text = palette().color(QPalette::Text);
    const bool dark = qucs_s::ink::isDark(palette().color(QPalette::Base));
    const QColor edgeColor = dark ? QColor(220, 225, 232) : QColor(40, 44, 52);
    const QColor wireColor = dark ? QColor(110, 116, 126) : QColor(176, 180, 188);
    const bool ghost = a_highlightLevel != Level::None;
    const QSet<int> lit(a_highlighted.begin(), a_highlighted.end());
    // What each face, edge and point of a topology is drawn as, by what its
    // parts are (Visibility): a face filled where a shown domain is on a side
    // of it (2), filled see-through where a transparent one is (3), its edges
    // alone where a framed one is (1), else not at all (0); an edge where a
    // face on it is drawn, a point where an edge is.
    struct Drawn {
        const Topology3* of = nullptr;
        std::vector<Visibility> domain;
        std::vector<char> face, edge, point;
        bool any = false;   ///< something hidden or framed
        bool none = false;  ///< every domain hidden
    } drawn;
    const bool hiding = anyHidden();
    auto drawnOf = [&](const Topology3* top) -> const Drawn& {
        if (drawn.of == top) return drawn;
        drawn = {};
        drawn.of = top;
        if (!top || !hiding) return drawn;
        drawn.domain = domainVisibilities(*top);
        drawn.any = std::any_of(drawn.domain.begin(), drawn.domain.end(), [](Visibility v) { return v != Visibility::Shown; });
        if (!drawn.any) return drawn;
        drawn.none = std::all_of(drawn.domain.begin(), drawn.domain.end(), [](Visibility v) { return v == Visibility::Hidden; });
        auto at = [&](int d) { return d >= 0 && d < int(drawn.domain.size()) ? drawn.domain[std::size_t(d)] : Visibility::Hidden; };
        drawn.face.resize(top->faces.size());
        for (std::size_t f = 0; f < top->faces.size(); ++f) {
            const Visibility a = at(top->faces[f].back), b = at(top->faces[f].front);
            drawn.face[f] = a == Visibility::Shown || b == Visibility::Shown                 ? 2
                            : a == Visibility::Transparent || b == Visibility::Transparent ? 3
                            : a == Visibility::Frame || b == Visibility::Frame             ? 1
                                                                                           : 0;
        }
        drawn.edge.resize(top->edges.size());
        for (std::size_t e = 0; e < top->edges.size(); ++e) {
            const std::vector<int>& on = top->edges[e].faces;
            drawn.edge[e] = on.empty() || std::any_of(on.begin(), on.end(), [&](int f) {
                return f >= 0 && f < int(drawn.face.size()) && drawn.face[std::size_t(f)] > 0;
            });
        }
        drawn.point.resize(top->points.size());
        for (std::size_t p = 0; p < top->points.size(); ++p) {
            const std::vector<int>& on = top->points[p].edges;
            drawn.point[p] = on.empty() || std::any_of(on.begin(), on.end(), [&](int e) {
                return e >= 0 && e < int(drawn.edge.size()) && drawn.edge[std::size_t(e)];
            });
        }
        return drawn;
    };
    // A face lit: one chosen (a boundary's), or one of a domain chosen that is
    // shown or see-through - not where that domain is hidden or framed, so the
    // face of the part shown beside it is not lit in its place (pmlT chosen
    // and hidden lit the oxide's top under it).
    auto domainAs = [&](int domain) {
        const Drawn& d = drawnOf(t);
        return d.any && domain >= 0 && domain < int(d.domain.size()) ? d.domain[std::size_t(domain)] : Visibility::Shown;
    };
    auto faceLit = [&](int f) {
        if (!t || f < 0) return false;
        const Topology3::Face& face = t->faces[std::size_t(f)];
        if (a_highlightLevel == Level::Domain)
            return (lit.contains(face.back) && drawnRank(domainAs(face.back)) >= 2)
                || (lit.contains(face.front) && drawnRank(domainAs(face.front)) >= 2);
        return a_highlightLevel == Level::Boundary && lit.contains(f);
    };
    // A face of a domain chosen that is framed: its frame drawn lit instead.
    auto faceFramedLit = [&](int f) {
        if (!t || f < 0 || a_highlightLevel != Level::Domain) return false;
        const Topology3::Face& face = t->faces[std::size_t(f)];
        return (lit.contains(face.back) && domainAs(face.back) == Visibility::Frame)
            || (lit.contains(face.front) && domainAs(face.front) == Visibility::Frame);
    };
    auto edgeFramedLit = [&](int e) {
        if (!t || e < 0 || e >= int(t->edges.size()) || a_highlightLevel != Level::Domain) return false;
        const std::vector<int>& on = t->edges[std::size_t(e)].faces;
        return std::any_of(on.begin(), on.end(), faceFramedLit);
    };
    // A face lit by a chosen domain of its own colour keeps that colour - the
    // colour just chosen is seen at once - and its edges are lit instead
    // (invalid: a side lit that has none of its own, lit as before).
    auto litOwn = [&](int f) {
        if (!t || f < 0 || a_highlightLevel != Level::Domain) return QColor();
        const Topology3::Face& face = t->faces[std::size_t(f)];
        const std::vector<QColor>& mine = ownColors(t);
        QColor own;
        for (const int side : {face.back, face.front}) {
            if (side < 0 || !lit.contains(side) || drawnRank(domainAs(side)) < 2) continue;
            if (side >= int(mine.size()) || !mine[std::size_t(side)].isValid()) return QColor();
            own = mine[std::size_t(side)];
        }
        return own;
    };
    auto edgeOwnLit = [&](int e) {
        if (!t || e < 0 || e >= int(t->edges.size()) || a_highlightLevel != Level::Domain) return false;
        const std::vector<int>& on = t->edges[std::size_t(e)].faces;
        return std::any_of(on.begin(), on.end(), [&](int f) { return faceLit(f) && litOwn(f).isValid(); });
    };
    auto faceColor = [&](int f) {
        if (faceLit(f)) {
            const QColor own = litOwn(f);
            return own.isValid() ? own : Highlight;
        }
        const Topology3::Face& face = t->faces[std::size_t(f)];
        // (Between a part shown and one hidden, framed or see-through: the
        // shown one's; between a see-through one and one not drawn, its.)
        const Drawn& d = drawnOf(t);
        if (d.any) {
            auto rank = [&d](int domain) { return domain >= 0 && domain < int(d.domain.size()) ? drawnRank(d.domain[std::size_t(domain)]) : 0; };
            if (rank(face.back) != rank(face.front)) return drawnColor(t, rank(face.back) > rank(face.front) ? face.back : face.front);
        }
        return drawnColor(t, std::max(face.back, face.front));
    };
    if (a_show == Show::Solution && a_solution) {
        // Its faces coloured by the expression at their nodes, and the cut's
        // slice of it where the view is cut.
        Solution3& sol = *a_solution;
        // (An animation's frame: its snapshot or its phase - as they were
        // after.)
        const int snapshotBefore = sol.selected();
        const double phaseBefore = sol.phase();
        if (a_anim.active && a_anim.kind == Animation::Snapshots) sol.select(a_anim.frame);
        if (a_anim.active && a_anim.kind == Animation::Phase) sol.setPhase(a_anim.phase);
        const Mesh3& m = sol.mesh();
        t = m.topology.get();
        const QString text = plotExpression();
        const Expression e = Expression::compile(text, sol.scope());
        const std::vector<QRgb>& table = colorTable(QStringLiteral("rainbow"));
        std::vector<double> nodal(m.nodes.size(), std::numeric_limits<double>::quiet_NaN());
        std::vector<SliceTriangle> cut;
        if (e.isValid()) {
            if (a_plotCache.solution != a_solution || a_plotCache.snapshot != sol.selected() || a_plotCache.text != text
                || a_plotCache.phase != sol.phase())
                a_plotCache = {a_solution, sol.selected(), text, nodalValues(sol, e), sol.phase()};
            nodal = a_plotCache.nodal;
            const int axis = a_clipBox->currentData().toInt();
            if (axis >= 0 && t) {
                const Box3& b = t->bounds;
                const double lo = axis == 0 ? b.x0 : axis == 1 ? b.y0 : b.z0, hi = axis == 0 ? b.x1 : axis == 1 ? b.y1 : b.z1;
                cut = slice(sol, e, axis, lo + (hi - lo) * a_clipSlider->value() / 100.0);
            }
        }
        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
        for (double v : nodal)
            if (std::isfinite(v)) {
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        for (const SliceTriangle& st : cut)
            for (double v : st.value)
                if (std::isfinite(v)) {
                    lo = std::min(lo, v);
                    hi = std::max(hi, v);
                }
        if (!(hi >= lo)) lo = hi = 0;
        else animatedRange(QStringLiteral(" solution"), lo, hi);
        a_plotRange = {lo, hi};
        if (e.isValid()) a_shown = Shown{a_solution, sol.selected(), sol.phase(), text, e, DisplayUnit()};
        const QColor none(190, 190, 190);
        auto colourOf = [&table, lo, hi, none](double v) {
            if (!std::isfinite(v)) return none;
            const double u = hi > lo ? (v - lo) / (hi - lo) : 0.5;
            return QColor::fromRgb(table[std::size_t(std::clamp(int(u * double(table.size() - 1) + 0.5), 0, int(table.size()) - 1))]);
        };
        for (const Mesh3::Face& f : m.faces) {
            const int n0 = f.nodes[0], n1 = f.nodes[1], n2 = f.nodes[2];
            View3D::Triangle a{{m.nodes[std::size_t(n0)], m.nodes[std::size_t(n1)], m.nodes[std::size_t(n2)]}, none, f.face};
            a.shaded = true;
            a.colors = {colourOf(nodal[std::size_t(n0)]), colourOf(nodal[std::size_t(n1)]), colourOf(nodal[std::size_t(n2)])};
            scene.triangles.push_back(a);
            if (f.quad) {
                const int n3 = f.nodes[3];
                View3D::Triangle b{{m.nodes[std::size_t(n0)], m.nodes[std::size_t(n2)], m.nodes[std::size_t(n3)]}, none, f.face};
                b.shaded = true;
                b.colors = {colourOf(nodal[std::size_t(n0)]), colourOf(nodal[std::size_t(n2)]), colourOf(nodal[std::size_t(n3)])};
                scene.triangles.push_back(b);
            }
        }
        for (const SliceTriangle& st : cut) {
            View3D::Triangle c{st.p, none, -1};
            c.shaded = true;
            c.colors = {colourOf(st.value[0]), colourOf(st.value[1]), colourOf(st.value[2])};
            scene.triangles.push_back(c);
        }
        if (t) {
            for (int edge = 0; edge < int(t->edges.size()) && a_drawEdges; ++edge) {
                const std::vector<Vec3> line = t->edgePolyline(edge);
                for (std::size_t i = 0; i + 1 < line.size(); ++i) scene.lines.push_back({line[i], line[i + 1], edgeColor, 1, edge});
            }
            scene.bounds = t->bounds;
        }
        if (e.isValid()) {
            const QString unit = unitName(e.dim()).isEmpty() ? (e.dim().isNone() ? QString() : dimName(e.dim())) : unitName(e.dim());
            legend.title = unit.isEmpty() ? text : QStringLiteral("%1 (%2)").arg(text, unit);
            std::tie(legend.low, legend.high) = legendEnds(lo, hi, e.dim(), DisplayUnit(), nullptr);
            legend.table = table;
            legend.shown = true;
        }
        sol.setPhase(phaseBefore);
        if (sol.selected() != snapshotBefore && snapshotBefore >= 0) sol.select(snapshotBefore);
    } else if (a_show == Show::Plot && a_solution && a_model.find(a_plotGroup)) {
        int axis = -1;
        double share = 0.5;
        plotGroupScene(*a_model.find(a_plotGroup), *a_solution, scene, legend, &axis, &share);
        t = a_solution->mesh().topology.get();
        // (The group's own clip, where the tab's Cut is none.)
        if (a_clipBox->currentData().toInt() < 0) {
            a_view->setClip(axis, share);
            groupClip = axis;
        }
    } else if (a_show == Show::Mesh && a_mesh && !a_meshStale && a_mesh->topology) {
        const Mesh3& m = *a_mesh;
        t = m.topology.get();
        const Drawn& d = drawnOf(t);
        for (const Mesh3::Face& f : m.faces) {
            const bool on = !ghost || faceLit(f.face);
            if (!on && !faceFramedLit(f.face)) continue;
            // (A part framed: its faces' mesh lines, not their fill - and a
            // framed part chosen, its lines alone.)
            int as = d.any && f.face >= 0 && f.face < int(d.face.size()) ? d.face[std::size_t(f.face)] : 2;
            if (!on) as = std::min(as, 1);
            if (as == 0) continue;
            const QColor color = faceColor(f.face);
            const Vec3 a = m.nodes[std::size_t(f.nodes[0])], b = m.nodes[std::size_t(f.nodes[1])], c = m.nodes[std::size_t(f.nodes[2])];
            if (as >= 2) {
                scene.triangles.push_back({{a, b, c}, color, f.face});
                if (f.quad) scene.triangles.push_back({{a, c, m.nodes[std::size_t(f.nodes[3])]}, color, f.face});
            }
            const int n = f.quad ? 4 : 3;
            for (int i = 0; i < n; ++i)
                scene.lines.push_back({m.nodes[std::size_t(f.nodes[std::size_t(i)])], m.nodes[std::size_t(f.nodes[std::size_t((i + 1) % n)])], edgeColor, 1, -1});
        }
        // (Its nodes on the faces drawn, where asked.)
        if (a_drawNodes) {
            std::vector<char> on(m.nodes.size(), 0);
            for (const Mesh3::Face& f : m.faces) {
                const int as = d.any && f.face >= 0 && f.face < int(d.face.size()) ? d.face[std::size_t(f.face)] : 2;
                if (as == 0 || (ghost && !faceLit(f.face) && !faceFramedLit(f.face))) continue;
                for (int i = 0; i < (f.quad ? 4 : 3); ++i) on[std::size_t(f.nodes[std::size_t(i)])] = 1;
            }
            for (std::size_t k = 0; k < on.size(); ++k)
                if (on[k]) scene.dots.push_back({m.nodes[k], edgeColor, 1.5f, -1});
        }
        if (ghost)
            for (int e = 0; e < int(t->edges.size()); ++e) {
                const bool framed = edgeFramedLit(e);
                const std::vector<Vec3> line = t->edgePolyline(e);
                for (std::size_t i = 0; i + 1 < line.size(); ++i)
                    scene.lines.push_back({line[i], line[i + 1], framed ? Highlight : wireColor, framed ? 2.0f : 1.0f, e});
            }
        scene.bounds = t->bounds;
    } else if (t && !t->domains.empty()) {
        for (int f = 0; f < int(t->faces.size()); ++f) {
            if (ghost && !faceLit(f)) continue;
            const QColor color = faceColor(f);
            for (const std::array<Vec3, 3>& tri : t->faceTriangles(f)) scene.triangles.push_back({tri, color, f});
        }
        for (int e = 0; e < int(t->edges.size()); ++e) {
            const bool on = a_highlightLevel == Level::Edge && lit.contains(e);
            const bool framed = !on && (edgeFramedLit(e) || edgeOwnLit(e));
            // (Edges not drawn: a chosen one, or a framed part's, all the same.)
            if (!a_drawEdges && !on && !framed) continue;
            const QColor color = on || framed ? Highlight : ghost ? wireColor : edgeColor;
            const std::vector<Vec3> line = t->edgePolyline(e);
            for (std::size_t i = 0; i + 1 < line.size(); ++i)
                scene.lines.push_back({line[i], line[i + 1], color, on ? 3.0f : framed ? 2.0f : 1.0f, e});
        }
        for (int p = 0; p < int(t->points.size()); ++p) {
            const bool on = a_highlightLevel == Level::Point && lit.contains(p);
            if (on) scene.dots.push_back({t->points[std::size_t(p)].position, Highlight, 4, p});
            else if (!ghost && a_drawVertices) scene.dots.push_back({t->points[std::size_t(p)].position, edgeColor, 1.5f, p});
        }
        scene.bounds = t->bounds;
    }
    // The parts hidden or framed: their faces (each triangle's id a face's),
    // edges and points left out where nothing drawn is on them - in each
    // view, the solution's and a plot group's too; a cut's slice kept. A
    // transparent part's faces see-through, what is inside seen through them.
    const Drawn& d = drawnOf(t);
    if (d.any) {
        auto& tris = scene.triangles;
        tris.erase(std::remove_if(tris.begin(), tris.end(),
                                  [&d](const View3D::Triangle& x) { return x.id >= 0 && x.id < int(d.face.size()) && d.face[std::size_t(x.id)] < 2; }),
                   tris.end());
        for (View3D::Triangle& x : tris)
            if (x.id >= 0 && x.id < int(d.face.size()) && d.face[std::size_t(x.id)] == 3) x.opacity = kTransparentOpacity;
        auto& lines = scene.lines;
        lines.erase(std::remove_if(lines.begin(), lines.end(),
                                   [&d](const View3D::Line& x) { return x.id >= 0 && x.id < int(d.edge.size()) && !d.edge[std::size_t(x.id)]; }),
                    lines.end());
        auto& dots = scene.dots;
        dots.erase(std::remove_if(dots.begin(), dots.end(),
                                  [&d](const View3D::Dot& x) { return x.id >= 0 && x.id < int(d.point.size()) && !d.point[std::size_t(x.id)]; }),
                   dots.end());
    }
    Q_UNUSED(text);
    // (Its frames' ranges being found: nothing drawn.)
    if (a_anim.collecting) return;
    if (!a_anim.active) updatePlayButton();
    // (The Plot box: what the plot group shown colours by, else what the
    // solution is.)
    if (a_plotBox && a_solution) {
        const Node* g = a_show == Show::Plot ? a_model.find(a_plotGroup) : nullptr;
        const QString says = g ? groupExpression(*g) : plotExpression();
        // (Not over what is being typed there: an animation's frames redraw.)
        const bool typing = a_plotBox->lineEdit() && a_plotBox->lineEdit()->isModified();
        if (!typing && !says.isEmpty() && a_plotBox->currentText() != says) a_plotBox->setEditText(says);
    }
    // (The Cut box's None the plot group's clip, where that is what cuts.)
    if (a_clipBox) {
        static const char* axes[3] = {"x", "y", "z"};
        a_clipBox->setItemText(0, groupClip >= 0 ? tr("Plot group's (%1)").arg(QLatin1String(axes[groupClip])) : tr("None"));
        a_clipBox->setItemData(0, groupClip >= 0 ? tr("The plot group shown cuts the model across %1 (its Clip); a cut here is "
                                                      "drawn in place of it").arg(QLatin1String(axes[groupClip]))
                                                 : QString(),
                               Qt::ToolTipRole);
    }
    a_view->setEmptyText(d.none ? tr("Every part is hidden: Visibility > Show All draws them again.")
                         : t && !t->domains.empty() ? QString()
                         : a_geometryStale && a_job ? tr("Building the geometry…")
                                                    : tr("No solids yet: add a Box, a Cylinder, an Extrude of a sketch or a Layer Stack to "
                                                         "the Geometry (the Multiphysics 3D panel's tree)."));
    // What the ruler's ends snap to: the geometry's corners and edges, a
    // hidden part's left out; the unit it says.
    {
        std::vector<Vec3> corners;
        std::vector<std::vector<Vec3>> edges;
        if (t) {
            for (int p = 0; p < int(t->points.size()); ++p)
                if (!d.any || (p < int(d.point.size()) && d.point[std::size_t(p)])) corners.push_back(t->points[std::size_t(p)].position);
            for (int e = 0; e < int(t->edges.size()); ++e)
                if (!d.any || (e < int(d.edge.size()) && d.edge[std::size_t(e)])) edges.push_back(t->edgePolyline(e));
        }
        a_view->setSnaps(std::move(corners), std::move(edges));
        a_view->setUnitName(geometryUnit());
        // (A face between two parts drawn: no side of the Cut's face.)
        if (t) {
            scene.between.assign(t->faces.size(), 0);
            for (std::size_t f = 0; f < t->faces.size(); ++f) {
                const Topology3::Face& face = t->faces[f];
                scene.between[f] = face.back >= 0 && face.front >= 0 && domainAs(face.back) != Visibility::Hidden && domainAs(face.front) != Visibility::Hidden;
            }
        }
    }
    a_view->setLegend(std::move(legend));
    a_view->setScene(std::move(scene), fit);
}

// ----------------------------------------------------------------------
// The pen

void Multiphysics3DDoc::updatePen()
{
    const qucs_s::markup::Drawing& d = a_view->drawing();
    const int n = int(d.strokes().size());
    a_penButton->setDrawingState(d.canUndo(), n, n);
}

QString Multiphysics3DDoc::geometryUnit() const
{
    if (!a_geometry.ok() || !a_geometry.topology || !a_geometry.topology->plan) return QString();
    const QString u = a_geometry.topology->plan->unitName;
    return u == QLatin1String("um") ? QStringLiteral("µm") : u;
}

namespace {

/// Domain \a d of \a t named by the solid that holds it: "domain 2 (slab)".
QString domainSaid3(const Topology3* t, int d)
{
    const int owner = t && d >= 0 && d < int(t->domains.size()) ? t->domains[std::size_t(d)].owner : -1;
    return owner >= 0 && owner < t->objectNames.size() ? QStringLiteral("domain %1 (%2)").arg(d + 1).arg(t->objectNames.at(owner))
                                                       : QStringLiteral("domain %1").arg(d + 1);
}

/// Face \a f of \a t as the model's selections number it, the domains either
/// side named by the solid that holds them: "boundary 5 (between domain 1
/// (box1) and domain 2 (slab))", "boundary 3 (of domain 1 (box1), outside)".
QString faceSaid(const Topology3* t, int f)
{
    if (f < 0) return QString();
    if (!t || f >= int(t->faces.size())) return QStringLiteral("boundary %1").arg(f + 1);
    const Topology3::Face& face = t->faces[std::size_t(f)];
    if (face.back >= 0 && face.front >= 0)
        return QStringLiteral("boundary %1 (between %2 and %3)")
            .arg(f + 1)
            .arg(domainSaid3(t, std::min(face.back, face.front)), domainSaid3(t, std::max(face.back, face.front)));
    const int d = std::max(face.back, face.front);
    return d >= 0 ? QStringLiteral("boundary %1 (of %2, outside)").arg(f + 1).arg(domainSaid3(t, d)) : QStringLiteral("boundary %1").arg(f + 1);
}

/// Edge \a e of \a t, and the boundaries that meet on it: "edge 4 (of
/// boundaries 2, 5)".
QString edgeSaid(const Topology3* t, int e)
{
    QStringList faces;
    if (t && e >= 0 && e < int(t->edges.size()))
        for (const int f : t->edges[std::size_t(e)].faces) faces << QString::number(f + 1);
    if (faces.isEmpty()) return QStringLiteral("edge %1").arg(e + 1);
    return QStringLiteral("edge %1 (of %2 %3)").arg(e + 1).arg(faces.size() == 1 ? QStringLiteral("boundary") : QStringLiteral("boundaries"),
                                                                faces.join(QStringLiteral(", ")));
}

/// \a v to six figures, nought where it is under a millionth of \a size
/// (the model's): a point on a plane through the origin, not 9e-17.
double figures(double v, double size)
{
    return !std::isfinite(v) || std::abs(v) <= 1e-6 * size ? 0 : QString::number(v, 'g', 6).toDouble();
}

QJsonArray pointJson3(const Vec3& p, double size)
{
    return QJsonArray{figures(p.x, size), figures(p.y, size), figures(p.z, size)};
}

QString pointSaid3(const QJsonArray& a)
{
    return QStringLiteral("(%1, %2, %3)").arg(a.at(0).toDouble()).arg(a.at(1).toDouble()).arg(a.at(2).toDouble());
}

/// \a p's distance from the segment \a a to \a b.
double fromSegment(const Vec3& p, const Vec3& a, const Vec3& b)
{
    const Vec3 d = b - a;
    const double l2 = d.dot(d);
    const double u = l2 > 0 ? std::clamp((p - a).dot(d) / l2, 0.0, 1.0) : 0;
    return (p - (a + d * u)).norm();
}

} // namespace

QJsonArray Multiphysics3DDoc::readDrawing(bool points) const
{
    const Topology3* t = a_geometry.ok() ? a_geometry.topology.get() : nullptr;
    const QList<qucs_s::markup::Stroke> strokes = a_view->drawing().on(View3D::penPart());
    QList<QPointF> tips;
    QList<int> heads;
    const QList<qucs_s::markup::Gesture> gestures = qucs_s::markup::gesturesOf(strokes, &tips, &heads);
    const double size = a_view->scene().bounds.diagonal();
    const auto pointJson = [size](const Vec3& p) { return pointJson3(p, size); };
    // The model's points and edges near a point of it, within a reach - the
    // nearest -, the edges' lines read once.
    std::vector<std::vector<Vec3>> lines;
    const auto nearPoint = [&](const Vec3& p, double reach) {
        int best = -1;
        double d = reach;
        for (int q = 0; t && q < int(t->points.size()); ++q)
            if (const double e = (t->points[std::size_t(q)].position - p).norm(); e <= d) {
                d = e;
                best = q;
            }
        return best;
    };
    const auto nearEdge = [&](const Vec3& p, double reach) {
        if (!t) return -1;
        if (lines.empty())
            for (int e = 0; e < int(t->edges.size()); ++e) lines.push_back(t->edgePolyline(e));
        int best = -1;
        double d = reach;
        for (int e = 0; e < int(t->edges.size()); ++e) {
            const Box3& b = t->edges[std::size_t(e)].bounds;
            if (p.x < b.x0 - d || p.x > b.x1 + d || p.y < b.y0 - d || p.y > b.y1 + d || p.z < b.z0 - d || p.z > b.z1 + d) continue;
            const std::vector<Vec3>& line = lines[std::size_t(e)];
            for (std::size_t i = 0; i + 1 < line.size(); ++i)
                if (const double f = fromSegment(p, line[i], line[i + 1]); f <= d) {
                    d = f;
                    best = e;
                }
        }
        return best;
    };
    // The values the view colours, read where a stroke lies: on the
    // solution as it was coloured (its snapshot and phase), as it was
    // after.
    const std::shared_ptr<Solution3> sol = a_shown ? a_shown->solution.lock() : nullptr;
    const int snapshotBefore = sol ? sol->selected() : -1;
    const double phaseBefore = sol ? sol->phase() : 0;
    if (sol) {
        if (a_shown->snapshot >= 0 && sol->selected() != a_shown->snapshot) sol->select(a_shown->snapshot);
        sol->setPhase(a_shown->phase);
    }
    const auto valueAt = [&](const Vec3& p, int face) -> std::optional<double> {
        if (!sol) return std::nullopt;
        const double k = sol->mesh().unitScale;
        if (const std::optional<double> v = evaluateAt3(*sol, a_shown->e, p * k)) return v;
        // (On the model's outside, a hair beyond it as its depth was kept:
        // on a flat face's plane, then a step in, a longer one.)
        if (!t || face < 0 || face >= int(t->faces.size())) return std::nullopt;
        const Topology3::Face& on = t->faces[std::size_t(face)];
        const Vec3 base = on.planar && on.normal.norm() > 0 ? p - on.normal.normalized() * (p - on.middle).dot(on.normal.normalized()) : p;
        for (const double step : {1e-6, 1e-4, 1e-2})
            for (const int d : {on.back, on.front}) {
                if (d < 0 || d >= int(t->domains.size())) continue;
                const Vec3 q = base + (t->domains[std::size_t(d)].inside - base).normalized() * (step * size);
                if (const std::optional<double> v = evaluateAt3(*sol, a_shown->e, q * k)) return v;
            }
        return std::nullopt;
    };
    const auto said = [&](double v) { return QStringLiteral("%1 = %2").arg(a_shown->text, shown(v, a_shown->e.dim(), a_shown->unit)); };
    QJsonArray out;
    for (int i = 0; i < strokes.size(); ++i) {
        const qucs_s::markup::Stroke& s = strokes.at(i);
        const qucs_s::markup::Gesture g = gestures.at(i);
        QJsonObject o = qucs_s::markup::readingOf(s, i + 1, g, false);
        o.remove(QStringLiteral("box"));
        const View3D::Ink* ink = a_view->inkOf(s.id);
        if (!ink || ink->points.empty() || s.points.size() != int(ink->points.size())) {
            out.append(o);
            continue;
        }
        // Its box where it lies on the model.
        Box3 box;
        for (const Vec3& p : ink->points) box.add(p);
        o.insert(QStringLiteral("box"), QJsonArray{figures(box.x0, size), figures(box.y0, size), figures(box.z0, size), figures(box.x1, size),
                                                   figures(box.y1, size), figures(box.z1, size)});
        // (A point of its gesture's - a tip, its middle - as the point of it
        // drawn nearest.)
        const auto nearestTo = [&s](QPointF q) {
            int best = 0;
            double d = std::numeric_limits<double>::infinity();
            for (int k = 0; k < s.points.size(); ++k)
                if (const double e = QLineF(s.points.at(k), q).length(); e < d) {
                    d = e;
                    best = k;
                }
            return best;
        };
        // Its reach at a point of it on the model: its measures' there.
        const double reach = qucs_s::markup::reachOf(s);
        const auto reachAt = [&](int k) { return reach * (std::size_t(k) < ink->sizes.size() ? ink->sizes[std::size_t(k)] : 1.0); };
        // What a point of it is on: the model's point within its reach, else
        // its edge, else the face under it.
        const auto on = [&](int k) {
            const Vec3& p = ink->points[std::size_t(k)];
            if (const int q = nearPoint(p, reachAt(k)); q >= 0)
                return QStringLiteral("point %1 at %2").arg(q + 1).arg(pointSaid3(pointJson(t->points[std::size_t(q)].position)));
            if (const int e = nearEdge(p, reachAt(k)); e >= 0) return edgeSaid(t, e);
            return faceSaid(t, ink->faces[std::size_t(k)]);
        };
        const auto put = [&o](const char* key, const QString& text) {
            if (!text.isEmpty()) o.insert(QLatin1String(key), text);
        };
        const auto putValue = [&](const char* key, int k) {
            if (const std::optional<double> v = valueAt(ink->points[std::size_t(k)], ink->faces[std::size_t(k)])) o.insert(QLatin1String(key), said(*v));
        };
        // The faces it lies on, in the order it crosses them.
        const auto crossed = [&] {
            QJsonArray list;
            QList<int> seen;
            for (const int f : ink->faces)
                if (f >= 0 && !seen.contains(f)) {
                    seen << f;
                    list.append(faceSaid(t, f));
                }
            return list;
        };
        // The edges it lies along, those it follows for a quarter of it at
        // least, nearest first - when most of it (seven tenths) lies along
        // one.
        const auto followed = [&] {
            QJsonArray list;
            QMap<int, int> near;
            int onAny = 0;
            const int n = int(ink->points.size());
            for (int k = 0; k < n; ++k)
                if (const int e = nearEdge(ink->points[std::size_t(k)], reachAt(k)); e >= 0) {
                    ++near[e];
                    ++onAny;
                }
            if (onAny < 0.7 * n) return list;
            std::vector<std::pair<int, int>> ranked;   // (count, edge)
            for (auto it = near.cbegin(); it != near.cend(); ++it)
                if (it.value() >= 0.25 * n) ranked.emplace_back(it.value(), it.key());
            std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
            for (const auto& [count, e] : ranked) list.append(edgeSaid(t, e));
            return list;
        };
        switch (g) {
        case qucs_s::markup::Gesture::Arrowhead: {
            const qucs_s::markup::Stroke& shaft = strokes.at(heads.at(i));
            o.insert(QStringLiteral("of stroke"), shaft.id > 0 ? shaft.id : heads.at(i) + 1);
            break;
        }
        case qucs_s::markup::Gesture::Dot:
            put("on", on(0));
            o.insert(QStringLiteral("point"), pointJson(ink->points.front()));
            putValue("value at", 0);
            break;
        case qucs_s::markup::Gesture::Corner: {
            const int k = nearestTo(tips.at(i));
            put("at", on(k));
            o.insert(QStringLiteral("point"), pointJson(ink->points[std::size_t(k)]));
            putValue("value at", k);
            break;
        }
        case qucs_s::markup::Gesture::Ring: {
            // Round what showed then: the domains all of whose faces that
            // showed lay half inside it at least; the faces most of whose
            // showing did, or some - a small one on a face, part of it.
            QJsonArray domains, faces, part;
            std::unordered_map<int, double> shares;
            for (const auto& [f, share] : ink->inside) {
                shares[f] = share;
                if (share >= 0.5) faces.append(faceSaid(t, f));
                else if (share >= 0.05) part.append(faceSaid(t, f));
            }
            if (faces.isEmpty() && part.isEmpty())
                for (const auto& [f, share] : ink->inside) part.append(faceSaid(t, f));
            for (int d = 0; t && d < int(t->domains.size()); ++d) {
                bool any = false, all = true;
                for (const int f : ink->visible) {
                    if (f < 0 || f >= int(t->faces.size()) || (t->faces[std::size_t(f)].back != d && t->faces[std::size_t(f)].front != d)) continue;
                    any = true;
                    const auto it = shares.find(f);
                    all = all && it != shares.end() && it->second >= 0.5;
                }
                if (any && all) domains.append(domainSaid3(t, d));
            }
            QJsonObject around;
            if (!domains.isEmpty()) around.insert(QStringLiteral("domains"), domains);
            if (!faces.isEmpty()) around.insert(QStringLiteral("boundaries"), faces);
            if (!around.isEmpty()) o.insert(QStringLiteral("around"), around);
            if (!part.isEmpty()) o.insert(QStringLiteral("around part of"), part);
            // The least and greatest of the values that showed inside it.
            double lo = std::numeric_limits<double>::infinity(), hi = -lo;
            Vec3 loAt, hiAt;
            for (const Vec3& p : sol ? ink->within : std::vector<Vec3>()) {
                const std::optional<double> v = valueAt(p, -1);
                if (!v) continue;
                if (*v < lo) {
                    lo = *v;
                    loAt = p;
                }
                if (*v > hi) {
                    hi = *v;
                    hiAt = p;
                }
            }
            if (std::isfinite(lo)) {
                o.insert(QStringLiteral("least inside"), QStringLiteral("%1 at %2").arg(said(lo), pointSaid3(pointJson(loAt))));
                o.insert(QStringLiteral("greatest inside"), QStringLiteral("%1 at %2").arg(said(hi), pointSaid3(pointJson(hiAt))));
            }
            break;
        }
        case qucs_s::markup::Gesture::Mark:
        case qucs_s::markup::Gesture::Line:
        case qucs_s::markup::Gesture::Arrow: {
            if (s.highlighter) {
                // The edges it lies along, else the faces it crosses.
                QJsonArray lit = followed();
                if (lit.isEmpty()) lit = crossed();
                if (!lit.isEmpty()) o.insert(QStringLiteral("highlights"), lit);
                if (g != qucs_s::markup::Gesture::Arrow) break;
            } else if (g == qucs_s::markup::Gesture::Mark) {
                const int k = nearestTo(s.bounds().center());
                put("on", on(k));
                o.insert(QStringLiteral("point"), pointJson(ink->points[std::size_t(k)]));
                putValue("value at", k);
                break;
            }
            // An arrow's tail is whichever end lies farther from its tip.
            const int end = nearestTo(tips.at(i));
            const int last = int(s.points.size()) - 1;
            const int start = g == qucs_s::markup::Gesture::Arrow && QLineF(s.points.at(end), s.points.at(last)).length()
                                                                             > QLineF(s.points.at(end), s.points.at(0)).length()
                                  ? last
                                  : 0;
            if (!s.highlighter) {
                const QJsonArray along = followed();
                if (!along.isEmpty()) o.insert(QStringLiteral("along"), along);
                const QJsonArray over = crossed();
                if (over.size() > 2) o.insert(QStringLiteral("over"), over);
            }
            put("from", on(start));
            put("points at", on(end));
            o.insert(QLatin1String(g == qucs_s::markup::Gesture::Arrow ? "tip" : "end"), pointJson(ink->points[std::size_t(end)]));
            o.insert(QLatin1String(g == qucs_s::markup::Gesture::Arrow ? "tail" : "start"), pointJson(ink->points[std::size_t(start)]));
            if (g == qucs_s::markup::Gesture::Arrow) {
                putValue("value at", end);
            } else {
                putValue("value at its start", start);
                putValue("value at its end", end);
            }
            break;
        }
        }
        if (points) {
            // Simplified as drawn on the screen - as every viewer's reading
            // simplifies it, to 32 points at most -, each point kept where it
            // lies on the model.
            const QRectF drawn = s.points.boundingRect();
            double tolerance = std::max({s.width / 2, 0.01 * std::hypot(drawn.width(), drawn.height()), 1e-12});
            QPolygonF kept = qucs_s::markup::simplified(s.points, tolerance);
            while (kept.size() > 32) kept = qucs_s::markup::simplified(s.points, tolerance *= 1.6);
            QJsonArray list;
            int k = 0;
            for (const QPointF& q : kept) {
                while (k < s.points.size() && s.points.at(k) != q) ++k;
                if (k >= s.points.size()) break;
                list.append(pointJson(ink->points[std::size_t(k)]));
            }
            o.insert(QStringLiteral("points"), list);
        }
        out.append(o);
    }
    if (sol) {
        sol->setPhase(phaseBefore);
        if (snapshotBefore >= 0 && sol->selected() != snapshotBefore) sol->select(snapshotBefore);
    }
    return out;
}

QString Multiphysics3DDoc::drawingSentences(int most) const
{
    const QString unit = geometryUnit().isEmpty() ? tr("the geometry's unit") : geometryUnit();
    QStringList lines;
    QJsonArray open;
    QStringList addressed;
    for (const QJsonValue& v : readDrawing(true)) {
        const QJsonObject r = v.toObject();
        if (r.value(QStringLiteral("addressed")).toBool()) addressed << QStringLiteral("stroke %1").arg(r.value(QStringLiteral("stroke")).toInt());
        else open.append(r);
    }
    const int from = std::max(0, int(open.size()) - most);
    if (from > 0) lines << QStringLiteral("(%1 earlier stroke(s) left out: read_drawings has them all)").arg(from);
    const auto listSaid = [](const QJsonValue& v) {
        QStringList parts;
        if (v.isObject()) {
            for (const char* key : {"domains", "boundaries"})
                for (const QJsonValue& one : v.toObject().value(QLatin1String(key)).toArray()) parts << one.toString();
        } else if (v.isArray()) {
            for (const QJsonValue& one : v.toArray()) parts << one.toString();
        } else {
            parts << v.toString();
        }
        return parts.join(QStringLiteral(", "));
    };
    for (int i = from; i < open.size(); ++i) {
        const QJsonObject r = open.at(i).toObject();
        QJsonObject base;
        for (const char* key : {"stroke", "drawn as", "tool", "colour", "of stroke"})
            if (r.contains(QLatin1String(key))) base.insert(QLatin1String(key), r.value(QLatin1String(key)));
        QString s = qucs_s::markup::sentenceOf(base, QStringLiteral("the 3D model"), unit);
        if (r.value(QStringLiteral("drawn as")).toString() != QLatin1String("arrowhead")) {
            const std::pair<const char*, const char*> fields[] = {{"around", "around"}, {"around part of", "around part of"}, {"highlights", "over"},
                                                                  {"on", "on"},         {"at", "its point on"},                {"along", "along"},
                                                                  {"over", "over"},     {"from", "from"},                      {"points at", "pointing at"}};
            for (const auto& [key, words] : fields)
                if (r.contains(QLatin1String(key))) s += QStringLiteral(" %1 %2").arg(QLatin1String(words), listSaid(r.value(QLatin1String(key))));
            for (const auto& [key, words] : {std::pair{"tip", "its tip at"}, std::pair{"tail", "its tail at"}, std::pair{"start", "from"},
                                             std::pair{"end", "to"}, std::pair{"point", "at"}})
                if (r.contains(QLatin1String(key))) s += QStringLiteral(", %1 %2").arg(QLatin1String(words), pointSaid3(r.value(QLatin1String(key)).toArray()));
            for (const char* key : {"value at", "value at its start", "value at its end", "least inside", "greatest inside"})
                if (r.contains(QLatin1String(key))) s += QStringLiteral("; %1 %2").arg(QLatin1String(key), r.value(QLatin1String(key)).toString());
            // (Its box, but a dot's: its point.)
            const QJsonArray b = r.value(QStringLiteral("box")).toArray();
            if (b.size() == 6 && r.value(QStringLiteral("drawn as")).toString() != QLatin1String("dot"))
                s += QStringLiteral(" (its box %1 to %2 %3)")
                         .arg(pointSaid3(QJsonArray{b.at(0), b.at(1), b.at(2)}), pointSaid3(QJsonArray{b.at(3), b.at(4), b.at(5)}), unit);
            const QJsonArray pts = r.value(QStringLiteral("points")).toArray();
            if (!pts.isEmpty() && pts.size() <= qucs_s::markup::MostPointsSaid) {
                QStringList said;
                for (const QJsonValue& p : pts) said << pointSaid3(p.toArray());
                s += QStringLiteral("; its points %1").arg(said.join(QLatin1Char(' ')));
            }
        }
        lines << s;
    }
    if (!addressed.isEmpty())
        lines << QStringLiteral("(%1 stroke(s) marked addressed, left out: %2)").arg(addressed.size()).arg(addressed.join(QStringLiteral(", ")));
    if (!lines.isEmpty())
        lines << QStringLiteral("(In the geometry's unit, %1, x y z; boundaries and domains by the numbers the model's selections use, read where each "
                                "point lay on the model as it was drawn.)")
                     .arg(unit);
    return lines.join(QLatin1Char('\n'));
}
