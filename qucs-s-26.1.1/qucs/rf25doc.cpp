/*
 * rf25doc.cpp - an RF 2.5D model in a tab of Qucs-S
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "rf25doc.h"
#include "rf25analysis.h"
#include "rf25settings.h"
#include "multiphysicsoptimization.h"

#include "elidedlabel.h"
#include "main.h"
#include "misc.h"
#include "symbolstyle.h"
#include "multiphysics/fem_expr.h"
#include "rf25/rf25_deembed.h"
#include "rf25/rf25_inductance.h"
#include "rf25/rf25_sparams.h"
#include "rf25/rf25_trl.h"
#include "qucs.h"
#include "settings.h"

#include <QApplication>

#include <Eigen/Dense>
#include <QColorDialog>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QRegularExpression>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QActionGroup>
#include <filesystem>
#include <QMenu>
#include <QJsonArray>
#include <QJsonObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPrinter>
#include <QProgressBar>
#include <QSaveFile>
#include <QScopeGuard>
#include <QSet>
#include <QSplitter>
#include <QThread>
#include <QScrollBar>
#include <QTimer>
#include <QToolButton>
#include <QUndoCommand>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

using namespace qucs_s::rf25;
namespace fem = qucs_s::fem;
using qucs_s::layout::LayerStyle;
using qucs_s::layout::Layout;
using qucs_s::layout::LayoutView;

namespace {

/// \a model's solve stamp with the files it reads beside it - a TRL
/// calibration's standards - from where its solve reads them, the folder of
/// \a document or the work folder (solveStampOf()).
QByteArray modelStampOf(const Model& model, const QString& document)
{
    const QDir dir = document.isEmpty() ? QDir(QucsSettings.QucsWorkDir) : QFileInfo(document).absoluteDir();
    return solveStampOf(model, dir.absolutePath());
}

/// What of \a model a solve is given and its solution is of: not what is
/// drawn, nor the exports, nor the names of the study and the analyses -
/// names that nothing solved reads, which a rename alone changes.
QJsonObject solvedPartOf(const Model& model)
{
    Model m = withoutDrawing(model);
    if (Node* exports = m.root.child(QStringLiteral("rf_exports"))) exports->children.clear();
    if (Node* study = m.root.child(QStringLiteral("rf_study"))) study->label.clear();
    if (Node* analyses = m.root.child(QStringLiteral("rf_analyses"))) {
        analyses->label.clear();
        for (Node& a : analyses->children) a.label.clear();
    }
    return m.toObject();
}

/// The layout under a model of its own shapes alone, which names no file:
/// one empty cell, the same one each time (a tab knows it by it).
std::shared_ptr<const Layout> ownShapesLayout()
{
    static const std::shared_ptr<const Layout> empty = [] {
        auto l = std::make_shared<Layout>();
        qucs_s::layout::Cell top;
        top.name = QStringLiteral("TOP");
        l->cells << top;
        l->topCells << 0;
        l->byName.insert(top.name, 0);
        return std::shared_ptr<const Layout>(l);
    }();
    return empty;
}

/// Whether \a model has a shape of its own (Layout > Shapes) enabled.
bool hasOwnShapes(const Model& model)
{
    const Node* own = model.layout().child(QStringLiteral("rf_shapes"));
    return own != nullptr && std::any_of(own->children.cbegin(), own->children.cend(), [](const Node& n) {
        return n.enabled && n.type == QLatin1String("rf_shape");
    });
}

const char* const kShowProcessedKey = "RF25/showProcessed";
const char* const kShowMeshKey = "RF25/showMesh";
const char* const kShowCurrentsKey = "RF25/showCurrents";
const char* const kShowPortsKey = "RF25/showPorts";
/// The own shapes' fill's alpha where they are drawn see-through: the
/// layout under them seen, dimmed, as before they were drawn solid.
constexpr int kOwnSeeThroughAlpha = 150;

/// The current density's colours, dark to bright: viridis, which reads in
/// order in either theme and to a reader who sees no red - its eight
/// anchors, and \a bands colours between them.
QList<QColor> currentRamp(int bands = 8)
{
    static const QList<QColor> anchors{QColor(0x44, 0x01, 0x54), QColor(0x46, 0x32, 0x7e), QColor(0x36, 0x5c, 0x8d),
                                       QColor(0x27, 0x7f, 0x8e), QColor(0x1f, 0xa1, 0x87), QColor(0x4a, 0xc1, 0x6d),
                                       QColor(0xa0, 0xda, 0x39), QColor(0xfd, 0xe7, 0x25)};
    QList<QColor> out;
    for (int b = 0; b < bands; ++b) {
        const double t = bands > 1 ? double(b) / (bands - 1) * (anchors.size() - 1) : 0.0;
        const int i = std::min(int(t), int(anchors.size()) - 2);
        const double u = t - i;
        const QColor& a = anchors.at(i);
        const QColor& c = anchors.at(i + 1);
        out << QColor(int(std::lround(a.red() + u * (c.red() - a.red()))), int(std::lround(a.green() + u * (c.green() - a.green()))),
                      int(std::lround(a.blue() + u * (c.blue() - a.blue()))), 235);
    }
    return out;
}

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

} // namespace

// ------------------------------------------------------------------ The stack

namespace qucs_s::rf25 {

StackView::StackView(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("rfStackView"));
    setMinimumWidth(90);
    setToolTip(tr("The stack from the bottom up, each layer as tall as it is thick. A click chooses it."));
}

void StackView::setStack(const Stack& stack)
{
    a_stack = stack;
    update();
}

void StackView::setFocused(const QString& tag)
{
    if (a_focus == tag) return;
    a_focus = tag;
    update();
}

void StackView::setVisibility(const QHash<QString, QString>& byName)
{
    if (a_visibility == byName) return;
    a_visibility = byName;
    update();
}

QList<QPair<QString, QRectF>> StackView::places() const
{
    QList<QPair<QString, QRectF>> out;
    if (a_stack.layers.isEmpty()) return out;
    const double top = 6, bottom = height() - 6.0, left = 6, right = width() - 6.0;
    const double room = std::max(20.0, bottom - top);
    // The thick layers share the room by thickness, with a floor under
    // each: a 0.6 µm metal beside a 300 µm substrate would be a hair
    // otherwise. The planes and the vias take no room of their own.
    double total = 0;
    int thick = 0;
    for (const Layer& l : a_stack.layers)
        if (l.z1 > l.z0) {
            total += l.z1 - l.z0;
            ++thick;
        }
    const double floorEach = thick > 0 ? std::min(14.0, room / (thick * 2.0)) : 0;
    const double share = std::max(0.0, room - floorEach * thick);
    double y = bottom;
    for (const Layer& l : a_stack.layers) {
        if (l.z1 <= l.z0) continue;
        const double h = floorEach + (total > 0 ? share * (l.z1 - l.z0) / total : 0);
        out.append({l.tag, QRectF(left, y - h, std::max(10.0, right - left), h)});
        y -= h;
    }
    // A ground plane under the stack, a cover over it where they have no
    // thickness, and the vias at the right edge over the room between
    // their metals.
    for (const Layer& l : a_stack.layers) {
        if (l.z1 > l.z0) continue;
        if (l.kind == Layer::Via) {
            const Layer* from = a_stack.named(l.from);
            const Layer* to = a_stack.named(l.to);
            double y0 = l.z0, y1 = l.z0;
            if (from != nullptr && to != nullptr) {
                y0 = std::min(from->z1, to->z1);
                y1 = std::max(from->z0, to->z0);
            }
            // (The z of the layers, into pixels: through the thick layers' places.)
            const auto pixelOf = [&out, this](double z) {
                for (const auto& [tag, place] : out) {
                    const Layer* layer = nullptr;
                    for (const Layer& x : a_stack.layers)
                        if (x.tag == tag) layer = &x;
                    if (layer == nullptr || !(layer->z1 > layer->z0)) continue;
                    if (z >= layer->z0 && z <= layer->z1) {
                        const double part = (z - layer->z0) / (layer->z1 - layer->z0);
                        return place.bottom() - part * place.height();
                    }
                }
                return out.isEmpty() ? 0.0 : out.last().second.top();
            };
            const double a = pixelOf(std::min(y0, y1)), b = pixelOf(std::max(y0, y1));
            out.append({l.tag, QRectF(right - 16, std::min(a, b), 10, std::max(6.0, std::abs(b - a)))});
        } else if (l.kind == Layer::Ground) {
            out.append({l.tag, QRectF(left, bottom, std::max(10.0, right - left), 5)});
        } else {
            out.append({l.tag, QRectF(left, std::max(top - 5, 0.0), std::max(10.0, right - left), 5)});
        }
    }
    return out;
}

void StackView::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), palette().color(QPalette::Base));
    if (a_stack.layers.isEmpty()) {
        p.setPen(palette().color(QPalette::Disabled, QPalette::Text));
        p.drawText(rect().adjusted(6, 6, -6, -6), Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, tr("No layer"));
        return;
    }
    QFont small = QApplication::font();
    small.setPixelSize(std::max(8, small.pixelSize() > 0 ? small.pixelSize() - 2 : 10));
    p.setFont(small);
    const QList<QPair<QString, QRectF>> drawn = places();
    for (const auto& [tag, place] : drawn) {
        int index = 0;
        const Layer* layer = nullptr;
        for (int i = 0; i < a_stack.layers.size(); ++i)
            if (a_stack.layers.at(i).tag == tag) {
                layer = &a_stack.layers.at(i);
                index = i;
            }
        if (layer == nullptr) continue;
        const QColor colour = RF25Doc::layerColor(index);
        // Hidden: a faint dashed outline, where it would be; its frame
        // alone: the outline, no fill.
        const QString shown = a_visibility.value(layer->name);
        if (shown == QLatin1String("hidden")) {
            QColor faint = palette().color(QPalette::Disabled, QPalette::Text);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(faint, tag == a_focus ? 2.0 : 1.0, Qt::DashLine));
        } else {
            p.setBrush(shown == QLatin1String("frame") ? QBrush(Qt::NoBrush)
                       : layer->isConductor()           ? QBrush(colour)
                                                        : QBrush(QColor(colour.red(), colour.green(), colour.blue(), 90)));
            p.setPen(QPen(colour.darker(140), tag == a_focus ? 2.0 : 1.0));
        }
        p.drawRect(place);
        if (place.height() >= 11 && place.width() > 30) {
            p.setPen(palette().color(shown == QLatin1String("hidden") ? QPalette::Disabled : QPalette::Normal, QPalette::Text));
            p.drawText(place.adjusted(4, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft,
                       p.fontMetrics().elidedText(layer->name, Qt::ElideRight, int(place.width()) - 8));
        }
    }
}

void StackView::mousePressEvent(QMouseEvent* event)
{
    for (const auto& [tag, place] : places())
        if (place.contains(event->position())) {
            emit layerChosen(tag);
            return;
        }
    QWidget::mousePressEvent(event);
}

} // namespace qucs_s::rf25

// ------------------------------------------------------------------ The tab

/// The layout file being read: on a thread of its own, as a layout's tab
/// reads it, so that a large GDSII file never holds the window.
struct RF25Doc::Job {
    QString path;
    QByteArray stamp;   ///< of the file's bytes, as read
    std::shared_ptr<Layout> result;
    QString error;
    std::atomic_bool cancelled{false};
    qucs_s::layout::Progress progress{-1};
};

/// What the solver would be given, made on a thread of its own: the
/// layer map applied and the processing run over the layout as read, and
/// those shapes divided into cells. The model is copied and the layout
/// held, so that an edit while it runs changes neither under it.
struct RF25Doc::AnalysisRun {
    QString tag, name;
    Model model;
    std::shared_ptr<const Layout> layout;
    QString called, folder;
    SweepPlan plan;
    RunControl control;
    SweepResult result;
    // An Optimization's.
    bool optimization = false;
    OptimizationPlan search;
    fem::OptimizationResult found;
    bool stopAsked = false;
};

struct RF25Doc::PrepareJob {
    Model model;
    std::shared_ptr<const Layout> layout;
    QString called;
    std::shared_ptr<Processed> processed;
    std::shared_ptr<Mesh> mesh;
};

RF25Doc::RF25Doc(QucsApp* app, const QString& name) : QFrame(), QucsDoc(app, name)
{
    setObjectName(QStringLiteral("RF25Doc"));
    a_model = starterModel();
    a_undo = new QUndoStack(this);
    connect(a_undo, &QUndoStack::cleanChanged, this, [this](bool clean) {
        setDocChanged(!clean);
        emit signalFileChanged(!clean);
    });
    const auto front = [this] {
        return a_App != nullptr && a_App->DocumentTab != nullptr && a_App->DocumentTab->currentWidget() == this;
    };
    connect(a_undo, &QUndoStack::canUndoChanged, this, [this, front](bool can) {
        if (front()) a_App->undo->setEnabled(can);
    });
    connect(a_undo, &QUndoStack::canRedoChanged, this, [this, front](bool can) {
        if (front()) a_App->redo->setEnabled(can);
    });
    a_prepareSoon = new QTimer(this);
    a_prepareSoon->setSingleShot(true);
    a_prepareSoon->setInterval(300);
    connect(a_prepareSoon, &QTimer::timeout, this, &RF25Doc::prepare);
    // A solve's bar while it runs, and a full-wave solve's frequencies
    // counted for the notes and the panel: a sweep of many is minutes.
    a_progress = new QTimer(this);
    a_progress->setInterval(400);
    connect(a_progress, &QTimer::timeout, this, [this] {
        showProgress();
        // (A quasi-static solve's too, now that it says what it is doing.)
        if (!a_solveJob) return;
        showProblems();
        // (Not solvedChanged: nothing solved has changed, and the panel
        //  made its whole form again at each.)
        emit progressed();
    });
    buildUi();
    // The starter model's stack, drawn from the first: only an edit or a
    // read drew it, so a new model's view said "No layer" beside a status
    // line counting three.
    a_stack->setStack(a_model.stack());
    a_stack->setVisibility(layerVisibility(a_model));
    showProblems();
    if (app != nullptr) connect(this, SIGNAL(signalFileChanged(bool)), app, SLOT(slotFileChanged(bool)));
}

void RF25Doc::restyleTools()
{
    // (The layout tab's flat icons, hovered and checked as there: each its
    //  own sheet - one on the bar drew its words' buttons square, Draw
    //  without its frame.)
    const QString sheet = LayoutDoc::toolButtonRules(palette());
    for (QToolButton* b : std::as_const(a_tools))
        if (b->styleSheet() != sheet) b->setStyleSheet(sheet);
}

void RF25Doc::changeEvent(QEvent* event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
        // (Once the palette has settled.) The overlays made again too: in
        // the application's theme the canvas is its palette's, and what is
        // drawn over the layout - the processed shapes' colours, the cells'
        // ink - is told against it.
        QTimer::singleShot(0, this, [this] {
            restyleTools();
            showOverlays();
        });
}

RF25Doc::~RF25Doc()
{
    // Its undo stack goes with it, emitting its clean and can-undo changes:
    // not to this, half gone (a cast UBSan calls undefined), nor to the
    // window, which may be going too.
    disconnect(a_undo, nullptr, this, nullptr);
    // The read going on is let go: it ends at its next step and drops its
    // result, which nothing holds any more.
    if (a_job) a_job->cancelled = true;
    // The same for the shapes and the mesh being made: the job holds its
    // own copy of the model and of the layout, so it ends on nothing this
    // tab owns.
    a_prepareJob.reset();
    // And a full-wave sweep stops at its next frequency rather than run on
    // for minutes for nothing.
    if (a_solveJob) a_solveJob->stop = true;
    if (a_analysis) a_analysis->control.requestStop();
}

Model RF25Doc::starterModel()
{
    return Model::blank();
}

QColor RF25Doc::layerColor(int index)
{
    return qucs_s::layout::paletteStyle(std::max(0, index)).fill;
}

QColor RF25Doc::outlineColor(const QColor& fill) const
{
    // Darker on a light canvas, lighter on a dark one: either way a line
    // told from the fill of that very colour under it.
    return a_view != nullptr && a_view->colors().background.lightness() < 128 ? fill.lighter(180) : fill.darker(220);
}

void RF25Doc::buildUi()
{
    auto* all = new QVBoxLayout(this);
    all->setContentsMargins(0, 0, 0, 0);
    all->setSpacing(0);

    auto* bar = new QWidget(this);
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(6, 4, 6, 4);
    row->setSpacing(6);
    const auto button = [&](const QString& text, const QString& tip, const char* name) {
        auto* b = new QToolButton(bar);
        b->setText(text);
        b->setToolTip(tip);
        b->setObjectName(QLatin1String(name));
        b->setToolButtonStyle(Qt::ToolButtonTextOnly);
        row->addWidget(b);
        return b;
    };
    // What the solver would be given, over the layout it came from.
    const QucsSettingsFile settings;
    a_showProcessed = settings.value(QLatin1String(kShowProcessedKey), true).toBool();
    a_showMesh = settings.value(QLatin1String(kShowMeshKey), false).toBool();
    // The model's own shapes solid or see-through (RF 2.5D > Settings…).
    a_ownSeeThrough = qucs_s::rf25::RF25SettingsDialog::ownShapesSeeThrough();
    connect(qucs_s::rf25::RF25ViewNotifier::instance(), &qucs_s::rf25::RF25ViewNotifier::ownShapesChanged, this, [this] {
        a_ownSeeThrough = qucs_s::rf25::RF25SettingsDialog::ownShapesSeeThrough();
        showOverlays();
    });
    a_showProcessedButton = button(tr("Processed Shapes"),
                                   tr("Draw the shapes as the processing leaves them in place of the layout's conductors: "
                                      "what the mesher is given"),
                                   "rfShowProcessed");
    a_showProcessedButton->setCheckable(true);
    a_showProcessedButton->setChecked(a_showProcessed);
    connect(a_showProcessedButton, &QToolButton::toggled, this, &RF25Doc::setProcessedShown);
    a_showMeshButton = button(tr("Mesh"), tr("Draw the cells the shapes are divided into"), "rfShowMesh");
    a_showMeshButton->setCheckable(true);
    a_showMeshButton->setChecked(a_showMesh);
    connect(a_showMeshButton, &QToolButton::toggled, this, &RF25Doc::setMeshShown);
    a_showCurrents = settings.value(QLatin1String(kShowCurrentsKey), false).toBool();
    a_showCurrentsButton = button(tr("Currents"),
                                  tr("Draw the surface current density a full-wave solve found, over the layout: of one "
                                     "port driven alone at one of its frequencies (the Results node chooses which)"),
                                  "rfShowCurrents");
    a_showCurrentsButton->setCheckable(true);
    a_showCurrentsButton->setChecked(a_showCurrents);
    connect(a_showCurrentsButton, &QToolButton::toggled, this, &RF25Doc::setCurrentsShown);
    a_showPorts = settings.value(QLatin1String(kShowPortsKey), true).toBool();
    a_showPortsButton = button(tr("Ports"),
                               tr("Draw the ports over the layout, each by its name: the edge an edge port drives, with "
                                  "an arrow out of it, a coplanar one's grounds beside it, an internal port's rectangle"),
                               "rfShowPorts");
    a_showPortsButton->setCheckable(true);
    a_showPortsButton->setChecked(a_showPorts);
    connect(a_showPortsButton, &QToolButton::toggled, this, &RF25Doc::setPortsShown);
    // Shown, hidden or its frame alone, each layer of the stack (as
    // Multiphysics 3D's Visibility): the
    // layer chosen in the tree, every one again, or each by its name.
    a_visibilityButton = button(tr("Visibility"),
                                tr("How the view draws each layer of the stack - its shapes, cells and currents: shown, hidden or its "
                                   "outlines alone. The first three act on the layer chosen in the tree; each layer is listed below "
                                   "them"),
                                "rfVisibility");
    a_visibilityButton->setPopupMode(QToolButton::InstantPopup);
    // (The style's own arrow is drawn over the text's last letters: the ▾ is
    //  part of the text, as Multiphysics 3D's is.)
    a_visibilityButton->setText(tr("Visibility") + QStringLiteral(" \u25BE"));
    a_visibilityButton->setAccessibleName(tr("Visibility"));
    a_visibilityButton->setStyleSheet(QStringLiteral("QToolButton#rfVisibility::menu-indicator { image: none; width: 0px; }"));
    {
        auto* menu = new QMenu(a_visibilityButton);
        menu->setObjectName(QStringLiteral("rfVisibilityMenu"));
        a_visibilityButton->setMenu(menu);
        connect(menu, &QMenu::aboutToShow, this, &RF25Doc::fillVisibilityMenu);
    }
    row->addSpacing(10);
    // Ports placed by hand on the layout.
    a_edgePortButton = button(tr("Edge Port"),
                              tr("Put an edge port on an edge of a metal's shape: click on the edge (Escape to stop)"),
                              "rfPlaceEdgePort");
    a_edgePortButton->setCheckable(true);
    connect(a_edgePortButton, &QToolButton::toggled, this, [this](bool on) {
        if (on) setPlacing(Placing::EdgePort);
        else if (a_placing == Placing::EdgePort) setPlacing(Placing::None);
    });
    a_internalPortButton = button(tr("Internal Port"),
                                  tr("Put an internal port on a metal: drag a rectangle over the cells it is to drive, or "
                                     "click for the one cell under the point; then Shift-drag the terminals it returns "
                                     "through, as a probe's ground tips (Escape to stop)"),
                                  "rfPlaceInternalPort");
    a_internalPortButton->setCheckable(true);
    connect(a_internalPortButton, &QToolButton::toggled, this, [this](bool on) {
        if (on) setPlacing(Placing::InternalPort);
        else if (a_placing == Placing::InternalPort) setPlacing(Placing::None);
    });
    // The shapes themselves drawn: the
    // button takes the last tool up again, its arrow chooses the tool, the
    // layer, the via's size.
    a_viaSize = std::max(1e-3, settings.value(QLatin1String("RF25/viaSize"), 1.0).toDouble());
    a_drawParametric = settings.value(QLatin1String("RF25/drawParametric"), false).toBool();
    a_drawButton = button(tr("Draw"),
                          tr("Draw shapes on a layer of the stack - rectangles, polygons, vias -, written at once to the layout "
                             "file (one begun beside the model where it names none); its arrow chooses the tool and the layer. "
                             "Delete deletes the shape selected"),
                          "rfDraw");
    a_drawButton->setCheckable(true);
    a_drawButton->setPopupMode(QToolButton::MenuButtonPopup);
    a_drawMenu = new QMenu(a_drawButton);
    a_drawMenu->setObjectName(QStringLiteral("rfDrawMenu"));
    a_drawButton->setMenu(a_drawMenu);
    connect(a_drawMenu, &QMenu::aboutToShow, this, &RF25Doc::fillDrawMenu);
    connect(a_drawButton, &QToolButton::toggled, this, [this](bool on) { setDrawTool(on ? a_lastTool : DrawTool::None); });
    row->addSpacing(10);
    // The one piece of work this build does on being asked rather than at
    // every edit: a dense matrix of the unknowns is cubic.
    a_solveButton = button(tr("Solve"),
                           tr("Solve the model by the study's solver: the quasi-static extraction (the conductors' "
                              "capacitance, a line's RLGC) or the full-wave one (the ports' S at each frequency)"),
                           "rfSolve");
    connect(a_solveButton, &QToolButton::clicked, this, [this] {
        if (isSolving()) stopSolving();
        else solve();
    });
    row->addSpacing(10);
    a_layoutLabel = new ElidedLabel(bar);
    a_layoutLabel->setObjectName(QStringLiteral("rfLayoutLabel"));
    a_layoutLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    row->addWidget(a_layoutLabel, 1);
    // The pen, as a layout's tab has it: what the user draws over the
    // layout, Claude reads (its menu: the arrow beside it).
    a_penButton = new qucs_s::markup::PenButton(tr("Cell"), bar);
    a_penButton->setObjectName(QStringLiteral("rfPen"));
    a_penButton->setProperty("layoutTool", true);
    row->addWidget(a_penButton);
    // Beside it, the view's own tools as a layout's tab has them: icons,
    // drawn and styled as there (they were words at the bar's start).
    const auto tool = [&](LayoutDoc::ToolIcon icon, const QString& tip, const char* name) {
        auto* b = new QToolButton(bar);
        b->setIcon(LayoutDoc::toolIcon(icon));
        b->setToolTip(tip);
        b->setObjectName(QLatin1String(name));
        LayoutDoc::makeToolButton(b);
        row->addWidget(b);
        return b;
    };
    a_fit = tool(LayoutDoc::ToolIcon::Fit, tr("Zoom Extents: show the whole layout"), "rfFit");
    connect(a_fit, &QToolButton::clicked, this, [this] { fitView(); });
    // Measured as in a layout's tab: the view's own ruler.
    a_rulerButton = tool(LayoutDoc::ToolIcon::Ruler,
                         tr("Ruler: drag to measure, snapped to corners and edges (Shift: across or up only; Escape clears)"), "rfRuler");
    a_rulerButton->setCheckable(true);
    a_reread = tool(LayoutDoc::ToolIcon::Reload, tr("Read the Layout Again: read the layout file the model names once more"),
                    "rfReread");
    connect(a_reread, &QToolButton::clicked, this, &RF25Doc::rereadLayout);
    a_tools = {a_penButton, a_fit, a_rulerButton, a_reread};
    restyleTools();
    all->addWidget(bar);

    a_splitter = new QSplitter(Qt::Vertical, this);
    a_splitter->setObjectName(QStringLiteral("rfSplitter"));
    a_sides = new QSplitter(Qt::Horizontal, a_splitter);
    a_sides->setObjectName(QStringLiteral("rfSides"));
    a_stack = new StackView(a_sides);
    // (Drawn by the GPU as RF 2.5D's own setting says: Viewers/rf25Gpu,
    //  RF 2.5D > Settings….)
    a_view = new LayoutView(a_sides, qucs_s::gpu::Viewer::RF25);
    a_view->setObjectName(QStringLiteral("rfView"));
    connect(a_stack, &StackView::layerChosen, this, &RF25Doc::focusNode);
    // (Enter, Backspace and a double click for a polygon being drawn;
    // Delete for the shape selected.)
    a_view->installEventFilter(this);
    connect(a_view, &LayoutView::pointerMoved, this, &RF25Doc::pointerMoved);
    // A port placed where the pointer picks, by the tool in hand; the view
    // back in its own mode (Escape) puts the tool down.
    // (With the Internal Port tool, Shift puts a terminal among the returns
    //  of the port it drew last: its signal's rectangle, then its grounds'.)
    connect(a_view, &LayoutView::picked, this, [this](QPointF at) {
        if (a_drawTool != DrawTool::None) return drawPicked(at);
        QString why;
        const bool shift = a_view->pickModifiers().testFlag(Qt::ShiftModifier);
        const QString tag = a_placing == Placing::EdgePort ? placeEdgePortAt(at, 0, &why)
                            : a_placing == Placing::InternalPort
                                ? (shift ? placeTerminal(QRectF(at, QSizeF(0, 0)), &why) : placeInternalPort(QRectF(at, QSizeF(0, 0)), &why))
                                : QString();
        if (tag.isEmpty() && !why.isEmpty()) a_status->setText(why);
    });
    connect(a_view, &LayoutView::boxPicked, this, [this](QRectF box) {
        if (a_drawTool == DrawTool::Dimension) {
            a_dimensionBox = QRectF(drawSnapped(box.topLeft()), drawSnapped(box.bottomRight())).normalized();
            a_view->setMode(LayoutView::Mode::PickPoint);
            a_status->setText(tr("Click the way the corners in the box move: beside it, toward +x, -x, +y or -y."));
            showDrawing();
            return;
        }
        if (a_drawTool == DrawTool::Rectangle) {
            const QRectF r = QRectF(drawSnapped(box.topLeft()), drawSnapped(box.bottomRight())).normalized();
            if (!(r.width() > 0 && r.height() > 0)) {
                a_status->setText(tr("The rectangle snapped to nothing: drag a larger one, or zoom in for a finer grid."));
                return;
            }
            QStringList done;
            QString why;
            const bool ok = drawShapes(toolEdits(QJsonArray{QJsonObject{{QStringLiteral("add"), QStringLiteral("rectangle")},
                                                                        {QStringLiteral("layer"), drawLayer()},
                                                                        {QStringLiteral("box"), QJsonArray{r.left(), r.top(), r.right(), r.bottom()}}}}),
                                       &done, &why);
            a_status->setText(ok ? done.join(QLatin1Char(' ')) : why);
            return;
        }
        if (a_placing != Placing::InternalPort) return;
        QString why;
        const bool shift = a_view->pickModifiers().testFlag(Qt::ShiftModifier);
        if ((shift ? placeTerminal(box, &why) : placeInternalPort(box, &why)).isEmpty() && !why.isEmpty()) a_status->setText(why);
    });
    connect(a_view, &LayoutView::modeChanged, this, [this](LayoutView::Mode mode) {
        // The view no longer picking - Select, the pen, the Ruler -: the
        // port or drawing tool in hand put down. (Putting a port tool down
        // puts the view in Select: the mode it went to is put back.)
        const bool picking = mode == LayoutView::Mode::PickPoint || mode == LayoutView::Mode::PickBox;
        if (!picking && a_placing != Placing::None) {
            setPlacing(Placing::None);
            if (a_view->mode() != mode) return a_view->setMode(mode);
        }
        if (!picking && a_drawTool != DrawTool::None) dropDrawTool();
        const QSignalBlocker quiet(a_penButton), quietRuler(a_rulerButton);
        a_penButton->setChecked(mode == LayoutView::Mode::Draw);
        a_rulerButton->setChecked(mode == LayoutView::Mode::Ruler);
    });
    // The Ruler taken up - the other tools put down - and put down.
    connect(a_rulerButton, &QToolButton::toggled, this, [this](bool on) {
        if (on && a_placing != Placing::None) setPlacing(Placing::None);
        if (on && a_drawTool != DrawTool::None) dropDrawTool();
        a_view->setMode(on ? LayoutView::Mode::Ruler : LayoutView::Mode::Select);
        a_view->setFocus();
        if (on && a_view->rulers().isEmpty())
            a_status->setText(tr("Drag over the layout to measure, snapped to corners and edges (Shift: across or up only); "
                                 "Escape clears."));
    });
    // What the last ruler measures, in the status line; gone with it.
    connect(a_view, &LayoutView::rulersChanged, this, [this] {
        const QString said = rulerSaid();
        if (!said.isEmpty()) a_status->setText(said);
        else showProblems();
    });
    // The pen taken up - the port tools put down - and put down; its menu's
    // undo and clearing.
    connect(a_penButton, &QToolButton::toggled, this, [this](bool on) {
        if (on && a_placing != Placing::None) setPlacing(Placing::None);
        if (on && a_drawTool != DrawTool::None) dropDrawTool();
        a_view->setMode(on ? LayoutView::Mode::Draw : LayoutView::Mode::Select);
        a_view->setFocus();
    });
    a_penButton->setColorChooser([this](const QColor& now) {
        const InADialog inADialog(this);   // (not freed under its own dialog)
        return QColorDialog::getColor(now, this, tr("The Pen's Colour"));
    });
    connect(a_penButton, &qucs_s::markup::PenButton::undoRequested, this, [this] { a_view->undoDrawing(); });
    connect(a_penButton, &qucs_s::markup::PenButton::clearPartRequested, this, [this] { a_view->clearDrawing(); });
    connect(a_penButton, &qucs_s::markup::PenButton::clearAllRequested, this, [this] { a_view->clearDrawing(true); });
    connect(a_view, &LayoutView::drawingChanged, this, &RF25Doc::updatePen);
    // (Strokes that cannot be kept beside the model: said, once.)
    connect(a_view, &LayoutView::drawingNotKept, this, [this](const QString& why) {
        a_drawingSaid = why;
        if (a_status != nullptr) a_status->setText(why);
        showProblems();
    });
    // (Kept again - Save As into a folder that can be written: no longer so.)
    connect(a_view, &LayoutView::drawingKept, this, [this] {
        a_drawingSaid.clear();
        showProblems();
    });
    // The canvas went light or dark: the outlines and the cells' ink are
    // told against it, so they are taken again.
    connect(a_view, &LayoutView::colorsChanged, this, &RF25Doc::showOverlays);
    a_sides->addWidget(a_stack);
    a_sides->addWidget(a_view);
    a_sides->setStretchFactor(0, 0);
    a_sides->setStretchFactor(1, 1);
    a_sides->setSizes({150, 850});
    a_problemsText = new QPlainTextEdit(a_splitter);
    a_problemsText->setObjectName(QStringLiteral("rfProblems"));
    a_problemsText->setReadOnly(true);
    a_problemsText->setMaximumBlockCount(400);
    a_splitter->addWidget(a_sides);
    a_splitter->addWidget(a_problemsText);
    // A Parametric Sweep's page, shown while its node is chosen or it runs.
    a_sweepPage = new SweepPage(a_splitter);
    a_splitter->addWidget(a_sweepPage);
    a_sweepPage->hide();
    // An Optimization's: the multiphysics optimization's page.
    a_optimizationPage = new fem::OptimizationPage(a_splitter);
    a_optimizationPage->setObjectName(QStringLiteral("rfOptimizationPage"));
    a_splitter->addWidget(a_optimizationPage);
    a_optimizationPage->hide();
    connect(a_optimizationPage, &fem::OptimizationPage::applyRequested, this, [this](int point) {
        const Node* focused = a_model.find(a_focus);
        const QString tag = focused != nullptr && focused->type == QLatin1String("rf_optimization") ? a_focus : QString();
        QStringList written;
        QString why;
        a_status->setText(applyOptimum(tag, point, &written, &why) ? tr("Written: %1").arg(written.join(QStringLiteral(", "))) : why);
    });
    connect(a_sweepPage, &SweepPage::touchstoneRequested, this, [this] {
        QStringList written;
        QString why;
        const Node* focused = a_model.find(a_focus);
        const QString tag = focused != nullptr && focused->type == QLatin1String("rf_sweep") ? a_focus : QString();
        a_status->setText(writeSweepTouchstones(tag, &written, &why) ? tr("Written: %1").arg(written.join(QStringLiteral(", "))) : why);
    });
    a_splitter->setStretchFactor(0, 5);
    a_splitter->setStretchFactor(1, 1);
    a_splitter->setSizes({560, 150});
    all->addWidget(a_splitter, 1);

    // The status line, and at its end how far a solve has got. The bar is
    // of a fixed width and the line gives way to it, so that the tab's
    // least width - the bar of buttons above's - is what it was, and no
    // taller than the line, so that nothing above it moves.
    auto* statusRow = new QHBoxLayout();
    statusRow->setContentsMargins(0, 0, 6, 0);
    statusRow->setSpacing(6);
    a_status = new ElidedLabel(this);
    a_status->setObjectName(QStringLiteral("rfStatus"));
    a_status->setContentsMargins(8, 2, 8, 2);
    a_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    statusRow->addWidget(a_status, 1);
    a_progressBar = new QProgressBar(this);
    a_progressBar->setObjectName(QStringLiteral("rfProgress"));
    a_progressBar->setFixedWidth(160);
    a_progressBar->setMaximumHeight(a_status->fontMetrics().height() + 4);
    a_progressBar->hide();
    statusRow->addWidget(a_progressBar);
    // Its Stop beside it, as the multiphysics tab's row has its Cancel - the
    // Solve button's Stop, where the bar is - and no taller than the line.
    a_progressStop = new QToolButton(this);
    a_progressStop->setObjectName(QStringLiteral("rfProgressStop"));
    a_progressStop->setText(tr("Stop"));
    a_progressStop->setToolTip(tr("Stop the solve, as the Solve button's Stop does"));
    a_progressStop->setAutoRaise(true);
    a_progressStop->setFixedHeight(a_status->fontMetrics().height() + 4);
    a_progressStop->hide();
    connect(a_progressStop, &QToolButton::clicked, this, [this] {
        if (isSolving()) stopSolving();
        else if (isAnalysing()) stopAnalysis();
    });
    statusRow->addWidget(a_progressStop);
    all->addLayout(statusRow);
}

// ------------------------------------------------------------------ QucsDoc

void RF25Doc::setName(const QString& name)
{
    a_DocName = name;
    emit stateChanged();
}

bool RF25Doc::load()
{
    // The file as it is now, taken before it is read: a file written again
    // while this read goes on must not be stamped as the one held (the
    // rule in qucsdoc.h).
    const QFileInfo asRead(a_DocName);
    QFile file(a_DocName);
    if (!file.open(QIODevice::ReadOnly)) {
        a_readNotes = file.errorString();
        misc::reportError(tr("Cannot read %1:\n%2").arg(a_DocName, file.errorString()));
        return false;
    }
    QString why;
    const std::optional<Model> m = Model::fromJson(file.readAll(), &why);
    if (!m) {
        a_readNotes = why;
        misc::reportError(tr("Cannot read %1:\n%2").arg(a_DocName, why));
        return false;
    }
    a_readNotes = why;
    a_undo->clear();
    applyModel(*m, true);
    a_undo->setClean();
    setDocChanged(false);
    // The pen's strokes on its view, kept beside it
    // (saved nowhere, a tab closed lost them).
    a_view->keepDrawingIn(a_DocName + QStringLiteral(".drawings"));
    stampedAs(asRead);
    readKeptSolution();
    if (const Node* analyses = a_model.root.child(QStringLiteral("rf_analyses")))
        for (const Node& n : analyses->children)
            if (n.props.contains(QStringLiteral("result"))) {
                showAnalysis(n.tag);
                break;
            }
    refreshLayout();
    return true;
}

bool RF25Doc::reload()
{
    const QFileInfo asRead(a_DocName);
    QFile file(a_DocName);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QString why;
    const std::optional<Model> m = Model::fromJson(file.readAll(), &why);
    if (!m) return false;
    a_readNotes = why;
    const QString focus = a_focus;
    a_undo->clear();   // (its steps were of the model as it was)
    applyModel(*m, true);
    setDocChanged(false);
    emit signalFileChanged(false);
    stampedAs(asRead);
    if (!focus.isEmpty() && a_model.find(focus) != nullptr) focusNode(focus);
    readKeptSolution();
    if (const Node* analyses = a_model.root.child(QStringLiteral("rf_analyses")))
        for (const Node& n : analyses->children)
            if (n.props.contains(QStringLiteral("result"))) {
                showAnalysis(n.tag);
                break;
            }
    refreshLayout();
    return true;
}

bool RF25Doc::writeTo(const QString& path)
{
    const QByteArray bytes = a_model.toJson();
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

int RF25Doc::save()
{
    if (!writeTo(a_DocName)) {
        misc::reportError(tr("Cannot write %1").arg(a_DocName));
        return -1;
    }
    a_undo->setClean();
    setDocChanged(false);
    emit signalFileChanged(false);
    // The solution shown, where it is of the model as saved, beside it; and
    // the pen's strokes (an untitled model's, or Save As: there now).
    keepSolution();
    a_view->keepDrawingIn(a_DocName + QStringLiteral(".drawings"), false);
    // The date and size the file itself has, not the clock's reading of
    // this moment: the two differ by a little, and changedOnDisk() would
    // then take the file this just wrote for another program's.
    stampedFromFile();
    // A layout named beside the model is another file now that the model
    // has moved (Save As), so it is read again - and only then: read again
    // at every save, each Save remade the shapes and the mesh, and Save All,
    // which saves every tab, did so in every model open.
    const QString layout = layoutFile();
    if (layout != a_layoutRead && !(a_job && a_job->path == layout)) refreshLayout();
    emit stateChanged();
    return 0;
}

void RF25Doc::print(QPrinter*, QPainter* painter, bool, bool)
{
    const QImage image = a_view->picture();
    if (image.isNull()) return;
    const QRect page = painter->viewport();
    const QSize fitted = image.size().scaled(page.size(), Qt::KeepAspectRatio);
    painter->drawImage(QRect(page.topLeft(), fitted), image);
}

void RF25Doc::becomeCurrent(bool)
{
    if (a_App != nullptr) {
        a_App->undo->setEnabled(a_undo->canUndo());
        a_App->redo->setEnabled(a_undo->canRedo());
    }
}

double RF25Doc::zoomBy(double factor)
{
    a_view->zoomBy(factor);
    return a_view->scale();
}

void RF25Doc::showAll()
{
    fitView();
}

void RF25Doc::fitView()
{
    // A model of its own shapes alone: they are what there is to fit.
    if (a_layout && a_layout == ownShapesLayout()) {
        QRectF bounds;
        for (const OwnShape& s : ownShapesOf(a_model)) bounds = bounds.united(s.outline.boundingRect());
        if (bounds.isValid()) {
            const double margin = 0.05 * std::max(bounds.width(), bounds.height());
            a_view->showRegion(bounds.adjusted(-margin, -margin, margin, margin));
            return;
        }
    }
    a_view->fit();
}

void RF25Doc::zoomToSelection()
{
    a_view->fit();
}

void RF25Doc::showNoZoom()
{
    a_view->fit();
}

void RF25Doc::undo()
{
    a_undo->undo();
}

void RF25Doc::redo()
{
    a_undo->redo();
}

// ------------------------------------------------------------------ The model

bool RF25Doc::setModel(const Model& model, const QString& what)
{
    if (model.toObject() == a_model.toObject()) return false;
    const Model before = a_model;
    applyModel(model);
    QPointer<RF25Doc> self = this;
    a_undo->push(new ModelCommand([self](const Model& m) {
        if (self) self->applyModel(m);
    }, before, model, what));
    return true;
}

bool RF25Doc::editNode(const QString& tag, const std::function<void(Node&)>& change, const QString& what, QString* error)
{
    Model m = a_model;
    Node* n = m.find(tag);
    if (n == nullptr) {
        if (error != nullptr) *error = tr("there is no node %1").arg(tag);
        return false;
    }
    change(*n);
    setModel(m, what);
    return true;
}

void RF25Doc::applyModel(const Model& model, bool read)
{
    const QString layoutBefore = layoutFile();
    // What is hidden alone changed: drawn again, nothing made again - the
    // shapes, the mesh and a solution are as they were.
    // (So too how the currents are drawn, Results' children.)
    const bool drawnOnly = !read && model.toObject() != a_model.toObject()
                           && withoutDrawing(model).toObject() == withoutDrawing(a_model).toObject();
    // Nothing solved changed - the study or an analysis renamed, an export
    // set: the shapes and the mesh are as they were, and a solve going on
    // goes on. What was solved, or is being solved, is of the model as it
    // is now: its stamp is this model's.
    const bool solvedAlike = drawnOnly || (!read && model.toObject() != a_model.toObject() && solvedPartOf(model) == solvedPartOf(a_model));
    if (solvedAlike) {
        const QByteArray was = modelStampOf(a_model, a_DocName), now = modelStampOf(model, a_DocName);
        if (was != now) {
            if (a_solvedModel == was) a_solvedModel = now;
            if (a_convergenceModel == was) a_convergenceModel = now;
            if (a_solveJob && a_solveJob->modelStamp == was) a_solveJob->modelStamp = now;
            if (a_kept && a_kept->modelHash == was) a_kept->modelHash = now;
        }
        a_model = model;
        a_lastChangeRead = false;
        edited();
        a_stack->setVisibility(layerVisibility(a_model));
        if (!drawnOnly) showProblems();
        showLayout();
        showOverlays();
        emit modelChanged();
        return;
    }
    a_model = model;
    a_lastChangeRead = read;
    if (read) contentRead();
    else edited();
    a_stack->setStack(a_model.stack());
    // (Read, reloaded, renamed, or set with something else: the picture's
    //  visibility follows the model's, as the view's does.)
    a_stack->setVisibility(layerVisibility(a_model));
    showProblems();
    // (A port added, moved or taken away is drawn at once, before any
    //  preparing it may bring.)
    showOverlays();
    emit modelChanged();
    // The layout file changed under it (another file, another cell): read
    // again, and what is made of it follows that read rather than this
    // edit.
    if (!read && layoutFile() != layoutBefore) refreshLayout();
    else if (!read) showLayout();
    // What the solver would be given is made of the model and the layout
    // both, so an edit of the stack, the map, the processing or the mesh
    // changes it without the layout being read again. A read just started
    // makes it when it ends.
    if (!a_job) schedulePrepare();
}

void RF25Doc::showProblems()
{
    const QStringList said = problems();
    QStringList lines;
    if (said.isEmpty()) {
        lines << tr("The model is whole: a stack, a layout with its map, and ports. Solve finds what the study asks for: "
                    "the quasi-static extraction or the full-wave solve.");
    } else {
        lines << tr("What is still missing:");
        for (const QString& s : said) lines << QStringLiteral("  • ") + s;
    }
    if (!a_layoutProblem.isEmpty()) lines << a_layoutProblem;
    if (!a_readNotes.isEmpty()) lines << tr("Read with notes: %1").arg(a_readNotes);
    // What the layout gives the solver: the processing's steps and the
    // mesh's, each saying what it did, and what the two of them cannot do.
    const QStringList did = preparedLines();
    if (a_prepareJob) {
        lines << tr("Making the shapes and the mesh…");
    } else if (!did.isEmpty()) {
        lines << tr("What the layout gives the solver:");
        for (const QString& line : did) lines << QStringLiteral("  • ") + line;
    }
    // The solve: what it found, or that it is running, or why it is not.
    // (And how long it should take yet, where that can be said.)
    const QString left = timeLeft();
    if (a_solveJob) {
        lines << (!a_solveJob->fullWave || a_solveJob->adaptive || !a_solveJob->levels.isEmpty() ? countNow().said
                  : a_solveJob->calibrating ? tr("Taking out the ports' own discontinuities: solving strips of their feeds…")
                                            : tr("Solving full-wave: %1 of %2 frequencies…")
                                                  .arg(frequenciesSolved()).arg(frequenciesToSolve()))
                     + (left.isEmpty() ? QString() : tr(" (%1)").arg(left));
    } else if (a_solveWhenPrepared) {
        lines << tr("Solving once the shapes and the mesh of the last edit are made…");
    } else if (a_fullWave && a_fullWave->ok()) {
        lines << tr("What it solves to:");
        for (const QString& line : a_fullWave->lines) lines << QStringLiteral("  • ") + line;
        for (const QString& line : fullWaveSummary()) lines << QStringLiteral("  • ") + line;
    } else if (a_extraction && a_extraction->ok()) {
        lines << tr("What it solves to:");
        for (const QString& line : a_extraction->lines) lines << QStringLiteral("  • ") + line;
        for (const QString& line : lineSummary()) lines << QStringLiteral("  • ") + line;
        for (const QString& line : inductanceSummary()) lines << QStringLiteral("  • ") + line;
    }
    // The last mesh convergence check, while the model is as it was checked.
    if (a_convergence) {
        lines << tr("Its mesh convergence:");
        for (const QString& line : a_convergence->lines) lines << QStringLiteral("  • ") + line;
        for (const QString& line : a_convergence->problems) lines << QStringLiteral("  • ") + line;
    }
    // What became of the solution kept beside the model: shown, or why not;
    // and what the last Read the Layout Again found.
    if (!a_keptSaid.isEmpty()) lines << a_keptSaid;
    if (!a_rereadSaid.isEmpty()) lines << a_rereadSaid;
    if (!a_drawingSaid.isEmpty()) lines << a_drawingSaid;
    QStringList cannot;
    if (a_processed) cannot += a_processed->problems;
    if (a_mesh) cannot += a_mesh->problems;
    if (!a_solveProblem.isEmpty()) cannot << a_solveProblem;
    // Each said once: a shape's problem is the model's and the processing's
    // both, and was listed under each heading (the review of 1213eeef).
    cannot.removeDuplicates();
    for (const QString& s : said) cannot.removeAll(s);
    if (!cannot.isEmpty()) {
        lines << tr("What stands in the way of a solve:");
        for (const QString& line : cannot) lines << QStringLiteral("  • ") + line;
    }
    // Set only when it says something else, where it was scrolled to kept:
    // a solve's count rewrote it each 400 ms, back at its top.
    const QString text = lines.join(QLatin1Char('\n'));
    if (a_problemsText->toPlainText() != text) {
        QScrollBar* bar = a_problemsText->verticalScrollBar();
        const int at = bar->value();
        a_problemsText->setPlainText(text);
        bar->setValue(std::min(at, bar->maximum()));
    }
    const Stack s = a_model.stack();
    // (conductors(): the metals and the ground - what the layer map and a
    // port may name. A via is metal too, but is named by its own metals.)
    QString tail = tr("%1 layer(s), %2 of them metals or ground; the stack is %3 high; %4")
                       .arg(s.layers.size())
                       .arg(s.conductors().size())
                       .arg(qucs_s::fem::formatQuantity(s.height(), qucs_s::fem::Dim::length()),
                            said.isEmpty() ? tr("nothing is missing") : tr("%1 thing(s) missing").arg(said.size()));
    // The unknowns, where the mesh has them: shown before a solve is ever
    // started.
    if (a_prepareJob) tail += tr("; the shapes and the mesh are being made");
    else if (a_mesh && !a_mesh->cells.isEmpty())
        // (The charges the solve has, which the log counts: a metal solved
        //  as its two faces has each cell twice. The line said its own
        //  cells "to solve the charge on" - 924 where the solve had 1848,
        //  a quarter of the matrix it filled. And its count is theirs, as
        //  the Mesh's notes give it: the mesh's own cells read 19,372 beside
        //  the notes' 22,148, a model's three metals solved as their faces
        //  - taken for a layer hidden.)
        tail += tr("; %1 cell(s), %2")
                    .arg(a_mesh->charges > 0 ? a_mesh->charges : int(a_mesh->cells.size()))
                    .arg(meshedCompressed(a_model) ? a_mesh->cost.said
                                                   : chargeCostOf(a_mesh->charges > 0 ? a_mesh->charges : int(a_mesh->cells.size()),
                                                                  !studyIsFullWave(),
                                                                  tabMeshSettings(a_model, nullptr).mostCompressedCharges()));
    if (a_solveJob && a_solveJob->fullWave && a_solveJob->calibrating)
        tail += tr("; calibrating the ports") + (left.isEmpty() ? QString() : tr(", %1 for this feed").arg(left));
    else if (a_solveJob && a_solveJob->fullWave)
        tail += tr("; solving %1 of %2 frequencies").arg(frequenciesSolved()).arg(frequenciesToSolve())
                + (left.isEmpty() ? QString() : tr(", %1").arg(left));
    else if (a_solveJob)
        tail += tr("; %1").arg(extractStepSaid(a_solveJob->step.load(), a_solveJob->stepDone.load(), a_solveJob->stepAll.load(),
                                               a_solveJob->images.load()));
    else if (a_fullWave && a_fullWave->ok())
        tail += tr("; full wave, %1 port(s) at %2 frequencies").arg(a_fullWave->portNames.size()).arg(a_fullWave->frequencies.size());
    else if (a_inductance && a_inductance->ok()) tail += tr("; the loop is %1 nH").arg(a_inductance->l * 1e9, 0, 'g', 4);
    else if (a_extraction && a_extraction->ok() && !a_extraction->names.isEmpty())
        tail += tr("; %1").arg(lineSummary().value(0, tr("solved")));
    // (What a drawing did, till the pointer moves on: the read and the
    // making of the shapes that follow it said no more of it.)
    a_status->setText(a_drawnSaid.isEmpty() ? tail : a_drawnSaid);
}

// ------------------------------------------------------------------ The layout

QString RF25Doc::layoutFile() const
{
    const QString named = textOf(a_model.layout(), QStringLiteral("file")).trimmed();
    if (named.isEmpty()) return {};
    const QFileInfo info(named);
    if (info.isAbsolute()) return info.absoluteFilePath();
    // Beside the model (the property says so); beside nothing while it has
    // no file of its own, where the workspace is what a relative name is
    // read against.
    const QDir dir = a_DocName.isEmpty() ? QDir(QucsSettings.QucsWorkDir) : QFileInfo(a_DocName).absoluteDir();
    return QDir::cleanPath(dir.absoluteFilePath(named));
}

void RF25Doc::refreshLayout()
{
    if (a_job) {
        a_job->cancelled = true;
        a_job.reset();
    }
    // The shapes and the mesh were made of the layout as it was: a run
    // going on is let go here, and they are made again from what this
    // read leaves.
    a_prepareJob.reset();
    a_prepareAgain = false;
    const QString path = layoutFile();
    a_layoutProblem.clear();
    a_layoutMissing = !path.isEmpty() && !QFileInfo::exists(path);
    // Nothing named, or nothing that can be read: what is shown says so,
    // and nothing is read.
    const auto nothing = [this](const QString& why) {
        a_layout.reset();
        a_layoutRead.clear();
        a_layoutProblem = why;
        prepare();   // (nothing read: it clears the shapes and the mesh)
        showLayout();
        showProblems();
        emit stateChanged();
    };
    if (path.isEmpty()) return nothing(QString());
    if (!QFileInfo::exists(path)) {
        // (The name as the Layout gives it, and where a relative one was
        //  looked for: beside the model, which a copy elsewhere moves.)
        const QString named = textOf(a_model.layout(), QStringLiteral("file")).trimmed();
        return nothing(QFileInfo(named).isAbsolute()
                           ? tr("The layout file %1 is not there.").arg(QDir::toNativeSeparators(path))
                           : tr("The layout file %1 is not there: the Layout names \"%2\", read beside the model, in %3.")
                                 .arg(QDir::toNativeSeparators(path), named,
                                      QDir::toNativeSeparators(QFileInfo(path).absolutePath())));
    }
    if (!qucs_s::layout::isLayoutFile(path))
        return nothing(tr("%1 is not a GDSII or OASIS layout.").arg(QFileInfo(path).fileName()));
    auto job = std::make_shared<Job>();
    job->path = path;
    a_job = job;
    QThread* thread = QThread::create([job] {
        job->result = qucs_s::layout::read(job->path, &job->error, &job->cancelled, &job->progress);
        // (Hashed as it is read: readAll() of a GB layout was a second copy
        //  of it in memory - the review of 6dce480e. The same SHA-1 as
        //  stampOf().)
        QFile bytes(job->path);
        QCryptographicHash hash(QCryptographicHash::Sha1);
        if (job->result && bytes.open(QIODevice::ReadOnly) && hash.addData(&bytes)) job->stamp = hash.result();
    });
    // (A main thread's stack is 8 MB and a thread's 512 kB on macOS, where
    // a layout's hierarchy is walked by recursion: layoutdoc.cpp's note.)
    thread->setStackSize(8u << 20);
    connect(thread, &QThread::finished, this, [this, job] {
        if (job == a_job) readingDone();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
    showLayout();
    emit stateChanged();
}

void RF25Doc::rereadLayout()
{
    // (What was read before, to say what this read found.)
    a_rereadAsked = true;
    a_rereadShapes = a_layout ? a_layout->shapeCount : 0;
    a_rereadStamp = a_readStamp;
    refreshLayout();
}

void RF25Doc::readingDone()
{
    const std::shared_ptr<Job> job = a_job;
    a_job.reset();
    if (!job->result) {
        a_layout.reset();
        a_layoutRead.clear();
        a_layoutProblem = job->error.isEmpty() ? tr("%1 could not be read.").arg(QFileInfo(job->path).fileName()) : job->error;
    } else {
        a_layout = job->result;
        a_layoutRead = job->path;
        a_layoutProblem.clear();
    }
    // (Its stamp with it, before anything asks for layoutStamp(); what V3's
    //  Read the Layout Again compares was taken when it was asked.)
    a_readStamp = job->result ? job->stamp : QByteArray();
    a_rulersKept = a_rulersDropped = 0;
    showLayout();
    // Read the Layout Again: what it found, said (no
    // word, so that a user could not tell it did anything).
    if (a_rereadAsked) {
        a_rereadAsked = false;
        if (!a_layout) {
            a_rereadSaid = tr("Read again: %1").arg(a_layoutProblem);
        } else {
            const bool same = !a_rereadStamp.isEmpty() && a_rereadStamp == job->stamp;
            a_rereadSaid = same ? tr("Read again: %1, as it was - %n shape(s).", nullptr, int(a_layout->shapeCount)).arg(QFileInfo(job->path).fileName())
                                : tr("Read again: %1 changed - %2 shape(s), where there were %3.")
                                      .arg(QFileInfo(job->path).fileName())
                                      .arg(QLocale().toString(qlonglong(a_layout->shapeCount)))
                                      .arg(QLocale().toString(qlonglong(a_rereadShapes)));
            if (a_rulersKept + a_rulersDropped > 0)
                a_rereadSaid += QLatin1Char(' ')
                                + (a_rulersDropped > 0 ? tr("%1 ruler(s) kept; %2 dropped, an end of each no longer on the corner or edge "
                                                            "it was snapped to.")
                                                             .arg(a_rulersKept)
                                                             .arg(a_rulersDropped)
                                                       : tr("Its %n ruler(s) kept.", nullptr, a_rulersKept));
        }
        if (a_status != nullptr) a_status->setText(a_rereadSaid);
        showProblems();
    }
    showProblems();
    emit stateChanged();
    // What the solver would be given, of the layout as it has just been
    // read. It is the work that follows a read, and it waits for none of
    // the 300 ms a burst of edits is given.
    prepare();
}

std::atomic_bool& RF25Doc::preparingHeld()
{
    static std::atomic_bool held{false};
    return held;
}

RF25Doc::Held::Held(RF25Doc* doc) : a_doc(doc)
{
    if (a_doc) ++a_doc->a_waiting;
}

RF25Doc::Held::~Held()
{
    if (a_doc && --a_doc->a_waiting == 0 && a_doc->a_closed) a_doc->deleteLater();
}

void RF25Doc::closeWhenFree()
{
    // (Its read, its mesh and its solve let go - each ends on its own
    //  copies, as at its deletion -, none started after; deleted as the last
    //  hold is let go.)
    a_closed = true;
    if (a_job) a_job->cancelled = true;
    a_prepareSoon->stop();
    a_prepareAgain = false;
    letSolveGo();
    if (a_waiting == 0) deleteLater();
}

void RF25Doc::waitWhile(const std::function<bool()>& going, int ms)
{
    // (Woken at once when the model says its state moved, else each 20 ms:
    //  misc::waitWhile. The waits once called processEvents in a loop of
    //  their own, which never slept: 4.9 s of the GUI thread's 5 while a
    //  solve was waited for, on macOS, and a Save panel opened meanwhile
    //  never reached the screen.)
    misc::waitWhile(going, ms, [this](QObject* context, const std::function<void()>& look) {
        for (auto signal : {&RF25Doc::stateChanged, &RF25Doc::preparedChanged, &RF25Doc::solvedChanged})
            connect(this, signal, context, look, Qt::QueuedConnection);
    });
}

bool RF25Doc::waitForLayout(int ms)
{
    const Held held(this);
    waitWhile([this] { return a_job && !a_closed; }, ms);
    return !a_job && !a_closed;
}

QVector<LayerStyle> RF25Doc::stylesFor(const Layout& layout) const
{
    // Which layer of the file goes to which layer of the stack: the map's
    // rows, "layer datatype stack-layer".
    QHash<QString, QString> mapped;   // "layer/datatype" to the stack layer's name
    if (const Node* map = a_model.layout().child(QStringLiteral("rf_layer_map")))
        for (const QJsonValue& row : map->props.value(QLatin1String("rows")).toArray()) {
            const QJsonArray cells = row.toArray();
            if (cells.size() < 3) continue;
            const QString to = tableCell(cells.at(2)).trimmed();
            if (to.isEmpty()) continue;
            const QString key = QStringLiteral("%1/%2").arg(tableCell(cells.at(0)).trimmed(), tableCell(cells.at(1)).trimmed());
            mapped.insert(key, to);
        }
    const Stack stack = a_model.stack();
    const QHash<QString, QString> hidden = layerVisibility(a_model);
    QVector<LayerStyle> styles;
    styles.reserve(layout.layers.size());
    for (int i = 0; i < layout.layers.size(); ++i) {
        const qucs_s::layout::LayerKey key = layout.layers.at(i).key;
        const QString to = mapped.value(key.text());
        int at = -1;
        for (int j = 0; j < stack.layers.size(); ++j)
            if (!to.isEmpty() && (stack.layers.at(j).name == to || stack.layers.at(j).tag == to)) at = j;
        LayerStyle style;
        if (at >= 0) {
            const QColor colour = layerColor(at);
            style.frame = colour.darker(140);
            style.fill = colour;
            style.pattern = stack.layers.at(at).isConductor() ? Qt::SolidPattern : Qt::Dense4Pattern;
            style.name = tr("%1 (%2)").arg(key.text(), stack.layers.at(at).name);
            // Its layer of the stack hidden, or its outlines alone.
            const QString shown = hidden.value(stack.layers.at(at).name);
            if (shown == QLatin1String("hidden")) style.visible = false;
            else if (shown == QLatin1String("frame")) style.pattern = Qt::NoBrush;
            // A conductor's shapes give way to the processed ones while
            // those are drawn: the processed shapes alone, not both, one
            // over the other. Not drawn, but read still - a stroke over
            // them names their layer, and the drawing snaps to their corners,
            // which are the file's.
            if (a_processedInPlace && stack.layers.at(at).isConductor()) style.drawn = false;
        } else {
            // Not sent to the stack: drawn hollow and grey, so that what is
            // left out of the solve is plain to see.
            style.frame = QColor(130, 135, 145);
            style.fill = QColor(130, 135, 145);
            style.pattern = Qt::NoBrush;
            style.name = tr("%1 (not mapped)").arg(key.text());
        }
        styles.append(style);
    }
    return styles;
}

void RF25Doc::showLayout()
{
    const QString named = textOf(a_model.layout(), QStringLiteral("file")).trimmed();
    if (a_job) {
        a_layoutLabel->setText(tr("Reading %1 (%2)…")
                                   .arg(QFileInfo(a_job->path).fileName(),
                                        QLocale().formattedDataSize(QFileInfo(a_job->path).size())));
    } else if (!a_layoutProblem.isEmpty()) {
        a_layoutLabel->setText(a_layoutProblem);
    } else if (named.isEmpty() && a_layout && a_layout == ownShapesLayout()) {
        a_layoutLabel->setText(tr("No layout file: the model's own shapes alone (Layout > Shapes)."));
    } else if (named.isEmpty()) {
        a_layoutLabel->setText(tr("The layout names no file yet: its Layout node takes a GDSII or OASIS file."));
    } else if (a_layout) {
        a_layoutLabel->setText(tr("%1: %2 cell(s), %3 layer(s), %4 shape(s)")
                                   .arg(QFileInfo(a_layoutRead).fileName())
                                   .arg(a_layout->cells.size())
                                   .arg(a_layout->layers.size())
                                   .arg(QLocale().toString(qlonglong(a_layout->shapeCount))));
    }
    if (!a_layout) {
        a_view->setLayout(nullptr);
        return;
    }
    const bool again = a_view->layout() == a_layout;
    const QPointF center = a_view->center();
    const double scale = a_view->scale();
    // (The rulers measure what is still there where it is shown in place: a
    //  drawing read again, another map or colour.)
    const QList<QLineF> rulers = again || a_keepView ? a_view->rulers() : QList<QLineF>();
    // The same file read again (Read the Layout Again): its rulers kept,
    // but for one an end of which was snapped to a corner or an edge that is
    // no longer there - cleared, every one went.
    const bool reread = !again && !a_keepView && a_view->layout() && a_view->layout()->file == a_layout->file
                        && a_view->cell() >= 0 && a_layout->cellIndex(a_view->layout()->cells.at(a_view->cell()).name) >= 0;
    QList<std::pair<QLineF, std::pair<bool, bool>>> held;   // (each ruler, and whether each end was snapped)
    // (An end on a shape's corner or edge: nudged off it by half the snap's
    //  reach, across or up, it snaps back. Where no shape is near, a point
    //  snaps to the database grid, which is no corner.)
    const auto onShape = [this](QPointF p) {
        const double nudge = 0.5 * 4.0 / std::max(1e-12, a_view->scale());
        for (const QPointF d : {QPointF(nudge, 0), QPointF(0, nudge)}) {
            const QPointF s = a_view->snapped(p + d);
            if (std::abs(s.x() - p.x()) + std::abs(s.y() - p.y()) <= 1e-9 * std::max(1.0, std::abs(p.x()) + std::abs(p.y()))) return true;
        }
        return false;
    };
    if (reread)
        for (const QLineF& r : a_view->rulers()) {
            if (!(r.length() > 0)) continue;
            held.append({r, {onShape(r.p1()), onShape(r.p2())}});
        }
    const QString heldCell = reread ? a_view->layout()->cells.at(a_view->cell()).name : QString();
    a_view->setLayout(a_layout);
    for (const QLineF& r : rulers) a_view->addRuler(r);
    a_view->setStyles(stylesFor(*a_layout));
    // The stack's names for the file's layers, by the layer map: a stroke's
    // reading says "V2 (12/0)" where it said "12/0".
    {
        const qucs_s::rf25::LayerMap map = qucs_s::rf25::layerMapOf(a_model);
        QHash<int, QString> names;
        for (int i = 0; i < a_layout->layers.size(); ++i) {
            const QString to = map.toLayer.value(a_layout->layers.at(i).key.text());
            if (!to.isEmpty()) names.insert(i, to);
        }
        a_view->setLayerNames(names);
    }
    const QString cell = textOf(a_model.layout(), QStringLiteral("cell")).trimmed();
    const int at = cell.isEmpty() ? a_layout->mainCell() : a_layout->cellIndex(cell);
    a_view->setCell(at >= 0 ? at : a_layout->mainCell());
    // The same layout with another map or another colour: the view stays
    // where the user left it; a layout just read is fitted - but for one
    // read again after a drawing, which stays as drawn on.
    if (again || a_keepView || reread) a_view->setView(center, scale);
    else fitView();
    if (reread && !held.isEmpty()) {
        a_view->setCell(a_layout->cellIndex(heldCell));
        for (const auto& [r, ends] : std::as_const(held)) {
            if ((ends.first && !onShape(r.p1())) || (ends.second && !onShape(r.p2()))) {
                ++a_rulersDropped;
                continue;
            }
            a_view->addRuler(r);
            ++a_rulersKept;
        }
    }
    if (!again) a_keepView = false;
    updatePen();
}

void RF25Doc::updatePen()
{
    const qucs_s::markup::Drawing& d = a_view->drawing();
    a_penButton->setDrawingState(d.canUndo(), d.count(a_view->drawingPart()), int(d.strokes().size()));
}

// ------------------------------- What the solver would be given

void RF25Doc::schedulePrepare()
{
    a_prepareSoon->start();
}

void RF25Doc::prepare()
{
    a_prepareSoon->stop();
    if (a_closed) return;
    // One run at a time: a model that changed while this one went on is
    // made again when it ends, so that a burst of edits over a slow
    // layout leaves one run waiting, not one an edit.
    if (a_prepareJob) {
        a_prepareAgain = true;
        return;
    }
    a_prepareAgain = false;
    // A model of its own shapes alone names no file: they are processed over
    // an empty layout, which goes when they do.
    {
        const bool alone = layoutFile().isEmpty() && !a_job && hasOwnShapes(a_model);
        if (alone && !a_layout) {
            a_layout = ownShapesLayout();
            a_layoutRead.clear();
            a_layoutProblem.clear();
            showLayout();
        } else if (!alone && a_layout && a_layout == ownShapesLayout()) {
            a_layout.reset();
            showLayout();
        }
    }
    if (!a_layout) {
        // Nothing read: there is nothing to process, and the layout's own
        // problem says why.
        const bool had = a_processed || a_mesh;
        a_processed.reset();
        a_mesh.reset();
        if (had) {
            showOverlays();
            showProblems();
            emit preparedChanged();
        }
        // A solve waiting for this is told now - there is nothing to solve,
        // and why -, from the event loop: it waited on for ever, its button
        // "Stop".
        // (Still wanted until it has said so, so that what waits for it
        //  waits for the answer. A layout being read is not nothing: the
        //  read's end makes them again, and the solve is told then.)
        if (a_solveWhenPrepared && !a_solveJob && !a_job)
            QTimer::singleShot(0, this, [this] {
                if (!a_solveWhenPrepared || a_solveJob) return;
                a_solveWhenPrepared = false;
                if (!a_closed) solve();
            });
        return;
    }
    auto job = std::make_shared<PrepareJob>();
    job->model = a_model;
    job->layout = a_layout;
    job->called = QFileInfo(a_layoutRead).fileName();
    a_prepareJob = job;
    QThread* thread = QThread::create([job] {
        // (Held by a test, until it lets go: what waits for the shapes is
        //  seen to wait, on a layout of any size.)
        while (preparingHeld().load()) QThread::msleep(2);
        job->processed = std::make_shared<Processed>(processRead(job->model, *job->layout, job->called));
        QStringList said;
        const MeshSettings how = tabMeshSettings(job->model, &said);
        Mesh mesh = meshOf(job->processed->conductors, how, job->model.solveStack(), topFrequency(job->model));
        mesh.problems = said + mesh.problems;
        job->mesh = std::make_shared<Mesh>(std::move(mesh));
    });
    // (The hierarchy of a cell is walked by recursion, as the read does
    // it: a thread's 512 kB stack on macOS is not enough.)
    thread->setStackSize(8u << 20);
    connect(thread, &QThread::finished, this, [this, job] {
        if (job == a_prepareJob) prepareDone();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
    emit preparedChanged();
}

void RF25Doc::prepareDone()
{
    const std::shared_ptr<PrepareJob> job = a_prepareJob;
    a_prepareJob.reset();
    a_processed = job->processed;
    a_mesh = job->mesh;
    ++a_preparedRuns;
    // The shapes or the cells are not the ones that were solved on, so
    // the capacitance is of something that is no longer there. A solve
    // going on is of them too, and goes with it - and is started again on
    // these, with one that waited for them: it was asked for, and an edit
    // under it is no reason to give it up and say nothing.
    const bool wanted = a_solveJob != nullptr || a_solveWhenPrepared;
    letSolveGo();
    // An edit that changes nothing the solver is given - an export added,
    // its file named - leaves what was solved standing: the same model to
    // solve and the same layout make the same mesh.
    const bool unchanged = (a_fullWave || a_extraction) && !a_solvedModel.isEmpty() && modelStampOf(a_model, a_DocName) == a_solvedModel
                           && layoutStamp() == a_solvedLayout && a_mesh && int(a_mesh->cells.size()) == a_solvedCells;
    // (A convergence check stands while the model and its layout are those
    //  it checked: its meshes are its own.)
    if (a_convergence && (modelStampOf(a_model, a_DocName) != a_convergenceModel || layoutStamp() != a_convergenceLayout))
        a_convergence.reset();
    if (!unchanged) {
        a_extraction.reset();
        a_fullWave.reset();
        a_waveNotes.clear();
        a_inductance.reset();
        a_portsSaid.clear();
        a_solvedLength = 0;
        a_solveProblem.clear();
        a_showsKept = false;
        a_solvedModel.clear();
        a_keptFile.clear();
    }
    // The solution kept beside the model, read with it: taken once the mesh
    // it was solved on is made again - the same cells; not where a solve
    // is wanted all the same, or the shapes are still to come (no mesh, the
    // layout not read yet) or are to be made again.
    if (a_kept && !a_prepareAgain && a_mesh && !a_mesh->cells.isEmpty()) {
        const qucs_s::rf25::KeptSolution kept = *a_kept;
        a_kept.reset();
        if (wanted) {
            a_keptSaid.clear();
        } else if (modelStampOf(a_model, a_DocName) != kept.modelHash || layoutStamp() != kept.layoutHash) {
            // (Edited, or its layout written again, before the mesh came.)
            a_keptSaid = tr("The solution kept beside the model is of another version of it: it is to be solved again.");
        } else if (int(a_mesh->cells.size()) != kept.cells) {
            a_keptSaid = tr("The solution kept beside the model was solved on a mesh of %1 cell(s), and its mesh is made of %2 "
                            "now: it is to be solved again.")
                             .arg(kept.cells)
                             .arg(a_mesh->cells.size());
        } else {
            a_fullWave = kept.fullWave;
            a_waveNotes = kept.waveNotes;
            a_extraction = kept.extraction;
            a_inductance = kept.inductance;
            a_portsSaid = kept.portsSaid;
            a_solvedLength = kept.solvedLength;
            a_solvedModel = kept.modelHash;
            a_solvedLayout = kept.layoutHash;
            a_solvedCells = kept.cells;
            a_solvedBy = kept.solvedBy;
            a_solvedAt = kept.solvedAt;
            a_showsKept = true;
            a_keptFile = solutionPathOf(a_DocName);
            a_keptSaid = tr("The solution kept beside the model is shown: solved by Qucs-S %1 on %2 UTC. Solve to solve it again.")
                             .arg(kept.solvedBy, kept.solvedAt.toUTC().toString(QStringLiteral("yyyy-MM-dd hh:mm")));
            if (a_fullWave && a_fullWave->ok()) {
                if (a_currentsPort >= a_fullWave->portNames.size()) a_currentsPort = 0;
                if (a_currentsFrequency >= a_fullWave->frequencies.size()) a_currentsFrequency = -1;
            }
        }
    }
    showOverlays();
    showProblems();
    emit preparedChanged();
    if (a_showsKept) emit solvedChanged();
    // It changed while that run went on: again, on what it is now - and a
    // solve wanted waits for that one.
    if (a_prepareAgain) {
        a_solveWhenPrepared = wanted;
        prepare();
    } else if (wanted) {
        solveWith(a_solveRequest);
    }
    showProgress();
}

bool RF25Doc::waitForPrepared(int ms)
{
    const Held held(this);
    // A run waiting its 300 ms is started at once: a test and a tool ask
    // for what the model says now, not for what it said 300 ms ago.
    if (a_prepareSoon->isActive()) prepare();
    waitWhile([this] { return (a_prepareJob || a_prepareAgain) && !a_closed; }, ms);
    return !a_prepareJob && !a_closed;
}

QStringList RF25Doc::preparedLines() const
{
    QStringList lines;
    if (a_processed) lines += a_processed->report.lines;
    if (a_mesh) lines += a_mesh->lines;
    return lines;
}

void RF25Doc::setProcessedShown(bool shown)
{
    if (a_showProcessed == shown) return;
    a_showProcessed = shown;
    if (a_showProcessedButton != nullptr && a_showProcessedButton->isChecked() != shown)
        a_showProcessedButton->setChecked(shown);
    QucsSettingsFile().setValue(QLatin1String(kShowProcessedKey), shown);
    showOverlays();
}

void RF25Doc::setMeshShown(bool shown)
{
    if (a_showMesh == shown) return;
    a_showMesh = shown;
    if (a_showMeshButton != nullptr && a_showMeshButton->isChecked() != shown)
        a_showMeshButton->setChecked(shown);
    QucsSettingsFile().setValue(QLatin1String(kShowMeshKey), shown);
    showOverlays();
}

void RF25Doc::setPortsShown(bool shown)
{
    if (a_showPorts == shown) return;
    a_showPorts = shown;
    if (a_showPortsButton != nullptr && a_showPortsButton->isChecked() != shown) a_showPortsButton->setChecked(shown);
    QucsSettingsFile().setValue(QLatin1String(kShowPortsKey), shown);
    showOverlays();
}

void RF25Doc::setPlacing(Placing placing)
{
    if (placing != Placing::None && a_drawTool != DrawTool::None) dropDrawTool();
    a_placing = placing;
    // The two tools, one at a time; the view picking for the one in hand.
    if (a_edgePortButton != nullptr) {
        const QSignalBlocker quiet(a_edgePortButton);
        a_edgePortButton->setChecked(placing == Placing::EdgePort);
    }
    if (a_internalPortButton != nullptr) {
        const QSignalBlocker quiet(a_internalPortButton);
        a_internalPortButton->setChecked(placing == Placing::InternalPort);
    }
    a_view->setMode(placing == Placing::EdgePort       ? LayoutView::Mode::PickPoint
                    : placing == Placing::InternalPort ? LayoutView::Mode::PickBox
                                                       : LayoutView::Mode::Select);
    if (placing == Placing::EdgePort)
        a_status->setText(tr("Click on an edge of a metal's shape to put an edge port on it; Escape to stop."));
    else if (placing == Placing::InternalPort)
        a_status->setText(tr("Drag a rectangle over a metal for an internal port driving its cells in it, or click for "
                             "the one cell under the point; Escape to stop."));
}

QString RF25Doc::placeEdgePortAt(QPointF at, double reach, QString* why)
{
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return QString();
    };
    if (!a_processed) return fail(tr("The layout has not been processed: there are no shapes to put a port on."));
    // The metals' shapes alone: a port is on a metal, not a via.
    const Stack stack = a_model.stack();
    QList<Conductor> metals;
    for (const Conductor& c : a_processed->conductors) {
        const Layer* layer = stack.named(c.layer);
        if (layer != nullptr && layer->kind == Layer::Metal) metals << c;
    }
    QLineF edge;
    QPointF outward;
    QString metal;
    if (!faceEdge(metals, at, QString(), QPointF(), &edge, &outward, &metal))
        return fail(tr("There is no shape of a metal to put an edge port on."));
    if (!(reach > 0)) reach = 10 / std::max(LayoutView::MinScale, a_view->scale());
    const QPointF d = edge.p2() - edge.p1();
    const double t = std::clamp(QPointF::dotProduct(at - edge.p1(), d) / std::max(1e-300, QPointF::dotProduct(d, d)), 0.0, 1.0);
    const QPointF onEdge = edge.p1() + t * d;
    if (std::hypot(at.x() - onEdge.x(), at.y() - onEdge.y()) > reach)
        return fail(tr("No edge of a metal's shape is near enough to put an edge port on: click on the edge itself."));
    // One port to an edge: the solve refuses two on one face.
    QString problem;
    for (const FullWavePort& p : portsOf(a_model, &problem)) {
        if (p.internal) continue;
        QLineF theirs;
        if (faceEdge(metals, p.at, p.metal, p.facing, &theirs) && theirs == edge)
            return fail(tr("%1 drives that edge already.").arg(p.name));
    }
    // At its middle, facing out of it the way of the axis it is along.
    const QPointF middle = edge.center();
    QString facing = QStringLiteral("auto");
    if (std::abs(outward.x()) > 0.999) facing = outward.x() > 0 ? QStringLiteral("+x") : QStringLiteral("-x");
    else if (std::abs(outward.y()) > 0.999) facing = outward.y() > 0 ? QStringLiteral("+y") : QStringLiteral("-y");
    Model m = a_model;
    Node port = m.make(QStringLiteral("rf_edge_port"));
    port.props.insert(QStringLiteral("conductor"), metal);
    port.props.insert(QStringLiteral("x"), QStringLiteral("%1[um]").arg(middle.x(), 0, 'g', 9));
    port.props.insert(QStringLiteral("y"), QStringLiteral("%1[um]").arg(middle.y(), 0, 'g', 9));
    port.props.insert(QStringLiteral("facing"), facing);
    const QString tag = port.tag;
    const QString label = port.label;
    QString error;
    if (m.add(QStringLiteral("ports"), port, -1, &error) == nullptr) return fail(error);
    if (!setModel(m, tr("an edge port"))) return fail(tr("The port could not be added."));
    a_lastPlaced = tag;
    focusNode(tag);
    a_status->setText(tr("%1 put on the edge of %2 from %3, %4 to %5, %6 µm, facing %7.")
                          .arg(label, metal)
                          .arg(edge.p1().x(), 0, 'g', 6)
                          .arg(edge.p1().y(), 0, 'g', 6)
                          .arg(edge.p2().x(), 0, 'g', 6)
                          .arg(edge.p2().y(), 0, 'g', 6)
                          .arg(facing));
    return tag;
}

QString RF25Doc::metalUnder(const QRectF& box) const
{
    // The topmost metal with a shape under it: under the point, or one that
    // the rectangle overlaps.
    if (!a_processed) return {};
    const Stack stack = a_model.stack();
    const QRectF r = box.normalized();
    const bool point = !(r.width() > 0 && r.height() > 0);
    QString metal;
    double highest = -1;
    for (const Conductor& c : a_processed->conductors) {
        const Layer* layer = stack.named(c.layer);
        if (layer == nullptr || layer->kind != Layer::Metal) continue;
        const bool under = point ? c.outline.containsPoint(r.center(), Qt::OddEvenFill)
                                 : !c.outline.intersected(QPolygonF(r)).isEmpty();
        if (!under) continue;
        const double z = metalHeight(stack, c.layer);
        if (z > highest) {
            highest = z;
            metal = c.layer;
        }
    }
    return metal;
}

QString RF25Doc::placeTerminal(const QRectF& box, QString* why)
{
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return QString();
    };
    if (!a_processed) return fail(tr("The layout has not been processed: there are no shapes to put a terminal on."));
    // Among the returns of the port drawn last - an internal port's, as the
    // tool's own drag drew it.
    const Node* port = a_lastPlaced.isEmpty() ? nullptr : a_model.find(a_lastPlaced);
    if (port == nullptr || (port->type != QLatin1String("rf_internal_port") && port->type != QLatin1String("rf_edge_port")))
        return fail(tr("A Shift-drag puts a return of the port drawn last, and there is none: drag the port's own rectangle "
                       "first, then Shift-drag its returns."));
    const QRectF r = box.normalized();
    const bool point = !(r.width() > 0 && r.height() > 0);
    const QString metal = metalUnder(r);
    if (metal.isEmpty()) return fail(tr("No shape of a metal is under it to put a terminal on."));
    Model m = a_model;
    Node terminal = m.make(QStringLiteral("rf_terminal"));
    terminal.props.insert(QStringLiteral("metal"), metal);
    terminal.props.insert(QStringLiteral("x"), QStringLiteral("%1[um]").arg(r.center().x(), 0, 'g', 9));
    terminal.props.insert(QStringLiteral("y"), QStringLiteral("%1[um]").arg(r.center().y(), 0, 'g', 9));
    if (!point) {
        terminal.props.insert(QStringLiteral("width"), QStringLiteral("%1[um]").arg(r.width(), 0, 'g', 9));
        terminal.props.insert(QStringLiteral("height"), QStringLiteral("%1[um]").arg(r.height(), 0, 'g', 9));
    }
    const QString tag = terminal.tag, name = terminal.label, owner = portName(*port);
    QString error;
    if (m.add(QStringLiteral("ports"), terminal, -1, &error) == nullptr) return fail(error);
    // The port returns through the terminals it names, this one among them
    // - one edit, undone together.
    Node* named = m.find(a_lastPlaced);
    const bool before = textOf(*named, QStringLiteral("return")) == QLatin1String("terminals");
    QStringList returns = before ? namesOf(*named, QStringLiteral("returns")) : QStringList();
    returns << name;
    named->props.insert(QStringLiteral("return"), QStringLiteral("terminals"));
    named->props.insert(QStringLiteral("returns"), QJsonArray::fromStringList(returns));
    if (!setModel(m, tr("a return terminal"))) return fail(tr("The terminal could not be added."));
    a_status->setText(point ? tr("%1 put on %2 at %3, %4 µm, the one cell under the point: %5 returns through %6.")
                                  .arg(name, metal)
                                  .arg(r.center().x(), 0, 'g', 6)
                                  .arg(r.center().y(), 0, 'g', 6)
                                  .arg(owner, returns.join(QStringLiteral(", ")))
                            : tr("%1 put on %2 over %3 by %4 µm at %5, %6 µm: %7 returns through %8.")
                                  .arg(name, metal)
                                  .arg(r.width(), 0, 'g', 6)
                                  .arg(r.height(), 0, 'g', 6)
                                  .arg(r.center().x(), 0, 'g', 6)
                                  .arg(r.center().y(), 0, 'g', 6)
                                  .arg(owner, returns.join(QStringLiteral(", "))));
    return tag;
}

QString RF25Doc::placeInternalPort(const QRectF& box, QString* why)
{
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return QString();
    };
    if (!a_processed) return fail(tr("The layout has not been processed: there are no shapes to put a port on."));
    const QRectF r = box.normalized();
    const bool point = !(r.width() > 0 && r.height() > 0);
    const QString metal = metalUnder(r);
    if (metal.isEmpty()) return fail(tr("No shape of a metal is under it to put an internal port on."));
    Model m = a_model;
    Node port = m.make(QStringLiteral("rf_internal_port"));
    port.props.insert(QStringLiteral("to"), metal);
    port.props.insert(QStringLiteral("from"), QStringLiteral("ground"));
    port.props.insert(QStringLiteral("x"), QStringLiteral("%1[um]").arg(r.center().x(), 0, 'g', 9));
    port.props.insert(QStringLiteral("y"), QStringLiteral("%1[um]").arg(r.center().y(), 0, 'g', 9));
    if (!point) {
        port.props.insert(QStringLiteral("width"), QStringLiteral("%1[um]").arg(r.width(), 0, 'g', 9));
        port.props.insert(QStringLiteral("height"), QStringLiteral("%1[um]").arg(r.height(), 0, 'g', 9));
    }
    const QString tag = port.tag;
    const QString label = port.label;
    QString error;
    if (m.add(QStringLiteral("ports"), port, -1, &error) == nullptr) return fail(error);
    if (!setModel(m, tr("an internal port"))) return fail(tr("The port could not be added."));
    a_lastPlaced = tag;
    focusNode(tag);
    a_status->setText(point ? tr("%1 put on %2 at %3, %4 µm, from the ground: the one cell under the point.")
                                  .arg(label, metal)
                                  .arg(r.center().x(), 0, 'g', 6)
                                  .arg(r.center().y(), 0, 'g', 6)
                            : tr("%1 put on %2 over %3 by %4 µm at %5, %6 µm, from the ground: its cells in the "
                                 "rectangle driven together.")
                                  .arg(label, metal)
                                  .arg(r.width(), 0, 'g', 6)
                                  .arg(r.height(), 0, 'g', 6)
                                  .arg(r.center().x(), 0, 'g', 6)
                                  .arg(r.center().y(), 0, 'g', 6));
    return tag;
}

void RF25Doc::setCurrentsShown(bool shown)
{
    if (a_showCurrents == shown) return;
    a_showCurrents = shown;
    if (a_showCurrentsButton != nullptr && a_showCurrentsButton->isChecked() != shown)
        a_showCurrentsButton->setChecked(shown);
    QucsSettingsFile().setValue(QLatin1String(kShowCurrentsKey), shown);
    showOverlays();
    emit solvedChanged();
}

void RF25Doc::setCurrentsOf(int port, int frequency)
{
    if (port == a_currentsPort && frequency == a_currentsFrequency) return;
    a_currentsPort = std::max(0, port);
    a_currentsFrequency = frequency;
    showOverlays();
    emit solvedChanged();
}

namespace {

// Whether \a a and \a b draw the same: their shapes, colours, widths and
// names (their labels by their texts).
bool sameOverlays(const QList<LayoutView::Overlay>& a, const QList<LayoutView::Overlay>& b)
{
    if (a.size() != b.size()) return false;
    for (int i = 0; i < a.size(); ++i) {
        const LayoutView::Overlay& x = a.at(i);
        const LayoutView::Overlay& y = b.at(i);
        if (x.name != y.name || x.line != y.line || x.fill != y.fill || x.width != y.width || x.shapes != y.shapes || x.labels.size() != y.labels.size()
            || x.image.cacheKey() != y.image.cacheKey() || x.imageAt != y.imageAt)
            return false;
        for (int j = 0; j < x.labels.size(); ++j)
            if (x.labels.at(j).text != y.labels.at(j).text || x.labels.at(j).at != y.labels.at(j).at || x.labels.at(j).towards != y.labels.at(j).towards)
                return false;
    }
    return true;
}

} // namespace

void RF25Doc::showOverlays()
{
    QList<LayoutView::Overlay> overlays;
    const Stack stack = a_model.stack();
    // (The colour a layer's shapes are drawn in, as the stack and the
    // layout viewer have it: a conductor and its cells are the same
    // colour in every tab.)
    const auto colourOf = [&stack](const QString& layer) {
        for (int i = 0; i < stack.layers.size(); ++i)
            if (stack.layers.at(i).name == layer || stack.layers.at(i).tag == layer) return RF25Doc::layerColor(i);
        return QColor(130, 135, 145);
    };
    // What is hidden of the stack (its Visibility): a hidden layer's shapes,
    // cells and currents not drawn; a framed one's outlines alone.
    const QHash<QString, QString> shown = layerVisibility(a_model);
    const auto hiddenLayer = [&shown](const QString& layer) { return shown.value(layer) == QLatin1String("hidden"); };
    const auto framedLayer = [&shown](const QString& layer) { return shown.value(layer) == QLatin1String("frame"); };
    // Where a layer is in the stack (-1: not in it), and whether it is a
    // conductor's - one the processing turns into its shapes.
    const auto stackIndexOf = [&stack](const QString& layer) {
        for (int i = 0; i < stack.layers.size(); ++i)
            if (stack.layers.at(i).name == layer || stack.layers.at(i).tag == layer) return i;
        return -1;
    };
    const auto conductorLayer = [&](const QString& layer) {
        const int i = stackIndexOf(layer);
        return i >= 0 && stack.layers.at(i).isConductor();
    };
    // The processed shapes drawn in place of the conductors' own: the
    // layout's conductor layers not drawn while they are (but read), so
    // that what is seen is what the processing made of them, not that over
    // the shapes it came from. Processing that made none - its stack in
    // error, say - leaves the layout's in sight. (Its styles set again only
    // when that changes: they redraw the whole layout.)
    const bool inPlace = a_showProcessed && a_processed != nullptr && !a_processed->conductors.isEmpty();
    if (inPlace != a_processedInPlace) {
        a_processedInPlace = inPlace;
        if (a_layout && a_view->layout() == a_layout) a_view->setStyles(stylesFor(*a_layout));
    }
    // The processed shapes beneath the layout's picture, in the place of
    // the conductors they are made of (LayoutView underlays): so whatever of
    // the layout is still drawn - the layers left out of the solve, a
    // dielectric's, its texts and its cells' frames - and the selection, the
    // Dimensions, the cells and the ports come over them; drawn over the
    // picture, their fill hid all of it where it lay on a conductor. The
    // model's own shapes not among them - all of them while the processed
    // shapes are off - over the picture, before the other overlays: beneath
    // it, any shape of the layout's on any layer drawn hid them (the review
    // of 9716cf5b). Each layer's from the bottom of the stack up, filled in
    // its colour as the canvas draws the layout's shapes (made to stand out
    // from it when the view adapts its colours - so turning the processed
    // shapes on changes no shape's colour), hollow where the layer is
    // framed, and outlined in that colour told against the canvas, not a
    // tint of it - a tint of a fill is no line at all. (The own shapes'
    // fill let through where RF 2.5D > Settings… draws them see-through:
    // solid, they hide what of the layout lies under them.)
    // (Filled whole, each keyhole as it is, and outlined loop by loop - its
    //  outline and its holes -, not along the keyhole's slit: a ring showed
    //  a line across itself, as if cut - the reviews of 27cc932c and
    //  747a2cfd.)
    const auto shownColourOf = [&](const QString& layer) {
        LayerStyle style;
        style.fill = colourOf(layer);
        return a_view->shownStyle(style).fill;
    };
    using ByStack = QList<std::pair<int, QList<LayoutView::Overlay>>>;   // (each layer's, by its place in the stack)
    ByStack under, over;
    const auto layerOf = [&](ByStack& into, const QString& layer, const QList<QPolygonF>& shapes, const QString& name, double width,
                             bool seeThrough) {
        const QColor colour = shownColourOf(layer);
        QList<LayoutView::Overlay> drawn;
        if (!framedLayer(layer)) {
            LayoutView::Overlay fill;
            fill.shapes = shapes;
            fill.fill = colour;
            if (seeThrough) fill.fill.setAlpha(kOwnSeeThroughAlpha);
            fill.name = name;
            drawn << fill;
        }
        LayoutView::Overlay edges;
        for (const QPolygonF& shape : shapes) edges.shapes += loopsOf(shape);
        edges.line = outlineColor(colour);
        edges.width = width;
        edges.name = name;
        drawn << edges;
        into.append({stackIndexOf(layer), drawn});
    };
    if (inPlace) {
        QMap<QString, QList<QPolygonF>> byLayer;
        for (const Conductor& k : a_processed->conductors)
            if (!hiddenLayer(k.layer)) byLayer[k.layer] << k.outline;
        for (auto it = byLayer.constBegin(); it != byLayer.constEnd(); ++it) layerOf(under, it.key(), it.value(), tr("%1, processed").arg(it.key()), 2.0, false);
    }
    // The model's own shapes: a conductor's are among those processed, and
    // give way to them as the layout's do.
    a_ownShapes = ownShapesOf(a_model);
    {
        QMap<QString, QList<QPolygonF>> byLayer;
        // (And the ruler and the drawing snap to them, each loop of its own -
        //  their outlines and holes, not a keyhole's slit: they are no shape
        //  of the layout, whose cell for a model of them alone is empty -
        //  drawn or not.)
        QList<QPolygonF> snapTo;
        for (const OwnShape& s : std::as_const(a_ownShapes))
            if (!hiddenLayer(s.layer)) {
                snapTo += loopsOf(s.outline);
                if (!(inPlace && conductorLayer(s.layer))) byLayer[s.layer] << s.outline;
            }
        a_view->setSnapShapes(snapTo);
        for (auto it = byLayer.constBegin(); it != byLayer.constEnd(); ++it)
            layerOf(over, it.key(), it.value(), tr("%1, the model's own shapes").arg(it.key()), 1.0, a_ownSeeThrough);
    }
    const auto byStack = [](ByStack& layers) {
        std::stable_sort(layers.begin(), layers.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        QList<LayoutView::Overlay> all;
        for (const auto& layer : std::as_const(layers)) all += layer.second;
        return all;
    };
    const QList<LayoutView::Overlay> underlays = byStack(under);
    overlays += byStack(over);
    // (Set again only when they change: they draw the layout's picture
    //  again, and this runs at every step of a drag that draws.)
    if (!sameOverlays(underlays, a_view->underlays())) a_view->setUnderlays(underlays);
    // The Dimensions: each box, an arrow the way it moves, its By by it.
    for (const Dimension& d : dimensionsOf(a_model)) {
        LayoutView::Overlay overlay;
        QPolygonF ring(d.box);
        ring.removeLast();
        overlay.shapes << ring;
        overlay.line = QColor(230, 120, 0);
        overlay.width = 1.5;
        overlay.name = tr("%1, moving %2's corners in it").arg(d.name, d.layer);
        const QPointF way = d.move.isNull() ? QPointF(1, 0) : d.move;
        overlay.labels << LayoutView::Overlay::Label{d.box.center(), tr("%1: %2").arg(d.name, d.offset), way};
        overlays << overlay;
    }
    if (a_showMesh && a_mesh) {
        // The cells are geometry, not metal: the canvas's own ink draws
        // them, which is told from every layer's colour and from the
        // background in either theme. Thin, and let through a little, so
        // that a fine mesh does not black out the shape it divides.
        QColor ink = a_view->colors().ink;
        ink.setAlpha(190);
        QMap<QString, QList<QPolygonF>> byLayer;
        for (const MeshCell& c : a_mesh->cells)
            if (!hiddenLayer(c.layer)) byLayer[c.layer] << c.outline;
        for (auto it = byLayer.constBegin(); it != byLayer.constEnd(); ++it) {
            LayoutView::Overlay overlay;
            overlay.shapes = it.value();
            overlay.line = ink;
            overlay.width = 1.0;
            overlay.name = tr("%1, the cells").arg(it.key());
            overlays << overlay;
        }
    }
    // A full-wave solve's surface current density, as Results > Current
    // density says: each cell filled by how much of the largest it carries,
    // or sampled within the cells and smoothed (currentPicture()) - in
    // decibels over some decades by default, since the current crowds at the
    // edges and the driven end and on a linear scale the rest of a line is
    // all one colour.
    LayoutView::Legend legend;
    a_currentsSaid.clear();
    if (a_showCurrents && a_fullWave && a_fullWave->ok() && a_mesh) {
        const int nf = int(a_fullWave->frequencies.size()), np = int(a_fullWave->portNames.size());
        const int asked = a_currentsFrequency < 0 || a_currentsFrequency >= nf ? nf - 1 : a_currentsFrequency;
        // (The nearest frequency whose currents were kept: a long sweep keeps
        //  them at some alone - keptCurrentsOf().)
        const int k = a_fullWave->nearestKept(asked);
        QString notKept;
        if (k >= 0 && k != asked)
            notKept = tr("The currents were not kept at %1 GHz - a long sweep keeps them at some of its frequencies "
                         "alone -: drawn at %2 GHz, the nearest kept.")
                          .arg(a_fullWave->frequencies.at(asked) / 1e9, 0, 'g', 6)
                          .arg(a_fullWave->frequencies.at(k) / 1e9, 0, 'g', 6);
        const int port = std::clamp(a_currentsPort, 0, np - 1);
        QStringList unread;
        const CurrentDrawing how = currentDrawingOf(a_model, &unread);
        // (A hidden layer's currents not drawn, nor a framed one's: its
        //  outlines alone.)
        QSet<QString> leftOutSet;
        for (const MeshCell& c : a_mesh->cells)
            if (hiddenLayer(c.layer) || framedLayer(c.layer)) leftOutSet.insert(c.layer);
        QStringList leftOut(leftOutSet.cbegin(), leftOutSet.cend());
        leftOut.sort();
        const bool dark = a_view->colors().background.lightness() < 128;
        CurrentsDrawn& drawn = a_currentsDrawn;
        if (!(drawn.wave == a_fullWave && drawn.mesh == a_mesh && drawn.k == k && drawn.port == port && drawn.how == how
              && drawn.leftOut == leftOut && drawn.dark == dark)) {
            drawn = CurrentsDrawn();
            drawn.wave = a_fullWave;
            drawn.mesh = a_mesh;
            drawn.k = k;
            drawn.port = port;
            drawn.how = how;
            drawn.leftOut = leftOut;
            drawn.dark = dark;
            // (Driven as a circuit drives it, by default: a source of the
            //  port's own reference, the other ports ended in theirs. Driven
            //  by an ampere with the others open, a line's far end is open
            //  and shows a standing wave that no circuit puts on it.)
            const QList<Complex> runs = runCurrentsOf(*a_fullWave, k, port, how.drive == CurrentDrawing::Wave);
            const QHash<int, CurrentVector> vectors = currentVectorsOf(*a_fullWave, runs);
            // (A via's current is upright: no x or y of it is drawn.)
            const bool inPlane = how.quantity == CurrentDrawing::AlongX || how.quantity == CurrentDrawing::AlongY;
            QHash<int, double> values;
            double most = 0;
            double cellsMost = 0;                          // (the cells' own, as no smoothing has them)
            double finest = INFINITY, coarsest = 0;        // µm, the cells' smaller sides
            for (auto it = vectors.cbegin(); it != vectors.cend(); ++it) {
                if (it.key() < 0 || it.key() >= a_mesh->cells.size() || leftOutSet.contains(a_mesh->cells.at(it.key()).layer)) continue;
                const bool via = a_fullWave->viaCells.contains(it.key());
                if (via && inPlane) continue;
                const double v = currentValue(*it, how.quantity, how.phase);
                values.insert(it.key(), v);
                if (via || !how.sampled()) most = std::max(most, v);
                cellsMost = std::max(cellsMost, v);
                if (!via) {
                    const QRectF r = a_mesh->cells.at(it.key()).outline.boundingRect();
                    const double side = std::min(r.width(), r.height());
                    if (side > 0) {
                        finest = std::min(finest, side);
                        coarsest = std::max(coarsest, side);
                    }
                }
            }
            CurrentPicture picture;
            if (how.sampled() || how.arrows) picture = currentPicture(*a_mesh, *a_fullWave, runs, how, leftOutSet);
            if (how.sampled()) most = std::max(most, picture.most);
            if (most > 0) {
                // (Twenty-four bands, 2.5 dB each over three decades, by
                //  default: eight looked like steps.)
                const int bands = how.bands > 0 ? how.bands : 256;
                const QList<QColor> ramp = currentRamp(bands);
                const double range = 20 * how.decades;
                const auto bandOf = [&](double v) {
                    if (!(v > 0)) return -1;
                    const double t = how.decibels ? (20 * std::log10(v / most) + range) / range : v / most;
                    return std::clamp(int(std::floor(t * bands)), 0, bands - 1);
                };
                // (The vias' cells in bands of their own, drawn over the
                //  metals' they stand on.)
                QList<LayoutView::Overlay> layer(bands), vias(bands);
                for (int b = 0; b < bands; ++b) {
                    layer[b].fill = vias[b].fill = ramp.at(b);
                    layer[b].name = tr("the current density");
                    vias[b].name = tr("the current round a via");
                }
                for (auto it = values.cbegin(); it != values.cend(); ++it) {
                    const bool via = a_fullWave->viaCells.contains(it.key());
                    if (how.sampled() && !via) continue;
                    const int b = bandOf(it.value());
                    if (b < 0) continue;
                    (via ? vias : layer)[b].shapes << a_mesh->cells.at(it.key()).outline;
                }
                // Sampled: each layer a picture of its samples, its first
                // row the highest y, as it is seen.
                if (how.sampled()) {
                    for (const CurrentRaster& r : std::as_const(picture.layers)) {
                        LayoutView::Overlay o;
                        o.name = tr("the current density");
                        o.image = currentImage(r, [&](float v) {
                            const int b = bandOf(v);
                            return b >= 0 ? ramp.at(b).rgba() : QRgb(0);
                        });
                        o.imageAt = r.box;
                        drawn.overlays << o;
                    }
                }
                for (const QList<LayoutView::Overlay>* each : {&layer, &vias})
                    for (const LayoutView::Overlay& o : *each)
                        if (!o.shapes.isEmpty()) drawn.overlays << o;
                // Its arrows, where the current is within the scale: dark
                // under light, so that they read on every colour of it.
                if (how.arrows && !picture.arrows.isEmpty()) {
                    const double floor = how.decibels ? most * std::pow(10.0, -how.decades) : most * 0.02;
                    const double length = 0.75 * picture.spacing;
                    LayoutView::Overlay under, over;
                    under.line = QColor(0, 0, 0, 200);
                    under.fill = under.line;
                    under.width = 3;
                    over.line = QColor(255, 255, 255, 230);
                    over.fill = over.line;
                    over.width = 1.3;
                    under.name = over.name = tr("the way the current goes");
                    for (const CurrentArrow& arrow : std::as_const(picture.arrows)) {
                        if (arrow.value < floor) continue;
                        const QPointF tip = arrow.at + arrow.along * (length / 2), tail = arrow.at - arrow.along * (length / 2);
                        const QPointF across(-arrow.along.y(), arrow.along.x());
                        const QPointF base = tip - arrow.along * (length * 0.28);
                        for (LayoutView::Overlay* o : {&under, &over}) {
                            o->shapes << QPolygonF{tail, base};
                            o->shapes << QPolygonF{tip, base + across * (length * 0.11), base - across * (length * 0.11)};
                        }
                    }
                    if (!over.shapes.isEmpty()) drawn.overlays << under << over;
                }
                const double f = a_fullWave->frequencies.at(k);
                const QString what = how.quantity == CurrentDrawing::Instant  ? tr("|J| at %1 degrees").arg(how.phase, 0, 'g', 4)
                                     : how.quantity == CurrentDrawing::AlongX ? tr("|Jx|")
                                     : how.quantity == CurrentDrawing::AlongY ? tr("|Jy|")
                                     : how.quantity == CurrentDrawing::Peak   ? tr("|J|'s peak")
                                                                              : tr("|J|");
                drawn.legend.title = tr("%1, %2 driven at %3 GHz, A/m").arg(what, a_fullWave->portNames.at(port)).arg(f / 1e9, 0, 'g', 4);
                drawn.legend.ramp = currentRamp();
                drawn.legend.low = how.decibels ? QString::number(most * std::pow(10.0, -how.decades), 'g', 3) : QStringLiteral("0");
                drawn.legend.high = QString::number(most, 'g', 3);
                const QString driven = how.drive == CurrentDrawing::Wave
                                           ? tr("driven by a wave of a watt from a source of its own %1 Ohm, the other ports ended in theirs")
                                                 .arg(a_fullWave->references.value(port), 0, 'g', 4)
                                           : tr("driven by an ampere, the other ports open");
                const QString scale = how.decibels ? tr("drawn from dark to bright over %1 decade(s) below that").arg(how.decades, 0, 'g', 3)
                                                   : tr("drawn from dark to bright, linearly from nought");
                // (Smoothed, its top is the smoothing's: a 3 µm Gaussian
                //  over edges crowding narrower than that brought it from
                //  1.28e4 A/m to 5.29e3, said as the current's peak.)
                const bool smoothed = how.sampled() && how.smoothing > 0 && cellsMost > most * (1 + 1e-3);
                drawn.said = tr("The surface current density (%1) at %2 GHz with %3 %4: up to %5 A/m%6, %7.")
                                 .arg(what)
                                 .arg(f / 1e9, 0, 'g', 4)
                                 .arg(a_fullWave->portNames.at(port), driven)
                                 .arg(most, 0, 'g', 3)
                                 .arg(smoothed ? tr(" smoothed (%1 A/m in its cells, unsmoothed)").arg(cellsMost, 0, 'g', 3) : QString())
                                 .arg(scale);
                if (how.sampled()) {
                    QString within = how.interpolation == CurrentDrawing::Linear
                                         ? tr("Sampled every %1 µm, each cell linear between the currents across its edges")
                                     : how.interpolation == CurrentDrawing::Smooth
                                         ? tr("Sampled every %1 µm, each cell linear between the currents across its edges and "
                                              "between it and the cells beside it, not out of the metal's edges")
                                         : tr("Sampled every %1 µm, each cell its own value");
                    within = within.arg(picture.step, 0, 'g', 3);
                    if (how.smoothing > 0)
                        within += tr(", smoothed by a Gaussian of %1 µm within the metal").arg(how.smoothing, 0, 'g', 3);
                    // (The cells drawn, from the finest to the coarsest: the
                    //  mesh's own size is its largest - "20 µm or so" of a
                    //  line whose rails' cells were 0.67 µm, 0.17 at their
                    //  edges.)
                    const bool range = std::isfinite(finest) && coarsest > 1.5 * finest;
                    drawn.said += QLatin1Char(' ') + within
                                  + (range ? tr(": no finer than the solve, whose cells here are %1 to %2 µm across.")
                                                 .arg(finest, 0, 'g', 3)
                                                 .arg(coarsest, 0, 'g', 3)
                                           : tr(": no finer than the solve, whose cells are %1 µm or so.")
                                                 .arg(std::isfinite(finest) ? coarsest : a_mesh->cellSize, 0, 'g', 3));
                }
                // (The arrows' own measure: the current at that instant, not
                //  the colour's - at a phase where it is small, none.)
                if (how.arrows)
                    drawn.said += QLatin1Char(' ')
                                  + tr("The arrows: the way the current goes at %1 degrees, where at that instant it is within "
                                       "the scale - at a phase where it is small, none, however bright its colour.")
                                        .arg(how.phase, 0, 'g', 4);
                if (!a_fullWave->viaCells.isEmpty())
                    drawn.said += QLatin1Char(' ')
                                  + (inPlane ? tr("A via's current is upright: it is not drawn as x or y.")
                                             : tr("A via is drawn by its current round its sides, per metre of them."));
                for (const QString& note : std::as_const(picture.notes)) drawn.said += QLatin1Char(' ') + note;
            }
            for (const QString& problem : std::as_const(unread)) drawn.said += QLatin1Char(' ') + problem;
            drawn.said = drawn.said.trimmed();
        }
        overlays += drawn.overlays;
        legend = drawn.legend;
        a_currentsSaid = drawn.said;
        if (!notKept.isEmpty()) a_currentsSaid = a_currentsSaid.isEmpty() ? notKept : notKept + QLatin1Char(' ') + a_currentsSaid;
    }
    // The ports, by their names, over everything: an edge port's face - the
    // whole edge it drives, as the solve finds it - and an arrow out of it,
    // a coplanar one's grounds beside it, thinner; an internal port's
    // rectangle, or a ring at its point.
    if (a_showPorts && a_processed) {
        const bool dark = a_view->colors().background.lightness() < 128;
        const QColor ink = dark ? QColor(255, 170, 70) : QColor(205, 75, 0);
        LayoutView::Overlay faces, grounds, regions;
        faces.line = grounds.line = regions.line = ink;
        faces.width = 4;
        grounds.width = 2;
        regions.width = 2;
        QColor tint = ink;
        tint.setAlpha(45);
        regions.fill = tint;
        faces.name = tr("the ports");
        grounds.name = tr("the ports' grounds beside them");
        regions.name = tr("the internal ports' rectangles");
        // (Drawn as the grounds are: what the lines return through.)
        LayoutView::Overlay returns = grounds;
        returns.name = tr("the return conductors");
        const QList<Conductor>& shapes = a_processed->conductors;
        // A coplanar port's grounds as the solve finds them.
        QList<bool> shapeReturns;
        bool coplanar = false;
        for (const Node& node : a_model.ports().children)
            coplanar = coplanar || (node.enabled && node.type == QLatin1String("rf_edge_port")
                                    && textOf(node, QStringLiteral("return")) == QLatin1String("beside"));
        if (coplanar) shapeReturns = returnShapes();
        // (Where each port and terminal is drawn, by its name: what a line
        //  from a port to its returns joins.)
        QHash<QString, QPointF> placeOf;
        for (const Node& node : a_model.ports().children) {
            if (!node.enabled) continue;
            const bool edge = node.type == QLatin1String("rf_edge_port");
            if (!edge && node.type != QLatin1String("rf_internal_port")) continue;
            const QString name = node.label.isEmpty() ? node.tag : node.label;
            bool okX = true, okY = true;
            const double x = numberOf(node, QStringLiteral("x"), a_model, 0, &okX);
            const double y = numberOf(node, QStringLiteral("y"), a_model, 0, &okY);
            if (!okX || !okY) continue;
            const QPointF at = QPointF(x, y) / 1e-6;
            if (edge) {
                const QPointF way = facingOf(textOf(node, QStringLiteral("facing")));
                QLineF face;
                QPointF outward;
                QString layer;
                if (faceEdge(shapes, at, textOf(node, QStringLiteral("conductor")).trimmed(), way, &face, &outward, &layer)) {
                    faces.shapes << QPolygonF(QList<QPointF>{face.p1(), face.p2()});
                    faces.labels << LayoutView::Overlay::Label{face.center(), name, outward};
                    placeOf.insert(name, face.center());
                    if (textOf(node, QStringLiteral("return")) == QLatin1String("beside"))
                        for (const QLineF& g : besideEdges(shapes, face, outward, layer, shapeReturns.isEmpty() ? nullptr : &shapeReturns))
                            if (!g.isNull()) grounds.shapes << QPolygonF(QList<QPointF>{g.p1(), g.p2()});
                } else {
                    faces.labels << LayoutView::Overlay::Label{at, name, QPointF()};
                    placeOf.insert(name, at);
                }
                continue;
            }
            bool okW = true, okH = true;
            const double w = numberOf(node, QStringLiteral("width"), a_model, 0, &okW) / 1e-6;
            const double h = numberOf(node, QStringLiteral("height"), a_model, 0, &okH) / 1e-6;
            if (okW && okH && w > 0 && h > 0) regions.shapes << QPolygonF(QRectF(at - QPointF(w, h) / 2, QSizeF(w, h)));
            faces.labels << LayoutView::Overlay::Label{at, name, QPointF()};
            placeOf.insert(name, at);
        }
        // The terminals, each by its name: its rectangle's outline, its
        // face, or its name alone at the point whose cell it is; and a line
        // from each port that names its returns to each of them, thin.
        LayoutView::Overlay terminals, links;
        terminals.line = ink;
        terminals.width = 2;
        terminals.name = tr("the terminals");
        QColor faint = ink;
        faint.setAlpha(150);
        links.line = faint;
        links.width = 1;
        links.name = tr("the ports' lines to their returns");
        for (const Node& node : a_model.ports().children) {
            if (!node.enabled || node.type != QLatin1String("rf_terminal")) continue;
            bool okX = true, okY = true, okW = true, okH = true;
            const double x = numberOf(node, QStringLiteral("x"), a_model, 0, &okX);
            const double y = numberOf(node, QStringLiteral("y"), a_model, 0, &okY);
            const double w = numberOf(node, QStringLiteral("width"), a_model, 0, &okW) / 1e-6;
            const double h = numberOf(node, QStringLiteral("height"), a_model, 0, &okH) / 1e-6;
            if (!okX || !okY) continue;
            const QPointF at = QPointF(x, y) / 1e-6;
            QPointF place = at;
            const QString face = textOf(node, QStringLiteral("face"));
            if (!face.isEmpty() && face != QLatin1String("none")) {
                QLineF edge;
                if (faceEdge(shapes, at, textOf(node, QStringLiteral("metal")).trimmed(), facingOf(face), &edge)) {
                    terminals.shapes << QPolygonF(QList<QPointF>{edge.p1(), edge.p2()});
                    place = edge.center();
                }
            } else if (okW && okH && w > 0 && h > 0) {
                terminals.shapes << QPolygonF(QRectF(at - QPointF(w, h) / 2, QSizeF(w, h)));
            }
            terminals.labels << LayoutView::Overlay::Label{place, portName(node), QPointF()};
            if (!placeOf.contains(portName(node))) placeOf.insert(portName(node), place);
        }
        for (const Node& node : a_model.ports().children) {
            if (!node.enabled || textOf(node, QStringLiteral("return")) != QLatin1String("terminals")) continue;
            if (node.type != QLatin1String("rf_edge_port") && node.type != QLatin1String("rf_internal_port")) continue;
            const QString name = portName(node);
            if (!placeOf.contains(name)) continue;
            for (const QString& r : namesOf(node, QStringLiteral("returns")))
                if (r != name && placeOf.contains(r)) links.shapes << QPolygonF(QList<QPointF>{placeOf.value(name), placeOf.value(r)});
        }
        // The return conductors, each by its name at its point.
        for (const Node& node : a_model.ports().children) {
            if (!node.enabled || node.type != QLatin1String("rf_return")) continue;
            bool okX = true, okY = true;
            const double x = numberOf(node, QStringLiteral("x"), a_model, 0, &okX);
            const double y = numberOf(node, QStringLiteral("y"), a_model, 0, &okY);
            if (okX && okY)
                returns.labels << LayoutView::Overlay::Label{QPointF(x, y) / 1e-6, node.label.isEmpty() ? node.tag : node.label,
                                                             QPointF()};
        }
        for (const LayoutView::Overlay* o : {&regions, &grounds, &returns, &links, &terminals, &faces})
            if (!o->shapes.isEmpty() || !o->labels.isEmpty()) overlays << *o;
    }
    // Where a layer that ends is (rf25_dielectric.h): its shapes' outline,
    // in its own colour, dashed by being thin - whatever else is shown.
    if (a_processed && !a_processed->extents.isEmpty()) {
        for (auto it = a_processed->extents.cbegin(); it != a_processed->extents.cend(); ++it) {
            LayoutView::Overlay o;
            o.line = outlineColor(colourOf(it.key()));
            o.width = 1.5;
            o.name = tr("where %1 is: beyond it, eps_r %2").arg(it.key()).arg(stack.named(it.key()) ? stack.named(it.key())->beyond : 1.0);
            o.shapes = it.value();
            overlays << o;
        }
    }
    // The Cutout's regions, whatever else is shown: the outline of each
    // that keeps, and each that takes out tinted as well.
    const Cutout cutout = cutoutOf(a_model, nullptr);
    if (!cutout.isEmpty()) {
        const bool dark = a_view->colors().background.lightness() < 128;
        LayoutView::Overlay kept, taken;
        kept.line = dark ? QColor(90, 210, 200) : QColor(0, 128, 118);
        taken.line = dark ? QColor(240, 110, 100) : QColor(198, 40, 40);
        QColor tint = taken.line;
        tint.setAlpha(50);
        taken.fill = tint;
        kept.width = taken.width = 2;
        kept.name = tr("the cutout's regions that keep");
        taken.name = tr("the cutout's regions that take out");
        for (const CutRegion& r : cutout.regions) (r.keep ? kept : taken).shapes << r.outline;
        for (const LayoutView::Overlay* o : {&taken, &kept})
            if (!o->shapes.isEmpty()) overlays << *o;
    }
    // (What is being drawn over them: showDrawing().)
    a_overlaysShown = overlays;
    showDrawing();
    a_view->setLegend(legend);
}

// ------------------------------------------------------ The solve

void RF25Doc::solve()
{
    solveWith(SolveRequest());
}

void RF25Doc::solveWith(const SolveRequest& request)
{
    letSolveGo();
    if (a_closed) return;
    a_solveProblem.clear();
    a_solveRequest = request;
    const auto nothing = [this](const QString& why) {
        a_extraction.reset();
        a_fullWave.reset();
        a_waveNotes.clear();
        a_inductance.reset();
        a_portsSaid.clear();
        a_solvedLength = 0;
        a_showsKept = false;
        a_keptFile.clear();
        a_solveProblem = why;
        showOverlays();
        showProblems();
        showProgress();
        emit solvedChanged();
    };
    // A layout that was not there when it was read, and is now - copied
    // beside the model after it was opened -: read, and solved when its
    // shapes and mesh are made. (The tab kept its failed read, "not there",
    // until it was closed and opened again.) Before an edit waiting to be
    // made into shapes: its run, of no layout, answered the solve with
    // "not there" - an edit, the file put back, and Solve. The read's end
    // makes them of the model as it is now.
    if (!a_layout && !a_job && a_layoutMissing) {
        const QString path = layoutFile();
        if (!path.isEmpty() && QFileInfo::exists(path)) {
            a_solveWhenPrepared = true;
            a_prepareSoon->stop();
            refreshLayout();
            if (a_solveButton != nullptr) a_solveButton->setText(tr("Stop"));
            showProblems();
            showProgress();
            emit solvedChanged();
            return;
        }
    }
    // An edit not yet made into shapes and cells, or being made: the solve
    // is of what the model says now, so it waits for them and starts when
    // they are done. Started at once, it was thrown away when they were,
    // and nothing said why - a Solve straight after an edit, or under the
    // sanitizers' slowness any solve after one, came to nothing.
    if (a_prepareSoon->isActive() || isPreparing()) {
        a_solveWhenPrepared = true;
        if (a_prepareSoon->isActive()) prepare();
        if (a_solveButton != nullptr) a_solveButton->setText(tr("Stop"));
        showProblems();
        showProgress();
        emit solvedChanged();
        return;
    }
    if (!a_mesh || a_mesh->cells.isEmpty()) {
        // What is missing, said: a layout file that is not there (a relative
        // path, the model copied elsewhere), the processing's and the mesh's
        // own problems - where it said only "give the model a layout and a
        // layer map", of a layout that was there all along or of shapes a
        // hundred metres long.
        QStringList why{tr("There is no mesh to solve on:")};
        if (!a_layoutProblem.isEmpty()) why << a_layoutProblem;
        if (a_processed) why += a_processed->problems;
        if (a_mesh) why += a_mesh->problems;
        if (why.size() == 1) why << tr("give the model a layout and a layer map, or shapes of its own, first.");
        return nothing(why.join(QLatin1Char(' ')));
    }
    if (!a_processed) return nothing(tr("The layout has not been processed."));
    auto job = std::make_shared<SolveJob>();
    job->modelStamp = modelStampOf(a_model, a_DocName);
    job->layoutStamp = layoutStamp();
    {
        const QDir dir = a_DocName.isEmpty() ? QDir(QucsSettings.QucsWorkDir) : QFileInfo(a_DocName).absoluteDir();
        const QString problem = setUpSolve(*job, a_model, *a_processed, *a_mesh, request, dir.absolutePath());
        if (!problem.isEmpty()) return nothing(problem);
    }
    job->held = a_solvesHeld;
    job->allowed = a_frequenciesAllowed;
    a_solveJob = job;
    a_solvesOut.removeIf([](const std::shared_ptr<std::atomic_bool>& over) { return over->load(); });
    const auto over = std::make_shared<std::atomic_bool>(false);
    a_solvesOut.append(over);
    ++a_solvesBegun;
    QThread* thread = QThread::create([job, over] {
        const auto said = qScopeGuard([&over] { *over = true; });
        // Held by a test, until it lets go; and a solve let go before it
        // computes anything - overtaken by an edit's mesh, or stopped - has
        // nothing to compute.
        while (job->held->load() && !job->stop.load()) QThread::msleep(2);
        if (job->stop.load()) return;
        if (!job->levels.isEmpty()) {
            convergeOn(*job);
            return;
        }
        runSolve(*job);
    });
    thread->setStackSize(8u << 20);
    connect(thread, &QThread::finished, this, [this, job] {
        if (job == a_solveJob) solveDone();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    // Its matrices, gigabytes of them, freed as the thread goes - a solve
    // stopped, or overtaken, too -, and offered back to the system: after a
    // Stop the app held 18.9 GB of what it had freed.
    // (A turn of the loop on, once the thread's last
    // reference to the job has gone with it.)
    connect(thread, &QObject::destroyed, qApp, [] { QTimer::singleShot(0, qApp, [] { misc::releaseFreedMemory(); }); });
    thread->start();
    if (a_solveButton != nullptr) a_solveButton->setText(tr("Stop"));
    showProblems();
    showProgress();
    emit solvedChanged();
}

bool RF25Doc::solvingFullWave() const
{
    if (a_solveJob) return a_solveJob->fullWave;
    // (Waiting for its mesh: set up as it begins.)
    return a_solveWhenPrepared && (a_solveRequest.solver.isEmpty() ? studyIsFullWave() : a_solveRequest.solver == QLatin1String("full_wave"));
}

int RF25Doc::frequenciesSolved() const
{
    return a_solveJob && a_solveJob->fullWave ? a_solveJob->done.load() : 0;
}

int RF25Doc::frequenciesToSolve() const
{
    // (An adaptive sweep's: those it has asked for so far.)
    if (!a_solveJob || !a_solveJob->fullWave) return 0;
    return a_solveJob->adaptive ? a_solveJob->asked.load() : int(a_solveJob->frequencies.size());
}

bool RF25Doc::isCheckingConvergence() const
{
    return a_solveJob && !a_solveJob->levels.isEmpty();
}

QList<int> RF25Doc::convergenceLevels() const
{
    QStringList said;
    return defaultLevels(tabMeshSettings(a_model, &said).cellsAcross);
}

void RF25Doc::stopSolving()
{
    if (isSolving()) ++a_stops;
    letSolveGo();
    showProgress();
}

void RF25Doc::letSolveGo()
{
    if (a_solveWhenPrepared && !a_solveJob) {
        a_solveWhenPrepared = false;
        if (a_solveButton != nullptr) a_solveButton->setText(tr("Solve"));
        emit solvedChanged();
        return;
    }
    a_solveWhenPrepared = false;
    if (!a_solveJob) return;
    // Let go: it ends on its own copies, and nothing is waiting for it. A
    // full-wave sweep is told to stop at its next frequency, so that a
    // stopped sweep of minutes does not run on for nothing.
    a_solveJob->stop = true;
    a_solveJob.reset();
    if (a_solveButton != nullptr) a_solveButton->setText(tr("Solve"));
    emit solvedChanged();
}

bool RF25Doc::solvingAlike(const SolveRequest& request) const
{
    if (!isSolving()) return false;
    const auto solverOf = [this](const SolveRequest& r) {
        return r.solver.isEmpty() ? (studyIsFullWave() ? QStringLiteral("full_wave") : QStringLiteral("quasi_static")) : r.solver;
    };
    if (solverOf(a_solveRequest) != solverOf(request)) return false;
    if (a_solveRequest.levels != request.levels) return false;
    // (A loop alone joins a whole quasi-static solve, which finds the loop
    //  too; a whole one does not join a loop alone, which has no charge.)
    if (a_solveRequest.loopOnly && !request.loopOnly) return false;
    if (solverOf(request) == QLatin1String("quasi_static")) return true;
    const auto matrixOf = [this](const SolveRequest& r) {
        return r.matrix.isEmpty() ? studyMatrix(a_model)
               : r.matrix == QLatin1String("dense")      ? FullWaveControl::Matrix::Dense
               : r.matrix == QLatin1String("compressed") ? FullWaveControl::Matrix::Compressed
                                                         : FullWaveControl::Matrix::Automatic;
    };
    return a_solveRequest.frequencies == request.frequencies && matrixOf(a_solveRequest) == matrixOf(request)
           && a_solveRequest.adaptive == request.adaptive;
}

QString RF25Doc::solveCount(int* done, int* of) const
{
    const Count c = countNow();
    *done = c.done;
    *of = c.of;
    return c.said;
}

QString RF25Doc::solvingSaid() const
{
    return isSolving() ? countNow().said : QString();
}

int RF25Doc::quasiStaticStep() const
{
    return a_solveJob && !a_solveJob->fullWave ? a_solveJob->step.load() : -1;
}

bool RF25Doc::waitForSolvesToEnd(int ms)
{
    // (Closed meanwhile, the solves still end on their own copies: waited
    //  for as before, the model held.)
    const Held held(this);
    const auto going = [those = a_solvesOut] {
        return std::any_of(those.cbegin(), those.cend(), [](const std::shared_ptr<std::atomic_bool>& over) { return !over->load(); });
    };
    waitWhile(going, ms);
    return !going();
}

int RF25Doc::solvesAtWork() const
{
    return int(std::count_if(a_solvesOut.cbegin(), a_solvesOut.cend(), [](const std::shared_ptr<std::atomic_bool>& over) { return !over->load(); }));
}

RF25Doc::Count RF25Doc::countNow() const
{
    // A sweep running, no solve of the tab's own: its points.
    if (a_analysis && !a_solveJob && !a_solveWhenPrepared) {
        Count c;
        c.of = a_analysis->control.of.load();
        c.done = std::min(a_analysis->control.done.load(), c.of);
        c.said = a_analysis->optimization ? tr("%1: %n solve(s) so far…", nullptr, a_analysis->control.solves.load()).arg(a_analysis->name)
                                          : tr("%1: %2 of %3 point(s) solved…").arg(a_analysis->name).arg(c.done).arg(c.of);
        c.key = QStringLiteral("analysis");
        return c;
    }
    // Nought of nought is busy: the quasi-static extraction, which cannot
    // say how far it has got, and a solve waiting for its mesh.
    const SolveJob* job = a_solveJob.get();
    Count c;
    c.said = job != nullptr ? tr("Solving…") : tr("Solving once the shapes and the mesh of the last edit are made…");
    if (job != nullptr && job->fullWave && job->calibrating) {
        // A calibration: its strips of the first length, each at the
        // frequencies the first begins with, counted from nought for each
        // calibration. Busy until the first begins, and where those strips
        // do not agree and shorter ones are solved too, which no count can
        // foresee (calibrate()).
        const int begun = job->stripsBegun, planned = job->stripFrequencies;
        if (begun > 0 && begun <= kStripsPerLength) c.of = kStripsPerLength * planned / begun;
        c.done = std::min(job->calibrated.load(), c.of);
        c.said = c.of > 0 ? tr("Taking out the ports' own discontinuities: %1 of %2 frequencies of the strips of their feeds solved")
                                .arg(c.done).arg(c.of)
                          : tr("Taking out the ports' own discontinuities: solving strips of their feeds…");
        if (job->calibrations > 1) c.said += tr(" (feed %1 of %2)").arg(job->calibrationsBegun.load()).arg(job->calibrations.load());
        c.key = QStringLiteral("feed %1").arg(job->calibrationsBegun.load());
    } else if (job != nullptr && job->fullWave) {
        c.of = frequenciesToSolve();
        c.done = std::min(frequenciesSolved(), c.of);
        c.said = job->adaptive ? tr("Solving full-wave, adding points where the answer changes: %1 of the %2 frequencies "
                                    "asked for so far solved, of the sweep's %3…")
                                     .arg(c.done).arg(c.of).arg(job->frequencies.size())
                               : tr("Solving full-wave: %1 of %2 frequencies…").arg(c.done).arg(c.of);
        // (Several at a time, none is counted until it ends: said, so that a
        //  count standing still is not taken for a solve standing still.)
        if (const int side = job->atOnce.load(); side > 1 && c.done < c.of)
            c.said += tr(" %1 at a time, each counted as it ends.").arg(std::min(side, c.of));
        // Held compressed, how far its GMRES has got: an hour at "0 of 1"
        // said nothing of whether to wait.
        if (const int iterations = job->gmresIterations.load(); iterations > 0)
            c.said += tr(" GMRES at iteration %1, residual %2.").arg(iterations).arg(job->gmresResidual.load(), 0, 'g', 2);
        c.key = QStringLiteral("sweep");
    } else if (job != nullptr) {
        // The quasi-static extraction: what it is at, counted where it can
        // count - the stack's Green's functions, the lossy layers - and busy
        // where it cannot, a matrix being filled and factored.
        const int step = job->step.load(), done = job->stepDone.load(), all = job->stepAll.load();
        c.said = tr("Solving quasi-statically: %1…").arg(extractStepSaid(step, done, all, job->images.load()));
        // The loop: how large, and how far its GMRES has got where it is held
        // compressed.
        if (step == ExtractControl::Loop) {
            const LoopProgress& lp = job->loopProgress;
            if (const int runs = lp.runs.load(); runs > 0)
                c.said += lp.compressed.load() ? tr(" %1 runs over %2 cells, held compressed").arg(runs).arg(lp.cells.load())
                                               : tr(" %1 runs over %2 cells, dense").arg(runs).arg(lp.cells.load());
            if (const int iterations = lp.iterations.load(); iterations > 0)
                c.said += tr("; GMRES at iteration %1, residual %2.").arg(iterations).arg(lp.residual.load(), 0, 'g', 2);
            else if (lp.runs.load() > 0)
                c.said += QLatin1Char('.');
        }
        // (Counted where it counts: the layers that end's panels, done -1,
        //  busy as the matrix's steps are - the bar stood full through them,
        //  -1 out of its range: the review of 791a8ed2.)
        if (all > 0 && done >= 0) {
            c.of = all;
            c.done = std::min(done, all);
            c.key = QStringLiteral("static %1").arg(step);
        }
    }
    // A convergence check: which of its meshes, each counted from nought.
    if (job != nullptr && !job->levels.isEmpty()) {
        const int at = std::clamp(job->levelAt.load(), 0, int(job->levels.size()) - 1);
        c.said = tr("Checking mesh convergence, mesh %1 of %2 (%3 cells across): %4")
                     .arg(at + 1).arg(job->levels.size()).arg(job->levels.at(at)).arg(c.said);
        c.key = QStringLiteral("mesh %1 %2").arg(at).arg(c.key);
    }
    return c;
}

QString RF25Doc::timeLeft() const
{
    // At the rate it has gone since its count began: what is left of it,
    // each counted one having taken as long as those before it on the
    // whole. Said once one is counted and a second has gone - a guess from
    // less is a wild one.
    const Count c = countNow();
    if (!isSolving() || c.key.isEmpty() || c.key != a_countKey || !a_countSince.isValid() || c.done <= 0 || c.done >= c.of)
        return QString();
    const qint64 gone = a_countSince.elapsed();
    if (gone < 1000) return QString();
    return leftSaid(double(gone) * (c.of - c.done) / c.done / 1000);
}

QString RF25Doc::leftSaid(double seconds)
{
    if (seconds < 10) return tr("a few seconds left");
    if (seconds < 90) return tr("about %1 s left").arg(5 * qRound(seconds / 5));
    if (seconds < 90 * 60) return tr("about %1 min left").arg(qRound(seconds / 60));
    const int minutes = qRound(seconds / 60);
    return tr("about %1 h %2 min left").arg(minutes / 60).arg(minutes % 60);
}

void RF25Doc::showProgress()
{
    if (!isSolving() && !isAnalysing()) {
        a_progress->stop();
        a_progressBar->hide();
        a_progressStop->hide();
        a_solvingSince.invalidate();
        a_countSince.invalidate();
        a_countKey.clear();
        return;
    }
    if (!a_solvingSince.isValid()) a_solvingSince.start();
    if (!a_progress->isActive()) a_progress->start();
    const Count c = countNow();
    // Each count's clock from its start: the sweep's, each feed's strips'.
    if (c.key != a_countKey) {
        a_countKey = c.key;
        a_countSince.start();
    }
    a_progressBar->setRange(0, c.of);
    a_progressBar->setValue(c.done);
    const QString left = timeLeft();
    a_progressBar->setToolTip(left.isEmpty() ? c.said : tr("%1 - %2").arg(c.said, left));
    // Shown once the solve has taken a quarter of a second, it never
    // flashes up and away: a coarse mesh solves in a few milliseconds.
    if (a_progressBar->isHidden() && a_solvingSince.elapsed() >= 250) {
        a_progressBar->show();
        a_progressStop->show();
    }
}

void RF25Doc::solveDone()
{
    const std::shared_ptr<SolveJob> job = a_solveJob;
    a_solveJob.reset();
    if (a_solveButton != nullptr) a_solveButton->setText(tr("Solve"));
    // A convergence check leaves the solution shown as it was: its meshes
    // are not the model's.
    if (!job->levels.isEmpty()) {
        a_convergence = job->check;
        a_convergenceModel = job->modelStamp;
        a_convergenceLayout = job->layoutStamp;
        showProblems();
        showProgress();
        emit solvedChanged();
        return;
    }
    // A loop alone asked of the very model and layout whose full wave is
    // shown, kept or just solved: its L and R taken beside it, the full wave
    // left shown and kept as it was. (Taken in its place, rf25_inductance
    // after a full-wave solve left the tab with no solution - rf25_export
    // said nothing was solved - and the next save kept none.) A full wave
    // that failed is not kept beside it: the loop takes its place, or the
    // failure stayed shown beside the loop's L and R.
    if (!job->fullWave && job->loopOnly && a_fullWave && a_fullWave->ok() && !a_solvedModel.isEmpty() && job->modelStamp == a_solvedModel
        && job->layoutStamp == a_solvedLayout && int(job->mesh.cells.size()) == a_solvedCells) {
        a_inductance = job->inductance;
        a_portsSaid = job->portsSaid;
        showOverlays();
        showProblems();
        showProgress();
        emit solvedChanged();
        return;
    }
    if (job->fullWave) {
        a_extraction.reset();
        a_inductance.reset();
        a_portsSaid.clear();
        a_solvedLength = 0;
        a_fullWave = job->wave;
        a_waveNotes = job->notes;
        a_solveProblem = job->wave && !job->wave->ok() ? job->wave->problems.join(QStringLiteral("; ")) : QString();
        if (a_fullWave && a_fullWave->ok()) {
            if (a_currentsPort >= a_fullWave->portNames.size()) a_currentsPort = 0;
            if (a_currentsFrequency >= a_fullWave->frequencies.size()) a_currentsFrequency = -1;
        }
    } else {
        a_fullWave.reset();
        a_waveNotes.clear();
        // (A loop alone leaves the charge solve shown of this very model as
        //  it was: it solved none.)
        if (!job->loopOnly || job->modelStamp != a_solvedModel) a_extraction = job->result;
        a_inductance = job->inductance;
        a_portsSaid = job->portsSaid;
        // A uniform line's own length along it - a short GSSG is wider than
        // it is long - else the longer side of what was solved.
        a_solvedLength = job->result && job->result->perMetre.fromMiddle && job->result->perMetre.length > 0
                             ? job->result->perMetre.length
                             : job->length;
        a_solveProblem = job->result && !job->result->ok() ? job->result->problems.join(QStringLiteral("; "))
                         : job->loopOnly && job->inductance && !job->inductance->ok() ? job->inductance->problems.join(QStringLiteral("; "))
                                                                                       : QString();
    }
    // What it was solved from and by; kept beside the model at once where
    // the model on disk is the one solved, else when it is saved.
    a_showsKept = false;
    a_keptSaid.clear();
    a_keptFile.clear();
    a_kept.reset();
    a_solvedModel = job->modelStamp;
    a_solvedLayout = job->layoutStamp;
    a_solvedCells = int(job->mesh.cells.size());
    a_solvedBy = misc::buildName();
    a_solvedAt = QDateTime::currentDateTimeUtc();
    if (!getDocChanged()) keepSolution();
    showOverlays();
    showProblems();
    showProgress();
    emit solvedChanged();
}

QByteArray RF25Doc::layoutStamp() const
{
    const QString path = layoutFile();
    if (path.isEmpty()) return QByteArray();
    // The layout as it was read - what was meshed and solved -, its stamp
    // taken on the reading thread: read whole again on the GUI thread at
    // each call (a solve's start, the solution's checks), a large GDS held
    // the window and was a second copy in memory (the review of 4b723ea9).
    if (!a_readStamp.isEmpty() && a_layoutRead == path) return a_readStamp;
    // (Before a read: the file on disk, hashed as it is read - the same
    //  SHA-1 as stampOf().)
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha1);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? hash.result() : QByteArray();
}

void RF25Doc::readKeptSolution()
{
    a_kept.reset();
    a_keptSaid.clear();
    a_showsKept = false;
    if (a_DocName.isEmpty()) return;
    const QString path = solutionPathOf(a_DocName);
    if (!QFileInfo::exists(path)) return;
    QString why;
    std::optional<KeptSolution> kept = readSolution(path, &why);
    if (!kept)
        a_keptSaid = tr("The solution beside the model was not read: %1").arg(why);
    else if (kept->modelHash != modelStampOf(a_model, a_DocName))
        a_keptSaid = tr("The solution kept beside the model is of another version of it: it is to be solved again.");
    else if (kept->layoutHash != layoutStamp())
        a_keptSaid = tr("The solution kept beside the model was solved on another version of its layout file: it is to be "
                        "solved again.");
    else
        a_kept = std::move(kept);   // (taken once its mesh is made: prepareDone())
}

void RF25Doc::keepSolution()
{
    // Beside a model that is a file, the solution shown of it as it is - an
    // edit since the solve leaves none shown, or another model's stamp.
    const bool wave = a_fullWave && a_fullWave->ok(), quasi = !a_fullWave && a_extraction && a_extraction->ok();
    if (a_DocName.isEmpty() || (!wave && !quasi) || a_solvedModel.isEmpty() || modelStampOf(a_model, a_DocName) != a_solvedModel) return;
    KeptSolution kept;
    kept.modelHash = a_solvedModel;
    kept.layoutHash = a_solvedLayout;
    kept.cells = a_solvedCells;
    kept.solvedBy = a_solvedBy;
    kept.solvedAt = a_solvedAt;
    if (wave) {
        kept.fullWave = a_fullWave;
        kept.waveNotes = a_waveNotes;
    } else {
        kept.extraction = a_extraction;
        kept.inductance = a_inductance;
        kept.portsSaid = a_portsSaid;
        kept.solvedLength = a_solvedLength;
    }
    QString error;
    if (writeSolution(solutionPathOf(a_DocName), kept, &error))
        a_keptFile = solutionPathOf(a_DocName);
    else
        a_keptSaid = tr("The solution could not be kept beside the model: %1").arg(error);
}

bool RF25Doc::waitForSolved(int ms, const std::function<bool()>& givenUp)
{
    const Held held(this);
    waitWhile([this, &givenUp] { return (a_solveJob || a_solveWhenPrepared) && !a_closed && !(givenUp && givenUp()); }, ms);
    return !a_solveJob && !a_solveWhenPrepared;
}

bool RF25Doc::runAnalysis(const QString& tag, QString* why)
{
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return false;
    };
    if (a_analysis) return fail(tr("%1 is running: stop it first, or wait for it.").arg(a_analysis->name));
    // The one asked for, else the one chosen, else the first.
    QString which = tag;
    if (which.isEmpty())
        if (const Node* focused = a_model.find(a_focus);
            focused != nullptr && (focused->type == QLatin1String("rf_sweep") || focused->type == QLatin1String("rf_optimization")))
            which = a_focus;
    const Node* node = sweepNode(a_model, which);
    if (node == nullptr) node = optimizationNode(a_model, which);
    if (node == nullptr)
        return fail(which.isEmpty() ? tr("The model has no Parametric Sweep or Optimization: add one under Analyses.")
                                    : tr("There is no Parametric Sweep or Optimization %1.").arg(which));
    if (!a_layout) return fail(a_layoutProblem.isEmpty() ? tr("The layout has not been read yet.") : a_layoutProblem);
    if (node->type == QLatin1String("rf_optimization")) return runOptimizationNode(*node, why);
    QString error;
    const std::optional<SweepPlan> plan = sweepPlan(a_model, *node, &error);
    if (!plan) return fail(error);
    auto run = std::make_shared<AnalysisRun>();
    run->tag = node->tag;
    run->name = nameOf(*node);
    run->model = a_model;
    run->layout = a_layout;
    run->called = QFileInfo(a_layoutRead).fileName();
    run->folder = a_DocName.isEmpty() ? QucsSettings.QucsWorkDir.absolutePath() : QFileInfo(a_DocName).absolutePath();
    run->plan = *plan;
    run->control.of = int(plan->points().size());
    a_analysis = run;
    ++a_analysesBegun;
    a_sweepPage->beginRun(run->name);
    a_sweepPage->show();
    QThread* thread = QThread::create([run] {
        run->result = runSweep(run->model, run->layout, run->called, run->folder, run->plan, run->control);
        if (const Node* n = sweepNode(run->model, run->tag)) run->result.setup = analysisSetup(run->model, *n);
    });
    thread->setStackSize(8u << 20);
    connect(thread, &QThread::finished, this, [this, run] {
        if (run == a_analysis) analysisDone();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QObject::destroyed, qApp, [] { QTimer::singleShot(0, qApp, [] { misc::releaseFreedMemory(); }); });
    thread->start();
    a_status->setText(tr("%1: solving %n point(s)…", nullptr, run->control.of.load()).arg(run->name));
    showProgress();
    emit analysedChanged();
    return true;
}

bool RF25Doc::runOptimizationNode(const Node& node, QString* why)
{
    QString error;
    const std::optional<OptimizationPlan> plan = optimizationPlan(a_model, node, &error);
    if (!plan) {
        if (why != nullptr) *why = error;
        return false;
    }
    auto run = std::make_shared<AnalysisRun>();
    run->tag = node.tag;
    run->name = nameOf(node);
    run->model = a_model;
    run->layout = a_layout;
    run->called = QFileInfo(a_layoutRead).fileName();
    run->folder = a_DocName.isEmpty() ? QucsSettings.QucsWorkDir.absolutePath() : QFileInfo(a_DocName).absolutePath();
    run->optimization = true;
    run->search = *plan;
    run->control.of = 1000;
    a_analysis = run;
    ++a_analysesBegun;
    a_sweepPage->hide();
    a_optimizationPage->beginRun(run->name);
    a_optimizationPage->show();
    // Each solve told to the page as it ends, on its own thread.
    QPointer<fem::OptimizationPage> page = a_optimizationPage;
    fem::OptimizationListener listener;
    listener.row = [page](const fem::OptimizationRow& row, const QStringList& columns) {
        QMetaObject::invokeMethod(qApp, [page, row, columns] {
            if (page) page->addRow(row, columns);
        }, Qt::QueuedConnection);
    };
    QThread* thread = QThread::create([run, listener] {
        run->found = runOptimization(run->model, run->layout, run->called, run->folder, run->search, run->control, listener);
        if (const Node* n = optimizationNode(run->model, run->tag)) run->found.setup = analysisSetup(run->model, *n);
    });
    thread->setStackSize(8u << 20);
    connect(thread, &QThread::finished, this, [this, run] {
        if (run == a_analysis) analysisDone();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QObject::destroyed, qApp, [] { QTimer::singleShot(0, qApp, [] { misc::releaseFreedMemory(); }); });
    thread->start();
    a_status->setText(tr("%1: searching…").arg(run->name));
    showProgress();
    emit analysedChanged();
    return true;
}

fem::OptimizationResult RF25Doc::optimizationResult(const QString& tag) const
{
    const Node* node = optimizationNode(a_model, tag);
    if (node == nullptr || !node->props.value(QLatin1String("result")).isObject()) return fem::OptimizationResult();
    return fem::OptimizationResult::fromJson(node->props.value(QLatin1String("result")).toObject());
}

bool RF25Doc::applyOptimum(const QString& tag, int point, QStringList* written, QString* why)
{
    const Node* node = optimizationNode(a_model, tag);
    if (node == nullptr) {
        if (why != nullptr) *why = tr("The model has no Optimization.");
        return false;
    }
    Model m = a_model;
    QStringList said;
    QString error;
    if (!qucs_s::rf25::applyOptimum(m, *node, point, &said, &error)) {
        if (why != nullptr) *why = error;
        return false;
    }
    if (!setModel(m, tr("Apply Optimum"))) {
        if (why != nullptr) *why = tr("The parameters are at the optimum already.");
        return false;
    }
    if (written != nullptr) *written = said;
    if (why != nullptr) *why = error;   // (what it could not write, where any)
    // Solved there, as the multiphysics optimization's Apply Optimum computes
    // its study.
    solve();
    return true;
}

QString RF25Doc::analysisRunning(int* done, int* of, QString* said) const
{
    if (!a_analysis) return QString();
    if (done != nullptr) *done = a_analysis->control.done.load();
    if (of != nullptr) *of = a_analysis->control.of.load();
    if (said != nullptr)
        *said = a_analysis->optimization ? tr("%1: %n solve(s) so far", nullptr, a_analysis->control.solves.load()).arg(a_analysis->name)
                                         : tr("%1: %2 of %3 point(s) solved").arg(a_analysis->name).arg(a_analysis->control.done.load()).arg(a_analysis->control.of.load());
    return a_analysis->tag;
}

bool RF25Doc::optimizing() const
{
    return a_analysis && a_analysis->optimization;
}

void RF25Doc::stopAnalysis()
{
    if (!a_analysis) return;
    a_analysis->stopAsked = true;
    a_analysis->control.requestStop();
}

bool RF25Doc::analysisStopping() const
{
    return a_analysis && a_analysis->stopAsked;
}

bool RF25Doc::waitForAnalysis(int ms, const std::function<bool()>& givenUp)
{
    const Held held(this);
    waitWhile([this, &givenUp] { return a_analysis && !a_closed && !(givenUp && givenUp()); }, ms);
    return !a_analysis;
}

void RF25Doc::analysisDone()
{
    const std::shared_ptr<AnalysisRun> run = a_analysis;
    a_analysis.reset();
    // Kept in its node, saved with the model: not an edit to undo, but the
    // model on disk is no longer the one in the tab.
    if (Node* node = a_model.find(run->tag)) {
        node->props.insert(QStringLiteral("result"), run->optimization ? run->found.toJson() : run->result.toJson());
        setDocChanged(true);
        emit signalFileChanged(true);
        emit modelChanged();
    }
    AnalysisEnd end;
    if (run->optimization) {
        const fem::OptimizationResult& r = run->found;
        end.stopped = r.status == qucs_s::optimization::statusWord(qucs_s::optimization::SearchStatus::Interrupted);
        end.failed = !r.error.isEmpty() || r.status == qucs_s::optimization::statusWord(qucs_s::optimization::SearchStatus::NoSolve);
        end.said = r.error.isEmpty() ? tr("%1: %2").arg(run->name, r.summary) : tr("%1: %2").arg(run->name, r.error);
    } else {
        const SweepResult& r = run->result;
        end.stopped = r.stopped;
        end.failed = !r.error.isEmpty() || (!r.stopped && r.solved == 0);
        end.said = r.error.isEmpty() ? tr("%1: %2 of %3 point(s) solved%4.").arg(run->name).arg(r.solved).arg(r.points.size())
                                           .arg(r.stopped ? tr(", stopped") : QString())
                                     : tr("%1: %2").arg(run->name, r.error);
    }
    a_analysisEnd = end;
    a_status->setText(end.said);
    showAnalysis(run->tag);
    showProgress();
    emit analysedChanged();
}

SweepResult RF25Doc::sweepResult(const QString& tag) const
{
    const Node* node = sweepNode(a_model, tag);
    if (node == nullptr || !node->props.value(QLatin1String("result")).isObject()) return SweepResult();
    return SweepResult::fromJson(node->props.value(QLatin1String("result")).toObject());
}

bool RF25Doc::analysisOld(const QString& tag) const
{
    const Node* node = a_model.find(tag);
    if (node == nullptr || !node->props.value(QLatin1String("result")).isObject()) return false;
    return node->props.value(QLatin1String("result")).toObject().value(QLatin1String("setup")).toString() != analysisSetup(a_model, *node);
}

void RF25Doc::showAnalysis(const QString& tag)
{
    if (a_sweepPage == nullptr || a_optimizationPage == nullptr) return;
    const Node* node = a_model.find(tag);
    if (a_analysis && a_analysis->tag == tag) {
        (a_analysis->optimization ? static_cast<QWidget*>(a_optimizationPage) : a_sweepPage)->show();
        (a_analysis->optimization ? static_cast<QWidget*>(a_sweepPage) : a_optimizationPage)->hide();
        return;
    }
    a_sweepPage->hide();
    a_optimizationPage->hide();
    if (node == nullptr || !node->props.value(QLatin1String("result")).isObject()) return;
    if (node->type == QLatin1String("rf_sweep")) {
        a_sweepPage->showResult(nameOf(*node), sweepResult(tag), analysisOld(tag));
        a_sweepPage->show();
    } else if (node->type == QLatin1String("rf_optimization")) {
        a_optimizationPage->showResult(nameOf(*node), optimizationResult(tag), analysisOld(tag));
        a_optimizationPage->show();
    }
}

bool RF25Doc::writeSweepTouchstones(const QString& tag, QStringList* written, QString* why)
{
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return false;
    };
    const Node* node = sweepNode(a_model, tag);
    if (node == nullptr) return fail(tr("The model has no Parametric Sweep."));
    const SweepResult r = sweepResult(node->tag);
    if (r.points.isEmpty()) return fail(tr("%1 has not been run: run it first.").arg(nameOf(*node)));
    if (a_DocName.isEmpty()) return fail(tr("Save the model first: the files are written beside it."));
    const QFileInfo model(a_DocName);
    const QString stem = model.completeBaseName() + QLatin1Char('_') + node->tag;
    QStringList done;
    for (int i = 0; i < r.points.size(); ++i) {
        const std::shared_ptr<FullWave> w = r.waveOf(i);
        if (!w) continue;
        QStringList comments{tr("RF 2.5D model %1, Parametric Sweep %2, point %3:").arg(model.fileName(), nameOf(*node)).arg(i + 1)};
        for (int a = 0; a < r.parameters && a < r.points.at(i).values.size(); ++a)
            comments << QStringLiteral("  %1 = %2 %3").arg(r.columns.at(a)).arg(r.points.at(i).values.at(a), 0, 'g', 9).arg(r.units.value(a));
        // (Where its ports' planes are, and a feed of one shorter than its
        //  field reaches - at this point's parameters, as solved.)
        comments << r.points.at(i).said;
        const QString text = touchstoneOf(*w, 50, comments);
        if (text.isEmpty()) continue;
        const QString path = model.absoluteDir().absoluteFilePath(QStringLiteral("%1_%2.s%3p").arg(stem).arg(i + 1).arg(w->portNames.size()));
        QSaveFile f(path);
        if (!f.open(QIODevice::WriteOnly)) return fail(tr("%1 could not be written: %2").arg(path, f.errorString()));
        f.write(text.toUtf8());
        if (!f.commit()) return fail(tr("%1 could not be written: %2").arg(path, f.errorString()));
        done << QFileInfo(path).fileName();
    }
    if (done.isEmpty()) return fail(tr("%1 has no full-wave point to write: its study solves quasi-statically.").arg(nameOf(*node)));
    if (written != nullptr) *written = done;
    return true;
}

QStringList RF25Doc::lineSummary() const
{
    QStringList out;
    if (!a_extraction || !a_extraction->ok()) return out;
    // At the top of the study's own sweep, which is where a line is
    // worst: the quasi-static values alone where it names none.
    const double f = topFrequency(a_model);
    // Several conductors are coupled lines, whose modes are what there is:
    // one net's own row - its charge with every conductor at a volt - is
    // neither mode, and was given as if it were a line of its own. Where there are returns, the signals'
    // lines against them.
    const int signalCount = a_extraction->hasReturns() ? int(a_extraction->signalNets().size()) : int(a_extraction->names.size());
    if (signalCount > 1) {
        const fem::CoupledLines cl = asCoupledLines(*a_extraction, a_solvedLength, f);
        if (!cl.error.isEmpty()) {
            out << tr("As coupled lines: %1.").arg(cl.error);
            return out;
        }
        QStringList modes, returning;
        for (const fem::LineMode& m : cl.modes)
            modes << tr("%1 Z %2 Ohm, eps_eff %3").arg(m.name).arg(m.Z.real(), 0, 'g', 4).arg(m.nEff * m.nEff, 0, 'g', 4);
        for (int i = 0; i < a_extraction->names.size(); ++i)
            if (a_extraction->returns.value(i, false)) returning << a_extraction->names.at(i);
        out << (returning.isEmpty() ? tr("%1 as coupled lines over %2 µm: %3")
                                          .arg(cl.names.join(QStringLiteral(", ")))
                                          .arg(a_solvedLength * 1e6, 0, 'g', 4)
                                          .arg(modes.join(QStringLiteral("; ")))
                                    : tr("%1 as coupled lines against %2, over %3 µm: %4")
                                          .arg(cl.names.join(QStringLiteral(", ")), returning.join(QStringLiteral(", ")))
                                          .arg(a_solvedLength * 1e6, 0, 'g', 4)
                                          .arg(modes.join(QStringLiteral("; "))));
        // Their matrices per metre.
        const auto rows = [](const fem::CoupledLines::Matrix& m, double scale) {
            QStringList all;
            for (const std::vector<double>& r : m) {
                QStringList row;
                for (const double v : r) row << QString::number(v * scale, 'g', 4);
                all << row.join(QStringLiteral(" "));
            }
            return all.join(QStringLiteral("; "));
        };
        out << tr("Per metre: C [%1] pF/m, C0 [%2] pF/m, L [%3] nH/m").arg(rows(cl.C, 1e12), rows(cl.C0, 1e12), rows(cl.L, 1e9));
        if (cl.rlgc) {
            QStringList losses;
            for (const fem::LineMode& m : cl.modes) losses << tr("%1 %2 dB/m").arg(m.name).arg(m.alphaDb, 0, 'g', 3);
            out << tr("At %1 GHz: %2").arg(cl.frequency / 1e9, 0, 'g', 3).arg(losses.join(QStringLiteral(", ")));
        }
        return out;
    }
    for (int i = 0; i < a_extraction->names.size(); ++i) {
        const LineParameters lp = lineParameters(*a_extraction, i, a_solvedLength, f);
        if (!lp.ok()) continue;
        out << tr("%1: %2 pF/m, eps_eff %3, Z0 %4 Ohm over %5 µm")
                   .arg(a_extraction->names.at(i))
                   .arg(lp.c * 1e12, 0, 'g', 4)
                   .arg(lp.epsilonEff, 0, 'g', 4)
                   .arg(lp.z0, 0, 'g', 4)
                   .arg(a_solvedLength * 1e6, 0, 'g', 4);
        if (lp.frequency > 0 && (lp.r > 0 || lp.g > 0))
            out << tr("%1 at %2 GHz: R %3 Ohm/m, L %4 nH/m, G %5 S/m, C %6 pF/m; %7 dB/m")
                       .arg(a_extraction->names.at(i))
                       .arg(lp.frequency / 1e9, 0, 'g', 3)
                       .arg(lp.r, 0, 'g', 4)
                       .arg(lp.l * 1e9, 0, 'g', 4)
                       .arg(lp.g, 0, 'g', 4)
                       .arg(lp.c * 1e12, 0, 'g', 4)
                       .arg(lp.alphaDb, 0, 'g', 3);
    }
    return out;
}

QStringList RF25Doc::fullWaveSummary() const
{
    QStringList out;
    if (!a_fullWave || !a_fullWave->ok()) return out;
    const FullWave& w = *a_fullWave;
    out << a_waveNotes;
    const int np = int(w.portNames.size()), last = int(w.frequencies.size()) - 1;
    QStringList refs;
    for (int p = 0; p < np; ++p) refs << tr("%1 into %2 Ohm").arg(w.portNames.at(p)).arg(w.references.at(p), 0, 'g', 4);
    out << tr("Full wave at %1 frequency(ies) from %2 to %3 GHz; the ports %4.")
               .arg(w.frequencies.size())
               .arg(w.frequencies.first() / 1e9, 0, 'g', 4)
               .arg(w.frequencies.last() / 1e9, 0, 'g', 4)
               .arg(refs.join(QStringLiteral(", ")));
    // At the top of the sweep: every term for a few ports, and for many the
    // first port's column and each port's own reflection.
    const auto dB = [](Complex v) { return 20 * std::log10(std::max(1e-300, std::abs(v))); };
    QStringList terms;
    for (int j = 0; j < np; ++j)
        for (int i = 0; i < np; ++i) {
            if (np > 4 && i != j && j != 0) continue;
            const Complex v = w.s.at(last).at(i).at(j);
            terms << tr("S%1,%2 %3 dB at %4°").arg(i + 1).arg(j + 1).arg(dB(v), 0, 'f', 2).arg(std::arg(v) * 180 / M_PI, 0, 'f', 1);
        }
    out << tr("At %1 GHz: %2.").arg(w.frequencies.at(last) / 1e9, 0, 'g', 4).arg(terms.join(QStringLiteral("; ")));
    // Where each port's reference plane is: de-embedded, at its edge or
    // moved along its feed, whose line is said.
    for (int p = 0; p < np; ++p) {
        const PortDeembedding d = w.deembedding.value(p);
        if (!d.done) continue;
        const QString from = d.calibrated ? tr("its edge") : tr("where it was solved");
        const QString plane = d.shift == 0 ? tr("at %1").arg(from)
                                           : tr("%1 µm %2 from %3").arg(std::abs(d.shift) * 1e6, 0, 'g', 4)
                                                 .arg(d.shift > 0 ? tr("in") : tr("out"), from);
        // (Its strips' line and discontinuity, at the top: where the strips
        //  do not agree on one line there, not to be trusted.)
        const QString untrusted = d.calibrated && !d.topAgrees
                                      ? tr(" - not to be trusted there: its strips do not agree on one line from %1 GHz")
                                            .arg(d.offFrom / 1e9, 0, 'g', 4)
                                      : QString();
        if (d.calibrated && !d.givenLine && !std::isfinite(d.impedance.real()))
            out << tr("%1 de-embedded: its own discontinuity taken out, %2 Ohm in series at 0 Hz, its reference plane %3; "
                      "its feed's line its metal's resistance alone, %4 Ohm/m%5.")
                       .arg(w.portNames.at(p))
                       .arg(d.seriesR, 0, 'g', 3)
                       .arg(plane)
                       .arg(d.lineR, 0, 'g', 4)
                       .arg(untrusted);
        else if (d.calibrated && !d.givenLine)
            out << tr("%1 de-embedded: its own discontinuity taken out, its reference plane %2; its feed a line of %3 Ohm, "
                      "eps_eff %4 at %5 GHz%6.")
                       .arg(w.portNames.at(p), plane)
                       .arg(d.impedance.real(), 0, 'g', 4)
                       .arg(d.epsEff, 0, 'g', 4)
                       .arg(w.frequencies.at(last) / 1e9, 0, 'g', 4)
                       .arg(untrusted);
        else
            out << tr("%1 de-embedded: %2, its reference plane %3 along a given line of %4 Ohm, eps_eff %5%6.")
                       .arg(w.portNames.at(p),
                            d.calibrated ? tr("its own discontinuity taken out") : tr("its own discontinuity left in"),
                            plane)
                       .arg(d.impedance.real(), 0, 'g', 4)
                       .arg(d.epsEff, 0, 'g', 4)
                       .arg(d.calibrated && !d.topAgrees
                                ? tr(" - its own discontinuity, taken at %1 GHz, not to be trusted there: its strips do not agree on "
                                     "one line from %2 GHz")
                                      .arg(w.frequencies.at(last) / 1e9, 0, 'g', 4)
                                      .arg(d.offFrom / 1e9, 0, 'g', 4)
                                : QString());
    }
    // Whether the answer is what physics allows: the first sign of a bad port
    // or a mesh too coarse is that it is not. A de-embedding can leave a
    // little of what the calibration strips and the structure's own feed
    // differ by, which is the de-embedding's, not the solve's.
    out << reciprocityNote(w);
    out << passivityNote(w);
    return out;
}

QString RF25Doc::reciprocityNote(const FullWave& w)
{
    // (De-embedded, it is S that is held to it: a thru has no Z.)
    const QString matrix = w.zSolved.isEmpty() ? QStringLiteral("Z") : QStringLiteral("S");
    // (Held to what rf25_solve holds it to: a de-embedded or a compressed
    //  answer to a dense solve's 1e-9 was "Not reciprocal - look at the
    //  ports and the mesh" where rf25_solve said reciprocal.)
    QString of;
    const double within = reciprocalWithin(w, &of);
    if (w.asymmetry <= within)
        return within <= 1e-9 ? tr("Reciprocal: %1 is symmetric to %2 of its largest term.").arg(matrix).arg(w.asymmetry, 0, 'g', 2)
                              : tr("Reciprocal: %1 is symmetric to %2 of its largest term, within %3 - %4.")
                                    .arg(matrix)
                                    .arg(w.asymmetry, 0, 'g', 2)
                                    .arg(within, 0, 'g', 2)
                                    .arg(of);
    return within <= 1e-9 ? tr("Not reciprocal: %1 is asymmetric by %2 of its largest term - look at the ports and the mesh.")
                                .arg(matrix)
                                .arg(w.asymmetry, 0, 'g', 2)
                          : tr("Not reciprocal: %1 is asymmetric by %2 of its largest term, beyond the %3 of %4 - look at the "
                               "ports and the mesh.")
                                .arg(matrix)
                                .arg(w.asymmetry, 0, 'g', 2)
                                .arg(within, 0, 'g', 2)
                                .arg(of);
}

QString RF25Doc::passivityNote(const FullWave& w)
{
    const bool deembedded = !w.zSolved.isEmpty();
    if (w.gain <= 1e-6)
        return tr("Passive: of a wave in at any port, at most %1 % comes back out over the sweep.").arg(100 * (1 + w.gain), 0, 'f', 2);
    if (deembedded && w.solvedGain <= 1e-6 && w.trlCalibrated) {
        // (TRL has no strips: its standards, solved apart, and this
        //  structure's own fixtures - most apart near the frequencies its
        //  warning names as poor, where it names any: a sweep with none
        //  was pointed to a warning that was not there. Told by the
        //  calibration, not found in the warnings' words, which a
        //  translation changes.)
        const bool named = w.trlPoorlyTold;
        return tr("Passive as solved; calibrated by TRL, at %3 GHz it gives back %1 % more than it is given - as much as "
                  "a reflection of %2 dB beside a whole transmission gives, and what the calibration's standards, solved "
                  "apart, and this structure's own fixtures differ by%4.")
                   .arg(100 * w.gain, 0, 'g', 3)
                   .arg(20 * std::log10(std::max(1e-15, w.gain / 2)), 0, 'f', 0)
                   .arg(w.gainAt / 1e9, 0, 'g', 4)
                   .arg(named ? tr(": most near a frequency its warning names as poor") : QString());
    }
    if (deembedded && w.solvedGain <= 1e-6)
        // (A thru that passes all of a wave and reflects a little more
        //  gives back twice that reflection: the recheck's 0.12 % was -64
        //  dB of it.)
        return tr("Passive as solved; de-embedded, at one frequency it gives back %1 % more than it is given - as much as "
                  "a reflection of %2 dB beside a whole transmission gives, and what the calibration strips and this "
                  "structure's own feeds differ by.")
                   .arg(100 * w.gain, 0, 'g', 3)
                   .arg(20 * std::log10(std::max(1e-15, w.gain / 2)), 0, 'f', 0);
    return tr("Not passive: at %1 GHz it gives back %2 % more than it is given - look at the ports and the mesh.")
                   .arg(w.gainAt / 1e9, 0, 'g', 4)
                   .arg(100 * w.gain, 0, 'g', 3);
}

QStringList RF25Doc::sParameterSummary(double reference) const
{
    QStringList out;
    if (!a_extraction || !a_extraction->ok() || !(a_solvedLength > 0)) return out;
    QString why;
    const QList<double> sweep = studySweep(a_model, &why);
    if (sweep.isEmpty()) {
        if (!why.isEmpty()) out << why;
        return out;
    }
    const double f = sweep.last();
    const auto dB = [](std::complex<double> s) { return 20 * std::log10(std::max(1e-300, std::abs(s))); };
    double slowest = 0;   // m/s: the slowest mode's, for where the S parameters first turn over
    const int nets = int(a_extraction->names.size());
    // What is no uniform line has no S parameters as one: said, and where
    // its capacitance stops being the whole story.
    if (!a_extraction->perMetre.fromMiddle) {
        out << tr("No uniform line, so no S parameters as one: the full-wave solve gives its ports' S.");
        const QuasiStaticLimit limit = quasiStaticLimit(a_model.solveStack(), a_mesh ? *a_mesh : Mesh(), 1e-6, 0, 0, nets, false);
        if (limit.frequency > 0)
            out << tr("Its capacitance is quasi-static to about %1 GHz (%2, eps_r %3).")
                       .arg(limit.frequency / 1e9, 0, 'g', 3)
                       .arg(limit.what)
                       .arg(limit.epsilonMax, 0, 'g', 3);
        return out;
    }
    // The lines are the signals - every net where none is a return.
    const QList<int> signalNets = a_extraction->signalNets();
    const int lines = int(signalNets.size());
    if (lines > 1) {
        // A coupled set as its 2N-port: the near ends first, then the far
        // ends, so that line 1's through is S(N+1, 1) and what it puts on
        // line 2 is S(2, 1) at the near end and S(N+2, 1) at the far.
        const fem::CoupledLines cl = asCoupledLines(*a_extraction, a_solvedLength, f);
        if (!cl.error.isEmpty()) return out;
        const double z = reference > 0 ? reference : 50.0;
        const std::vector<std::vector<std::complex<double>>> sm = fem::coupledSParameters(cl, a_solvedLength, z);
        const std::size_t n = std::size_t(lines);
        if (sm.size() != 2 * n || cl.names.size() != lines) return out;
        out << tr("%1 as a %2-port into %3 Ohm at %4 GHz: %5 through S%6,1 %7 dB; onto %8 S2,1 %9 dB at the near end, "
                  "S%10,1 %11 dB at the far.")
                   .arg(cl.names.join(QStringLiteral(", ")))
                   .arg(2 * lines)
                   .arg(z, 0, 'g', 4)
                   .arg(f / 1e9, 0, 'g', 3)
                   .arg(cl.names.at(0))
                   .arg(lines + 1)
                   .arg(dB(sm[n][0]), 0, 'f', 2)
                   .arg(cl.names.at(1))
                   .arg(dB(sm[1][0]), 0, 'f', 1)
                   .arg(lines + 2)
                   .arg(dB(sm[n + 1][0]), 0, 'f', 1);
        for (const fem::LineMode& m : cl.modes)
            if (m.nEff > 0) slowest = slowest > 0 ? std::min(slowest, kLightSpeed / m.nEff) : kLightSpeed / m.nEff;
    } else {
        const int index = signalNets.value(0, 0);
        const fem::LineRLGC line = asLine(*a_extraction, index, a_solvedLength, f);
        if (!line.error.isEmpty()) return out;
        // Into ports of its own impedance, which is the match a user is
        // looking for - or into the reference asked for, said as such
        // with its own impedance beside it.
        const double own = line.Zc.real();
        if (!(own > 0)) return out;
        const double z = reference > 0 ? reference : own;
        const std::array<std::complex<double>, 4> sp = fem::lineSParameters(line, a_solvedLength, z);
        out << (reference > 0 ? tr("%1 as a two-port into %2 Ohm at %3 GHz: S11 %4 dB, S21 %5 dB at %6°; its own Zc is "
                                   "%7 Ohm.")
                                    .arg(a_extraction->names.at(index))
                                    .arg(z, 0, 'g', 4)
                                    .arg(f / 1e9, 0, 'g', 3)
                                    .arg(dB(sp[0]), 0, 'f', 1)
                                    .arg(dB(sp[1]), 0, 'f', 2)
                                    .arg(std::arg(sp[1]) * 180 / M_PI, 0, 'f', 1)
                                    .arg(own, 0, 'g', 4)
                              : tr("%1 as a two-port into its own %2 Ohm at %3 GHz: S11 %4 dB, S21 %5 dB at %6°.")
                                    .arg(a_extraction->names.at(index))
                                    .arg(z, 0, 'g', 4)
                                    .arg(f / 1e9, 0, 'g', 3)
                                    .arg(dB(sp[0]), 0, 'f', 1)
                                    .arg(dB(sp[1]), 0, 'f', 2)
                                    .arg(std::arg(sp[1]) * 180 / M_PI, 0, 'f', 1));
        slowest = slowestVelocity(*a_extraction, index, a_solvedLength);
    }
    if (out.isEmpty()) return out;
    // And where the quasi-static answer stops being the whole story,
    // which is the one thing a caller must not have to guess at.
    const QuasiStaticLimit limit =
        quasiStaticLimit(a_model.solveStack(), a_mesh ? *a_mesh : Mesh(), 1e-6, slowest, a_solvedLength, nets);
    if (limit.frequency > 0) {
        out << tr("Quasi-static to about %1 GHz (%2, eps_r %3): above that a mode other than quasi-TEM appears and "
                  "none of this is the whole story.")
                   .arg(limit.frequency / 1e9, 0, 'g', 3)
                   .arg(limit.what)
                   .arg(limit.epsilonMax, 0, 'g', 3);
        if (f > limit.frequency)
            out << tr("The study's own %1 GHz is above that: the numbers are extrapolated, not solved.")
                       .arg(f / 1e9, 0, 'g', 3);
    }
    if (limit.resonance > 0)
        out << tr("This %1 µm of line is a half wave at %2 GHz, which is where its S parameters first turn over.")
                   .arg(a_solvedLength * 1e6, 0, 'g', 4)
                   .arg(limit.resonance / 1e9, 0, 'g', 3);
    return out;
}

namespace {

/// The Touchstone export of \a model known by \a tag, or null.
const Node* touchstoneNode(const qucs_s::rf25::Model& model, const QString& tag)
{
    const Node* node = model.root.find(tag);
    if (node == nullptr || node->type != QLatin1String("rf_touchstone")) return nullptr;
    return node;
}

/// The Equivalent circuit export of \a model known by \a tag, or null.
const Node* circuitNode(const qucs_s::rf25::Model& model, const QString& tag)
{
    const Node* node = model.root.find(tag);
    if (node == nullptr || node->type != QLatin1String("rf_circuit")) return nullptr;
    return node;
}

} // namespace

bool RF25Doc::isLayoutExport(const QString& tag) const
{
    const Node* node = a_model.root.find(tag);
    return node != nullptr
           && (node->type == QLatin1String("rf_mp3d") || node->type == QLatin1String("rf_palace") || node->type == QLatin1String("rf_gds")
               || node->type == QLatin1String("rf_dxf"));
}

QString RF25Doc::exportPath(const QString& tag) const
{
    const QDir dir = a_DocName.isEmpty() ? QDir(QucsSettings.QucsWorkDir) : QFileInfo(a_DocName).absoluteDir();
    const QString stem = a_DocName.isEmpty() ? QStringLiteral("model") : QFileInfo(a_DocName).completeBaseName();
    // The model's shapes: the node's file, else <model>_<tag> beside it, of
    // its kind's suffix.
    if (isLayoutExport(tag)) {
        const Node* node = a_model.root.find(tag);
        const QString suffix = node->type == QLatin1String("rf_mp3d")     ? QStringLiteral("qfem3d")
                               : node->type == QLatin1String("rf_palace") ? QStringLiteral("json")
                               : node->type == QLatin1String("rf_gds")    ? QStringLiteral("gds")
                                                                          : QStringLiteral("dxf");
        const QString named = textOf(*node, QStringLiteral("file")).trimmed();
        if (named.isEmpty()) return QDir::cleanPath(dir.absoluteFilePath(QStringLiteral("%1_%2.%3").arg(stem, tag, suffix)));
        const QFileInfo info(named);
        return info.isAbsolute() ? info.absoluteFilePath() : QDir::cleanPath(dir.absoluteFilePath(named));
    }
    // An equivalent circuit: the node's file, else a part beside the model.
    if (const Node* circuit = circuitNode(a_model, tag)) {
        const QString named = textOf(*circuit, QStringLiteral("file")).trimmed();
        if (named.isEmpty()) return QDir::cleanPath(dir.absoluteFilePath(QStringLiteral("%1_%2.sch").arg(stem, tag)));
        const QFileInfo info(named);
        return info.isAbsolute() ? info.absoluteFilePath() : QDir::cleanPath(dir.absoluteFilePath(named));
    }
    const Node* node = touchstoneNode(a_model, tag);
    if (node == nullptr) return {};
    const QString named = textOf(*node, QStringLiteral("file")).trimmed();
    if (!named.isEmpty()) {
        const QFileInfo info(named);
        return info.isAbsolute() ? info.absoluteFilePath() : QDir::cleanPath(dir.absoluteFilePath(named));
    }
    // Named nothing: beside the model, with as many ports as it writes - a
    // full-wave solve's own, or a quasi-static solve's line or lines.
    const bool coupled = textOf(*node, QStringLiteral("of")) == QLatin1String("coupled");
    const int lines = a_extraction ? int(a_extraction->signalNets().size()) : 1;
    const int ports = a_fullWave && a_fullWave->ok() ? int(a_fullWave->portNames.size())
                      : coupled                       ? 2 * std::max(1, lines)
                                                      : 2;
    return QDir::cleanPath(dir.absoluteFilePath(QStringLiteral("%1_%2.s%3p").arg(stem, tag).arg(ports)));
}

bool RF25Doc::exportRequest(const QString& tag, ExportRequest* what, QString* error) const
{
    if (error != nullptr) error->clear();
    const Node* node = touchstoneNode(a_model, tag);
    if (node == nullptr) {
        if (error != nullptr) *error = tr("There is no Touchstone export called %1 in this model.").arg(tag);
        return false;
    }
    ExportRequest out;
    out.coupled = textOf(*node, QStringLiteral("of")) == QLatin1String("coupled");
    out.net = textOf(*node, QStringLiteral("net")).trimmed();
    bool ok = true;
    out.impedance = numberOf(*node, QStringLiteral("impedance"), a_model, 50.0, &ok);
    if (!ok) {
        if (error != nullptr) *error = tr("The export's reference impedance is not a number.");
        return false;
    }
    out.length = numberOf(*node, QStringLiteral("length"), a_model, 0.0, &ok);
    if (!ok) {
        if (error != nullptr) *error = tr("The export's length is not a number.");
        return false;
    }
    out.version2 = textOf(*node, QStringLiteral("version")) == QLatin1String("2.0");
    out.mixed = textOf(*node, QStringLiteral("modes")) == QLatin1String("mixed");
    if (what != nullptr) *what = out;
    return true;
}

namespace {

/// \a text, Touchstone 1.1 of \a ports ports at \a frequencies
/// frequencies, every port into the one reference its option line gives,
/// made Touchstone 2.0: [Version] before the option line, the keywords
/// after it - [Reference] giving every port that one - and [End]. Its data
/// stay as 1.1 writes them, four pairs to a line, which 2.0 allows.
QString touchstone2From(const QString& text, int ports, int frequencies)
{
    const bool first = text.startsWith(QLatin1Char('#'));
    const qsizetype option = first ? 0 : text.indexOf(QLatin1String("\n#")) + 1;
    const qsizetype data = first || option > 0 ? text.indexOf(QLatin1Char('\n'), option) + 1 : 0;
    if (data <= 0) return text;
    // (# Hz S RI R <z>: the reference as the option line writes it.)
    const QString reference = text.mid(option, data - option).trimmed().section(QLatin1Char(' '), -1);
    QStringList references;
    for (int p = 0; p < ports; ++p) references << reference;
    QString keywords = QStringLiteral("[Number of Ports] %1\n").arg(ports);
    if (ports == 2) keywords += QStringLiteral("[Two-Port Data Order] 21_12\n");
    keywords += QStringLiteral("[Number of Frequencies] %1\n[Reference] %2\n[Network Data]\n")
                    .arg(frequencies)
                    .arg(references.join(QLatin1Char(' ')));
    return text.left(option) + QStringLiteral("[Version] 2.0\n") + text.mid(option, data - option) + keywords + text.mid(data)
           + QStringLiteral("[End]\n");
}

} // namespace

QString RF25Doc::exportText(const QString& tag, QString* error) const
{
    if (const Node* node = circuitNode(a_model, tag)) {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const std::optional<EquivalentCircuit> circuit
            = equivalentCircuit(error, textOf(*node, QStringLiteral("from")).trimmed().isEmpty() ? nan : numberOf(*node, QStringLiteral("from"), a_model, nan),
                                textOf(*node, QStringLiteral("to")).trimmed().isEmpty() ? nan : numberOf(*node, QStringLiteral("to"), a_model, nan));
        if (!circuit) return {};
        if (error != nullptr) error->clear();
        return circuitText(*circuit, exportPath(tag), textOf(*node, QStringLiteral("name")).trimmed());
    }
    ExportRequest what;
    if (!exportRequest(tag, &what, error)) return {};
    return exportText(what, error);
}

std::optional<EquivalentCircuit> RF25Doc::equivalentCircuit(QString* error, double from, double to) const
{
    const auto none = [error](const QString& why) {
        if (error != nullptr) *error = why;
        return std::optional<EquivalentCircuit>();
    };
    if (!a_fullWave || !a_fullWave->ok())
        return none(tr("An equivalent circuit is fitted to a full-wave solve of the ports: solve the model full-wave first."));
    // (Its window's frequencies, to a part in a billion at its ends.)
    QList<double> fs;
    QList<QList<QList<std::complex<double>>>> s;
    for (int k = 0; k < a_fullWave->frequencies.size(); ++k) {
        const double f = a_fullWave->frequencies.at(k);
        // (A sweep's 0 Hz left out: a circuit is fitted above it.)
        if (!(f > 0)) continue;
        if (std::isfinite(from) && f < from * (1 - 1e-9)) continue;
        if (std::isfinite(to) && f > to * (1 + 1e-9)) continue;
        fs << f;
        s << a_fullWave->s.at(k);
    }
    if (fs.isEmpty())
        return none(tr("No frequency of the solve's (%1 to %2 GHz) is from %3 to %4 GHz.")
                        .arg(a_fullWave->frequencies.first() / 1e9, 0, 'g', 6)
                        .arg(a_fullWave->frequencies.last() / 1e9, 0, 'g', 6)
                        .arg(std::isfinite(from) ? QString::number(from / 1e9, 'g', 6) : QStringLiteral("…"),
                             std::isfinite(to) ? QString::number(to / 1e9, 'g', 6) : QStringLiteral("…")));
    EquivalentCircuit c = fitCircuit(a_fullWave->portNames, fs, s, a_fullWave->references);
    if (!c.ok()) return none(c.problems.join(QLatin1Char(' ')));
    return c;
}

QString RF25Doc::circuitText(const EquivalentCircuit& circuit, const QString& path, const QString& name) const
{
    // What it is, of what, by what, and how well - in its comment.
    const QString model = a_DocName.isEmpty() ? tr("an RF 2.5D model") : QFileInfo(a_DocName).fileName();
    QStringList comment;
    comment << tr("An equivalent circuit of %1, fitted to its full-wave solve by Qucs-S %2.").arg(model, misc::buildName());
    comment << circuit.lines;
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QLatin1String("sch"))
        return schematicOf(circuit, comment, QFileInfo(path).completeBaseName(), QucsSettings.ComponentSymbols == qucs_s::symbols::US);
    // (A SPICE name: letters, digits and underscores.)
    QString sub = name.isEmpty() ? (a_DocName.isEmpty() ? QStringLiteral("model") : QFileInfo(a_DocName).completeBaseName()) : name;
    sub.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_]")), QStringLiteral("_"));
    if (sub.isEmpty() || sub.at(0).isDigit()) sub.prepend(QLatin1Char('x'));
    return spiceOf(circuit, sub, comment);
}

QString RF25Doc::exportText(const ExportRequest& what, QString* error) const
{
    const auto refuse = [error](const QString& why) {
        if (error != nullptr) *error = why;
        return QString();
    };
    if (error != nullptr) error->clear();
    // A full-wave solve's ports, whatever the export's Of says - that is a
    // choice among a quasi-static solve's lines, and the S of a full-wave
    // solve is its ports'.
    if (a_fullWave && a_fullWave->ok()) {
        if (!(what.impedance > 0))
            return refuse(tr("A reference impedance of %1 Ohm is none.").arg(what.impedance, 0, 'g', 4));
        QStringList comments;
        comments << tr("%1, an RF 2.5D model of Qucs-S").arg(QFileInfo(a_DocName).fileName());
        comments << tr("Full wave: the mixed-potential integral equation on the mesh, the retarded Green's functions of "
                       "the stack");
        for (const QString& line : a_fullWave->portsSaid) comments << line;
        comments << returnSharesOf(*a_fullWave);
        // Where each reference plane is, and a port's feed shorter than its
        // field reaches - in the file that is cascaded long after the
        // solve's warnings are gone.
        comments << deembeddingNotes(*a_fullWave);
        for (const QString& line : a_waveNotes) comments << line;
        // A differential pair's modes are Touchstone 2.0's alone.
        if (what.mixed) {
            if (a_fullWave->pairs.isEmpty())
                return refuse(tr("Mixed modes are of differential pairs, and the solve has none: pair two ports (a port's "
                                 "Pair with) and solve again."));
            comments << tr("Each port into its own reference, as [Reference] says");
            return touchstone2Of(*a_fullWave, comments, true);
        }
        if (what.version2) {
            comments << tr("Each port into its own reference, as [Reference] says");
            return touchstone2Of(*a_fullWave, comments);
        }
        comments << tr("Every port into %1 Ohm here, whatever its own reference").arg(what.impedance, 0, 'g', 4);
        return touchstoneOf(*a_fullWave, what.impedance, comments);
    }
    if (!a_extraction || !a_extraction->ok())
        return refuse(a_solveProblem.isEmpty() ? tr("Nothing is solved yet: Solve the model first.") : a_solveProblem);
    if (what.mixed)
        return refuse(tr("Mixed modes are of a full-wave solve's differential pairs: a quasi-static solve's coupled lines "
                         "are written by their nets."));
    QString why;
    const QList<double> sweep = studySweep(a_model, &why);
    if (sweep.isEmpty()) return refuse(why.isEmpty() ? tr("The study asks for no frequencies to write.") : why);
    if (!(what.impedance > 0))
        return refuse(tr("A reference impedance of %1 Ohm is none.").arg(what.impedance, 0, 'g', 4));
    const double length = what.length > 0 ? what.length : a_solvedLength;
    if (!(length > 0))
        return refuse(tr("A line's S parameters are of a length of it: the solve found none, so give the export one."));

    QStringList comments;
    comments << tr("%1, an RF 2.5D model of Qucs-S").arg(QFileInfo(a_DocName).fileName());
    comments << tr("Quasi-static: C and C0 from a charge solve, L from C0, R from the metal's surface impedance, G "
                   "from the dielectrics' loss");
    // (Into the export's own reference, which is what its data are of.)
    for (const QString& line : sParameterSummary(what.impedance)) comments << line;

    if (what.coupled) {
        const fem::CoupledSweep cs = coupledSweep(*a_extraction, length, sweep);
        if (!cs.error.isEmpty()) return refuse(cs.error);
        // (The signals' lines, against the returns where there are any.)
        QStringList lines;
        for (const int i : a_extraction->signalNets()) lines << a_extraction->names.at(i);
        comments << tr("Ports 1 to %1 are the near ends of %2, in that order; %3 to %4 their far ends")
                        .arg(lines.size())
                        .arg(lines.join(QStringLiteral(", ")))
                        .arg(lines.size() + 1)
                        .arg(2 * lines.size());
        const QString text = fem::touchstoneCoupled(cs, length, what.impedance, false, comments);
        return what.version2 ? touchstone2From(text, 2 * int(lines.size()), int(cs.points.size())) : text;
    }
    // One net, as a two-port: the one it names, or the first signal.
    int index = a_extraction->signalNets().value(0, 0);
    if (!what.net.isEmpty()) {
        index = int(a_extraction->names.indexOf(what.net));
        if (index < 0)
            return refuse(tr("There is no net called %1: the solve found %2.")
                              .arg(what.net, a_extraction->names.join(QStringLiteral(", "))));
    }
    const fem::LineSweep ls = lineSweep(*a_extraction, index, length, sweep);
    if (!ls.error.isEmpty()) return refuse(ls.error);
    comments << tr("Net %1, port 1 at its start").arg(a_extraction->names.value(index));
    const QString text = fem::touchstone(ls, length, what.impedance, comments);
    return what.version2 ? touchstone2From(text, 2, int(ls.points.size())) : text;
}

QString RF25Doc::overOwnFile(const QString& path) const
{
    // The same file however it is named - a link, another case on a disk
    // that does not tell them apart: std::filesystem::equivalent(), which is
    // false where either is not there.
    const auto same = [](const QString& a, const QString& b) {
        std::error_code ec;
        return std::filesystem::equivalent(std::filesystem::path(a.toStdU16String()), std::filesystem::path(b.toStdU16String()), ec) && !ec;
    };
    const QString layout = layoutFile();
    if (!layout.isEmpty() && (QDir::cleanPath(path) == QDir::cleanPath(layout) || same(path, layout)))
        return tr("%1 is the model's own layout: an export would write over it. Give the export another File.")
            .arg(QDir::toNativeSeparators(path));
    if (!a_DocName.isEmpty() && (QDir::cleanPath(path) == QDir::cleanPath(QFileInfo(a_DocName).absoluteFilePath()) || same(path, a_DocName)))
        return tr("%1 is the model itself: an export would write over it. Give the export another File.").arg(QDir::toNativeSeparators(path));
    return {};
}

QStringList RF25Doc::writeLayoutExport(const QString& tag, QStringList* said, QString* error) const
{
    const auto fail = [error](const QString& why) {
        if (error != nullptr) *error = why;
        return QStringList();
    };
    if (error != nullptr) error->clear();
    const Node* node = a_model.root.find(tag);
    if (!isLayoutExport(tag)) return fail(tr("There is no Multiphysics 3D, Palace EM, GDSII or DXF export called %1 in this model.").arg(tag));
    if (!a_processed)
        return fail(a_layoutProblem.isEmpty() ? tr("Its shapes are not made yet: its layout has not been read.") : a_layoutProblem);
    if (node->type == QLatin1String("rf_palace")) {
        // Its options as the node says them, each a length where it is one.
        PalaceOptions options;
        const auto length = [&](const QString& key, double* into) {
            if (textOf(*node, key).trimmed().isEmpty()) return true;
            bool ok = true;
            const double v = numberOf(*node, key, a_model, 0, &ok);
            if (!ok || !(v > 0)) return false;
            *into = v;
            return true;
        };
        if (!length(QStringLiteral("margin"), &options.margin) || !length(QStringLiteral("air"), &options.air)
            || !length(QStringLiteral("largest"), &options.largest) || !length(QStringLiteral("edges"), &options.edges))
            return fail(tr("The export's margin, air, largest element and elements at the edges are each a length above nought, or empty."));
        options.order = integerOf(*node, QStringLiteral("order"));
        options.sheets = textOf(*node, QStringLiteral("metals")) == QLatin1String("sheets");
        options.sides = textOf(*node, QStringLiteral("sides")) == QLatin1String("absorbing") ? QStringLiteral("absorbing") : QStringLiteral("perfect");
        options.solver = textOf(*node, QStringLiteral("solver")).isEmpty() ? QStringLiteral("default") : textOf(*node, QStringLiteral("solver"));
        bool ok = true;
        options.adaptiveTolerance = textOf(*node, QStringLiteral("adaptive_tolerance")).trimmed().isEmpty()
                                        ? 1e-3
                                        : numberOf(*node, QStringLiteral("adaptive_tolerance"), a_model, 1e-3, &ok);
        if (!ok || options.adaptiveTolerance < 0) return fail(tr("The export's adaptive tolerance is a number of nought or more."));
        return writePalace(exportPath(tag), options, said, error);
    }
    const LayoutExport shapes = layoutExportOf(a_model, *a_processed);
    if (!shapes.ok()) return fail(shapes.problems.join(QLatin1Char(' ')));
    const QString path = exportPath(tag);
    // (Never over the model's own files: a 3D model's .gds beside it, or a
    //  GDSII export's File, that is the layout read would replace it with
    //  its processed shapes, and the model would read its own output.)
    if (const QString why = overOwnFile(path); !why.isEmpty()) return fail(why);
    const QString madeBy = QStringLiteral("Qucs-S %1").arg(misc::buildName());
    const QString title = a_DocName.isEmpty() ? QStringLiteral("model") : QFileInfo(a_DocName).completeBaseName();
    QStringList notes = shapes.notes;
    QStringList written;
    const auto put = [&](const QString& where, const QByteArray& bytes) {
        QSaveFile file(where);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
            if (error != nullptr) *error = tr("%1 could not be written: %2.").arg(QDir::toNativeSeparators(where), file.errorString());
            return false;
        }
        written << where;
        return true;
    };
    if (node->type == QLatin1String("rf_dxf")) {
        // (Each layer coloured as this tab draws it.)
        QMap<QString, QColor> colours;
        const Stack stack = a_model.stack();
        for (int i = 0; i < stack.layers.size(); ++i) colours.insert(stack.layers.at(i).name, layerColor(i));
        if (!put(path, dxfOf(shapes, colours, madeBy))) return {};
    } else if (node->type == QLatin1String("rf_gds")) {
        QString why;
        if (!writeLayoutGds(shapes, path, QStringLiteral("TOP"), &why)) return fail(why);
        written << path;
    } else {
        // The 3D model, and the GDSII file it reads its shapes from beside
        // it, of its name.
        const QFileInfo info(path);
        const QString gds = info.completeBaseName() + QStringLiteral(".gds");
        const double nan = std::numeric_limits<double>::quiet_NaN();
        bool ok = true;
        const double margin = textOf(*node, QStringLiteral("margin")).trimmed().isEmpty()
                                  ? nan
                                  : numberOf(*node, QStringLiteral("margin"), a_model, nan, &ok);
        if (!ok || (std::isfinite(margin) && margin < 0)) return fail(tr("The export's margin is not a length of nought or more."));
        const QString gdsPath = info.absoluteDir().filePath(gds);
        if (const QString why = overOwnFile(gdsPath); !why.isEmpty()) return fail(why);
        const Mp3dExport three = mp3dOf(a_model, shapes, gds, title, margin, madeBy);
        if (!three.ok()) return fail(three.problems.join(QLatin1Char(' ')));
        notes << three.notes;
        // The shapes first: an open 3D tab then builds the new model on its
        // new shapes once, and a .gds that cannot be written leaves the
        // .qfem3d as it was. (The .qfem3d first in what is returned.)
        QString why;
        if (!writeLayoutGds(shapes, gdsPath, QStringLiteral("TOP"), &why)) return fail(why);
        if (!put(path, three.json)) return {};
        written = QStringList{path, gdsPath};
    }
    if (said != nullptr) *said = notes;
    return written;
}

QStringList RF25Doc::writePalace(const QString& path, const PalaceOptions& options, QStringList* said, QString* error) const
{
    const auto fail = [error](const QString& why) {
        if (error != nullptr) *error = why;
        return QStringList();
    };
    if (error != nullptr) error->clear();
    if (!a_processed)
        return fail(a_layoutProblem.isEmpty() ? tr("Its shapes are not made yet: its layout has not been read.") : a_layoutProblem);
    const QFileInfo info(path);
    const QString meshPath = info.absoluteDir().filePath(info.completeBaseName() + QStringLiteral(".msh"));
    for (const QString& where : {info.absoluteFilePath(), meshPath})
        if (const QString why = overOwnFile(where); !why.isEmpty()) return fail(why);
    // (An edge port drawn on a curve's edge taken onto it as the solve takes
    //  it: within the processing's largest move of an outline.)
    PalaceOptions how = options;
    if (!(how.portReach > 0)) how.portReach = a_processed->report.simplifiedMost + 0.002;
    const PalaceExport written =
        palaceExportOf(a_model, a_processed->conductors, how, info.completeBaseName(), QStringLiteral("Qucs-S %1").arg(misc::buildName()),
                       returnShapes());
    if (!written.ok()) return fail(written.problems.join(QLatin1Char(' ')));
    QStringList files;
    QString why;
    if (!writePalaceExport(written, info.absoluteFilePath(), &files, &why)) return fail(why);
    if (said != nullptr) *said = written.notes + written.portSaid;
    return files;
}

QString RF25Doc::writeExport(const QString& tag, QString* error, QStringList* said) const
{
    if (isLayoutExport(tag)) {
        const QStringList written = writeLayoutExport(tag, said, error);
        return written.value(0);
    }
    // (Where first: never over the model's own files, solved or not.)
    if (const QString over = overOwnFile(exportPath(tag)); !over.isEmpty()) {
        if (error != nullptr) *error = over;
        return {};
    }
    QString why;
    const QString text = exportText(tag, &why);
    if (!why.isEmpty()) {
        if (error != nullptr) *error = why;
        return {};
    }
    const QString path = exportPath(tag);
    if (path.isEmpty()) {
        if (error != nullptr) *error = tr("There is nowhere to write it: give the export a file.");
        return {};
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (error != nullptr) *error = tr("%1 could not be written: %2.").arg(path, file.errorString());
        return {};
    }
    file.write(text.toUtf8());
    file.close();
    if (error != nullptr) error->clear();
    return path;
}

QList<bool> RF25Doc::returnShapes() const
{
    // The nearest return conductors either side, past a signal
    // (returnNetsOf()) - each shape a return where the net of a cell inside it
    // is one.
    QList<bool> shapeReturns;
    if (!a_mesh || !a_processed) return shapeReturns;
    const QList<Conductor>& shapes = a_processed->conductors;
    QString problem;
    const QList<ReturnMark> marks = returnMarksOf(a_model, &problem);
    const Stack stack = a_model.solveStack();
    const QList<Net> nets = netsOf(*a_mesh, shapes, stack);
    const QList<bool> isReturn = returnNetsOf(nets, *a_mesh, shapes, stack, marks);
    if (!isReturn.contains(true)) return shapeReturns;
    for (const Conductor& shape : shapes) {
        const QRectF box = shape.outline.boundingRect();
        int net = -1;
        for (int i = 0; i < nets.size() && net < 0; ++i)
            for (const int c : nets.at(i).cells) {
                const MeshCell& cell = a_mesh->cells.at(c);
                if (cell.layer == shape.layer && box.contains(cell.centre) && shape.outline.containsPoint(cell.centre, Qt::OddEvenFill)) {
                    net = i;
                    break;
                }
            }
        shapeReturns << isReturn.value(net, false);
    }
    return shapeReturns;
}

HfssExport RF25Doc::hfssExport(const HfssOptions& options) const
{
    if (!a_processed) {
        HfssExport none;
        none.problems << (a_layoutProblem.isEmpty() ? tr("Its shapes are not made yet: its layout has not been read.") : a_layoutProblem);
        return none;
    }
    const QString name = getDocName();
    HfssOptions how = options;
    if (!name.isEmpty() && how.modelFolder.isEmpty()) how.modelFolder = QFileInfo(name).absolutePath();
    if (!(how.portReach > 0)) how.portReach = a_processed->report.simplifiedMost + 0.002;
    return hfssExportOf(a_model, a_processed->conductors, how, name.isEmpty() ? QStringLiteral("RF25") : QFileInfo(name).completeBaseName(),
                        QStringLiteral("Qucs-S %1").arg(misc::buildName()), returnShapes());
}

bool RF25Doc::exportStack(const QString& path, StackWritten* written, QString* error, bool ended) const
{
    const std::optional<StackFormat> format = stackFormatOf(path);
    if (!format) {
        if (error != nullptr) *error = tr("%1 is neither an XML stackup (.xml), an EMX process file (.proc) nor a drawing (.pdf).").arg(QFileInfo(path).fileName());
        return false;
    }
    const QString name = getDocName().isEmpty() ? QString() : QFileInfo(getDocName()).completeBaseName();
    const QString madeBy = QStringLiteral("Qucs-S %1").arg(misc::buildName());
    // The layers that end: those the layout gives shapes (Processed::
    // extents). A drawing showed every layer without end, a die's oxide
    // over a board as wide as the board.
    QStringList ends;
    if (a_processed)
        for (auto it = a_processed->extents.cbegin(); it != a_processed->extents.cend(); ++it)
            if (!it.value().isEmpty()) ends << it.key();
    StackWritten w = *format == StackFormat::Hfss ? hfssStackupOf(a_model, name, madeBy)
                     : *format == StackFormat::Emx ? emxProcessOf(a_model, name, madeBy)
                                                   : stackPdfOf(a_model, name, madeBy, ended ? ends : QStringList());
    if (*format == StackFormat::Pdf && w.ok()) {
        if (!ended && !ends.isEmpty())
            w.notes << tr("%1 drawn without end, as asked: in the model each is there only inside its shapes.").arg(ends.join(QStringLiteral(", ")));
        else if (ended && !a_processed)
            w.notes << tr("Its layout is not read yet: any layer with shapes is drawn without end.");
    }
    if (written != nullptr) *written = w;
    if (!w.ok()) {
        if (error != nullptr) *error = tr("The stack cannot be written as it stands: %1").arg(w.problems.join(QLatin1Char(' ')));
        return false;
    }
    const QByteArray bytes = w.bytes();
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        if (error != nullptr) *error = tr("%1 could not be written: %2.").arg(QDir::toNativeSeparators(path), file.errorString());
        return false;
    }
    return true;
}

bool RF25Doc::importStack(const QString& path, StackRead* read, QStringList* notes, QString* error)
{
    const std::optional<StackRead> r = stackFileRead(path, error);
    if (!r) return false;
    QStringList named;
    const Model changed = withStackOf(a_model, *r, &named);
    setModel(changed, tr("Import Stack"));
    if (read != nullptr) *read = *r;
    if (notes != nullptr) *notes = r->notes + named;
    return true;
}

QStringList RF25Doc::inductanceSummary() const
{
    QStringList out;
    if (!a_extraction || !a_extraction->ok()) return out;
    if (!a_inductance) {
        if (!a_portsSaid.isEmpty()) out << a_portsSaid;
        return out;
    }
    if (!a_inductance->ok()) {
        out << (a_inductance->problems.isEmpty() ? tr("The loop's inductance came to nothing.")
                                                 : a_inductance->problems.join(QStringLiteral(" ")));
        return out;
    }
    if (!a_portsSaid.isEmpty()) out << a_portsSaid;
    out << tr("The loop is %1 nH over %2 run(s) of current where its inductance outweighs its resistance; %3 nH "
              "and %4 Ohm at direct current.")
               .arg(a_inductance->l * 1e9, 0, 'g', 4)
               .arg(a_inductance->branches)
               .arg(a_inductance->lDc * 1e9, 0, 'g', 4)
               .arg(a_inductance->rDc, 0, 'g', 4);
    if (a_inductance->q > 0)
        out << tr("Q is %1 at %2 GHz, of that inductance over the resistance at direct current.")
                   .arg(a_inductance->q, 0, 'g', 3)
                   .arg(a_inductance->frequency / 1e9, 0, 'g', 3);
    return out;
}

QStringList RF25Doc::solvedLines() const
{
    return a_extraction ? a_extraction->lines : QStringList();
}

double RF25Doc::solvedLength() const
{
    return a_solvedLength;
}

void RF25Doc::pointerMoved(QPointF point, bool inside)
{
    a_drawnSaid.clear();
    // Where a drawing tool would put a corner: snapped, said, and the
    // polygon being drawn led to it.
    if (a_drawTool != DrawTool::None) {
        a_drawPointerIn = inside;
        if (inside) {
            a_drawPointer = drawSnapped(point);
            a_status->setText(tr("x = %1, y = %2 µm on %3%4")
                                  .arg(QString::number(a_drawPointer.x(), 'g', 7), QString::number(a_drawPointer.y(), 'g', 7), drawLayer(),
                                       a_drawTool == DrawTool::Polygon && !a_polygon.isEmpty()
                                           ? tr(" (corner %1; a double click, Enter or the first corner closes it)").arg(a_polygon.size() + 1)
                                           : QString()));
        }
        if (a_drawTool == DrawTool::Polygon && !a_polygon.isEmpty()) showDrawing();
        return;
    }
    if (!inside || !a_layout) {
        showProblems();
        return;
    }
    const QString where = tr("x = %1, y = %2")
                              .arg(qucs_s::layout::micrometres(*a_layout, point.x()),
                                   qucs_s::layout::micrometres(*a_layout, point.y()));
    const QString ruler = rulerSaid();
    a_status->setText(ruler.isEmpty() ? where : tr("%1 - %2").arg(ruler, where));
}

QString RF25Doc::rulerSaid() const
{
    if (!a_layout || a_view->rulers().isEmpty()) return QString();
    using qucs_s::layout::micrometres;
    const QLineF r = a_view->rulers().last();
    const QPointF d = r.p2() - r.p1();
    return tr("Ruler: %1 µm (dx %2, dy %3) from %4, %5 to %6, %7")
        .arg(micrometres(*a_layout, std::hypot(d.x(), d.y())), micrometres(*a_layout, d.x()), micrometres(*a_layout, d.y()),
             micrometres(*a_layout, r.p1().x()), micrometres(*a_layout, r.p1().y()), micrometres(*a_layout, r.p2().x()))
        .arg(micrometres(*a_layout, r.p2().y()));
}

QString RF25Doc::visibilityName(Visibility v)
{
    return v == Visibility::Hidden ? QStringLiteral("hidden") : v == Visibility::Frame ? QStringLiteral("frame") : QString();
}

RF25Doc::Visibility RF25Doc::visibilityOf(const QString& name)
{
    if (name == QLatin1String("hidden")) return Visibility::Hidden;
    if (name == QLatin1String("frame")) return Visibility::Frame;
    return Visibility::Shown;
}

bool RF25Doc::canHide(const QString& tag) const
{
    const Node* n = a_model.find(tag);
    return n != nullptr && qucs_s::rf25::canHide(*n);
}

RF25Doc::Visibility RF25Doc::visibility(const QString& tag) const
{
    const Node* n = a_model.find(tag);
    return n != nullptr && qucs_s::rf25::canHide(*n) ? visibilityOf(n->visibility) : Visibility::Shown;
}

bool RF25Doc::setVisibility(const QString& tag, Visibility v)
{
    if (!canHide(tag) || visibility(tag) == v) return false;
    const Node* n = a_model.find(tag);
    const QString what = v == Visibility::Hidden ? tr("Hide %1") : v == Visibility::Frame ? tr("Frame Only %1") : tr("Show %1");
    return editNode(tag, [name = visibilityName(v)](Node& node) { node.visibility = name; }, what.arg(nameOf(*n)));
}

bool RF25Doc::anyHidden() const
{
    return !layerVisibility(a_model).isEmpty();
}

bool RF25Doc::showAllLayers()
{
    if (!anyHidden()) return false;
    return setModel(withoutVisibility(a_model), tr("Show All"));
}

void RF25Doc::fillVisibilityMenu()
{
    QMenu* menu = a_visibilityButton->menu();
    menu->clear();
    // The layer chosen in the tree: the three states, its own checked.
    const bool layer = canHide(a_focus);
    const Visibility now = visibility(a_focus);
    auto* group = new QActionGroup(menu);
    const auto add = [&](const QString& text, const char* name, Visibility v) {
        QAction* a = menu->addAction(text);
        a->setObjectName(QLatin1String(name));
        a->setCheckable(true);
        a->setChecked(layer && now == v);
        a->setEnabled(layer);
        group->addAction(a);
        const QString tag = a_focus;
        connect(a, &QAction::triggered, this, [this, tag, v] { setVisibility(tag, v); });
    };
    add(tr("Show"), "rfVisibilityShow", Visibility::Shown);
    add(tr("Hide"), "rfVisibilityHide", Visibility::Hidden);
    add(tr("Frame Only"), "rfVisibilityFrame", Visibility::Frame);
    if (!layer) {
        QAction* why = menu->addAction(tr("Choose a layer of the stack in the tree for these"));
        why->setEnabled(false);
    }
    menu->addSeparator();
    QAction* all = menu->addAction(tr("Show All"), this, [this] { showAllLayers(); });
    all->setObjectName(QStringLiteral("rfVisibilityShowAll"));
    all->setEnabled(anyHidden());
    // Each layer by its name: checked where it is drawn, its outlines alone
    // said; a click hides a drawn one and shows a hidden one.
    const Node& stack = a_model.stackNode();
    if (!stack.children.empty()) menu->addSection(tr("Layers"));
    for (const Node& n : stack.children) {
        if (!qucs_s::rf25::canHide(n)) continue;
        const Visibility v = visibilityOf(n.visibility);
        QAction* a = menu->addAction(v == Visibility::Frame ? tr("%1 (frame only)").arg(nameOf(n)) : nameOf(n));
        a->setObjectName(QStringLiteral("rfVisibilityLayer_") + n.tag);
        a->setCheckable(true);
        a->setChecked(v != Visibility::Hidden);
        const QString tag = n.tag;
        connect(a, &QAction::triggered, this, [this, tag, v] { setVisibility(tag, v == Visibility::Hidden ? Visibility::Shown : Visibility::Hidden); });
    }
}

void RF25Doc::focusNode(const QString& tag)
{
    a_focus = tag;
    a_stack->setFocused(tag);
    if (const Node* n = a_model.find(tag); n != nullptr && (n->type == QLatin1String("rf_sweep") || n->type == QLatin1String("rf_optimization")))
        showAnalysis(tag);
    emit focusChanged(tag);
}
