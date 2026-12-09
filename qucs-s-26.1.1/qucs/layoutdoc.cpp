/*
 * layoutdoc.cpp - a GDSII or OASIS layout in a tab of Qucs-S: its cells
 *                 and layers beside it, panned and zoomed, measured and
 *                 searched
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "layoutdoc.h"

#include "apptheme.h"
#include "columnwidths.h"
#include "elidedlabel.h"
#include "gpurendering.h"
#ifdef QUCS_GPU_VIEW
#include "layoutrouterpanel.h"
#include "layoutstrokes.h"
#include "layoutviewgpu.h"
#endif
#include "links.h"
#include "misc.h"
#include "multiphysicsdoc.h"
#include "popupmenu.h"
#include "qucs.h"
#include "settings.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QBoxLayout>
#include <QClipboard>
#include <QColorDialog>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QComboBox>
#include <QTableWidget>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QSaveFile>
#include <QHeaderView>
#include <QIconEngine>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMap>
#include <QMenu>
#include <QMessageBox>
#include <QNativeGestureEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QPrinter>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QShortcut>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStatusBar>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QUrl>
#include <QWheelEvent>

#include <algorithm>
#include <numeric>
#include <cmath>
#include <limits>

using namespace qucs_s::layout;
namespace markup = qucs_s::markup;

namespace {

const char* const kSidebarKey = "LayoutViewer/sidebar";
const char* const kLabelsKey = "LayoutViewer/labels";
const char* const kBackgroundKey = "LayoutViewer/background";   // app, light or dark
const char* const kContrastKey = "LayoutViewer/contrast";       // the layers' colours adapted to it
const char* const kGridKey = "LayoutViewer/grid";
const char* const kGridStyleKey = "LayoutViewer/gridStyle";     // dots, lines or crosses
const char* const kLookKey = "LayoutViewer/lypLook";            // a .lyp drawn as klayout does, or the viewer's own way
const char* const kRecentKey = "LayoutViewer/recent";           // the layouts opened lately, the latest first

LayoutView::Theme themeNamed(const QString& name)
{
    if (name == QLatin1String("light")) return LayoutView::Theme::Light;
    if (name == QLatin1String("dark")) return LayoutView::Theme::Dark;
    return LayoutView::Theme::Application;
}

QString nameOf(LayoutView::Theme theme)
{
    switch (theme) {
    case LayoutView::Theme::Light: return QStringLiteral("light");
    case LayoutView::Theme::Dark: return QStringLiteral("dark");
    case LayoutView::Theme::Application: break;
    }
    return QStringLiteral("app");
}

LayoutView::GridStyle gridStyleNamed(const QString& name)
{
    if (name == QLatin1String("lines")) return LayoutView::GridStyle::Lines;
    if (name == QLatin1String("crosses")) return LayoutView::GridStyle::Crosses;
    return LayoutView::GridStyle::Dots;
}

QString nameOf(LayoutView::GridStyle style)
{
    switch (style) {
    case LayoutView::GridStyle::Lines: return QStringLiteral("lines");
    case LayoutView::GridStyle::Crosses: return QStringLiteral("crosses");
    case LayoutView::GridStyle::Dots: break;
    }
    return QStringLiteral("dots");
}

constexpr int AllLevels = 100;   // the depth box's "all"

// The toolbar's icons, drawn in the text's colour of the moment.
class GlyphIcon : public QIconEngine
{
public:
    enum Kind { Sidebar, Minus, Plus, Fit, Ruler, Text, Grid, Search, More, Close, Up, Down, Route, Reload, Picture };
    explicit GlyphIcon(Kind kind) : a_kind(kind) {}
    QIconEngine* clone() const override { return new GlyphIcon(a_kind); }
    void paint(QPainter* p, const QRect& rect, QIcon::Mode mode, QIcon::State) override
    {
        const QColor c = QApplication::palette().color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active,
                                                       QPalette::WindowText);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const qreal s = std::min(rect.width(), rect.height());
        p->translate(rect.center().x() - s / 2 + 0.5, rect.center().y() - s / 2 + 0.5);
        p->scale(s / 16.0, s / 16.0);
        p->setPen(QPen(c, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p->setBrush(Qt::NoBrush);
        switch (a_kind) {
        case Sidebar:
            p->drawRoundedRect(QRectF(2, 3, 12, 10), 1.5, 1.5);
            p->drawLine(QPointF(6, 3), QPointF(6, 13));
            break;
        case Minus: p->drawLine(QPointF(4, 8), QPointF(12, 8)); break;
        case Plus:
            p->drawLine(QPointF(4, 8), QPointF(12, 8));
            p->drawLine(QPointF(8, 4), QPointF(8, 12));
            break;
        case Fit:
            for (const QPolygonF& corner : {QPolygonF{QPointF(2, 6), QPointF(2, 2), QPointF(6, 2)},
                                            QPolygonF{QPointF(10, 2), QPointF(14, 2), QPointF(14, 6)},
                                            QPolygonF{QPointF(14, 10), QPointF(14, 14), QPointF(10, 14)},
                                            QPolygonF{QPointF(6, 14), QPointF(2, 14), QPointF(2, 10)}})
                p->drawPolyline(corner);
            p->drawRect(QRectF(5.5, 5.5, 5, 5));
            break;
        case Ruler:
            p->drawLine(QPointF(2, 12), QPointF(12, 2));
            p->drawLine(QPointF(2, 12), QPointF(4, 14));
            p->drawLine(QPointF(12, 2), QPointF(14, 4));
            for (qreal t : {0.3, 0.5, 0.7}) {
                const QPointF at(2 + 10 * t, 12 - 10 * t);
                p->drawLine(at, at + QPointF(1.5, 1.5));
            }
            break;
        case Text:
            p->drawLine(QPointF(3, 3), QPointF(13, 3));
            p->drawLine(QPointF(8, 3), QPointF(8, 13));
            break;
        case Grid:
            for (qreal at : {5.5, 10.5}) {
                p->drawLine(QPointF(at, 2), QPointF(at, 14));
                p->drawLine(QPointF(2, at), QPointF(14, at));
            }
            break;
        case Route:
            // Two pads joined by a line with a bend.
            p->drawRect(QRectF(1.5, 1.5, 4, 4));
            p->drawRect(QRectF(10.5, 10.5, 4, 4));
            p->drawPolyline(QPolygonF{QPointF(5.5, 3.5), QPointF(12.5, 3.5), QPointF(12.5, 10.5)});
            break;
        case Search:
            p->drawEllipse(QPointF(7, 7), 4, 4);
            p->drawLine(QPointF(10, 10), QPointF(13.5, 13.5));
            break;
        case More:
            p->setBrush(c);
            p->setPen(Qt::NoPen);
            for (qreal x : {4.0, 8.0, 12.0}) p->drawEllipse(QPointF(x, 8), 1.2, 1.2);
            break;
        case Close:
            p->drawLine(QPointF(5, 5), QPointF(11, 11));
            p->drawLine(QPointF(11, 5), QPointF(5, 11));
            break;
        case Reload: {
            // A circle's arrow, open at its top right, turning clockwise:
            // read again. (Its head at 60 degrees, (8 + 5.5 cos 60,
            // 8 - 5.5 sin 60), pointing on round the circle.)
            p->drawArc(QRectF(2.5, 2.5, 11, 11), 60 * 16, 300 * 16);
            const QPointF tip(10.75, 3.24);
            p->drawPolyline(QPolygonF{tip + QPointF(-1.1, -3.0), tip, tip + QPointF(-3.15, 0.56)});
            break;
        }
        case Picture:
            // A picture: its frame, hills and the sun.
            p->drawRoundedRect(QRectF(1.5, 2.5, 13, 11), 1.5, 1.5);
            p->drawPolyline(QPolygonF{QPointF(1.5, 12), QPointF(6, 7.5), QPointF(9, 10.5), QPointF(10.5, 9), QPointF(14.5, 13)});
            p->drawEllipse(QPointF(10.5, 5.75), 1.25, 1.25);
            break;
        case Up: p->drawPolyline(QPolygonF{QPointF(4, 10), QPointF(8, 6), QPointF(12, 10)}); break;
        case Down: p->drawPolyline(QPolygonF{QPointF(4, 6), QPointF(8, 10), QPointF(12, 6)}); break;
        }
        p->restore();
    }
    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        QPixmap pm(size);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        paint(&p, QRect(QPoint(0, 0), size), mode, state);
        return pm;
    }

private:
    Kind a_kind;
};

QIcon glyph(GlyphIcon::Kind kind)
{
    return QIcon(new GlyphIcon(kind));
}

QToolButton* toolButton(QWidget* parent, const QIcon& icon, const QString& tip)
{
    auto* b = new QToolButton(parent);
    b->setIcon(icon);
    b->setToolTip(tip);
    LayoutDoc::makeToolButton(b);
    return b;
}

// The depth: levels, or all of them.
class DepthBox : public QSpinBox
{
public:
    explicit DepthBox(QWidget* parent) : QSpinBox(parent)
    {
        setRange(0, AllLevels);
        setValue(AllLevels);
        setFocusPolicy(Qt::ClickFocus);
        setAccelerated(true);
    }

protected:
    QString textFromValue(int value) const override
    {
        return value >= AllLevels ? QCoreApplication::translate("LayoutDoc", "all") : QString::number(value);
    }
    int valueFromText(const QString& text) const override
    {
        bool ok = false;
        const int v = text.trimmed().toInt(&ok);
        return ok ? v : AllLevels;
    }
    QValidator::State validate(QString& text, int&) const override
    {
        const QString t = text.trimmed();
        if (t.isEmpty() || QCoreApplication::translate("LayoutDoc", "all").startsWith(t, Qt::CaseInsensitive))
            return QValidator::Intermediate;
        bool ok = false;
        const int v = t.toInt(&ok);
        return ok && v >= 0 && v <= AllLevels ? QValidator::Acceptable : QValidator::Invalid;
    }
};

// "1 text", "14 shapes": a number of things, in the locale's digits.
QString counted(quint64 n, const char* one, const char* many)
{
    return QCoreApplication::translate("LayoutDoc", n == 1 ? one : many).arg(QLocale().toString(n));
}

bool sameFound(const Found& a, const Found& b)
{
    return a.cell == b.cell && a.shape == b.shape && a.label == b.label && a.copy == b.copy && a.transform == b.transform
           && a.via == b.via;
}

// LayoutDoc::kLayoutProgram()'s search.
QString foundKLayout()
{
    QString found = QStandardPaths::findExecutable(QStringLiteral("klayout"));
    if (!found.isEmpty()) return found;
#if defined(Q_OS_MACOS)
    for (const QString& app : {QStringLiteral("/Applications/klayout.app"), QDir::homePath() + QStringLiteral("/Applications/klayout.app"),
                               QStringLiteral("/Applications/KLayout/klayout.app")}) {
        const QString exe = app + QStringLiteral("/Contents/MacOS/klayout");
        if (QFileInfo(exe).isExecutable()) return exe;
    }
#elif defined(Q_OS_WIN)
    found = QStandardPaths::findExecutable(QStringLiteral("klayout_app"));
    if (!found.isEmpty()) return found;
    for (const QString& dir : {qEnvironmentVariable("APPDATA") + QStringLiteral("/KLayout"),
                               qEnvironmentVariable("ProgramFiles") + QStringLiteral("/KLayout"),
                               qEnvironmentVariable("ProgramFiles(x86)") + QStringLiteral("/KLayout")}) {
        const QString exe = dir + QStringLiteral("/klayout_app.exe");
        if (QFileInfo(exe).isExecutable()) return exe;
    }
#endif
    return QString();
}

} // namespace

// ----------------------------------------------------------------------
// LayoutView

namespace qucs_s::layout {

LayoutView::LayoutView(QWidget* parent, gpu::Viewer gpuViewer) : QWidget(parent), a_gpuViewer(gpuViewer)
{
    connect(this, &LayoutView::drawingChanged, this, [this] { saveDrawing(); });
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(120, 80);
    // Drawn by the GPU as set, and when the setting changes (the layout
    // viewer's, or the setting a tab gives it: setGpuViewer()).
    setGpu(gpu::used(a_gpuViewer));
    connect(gpu::Notifier::instance(), &gpu::Notifier::changed, this, [this](gpu::Viewer viewer) {
        if (viewer == a_gpuViewer) setGpu(gpu::used(a_gpuViewer));
    });
    // KLayout's animations: a step a quarter second while a layer shown
    // scrolls or blinks.
    a_animation = new QTimer(this);
    a_animation->setInterval(AnimationStep);
    connect(a_animation, &QTimer::timeout, this, [this] {
        ++a_tick;
        invalidate();
    });
}

bool LayoutView::animating() const
{
    return std::any_of(a_styles.cbegin(), a_styles.cend(), [](const LayerStyle& s) { return s.klayout && s.visible && s.animation != 0; });
}

void LayoutView::setGpu(bool on)
{
#ifdef QUCS_GPU_VIEW
    if (on && !a_canvas && !a_gpuBroken && gpu::hindrance().isEmpty()) {
        a_canvas = new LayoutGpu(this);
        a_canvas->setGeometry(rect());
        a_canvas->show();
    } else if (!on && a_canvas) {
        delete a_canvas;
        a_canvas = nullptr;
    }
#else
    Q_UNUSED(on);
#endif
    invalidate();
}

void LayoutView::setGpuViewer(gpu::Viewer viewer)
{
    if (viewer == a_gpuViewer) return;
    a_gpuViewer = viewer;
    setGpu(gpu::used(viewer));
}

bool LayoutView::gpu() const
{
#ifdef QUCS_GPU_VIEW
    return a_canvas && !a_canvas->failed();
#else
    return false;
#endif
}

void LayoutView::canvasFailed()
{
#ifdef QUCS_GPU_VIEW
    a_gpuBroken = true;
    if (a_canvas) {
        a_canvas->deleteLater();
        a_canvas = nullptr;
    }
#endif
    invalidate();
}

void LayoutView::setLayout(std::shared_ptr<const Layout> layout)
{
    a_layout = std::move(layout);
    ++a_layoutGeneration;
    a_selection.reset();
    a_selectionOutline.clear();
    a_rulers.clear();
    a_cell = a_layout ? a_layout->mainCell() : -1;
    if (!a_highlights.isEmpty()) {
        a_highlights.clear();
        emit highlightsChanged();
    }
    invalidate();
}

void LayoutView::setStyles(const QVector<LayerStyle>& styles)
{
    a_styles = styles;
    if (animating() != a_animation->isActive()) {
        if (animating()) a_animation->start();
        else a_animation->stop();
    }
    invalidate();
}

void LayoutView::setCell(int cell)
{
    if (!a_layout || cell < 0 || cell >= a_layout->cells.size()) return;
    if (cell != a_cell && !a_highlights.isEmpty()) {
        a_highlights.clear();
        emit highlightsChanged();
    }
    a_cell = cell;
    a_selection.reset();
    a_selectionOutline.clear();
    emit selectionChanged();
    invalidate();
}

void LayoutView::setDepth(int depth)
{
    a_depth = std::max(0, depth);
    invalidate();
}

void LayoutView::setLabelsShown(bool shown)
{
    a_labels = shown;
    invalidate();
}

void LayoutView::setTheme(Theme theme)
{
    if (theme == a_theme) return;
    a_theme = theme;
    invalidate();
    emit colorsChanged();
}

void LayoutView::setColorsAdapted(bool adapted)
{
    if (adapted == a_adapted) return;
    a_adapted = adapted;
    invalidate();
    emit colorsChanged();
}

LayerStyle LayoutView::shownStyle(const LayerStyle& style) const
{
    return a_adapted ? standingOut(style, colors().background) : style;
}

void LayoutView::setGridShown(bool shown)
{
    if (shown == a_grid) return;
    a_grid = shown;
    invalidate();
}

void LayoutView::setGridStyle(GridStyle style)
{
    if (style == a_gridStyle) return;
    a_gridStyle = style;
    invalidate();
}

double LayoutView::gridStep() const
{
    // The least of 1, 2 and 5 times a power of ten that is far enough
    // apart.
    const double least = MinGridPixels / a_scale;
    const double decade = std::pow(10.0, std::floor(std::log10(least)));
    double step = decade * 10;
    for (double m : {1.0, 2.0, 5.0})
        if (decade * m >= least * (1 - 1e-9)) {
            step = decade * m;
            break;
        }
    return a_layout ? std::max(step, a_layout->dbu) : step;
}

double LayoutView::gridMajorStep() const
{
    return std::pow(10.0, std::floor(std::log10(gridStep()) + 1e-9) + 1);
}

LayoutView::Colors LayoutView::colors() const
{
    switch (a_theme) {
    case Theme::Light: return {QColor(255, 255, 255), QColor(32, 32, 32), QColor(80, 80, 80, 170), QColor(0, 110, 220)};
    case Theme::Dark: return {QColor(22, 22, 24), QColor(230, 230, 230), QColor(200, 200, 200, 150), QColor(90, 170, 255)};
    case Theme::Application: break;
    }
    QColor frames = palette().color(QPalette::Text);
    frames.setAlpha(150);
    return {palette().color(QPalette::Base), palette().color(QPalette::Text), frames, palette().color(QPalette::Highlight)};
}

void LayoutView::invalidate()
{
    a_dirty = true;
    a_netsStale = true;
    a_countStale = true;
    update();
}

RenderOptions LayoutView::renderOptions() const
{
    const Colors c = colors();
    RenderOptions o;
    o.cell = a_cell;
    o.depth = a_depth;
    o.device = QRectF(rect());
    o.toDevice = viewTransform(a_center, a_scale, o.device);
    o.styles = &a_styles;
    o.labels = a_labels;
    o.frames = c.frames;
    o.text = c.ink;
    if (a_adapted) o.background = c.background;
    o.canvas = c.background;
    o.tick = a_tick;
    return o;
}

const RenderStats& LayoutView::lastStats() const
{
    if (a_countStale || a_countedSize != size()) {
        a_counted = a_layout && a_cell >= 0 ? qucs_s::layout::countDrawn(*a_layout, renderOptions()) : RenderStats();
        a_countStale = false;
        a_countedSize = size();
    }
    return a_counted;
}

bool LayoutView::drawnInPart() const
{
#ifdef QUCS_GPU_VIEW
    if (a_canvas && !a_canvas->failed() && !a_canvas->cpuDraws()) return a_canvas->textsCut();
#endif
    return a_stats.incomplete;
}

void LayoutView::paintEvent(QPaintEvent*)
{
#ifdef QUCS_GPU_VIEW
    // (The canvas over the view draws it.)
    if (a_canvas) {
        a_canvas->update();
        return;
    }
#endif
    QPainter p(this);
    paintFrame(p, nullptr);
}

void LayoutView::setView(QPointF center, double scale)
{
    a_center = center;
    a_scale = std::clamp(scale, MinScale, MaxScale);
    a_fitted = false;
    invalidate();
    emit viewChanged();
}

void LayoutView::showRegion(const QRectF& region)
{
    if (region.isNull() && region.topLeft().isNull()) return;
    const double minSide = a_layout ? a_layout->dbu * 10 : 0.01;
    const double w = std::max(region.width(), minSide), h = std::max(region.height(), minSide);
    const double sx = std::max(1, width() - 24) / w, sy = std::max(1, height() - 24) / h;
    a_center = region.center();
    a_scale = std::clamp(std::min(sx, sy), MinScale, MaxScale);
    a_fitted = false;
    invalidate();
    emit viewChanged();
}

void LayoutView::fit()
{
    if (!a_layout || a_cell < 0) return;
    showRegion(a_layout->cells.at(a_cell).bounds);
    a_fitted = true;
}

void LayoutView::zoomBy(double factor, QPointF anchor)
{
    if (anchor.x() < 0) anchor = QPointF(width() / 2.0, height() / 2.0);
    const QPointF at = toLayout(anchor);
    const double scale = std::clamp(a_scale * factor, MinScale, MaxScale);
    const QPointF d((anchor.x() - width() / 2.0) / scale, -(anchor.y() - height() / 2.0) / scale);
    a_center = at - d;
    a_scale = scale;
    a_fitted = false;
    invalidate();
    emit viewChanged();
}

QRectF LayoutView::visibleRegion() const
{
    return QRectF(toLayout(QPointF(0, height())), toLayout(QPointF(width(), 0))).normalized();
}

QPointF LayoutView::toLayout(QPointF pixel) const
{
    return QPointF(a_center.x() + (pixel.x() - width() / 2.0) / a_scale, a_center.y() - (pixel.y() - height() / 2.0) / a_scale);
}

QPointF LayoutView::toPixel(QPointF point) const
{
    return QPointF(width() / 2.0 + (point.x() - a_center.x()) * a_scale, height() / 2.0 - (point.y() - a_center.y()) * a_scale);
}

void LayoutView::setMode(Mode mode)
{
    if (mode == a_mode) return;
    a_mode = mode;
    a_measuring = false;
    // A stroke being drawn is let go; what an eraser took is kept, for Undo.
    if (a_drag == Drag::Ink) {
        a_drag = Drag::None;
        a_stroke = markup::Stroke();
        update();
    } else if (a_drag == Drag::Erase) {
        a_drag = Drag::None;
        if (a_erased) a_drawing.changed(a_beforeErase);
        a_erased = false;
        emit drawingChanged();
    }
    if (a_drag == Drag::Box) {
        a_drag = Drag::None;
        a_zoomBox = QRect();
        update();
    }
    setCursor(mode == Mode::Select ? Qt::ArrowCursor : Qt::CrossCursor);
    emit modeChanged(mode);
}

void LayoutView::setOverlays(const QList<Overlay>& overlays)
{
    a_overlays = overlays;
    // (Drawn over the layout's picture, which is unchanged: no invalidate.)
    update();
}

void LayoutView::setUnderlays(const QList<Overlay>& underlays)
{
    a_underlays = underlays;
    // (Beneath the layout's picture, the CPU's cached: drawn again.)
    invalidate();
}

const QColor LayoutView::SketchColor = QColor(0x00, 0xa5, 0xb5);

void LayoutView::setSketch(const QString& cell, const QList<Sketch>& items)
{
    if (items.isEmpty()) a_sketch.remove(cell);
    else a_sketch.insert(cell, items);
    update();
    emit sketchChanged();
}

bool LayoutView::clearSketches()
{
    if (a_sketch.isEmpty()) return false;
    a_sketch.clear();
    update();
    emit sketchChanged();
    return true;
}

int LayoutView::setAddressed(const QList<int>& ids, bool addressed)
{
    const int changed = a_drawing.setAddressed(drawingPart(), ids, addressed);
    if (changed > 0) {
        update();
        emit drawingChanged();
    }
    return changed;
}

void LayoutView::paintSketch(QPainter& p, const Colors& c) const
{
    const QList<Sketch> items = a_sketch.value(drawingPart());
    if (items.isEmpty()) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    QFont font = p.font();
    font.setPixelSize(12);
    p.setFont(font);
    const QFontMetricsF fm(font);
    QColor paper = c.background;
    paper.setAlpha(225);
    for (const Sketch& item : items) {
        const QColor ink = item.color.isValid() ? item.color : SketchColor;
        QColor fill = ink;
        fill.setAlphaF(0.28);
        QPolygonF shown;
        for (const QPointF& pt : item.points) shown << toPixel(pt);
        if (shown.isEmpty()) continue;
        const auto card = [&](QPointF at, const QString& text) {
            if (text.isEmpty()) return;
            QRectF box(at + QPointF(6, -fm.height() - 4), QSizeF(fm.horizontalAdvance(text) + 8, fm.height() + 2));
            // (Kept in sight: to the left of its point near the right edge,
            //  below it near the top.)
            if (box.right() > width() - 4) box.moveRight(at.x() - 6);
            if (box.top() < 4) box.moveTop(at.y() + 6);
            p.setPen(QPen(ink, 1));
            p.setBrush(paper);
            p.drawRoundedRect(box, 3, 3);
            p.setPen(ink);
            p.drawText(box, Qt::AlignCenter, text);
        };
        switch (item.kind) {
        case Sketch::Kind::Polygon:
            p.setPen(QPen(ink, 2, Qt::DashLine));
            p.setBrush(fill);
            p.drawPolygon(shown);
            break;
        case Sketch::Kind::Path: {
            // As broad as it would be (flush ends, mitred), its outline
            // dashed and its spine fine.
            QPainterPath spine;
            spine.addPolygon(shown);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(fill, std::max(1.0, item.width * a_scale), Qt::SolidLine, Qt::FlatCap, Qt::MiterJoin));
            p.drawPath(spine);
            QPainterPathStroker stroker;
            stroker.setWidth(std::max(1.0, item.width * a_scale));
            stroker.setCapStyle(Qt::FlatCap);
            stroker.setJoinStyle(Qt::MiterJoin);
            p.setPen(QPen(ink, 1.5, Qt::DashLine));
            p.drawPath(stroker.createStroke(spine).simplified());
            p.setPen(QPen(ink, 1, Qt::DotLine));
            p.drawPath(spine);
            break;
        }
        case Sketch::Kind::Text:
            p.setPen(QPen(ink, 2));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(shown.first(), 3, 3);
            card(shown.first() + QPointF(0, fm.height() / 2), item.text);
            break;
        case Sketch::Kind::Arrow: {
            if (shown.size() < 2) break;
            const QPointF tail = shown.first(), tip = shown.last();
            const QLineF line(tail, tip);
            p.setPen(QPen(ink, 2));
            p.drawLine(line);
            if (line.length() > 0) {
                const QPointF way = (tip - tail) / line.length(), side(-way.y(), way.x());
                p.setBrush(ink);
                p.drawPolygon(QPolygonF{tip, tip - 10 * way + 5 * side, tip - 10 * way - 5 * side});
            }
            card(tail, item.text);
            break;
        }
        }
    }
    p.restore();
}

void LayoutView::setLegend(const Legend& legend)
{
    a_legend = legend;
    update();
}

void LayoutView::addRuler(const QLineF& ruler)
{
    a_rulers.append(ruler);
    update();
    emit rulersChanged();
}

QString LayoutView::drawingPart() const
{
    return a_layout && a_cell >= 0 && a_cell < a_layout->cells.size() ? a_layout->cells.at(a_cell).name : QString();
}

void LayoutView::addStroke(const markup::Stroke& stroke)
{
    if (stroke.points.isEmpty()) return;
    a_drawing.add(stroke);
    update();
    emit drawingChanged();
}

bool LayoutView::undoDrawing()
{
    if (!a_drawing.undo()) return false;
    update();
    emit drawingChanged();
    return true;
}

bool LayoutView::clearDrawing(bool all)
{
    if (!all && drawingPart().isEmpty()) return false;
    if (!a_drawing.clear(all ? QString() : drawingPart())) return false;
    update();
    emit drawingChanged();
    return true;
}

QJsonArray LayoutView::readDrawing(bool points) const
{
    QJsonArray out;
    if (!a_layout) return out;
    const Layout& layout = *a_layout;
    // What is seen: the layers shown, to the depth drawn, the texts if shown.
    QVector<bool> layers(layout.layers.size(), true);
    for (int i = 0; i < a_styles.size() && i < layers.size(); ++i) layers[i] = a_styles.at(i).visible;
    for (const QString& part : a_drawing.parts()) {
        const int cell = layout.cellIndex(part);
        if (cell < 0) continue;
        Query base;
        base.cell = cell;
        base.depth = a_depth;
        base.layers = layers;
        base.labels = a_labels;
        for (const QJsonValue& v : readStrokes(layout, base, a_drawing.on(part), points, a_layerNames.isEmpty() ? nullptr : &a_layerNames)) out.append(v);
    }
    return out;
}

void LayoutView::keepDrawingIn(const QString& path, bool read)
{
    a_drawingFile = path;
    if (path.isEmpty()) return;
    if (read && a_drawing.isEmpty()) {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonObject o = QJsonDocument::fromJson(file.readAll()).object();
            const QList<markup::Stroke> kept = markup::strokesOf(o.value(QLatin1String("strokes")).toArray());
            if (!kept.isEmpty()) {
                a_drawing.restore(kept);
                update();
                emit drawingChanged();
            }
        }
    } else {
        saveDrawing();   // (drawn before it had a file, or saved elsewhere: kept there now)
    }
}

void LayoutView::saveDrawing()
{
    if (a_drawingFile.isEmpty()) return;
    const auto kept = [this] {
        if (!a_drawingUnkept) return;
        a_drawingUnkept = false;
        emit drawingKept();
    };
    if (a_drawing.isEmpty()) {
        QFile::remove(a_drawingFile);
        kept();
        return;
    }
    QSaveFile file(a_drawingFile);
    const bool written = file.open(QIODevice::WriteOnly)
                         && file.write(QJsonDocument(QJsonObject{{QStringLiteral("format"), QStringLiteral("qucs-s pen strokes 1")},
                                                                 {QStringLiteral("strokes"), markup::strokesJson(a_drawing.strokes())}})
                                           .toJson(QJsonDocument::Indented))
                                > 0
                         && file.commit();
    if (written) {
        kept();
    } else if (!a_drawingUnkept || a_unkeptFile != a_drawingFile) {
        a_drawingUnkept = true;
        a_unkeptFile = a_drawingFile;
        emit drawingNotKept(tr("The pen's strokes cannot be kept in %1 (%2): they go when the tab is closed.")
                                .arg(QDir::toNativeSeparators(a_drawingFile), file.errorString()));
    }
}

void LayoutView::clearRulers()
{
    a_rulers.clear();
    a_measuring = false;
    update();
    emit rulersChanged();
}

void LayoutView::select(const std::optional<Found>& found)
{
    a_selection = found;
    a_selectionOutline = found && a_layout ? outlineOf(*a_layout, *found) : QPolygonF();
    update();
    emit selectionChanged();
}

double LayoutView::tolerance() const
{
    return 4.0 / a_scale;
}

QPointF LayoutView::snapped(QPointF point) const
{
    if (!a_layout || a_cell < 0) return point;
    return snap(*a_layout, queryHere(), point, tolerance() * 1.5, a_snapShapes);
}

Query LayoutView::queryHere() const
{
    Query q;
    q.cell = a_cell;
    q.depth = a_depth;
    q.labels = a_labels;
    q.layers.resize(a_layout ? a_layout->layers.size() : 0);
    for (int i = 0; i < q.layers.size(); ++i) q.layers[i] = i >= a_styles.size() || a_styles.at(i).visible;
    return q;
}

bool LayoutView::selectAt(QPointF pixel)
{
    if (!a_layout || a_cell < 0) return false;
    const QPointF at = toLayout(pixel);
    const double tol = tolerance();
    Query q = queryHere();
    q.region = QRectF(at - QPointF(tol, tol), QSizeF(2 * tol, 2 * tol));
    QList<QPair<double, Found>> under;
    int looked = 0;
    search(*a_layout, q, [&](const Found& f) {
        if (hits(*a_layout, f, at, tol)) {
            const QRectF b = outlineOf(*a_layout, f).boundingRect();
            under.append({f.isText() ? -1.0 : b.width() * b.height(), f});
        }
        return ++looked < 200000;
    });
    if (under.isEmpty()) {
        select(std::nullopt);
        return false;
    }
    // The smallest first; clicked again, the next one under it.
    std::stable_sort(under.begin(), under.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    int pick = 0;
    if (a_selection)
        for (int i = 0; i < under.size(); ++i)
            if (sameFound(under.at(i).second, *a_selection)) {
                pick = (i + 1) % under.size();
                break;
            }
    select(under.at(pick).second);
    return true;
}

QString LayoutView::rulerText(const QLineF& ruler) const
{
    if (!a_layout) return QString();
    const QPointF d = ruler.p2() - ruler.p1();
    return QCoreApplication::translate("LayoutDoc", "%1 µm").arg(micrometres(*a_layout, std::hypot(d.x(), d.y())));
}

QImage LayoutView::picture()
{
    return grab().toImage();
}

void LayoutView::paintFrame(QPainter& p, LayoutGpu* gl)
{
    const qreal ratio = devicePixelRatioF();
    const QSize pixels = (QSizeF(size()) * ratio).toSize();
    const Colors c = colors();
    // The GPU's: the grid by QPainter, the layers from its buffers - past
    // its budget, nothing drawn, the CPU's picture as without it.
    bool drawn = false;
#ifdef QUCS_GPU_VIEW
    if (gl) {
        gl->fillBackground(p, c.background);
        drawn = true;
        if (a_layout && a_cell >= 0) {
            if (a_grid) paintGrid(p, c);
            paintUnderlays(p, c);
            drawn = gl->drawLayout(p, nullptr);
            if (drawn) a_dirty = false;
        } else {
            paintUnderlays(p, c);
        }
    }
#else
    Q_UNUSED(gl);
#endif
    if (!drawn && (a_dirty || a_cache.size() != pixels)) {
        a_cache = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
        a_cache.setDevicePixelRatio(ratio);
        a_cache.fill(c.background);
        QPainter cached(&a_cache);
        if (a_layout && a_cell >= 0) {
            if (a_grid) paintGrid(cached, c);
            paintUnderlays(cached, c);
            a_stats = qucs_s::layout::render(cached, *a_layout, renderOptions());
            ++a_renders;
            // (what lastStats() would count: the same view)
            a_counted = a_stats;
            a_countStale = false;
            a_countedSize = size();
        } else {
            paintUnderlays(cached, c);
            a_stats = RenderStats();
        }
        a_dirty = false;
    }
    if (!drawn) p.drawImage(QPointF(0, 0), a_cache);
    paintOver(p, c, true);
    // (Told as it is drawn: the info line asked when the view changed,
    // before it was drawn, and said what the drawing before it was - "drawn
    // in part" kept once zoomed in, left out once zoomed out.)
    if (const bool part = drawnInPart(); part != a_wasInPart) {
        a_wasInPart = part;
        emit drawnInPartChanged();
    }
}

void LayoutView::setHighlights(const QList<NetHighlight>& nets)
{
    a_highlights = nets;
    a_netsStale = true;
    update();
    emit highlightsChanged();
}

QColor LayoutView::highlightColor(int n)
{
    // Strong, apart from one another on a light canvas and a dark one.
    static const QColor colors[] = {QColor(255, 140, 0), QColor(0, 170, 255), QColor(230, 40, 160), QColor(60, 200, 60),
                                    QColor(255, 215, 0), QColor(150, 90, 255), QColor(0, 210, 190), QColor(255, 70, 70)};
    return colors[std::size_t(n) % (sizeof(colors) / sizeof(colors[0]))];
}

void LayoutView::paintOverlays(QPainter& p, const Colors& c, const QList<Overlay>& overlays, int& drawn, int& leftOut) const
{
    if (!overlays.isEmpty()) {
        const QRectF seen = visibleRegion();
        // (A shape's box grown by a pixel: a line along x or y - a port's
        //  face - has a box of no width, which meets nothing.)
        const double pad = 1.0 / std::max(a_scale, MinScale);
        QVector<QPointF> dots;
        for (const Overlay& overlay : overlays) {
            if (!overlay.image.isNull() && overlay.imageAt.intersects(seen)) {
                const QRectF at = QRectF(toPixel(QPointF(overlay.imageAt.left(), overlay.imageAt.bottom())),
                                         toPixel(QPointF(overlay.imageAt.right(), overlay.imageAt.top())))
                                      .normalized();
                p.save();
                p.setRenderHint(QPainter::SmoothPixmapTransform);
                p.drawImage(at, overlay.image);
                p.restore();
            }
            if (overlay.line.isValid()) p.setPen(QPen(overlay.line, overlay.width));
            else p.setPen(Qt::NoPen);
            p.setBrush(overlay.fill.isValid() ? QBrush(overlay.fill) : QBrush(Qt::NoBrush));
            dots.clear();
            for (const QPolygonF& shape : overlay.shapes) {
                if (shape.size() < 2) continue;
                const QRectF box = shape.boundingRect();
                if (!box.adjusted(-pad, -pad, pad, pad).intersects(seen)) continue;
                if (drawn >= MostOverlayShapes) {
                    ++leftOut;
                    continue;
                }
                ++drawn;
                // Smaller than two pixels: a point, which is what a cell
                // of a fine mesh is at this scale, and far cheaper than a
                // polygon of its own.
                if (box.width() * a_scale < 2 && box.height() * a_scale < 2) {
                    dots << toPixel(box.center());
                    continue;
                }
                QPolygonF shown;
                shown.reserve(shape.size());
                for (const QPointF& pt : shape) shown << toPixel(pt);
                p.drawPolygon(shown);
            }
            if (!dots.isEmpty()) {
                // (A filled overlay's points are its fill's colour.)
                p.setPen(QPen(overlay.fill.isValid() ? overlay.fill : overlay.line, std::max(1.4, overlay.width)));
                p.drawPoints(dots.constData(), int(dots.size()));
            }
            paintLabels(p, c, overlay);
        }
    }
}

void LayoutView::paintUnderlays(QPainter& p, const Colors& c) const
{
    if (a_underlays.isEmpty()) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    int drawn = 0, leftOut = 0;
    paintOverlays(p, c, a_underlays, drawn, leftOut);
    p.restore();
}

void LayoutView::paintNets(QPainter& p, const Colors& c) const
{
    // Nets lit: the layout dimmed under them, each net in its colour.
    QColor veil = c.background;
    veil.setAlpha(170);
    p.fillRect(rect(), veil);
    const QRectF seen = visibleRegion();
    for (const NetHighlight& net : std::as_const(a_highlights)) {
        QColor fill = net.color;
        fill.setAlpha(150);
        p.setPen(QPen(net.color, 1.5));
        p.setBrush(fill);
        for (const QPolygonF& shape : net.shapes) {
            if (shape.size() < 2 || !shape.boundingRect().intersects(seen)) continue;
            QPolygonF shown;
            shown.reserve(shape.size());
            for (const QPointF& pt : shape) shown << toPixel(pt);
            p.drawPolygon(shown);
        }
    }
}

void LayoutView::paintOver(QPainter& p, const Colors& c, bool screen)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    // The lit nets: on the screen drawn again only when the view or the nets
    // change - a ruler dragged over a net of 100,000 shapes drew them all at
    // each move, a fifth of a second.
    if (!a_highlights.isEmpty() && screen) {
        const qreal ratio = devicePixelRatioF();
        const QSize pixels = (QSizeF(size()) * ratio).toSize();
        if (a_netsStale || a_netCache.size() != pixels || a_netCache.devicePixelRatio() != ratio) {
            a_netCache = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
            a_netCache.setDevicePixelRatio(ratio);
            a_netCache.fill(Qt::transparent);
            QPainter nets(&a_netCache);
            nets.setRenderHint(QPainter::Antialiasing);
            paintNets(nets, c);
            a_netsStale = false;
            ++a_netRenders;
        }
        p.drawImage(QPointF(0, 0), a_netCache);
    } else if (!a_highlights.isEmpty()) {
        paintNets(p, c);
    } else {
        a_netCache = QImage();
    }
    if (a_grid && a_layout && a_cell >= 0) paintScale(p, c);
    // What is selected.
    if (!a_selectionOutline.isEmpty()) {
        QPen pen(c.highlight, 2);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        QPolygonF shown;
        for (const QPointF& pt : a_selectionOutline) shown << toPixel(pt);
        if (a_selection && a_selection->isText()) p.drawEllipse(shown.first(), 6, 6);
        else p.drawPolygon(shown);
    }
    // What another tab makes of the layout: drawn over it, in the order
    // given. Only what is in sight, and no more shapes than the budget.
    a_overlayDrawn = 0;
    a_overlayLeftOut = 0;
    paintOverlays(p, c, a_overlays, a_overlayDrawn, a_overlayLeftOut);
    // What Claude drew over the cell to show what it means to do.
    paintSketch(p, c);
    // The scale of what the overlays colour, in the top right corner (the
    // bottom left is the scale bar's).
    if (!a_legend.isEmpty()) {
        QFont font = p.font();
        font.setPixelSize(11);
        p.setFont(font);
        const QFontMetricsF fm(font);
        const double bar = 160, high = 10, pad = 6;
        const double textHeight = fm.height();
        const QRectF box(width() - 10 - (bar + 2 * pad), 10, bar + 2 * pad, pad * 3 + textHeight * 2 + high);
        QColor paper = c.background;
        paper.setAlpha(225);
        p.setPen(QPen(c.ink, 0.8));
        p.setBrush(paper);
        p.drawRoundedRect(box, 3, 3);
        p.setPen(c.ink);
        p.drawText(QPointF(box.left() + pad, box.top() + pad + fm.ascent()), fm.elidedText(a_legend.title, Qt::ElideRight, bar));
        QLinearGradient ramp(box.left() + pad, 0, box.left() + pad + bar, 0);
        const int n = int(a_legend.ramp.size());
        for (int i = 0; i < n; ++i) ramp.setColorAt(n > 1 ? double(i) / (n - 1) : 0.0, a_legend.ramp.at(i));
        const QRectF strip(box.left() + pad, box.top() + pad + textHeight + pad / 2, bar, high);
        p.setPen(Qt::NoPen);
        p.setBrush(ramp);
        p.drawRect(strip);
        p.setPen(c.ink);
        const double below = strip.bottom() + pad / 2 + fm.ascent();
        p.drawText(QPointF(strip.left(), below), a_legend.low);
        p.drawText(QPointF(strip.right() - fm.horizontalAdvance(a_legend.high), below), a_legend.high);
    }
    // The rulers.
    if (!a_rulers.isEmpty()) {
        const QColor ink = c.ink;
        QFont font = p.font();
        font.setPixelSize(11);
        p.setFont(font);
        const QFontMetricsF fm(font);
        for (const QLineF& r : a_rulers) {
            const QPointF a = toPixel(r.p1()), b = toPixel(r.p2());
            p.setPen(QPen(ink, 1.2));
            p.drawLine(a, b);
            const QLineF line(a, b);
            const QPointF normal = line.length() > 0 ? QPointF(-(b.y() - a.y()), b.x() - a.x()) / line.length() * 5 : QPointF(0, 5);
            p.drawLine(a - normal, a + normal);
            p.drawLine(b - normal, b + normal);
            const QString text = rulerText(r);
            const QRectF box = fm.boundingRect(text).adjusted(-3, -1, 3, 1);
            const QPointF mid = (a + b) / 2 + QPointF(6, -6);
            const QRectF at(mid, box.size());
            QColor paper = c.background;
            paper.setAlpha(220);
            p.fillRect(at, paper);
            p.drawText(at, Qt::AlignCenter, text);
        }
    }
    // What the pen drew on the cell shown, and the stroke being drawn.
    if (a_layout && a_cell >= 0 && (!a_drawing.isEmpty() || a_drag == Drag::Ink)) {
        QList<markup::Stroke> strokes = a_drawing.on(drawingPart());
        if (a_drag == Drag::Ink) strokes << a_stroke;
        markup::paint(p, strokes, [this](QPointF pt) { return toPixel(pt); }, a_scale);
    }
    if ((a_drag == Drag::Zoom || a_drag == Drag::Box) && !a_zoomBox.isNull()) {
        p.setPen(QPen(c.highlight, a_drag == Drag::Box ? 1.5 : 1, a_drag == Drag::Box ? Qt::SolidLine : Qt::DashLine));
        QColor tint = c.highlight;
        tint.setAlpha(40);
        p.setBrush(tint);
        p.drawRect(a_zoomBox);
    }
    p.restore();
}

void LayoutView::paintOnto(QPainter& p, bool background)
{
    // As paintFrame() draws it, the layout drawn afresh rather than its
    // cached picture: at the device's own resolution, as vectors on one
    // that has them.
    const Colors c = colors();
    if (background) p.fillRect(QRectF(rect()), c.background);
    if (a_layout && a_cell >= 0) {
        if (a_grid) paintGrid(p, c);
        qucs_s::layout::render(p, *a_layout, renderOptions());
    }
    paintOver(p, c);
}

void LayoutView::paintLabels(QPainter& p, const Colors& c, const Overlay& overlay) const
{
    if (overlay.labels.isEmpty()) return;
    const QColor ink = overlay.line.isValid() ? overlay.line : c.ink;
    QFont font = p.font();
    font.setPixelSize(12);
    font.setBold(true);
    p.setFont(font);
    const QFontMetricsF fm(font);
    const QRectF seen = QRectF(rect()).adjusted(-40, -40, 40, 40);
    QColor paper = c.background;
    paper.setAlpha(225);
    for (const Overlay::Label& label : overlay.labels) {
        const QPointF at = toPixel(label.at);
        if (!seen.contains(at)) continue;
        // Its arrow, a fixed size whatever the zoom, out the way it points
        // (y up in µm, down in pixels); or a ring at the point.
        const double norm = std::hypot(label.towards.x(), label.towards.y());
        QPointF tip = at, way(0.7071, -0.7071);
        p.setPen(QPen(ink, 2));
        if (norm > 0) {
            way = QPointF(label.towards.x() / norm, -label.towards.y() / norm);
            tip = at + 22 * way;
            p.drawLine(at, tip);
            const QPointF side(-way.y(), way.x());
            QPolygonF head;
            head << tip + 3 * way << tip - 5 * way + 4 * side << tip - 5 * way - 4 * side;
            p.setBrush(ink);
            p.drawPolygon(head);
        } else {
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(at, 5, 5);
            tip = at + 7 * way;
        }
        // The text by the tip, on the side it points to, on a little card.
        const QSizeF size(fm.horizontalAdvance(label.text) + 8, fm.height() + 2);
        QPointF corner = tip + 4 * way;
        if (way.x() < -0.3) corner.rx() -= size.width();
        else if (std::abs(way.x()) <= 0.3) corner.rx() -= size.width() / 2;
        if (way.y() < -0.3) corner.ry() -= size.height();
        else if (std::abs(way.y()) <= 0.3) corner.ry() -= size.height() / 2;
        const QRectF card(corner, size);
        p.setPen(QPen(ink, 1));
        p.setBrush(paper);
        p.drawRoundedRect(card, 3, 3);
        p.setPen(ink);
        p.drawText(card, Qt::AlignCenter, label.text);
    }
}

void LayoutView::paintGrid(QPainter& p, const Colors& c) const
{
    const double step = gridStep();
    // Every n'th step on a power of ten (none when the step is the
    // database unit, and that is not 1, 2 or 5 of one).
    const double ratio = gridMajorStep() / step;
    const qint64 n = std::abs(ratio - std::round(ratio)) < 1e-6 ? std::llround(ratio) : 0;
    const auto major = [n](qint64 k) { return n > 0 && k % n == 0; };
    const QRectF seen = visibleRegion();
    // Counted as doubles first: a region reaching 1e308 made a step number
    // past a qint64, and its cast was undefined.
    const double fx0 = std::ceil(seen.left() / step), fx1 = std::floor(seen.right() / step);
    const double fy0 = std::ceil(seen.top() / step), fy1 = std::floor(seen.bottom() / step);
    const auto fits = [](double v) { return std::isfinite(v) && std::abs(v) < 1e15; };
    if (!fits(fx0) || !fits(fx1) || !fits(fy0) || !fits(fy1) || fx1 < fx0 || fy1 < fy0 || (fx1 - fx0 + 1) * (fy1 - fy0 + 1) > 4000000)
        return;
    const qint64 x0 = qint64(fx0), x1 = qint64(fx1), y0 = qint64(fy0), y1 = qint64(fy1);
    // Whole pixels: each line, each point, as crisp as the screen has it.
    QVector<double> xs, ys;
    for (qint64 i = x0; i <= x1; ++i) xs << std::round(toPixel(QPointF(i * step, 0)).x());
    for (qint64 j = y0; j <= y1; ++j) ys << std::round(toPixel(QPointF(0, j * step)).y());
    const auto ink = [&c](int alpha) {
        QColor ink = c.ink;
        ink.setAlpha(alpha);
        return ink;
    };
    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    switch (a_gridStyle) {
    case GridStyle::Lines: {
        QPen pen(ink(30), 0);
        pen.setCosmetic(true);
        for (bool strong : {false, true}) {
            pen.setColor(ink(strong ? 70 : 30));
            p.setPen(pen);
            for (int i = 0; i < xs.size(); ++i)
                if (major(x0 + i) == strong) p.drawLine(QPointF(xs[i] + 0.5, 0), QPointF(xs[i] + 0.5, height()));
            for (int j = 0; j < ys.size(); ++j)
                if (major(y0 + j) == strong) p.drawLine(QPointF(0, ys[j] + 0.5), QPointF(width(), ys[j] + 0.5));
        }
        break;
    }
    case GridStyle::Dots:
    case GridStyle::Crosses: {
        QVector<QPointF> weak, strong;
        for (int i = 0; i < xs.size(); ++i)
            for (int j = 0; j < ys.size(); ++j)
                (major(x0 + i) && major(y0 + j) ? strong : weak) << QPointF(xs[i] + 0.5, ys[j] + 0.5);
        if (a_gridStyle == GridStyle::Dots) {
            p.setPen(QPen(ink(90), 1, Qt::SolidLine, Qt::SquareCap));
            p.drawPoints(weak.constData(), int(weak.size()));
            p.setPen(QPen(ink(170), 2, Qt::SolidLine, Qt::SquareCap));
            p.drawPoints(strong.constData(), int(strong.size()));
        } else {
            for (const auto& [points, arm, alpha] : {std::tuple{&weak, 2.0, 80}, std::tuple{&strong, 4.0, 150}}) {
                QPen pen(ink(alpha), 0);
                pen.setCosmetic(true);
                p.setPen(pen);
                QVector<QLineF> lines;
                lines.reserve(points->size() * 2);
                for (const QPointF& at : *points) {
                    lines << QLineF(at - QPointF(arm, 0), at + QPointF(arm, 0));
                    lines << QLineF(at - QPointF(0, arm), at + QPointF(0, arm));
                }
                p.drawLines(lines);
            }
        }
        break;
    }
    }
    p.restore();
}

void LayoutView::paintScale(QPainter& p, const Colors& c) const
{
    // A step of the stronger grid, when it is short enough, its steps
    // ticked; else one step.
    const double step = gridStep(), major = gridMajorStep();
    const bool whole = major * a_scale <= 200;
    const double length = whole ? major : step;
    const double pixels = length * a_scale;
    const QString text = QCoreApplication::translate("LayoutDoc", "%1 µm").arg(micrometres(*a_layout, length));
    QFont font = p.font();
    font.setPixelSize(11);
    p.save();
    p.setFont(font);
    const QFontMetricsF fm(font);
    const QPointF from(12.5, height() - 10.5), to = from + QPointF(pixels, 0);
    const QRectF label(from + QPointF(0, -8 - fm.height()), QSizeF(fm.horizontalAdvance(text) + 2, fm.height()));
    QColor paper = c.background;
    paper.setAlpha(200);
    p.setRenderHint(QPainter::Antialiasing, false);
    p.fillRect(QRectF(QPointF(from.x() - 5, label.top() - 2), QPointF(std::max(to.x(), label.right()) + 5, from.y() + 5)), paper);
    p.setPen(QPen(c.ink, 1));
    p.drawLine(from, to);
    p.drawLine(from + QPointF(0, -5), from + QPointF(0, 3));
    p.drawLine(to + QPointF(0, -5), to + QPointF(0, 3));
    if (whole && step * a_scale >= 4)
        for (double at = step; at < length - step / 2; at += step) {
            const QPointF tick = from + QPointF(std::round(at * a_scale), 0);
            p.drawLine(tick + QPointF(0, -3), tick);
        }
    p.drawText(label, Qt::AlignLeft | Qt::AlignVCenter, text);
    p.restore();
}

void LayoutView::resizeEvent(QResizeEvent*)
{
#ifdef QUCS_GPU_VIEW
    if (a_canvas) a_canvas->setGeometry(rect());
#endif
    if (a_fitted) {
        fit();
        a_fitted = true;
    }
    invalidate();
}

bool LayoutView::event(QEvent* event)
{
    // Escape is the window's too (it ends a schematic's mode): here, while
    // there is something to let go of, it is the view's.
    if (event->type() == QEvent::ShortcutOverride) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier
            && (a_measuring || a_tracingNet || a_selection || !a_highlights.isEmpty() || !a_rulers.isEmpty() || a_mode != Mode::Select
                || a_drag == Drag::Zoom || a_drag == Drag::Box)) {
            event->accept();
            return true;
        }
    }
    if (event->type() == QEvent::NativeGesture) {
        auto* g = static_cast<QNativeGestureEvent*>(event);
        if (g->gestureType() == Qt::ZoomNativeGesture) {
            zoomBy(1.0 + g->value(), g->position());
            return true;
        }
    }
    return QWidget::event(event);
}

void LayoutView::wheelEvent(QWheelEvent* event)
{
    // A wheel zooms or pans as the settings say, with Ctrl the other way;
    // a trackpad's two fingers pan, and zoom with Ctrl. Sideways - a
    // wheel tilted, or turned with Shift - pans, as on a schematic.
    const QPoint angle = event->angleDelta();
    const bool shift = event->modifiers() & Qt::ShiftModifier;
    if (!shift && angle.x() == 0 && misc::wheelZooms(event)) {
        if (angle.y() != 0) zoomBy(std::pow(1.25, angle.y() / 120.0), event->position());
    } else {
        // A trackpad's pixels, or half a wheel's angle (as a schematic
        // scrolls).
        QPoint d = event->pixelDelta().isNull() ? angle / 2 : event->pixelDelta();
        if (shift && d.x() == 0) d = QPoint(d.y(), 0);
        setView(a_center + QPointF(-d.x() / a_scale, d.y() / a_scale), a_scale);
    }
    event->accept();
}

void LayoutView::mousePressEvent(QMouseEvent* event)
{
    setFocus();
    // (Another button pressed while a stroke is drawn, a ruler, a box or a
    // pan dragged changes nothing: a right click took a ruler's drag over,
    // left it half drawn and still measuring - Escape then took it away. A
    // drag whose button is no longer held lost its release: begun anew.)
    if (a_drag == Drag::Ink || a_drag == Drag::Erase || (a_drag != Drag::None && (event->buttons() & a_dragButton))) return;
    if (a_drag == Drag::Ruler) {
        a_measuring = false;
        if (!a_rulers.isEmpty() && a_rulers.last().length() == 0) a_rulers.removeLast();
        emit rulersChanged();
    }
    a_drag = Drag::None;
    a_zoomBox = QRect();
    a_dragButton = event->button();
    a_pressPos = a_lastPos = event->position().toPoint();
    a_moved = false;
    if (event->button() == Qt::LeftButton && a_mode == Mode::Draw && !drawingPart().isEmpty()) {
        const markup::Pen pen = markup::currentPen();
        const QPointF at = toLayout(event->position());
        if (pen.tool == markup::Tool::Eraser) {
            a_beforeErase = a_drawing.strokes();
            a_erased = false;
            a_drag = Drag::Erase;
            while (a_drawing.eraseAt(drawingPart(), at, markup::EraserReach / a_scale)) a_erased = true;
            if (a_erased) {
                update();
                emit drawingChanged();
            }
        } else {
            a_stroke = markup::begin(pen, drawingPart(), at, a_scale);
            a_drag = Drag::Ink;
            update();
        }
        return;
    }
    if (event->button() == Qt::LeftButton && a_mode == Mode::Ruler && a_layout) {
        const QPointF start = snapped(toLayout(event->position()));
        a_rulers.append(QLineF(start, start));
        a_measuring = true;
        a_drag = Drag::Ruler;
        update();
        return;
    }
    if (event->button() == Qt::LeftButton && a_mode == Mode::PickBox) a_drag = Drag::Box;
    else if (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton) a_drag = Drag::Pan;
    else if (event->button() == Qt::RightButton) a_drag = Drag::Zoom;
}

void LayoutView::mouseMoveEvent(QMouseEvent* event)
{
    const QPoint pos = event->position().toPoint();
    emit pointerMoved(toLayout(event->position()), true);
    if (a_drag == Drag::None) return;
    // The pen and the eraser follow every move, the least of them too.
    if (a_drag == Drag::Ink) {
        if (QLineF(toPixel(a_stroke.points.last()), event->position()).length() >= markup::LeastStep) {
            a_stroke.points << toLayout(event->position());
            update();
        }
        return;
    }
    if (a_drag == Drag::Erase) {
        bool erased = false;
        while (a_drawing.eraseAt(drawingPart(), toLayout(event->position()), markup::EraserReach / a_scale)) erased = true;
        if (erased) {
            a_erased = true;
            update();
            emit drawingChanged();
        }
        return;
    }
    if (!a_moved && (pos - a_pressPos).manhattanLength() >= 4) a_moved = true;
    if (!a_moved) return;
    switch (a_drag) {
    case Drag::Pan: {
        const QPoint d = pos - a_lastPos;
        a_center -= QPointF(d.x() / a_scale, -d.y() / a_scale);
        a_fitted = false;
        invalidate();
        emit viewChanged();
        break;
    }
    case Drag::Ink:
    case Drag::Erase: break;
    case Drag::Zoom:
    case Drag::Box:
        // The box between the two points, whichever way it is dragged: Qt 6's
        // QRect::normalized() moves a swapped corner in by a pixel, and a box
        // dragged up or to the left came out two pixels short.
        a_zoomBox = QRect(QPoint(std::min(a_pressPos.x(), pos.x()), std::min(a_pressPos.y(), pos.y())),
                          QPoint(std::max(a_pressPos.x(), pos.x()), std::max(a_pressPos.y(), pos.y())));
        update();
        break;
    case Drag::Ruler:
        if (!a_rulers.isEmpty() && a_layout) {
            QPointF end = snapped(toLayout(event->position()));
            // With Shift: across or up only.
            if (event->modifiers() & Qt::ShiftModifier) {
                const QPointF start = a_rulers.last().p1();
                if (std::abs(end.x() - start.x()) >= std::abs(end.y() - start.y())) end.setY(start.y());
                else end.setX(start.x());
            }
            a_rulers.last().setP2(end);
            update();
            emit rulersChanged();
        }
        break;
    case Drag::None: break;
    }
    a_lastPos = pos;
}

void LayoutView::mouseReleaseEvent(QMouseEvent* event)
{
    const Drag drag = a_drag;
    // (A drag ends with the button that began it.)
    if (drag != Drag::None && event->button() != a_dragButton) return;
    a_drag = Drag::None;
    a_pickModifiers = event->modifiers();
    switch (drag) {
    case Drag::Ink:
        a_drawing.add(a_stroke);
        a_stroke = markup::Stroke();
        update();
        emit drawingChanged();
        break;
    case Drag::Erase:
        if (a_erased) a_drawing.changed(a_beforeErase);
        a_beforeErase.clear();
        a_erased = false;
        emit drawingChanged();
        break;
    case Drag::Pan:
        if (!a_moved && event->button() == Qt::LeftButton) {
            if (a_mode == Mode::PickPoint || a_mode == Mode::PickBox) emit picked(toLayout(event->position()));
            else selectAt(event->position());
        }
        break;
    case Drag::Box:
        // A box of a few pixels and more is a box; less, a click.
        if (a_moved && a_zoomBox.width() > 4 && a_zoomBox.height() > 4)
            emit boxPicked(QRectF(toLayout(a_zoomBox.bottomLeft()), toLayout(a_zoomBox.topRight())).normalized());
        else if (event->button() == Qt::LeftButton)
            emit picked(toLayout(event->position()));
        a_zoomBox = QRect();
        update();
        break;
    case Drag::Zoom:
        if (a_moved && a_zoomBox.width() > 4 && a_zoomBox.height() > 4) {
            showRegion(QRectF(toLayout(a_zoomBox.bottomLeft()), toLayout(a_zoomBox.topRight())).normalized());
        } else if (!a_moved) {
            emit menuRequested(event->globalPosition().toPoint());
        }
        a_zoomBox = QRect();
        update();
        break;
    case Drag::Ruler:
        a_measuring = false;
        if (!a_rulers.isEmpty() && a_rulers.last().length() == 0) a_rulers.removeLast();
        update();
        emit rulersChanged();
        break;
    case Drag::None: break;
    }
}

void LayoutView::mouseDoubleClickEvent(QMouseEvent* event)
{
    // A cell the shown one places, under the pointer: shown instead (the
    // smallest, when they overlap).
    if (!a_layout || a_cell < 0 || event->button() != Qt::LeftButton || a_mode != Mode::Select) return;
    const QPointF at = toLayout(event->position());
    const Cell& cell = a_layout->cells.at(a_cell);
    // (Copies looked at near the point only: a box of no size is none, and
    // an array's every copy was looked at - seconds for 900 million.)
    const double near = 0.5 / a_scale;
    const QRectF here(at - QPointF(near, near), QSizeF(2 * near, 2 * near));
    int best = -1;
    double bestArea = 0;
    // (The placements near it from the cell's index.)
    instancesMeeting(cell, here, [&](int i) {
        const Instance& inst = cell.instances.at(i);
        if (inst.cell < 0) return true;
        const QRectF one = inst.transform().mapRect(a_layout->cells.at(inst.cell).bounds);
        const auto check = [&](QPointF off) {
            const QRectF b = one.translated(off);
            if (b.contains(at) && (best < 0 || b.width() * b.height() < bestArea)) {
                best = inst.cell;
                bestArea = b.width() * b.height();
            }
            return true;
        };
        if (inst.repetition < 0) check(QPointF());
        else cell.repetitions.at(inst.repetition).forEach(one, here, check);
        return true;
    });
    if (best >= 0) emit cellRequested(best);
}

void LayoutView::keyPressEvent(QKeyEvent* event)
{
    const double step = (event->modifiers() & Qt::ShiftModifier ? 0.05 : 0.25);
    const double dx = width() * step / a_scale, dy = height() * step / a_scale;
    switch (event->key()) {
    case Qt::Key_Left: setView(a_center - QPointF(dx, 0), a_scale); break;
    case Qt::Key_Right: setView(a_center + QPointF(dx, 0), a_scale); break;
    case Qt::Key_Up: setView(a_center + QPointF(0, dy), a_scale); break;
    case Qt::Key_Down: setView(a_center - QPointF(0, dy), a_scale); break;
    case Qt::Key_Plus:
    case Qt::Key_Equal: zoomBy(1.25); break;
    case Qt::Key_Minus: zoomBy(1 / 1.25); break;
    case Qt::Key_F:
    case Qt::Key_Home: fit(); break;
    case Qt::Key_G:
        if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
            QWidget::keyPressEvent(event);
            return;
        }
        emit gridToggleRequested();
        break;
    case Qt::Key_Escape:
        // One thing at a time: the stroke, the box or the ruler being
        // drawn, the selection, the rulers, the mode.
        if (a_drag == Drag::Zoom || a_drag == Drag::Box) {
            // (Its release then zooms to nothing, picks nothing.)
            a_drag = Drag::None;
            a_zoomBox = QRect();
            update();
        } else if (a_drag == Drag::Ink) {
            a_drag = Drag::None;
            a_stroke = markup::Stroke();
            update();
        } else if (a_measuring && !a_rulers.isEmpty()) {
            a_rulers.removeLast();
            a_measuring = false;
            a_drag = Drag::None;
            update();
            emit rulersChanged();
        } else if (a_tracingNet) {
            emit stopRequested();
        } else if (a_selection) {
            select(std::nullopt);
        } else if (!a_highlights.isEmpty()) {
            setHighlights({});
        } else if (!a_rulers.isEmpty()) {
            clearRulers();
        } else if (a_mode != Mode::Select) {
            setMode(Mode::Select);
        } else {
            event->ignore();
        }
        return;
    default:
        if (a_mode == Mode::Draw && event->matches(QKeySequence::Undo)) {
            undoDrawing();
            break;
        }
        QWidget::keyPressEvent(event);
        return;
    }
    event->accept();
}

void LayoutView::leaveEvent(QEvent*)
{
    emit pointerMoved(QPointF(), false);
}

} // namespace qucs_s::layout

// ----------------------------------------------------------------------
// LayoutDoc

struct LayoutDoc::Job {
    QString path;
    std::atomic_bool cancelled{false};
    Progress progress{-1};
    std::shared_ptr<Layout> result;
    QString error;
    qint64 size = 0;
};

LayoutDoc::LayoutDoc(QucsApp* app, const QString& name) : QFrame(), QucsDoc(app, name)
{
    // No dataset, no data display, no script: it is not simulated.
    a_DataSet.clear();
    a_DataDisplay.clear();
    a_Script.clear();
    a_source = a_DocName;
    buildUi();

    a_progressTimer = new QTimer(this);
    a_progressTimer->setInterval(100);
    connect(a_progressTimer, &QTimer::timeout, this, [this] {
        if (!a_job) return;
        const int p = a_job->progress.load();
        if (p < 0) a_progress->setRange(0, 0);
        else {
            a_progress->setRange(0, 1000);
            a_progress->setValue(p);
        }
    });
    a_watcher = new QFileSystemWatcher(this);
    a_reloadTimer = new QTimer(this);
    a_reloadTimer->setSingleShot(true);
    a_reloadTimer->setInterval(400);
    connect(a_reloadTimer, &QTimer::timeout, this, [this] {
        if (QFileInfo::exists(a_DocName)) reload();
    });
    connect(a_watcher, &QFileSystemWatcher::fileChanged, this, [this] {
        // Written anew (maybe replaced): watched again, read when it is done.
        if (QFileInfo::exists(a_DocName)) {
            if (!a_watcher->files().contains(a_DocName)) a_watcher->addPath(a_DocName);
            a_reloadTimer->start();
            return;
        }
        // Deleted - to be written again, a layout made anew: its folder
        // watched until it is there again. Shown as it was meanwhile.
        const QString folder = QFileInfo(a_DocName).absolutePath();
        if (!a_watcher->directories().contains(folder)) a_watcher->addPath(folder);
        if (a_App != nullptr)
            a_App->statusBar()->showMessage(tr("%1 was deleted: it is shown as it was, and read again when it is written again.")
                                                .arg(QFileInfo(a_DocName).fileName()), 8000);
    });
    connect(a_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString& folder) {
        if (!QFileInfo::exists(a_DocName)) return;
        a_watcher->removePath(folder);
        if (!a_watcher->files().contains(a_DocName)) a_watcher->addPath(a_DocName);
        a_reloadTimer->start();
    });
}

LayoutDoc::~LayoutDoc()
{
    // A read still going: it stops at its next step, and nothing waits for it.
    if (a_job) a_job->cancelled = true;
    // A net being traced: stopped, and waited for (it reads the layout this
    // tab holds; what it found is dropped with the tab).
    for (const qucs_s::layout::NetTracing& t : std::as_const(a_tracing)) t.stop();
    for (const qucs_s::layout::NetTracing& t : std::as_const(a_tracing)) t.wait();
    // The Route panel first, while this is still a LayoutDoc and its view is
    // there: its destructor gives the view back its mode and overlays. Left to
    // ~QWidget's children, it reached them through a document already past
    // this destructor (UBSan on Linux: a downcast of an object that is no
    // longer a LayoutDoc).
    delete a_routerPanel;
    a_routerPanel = nullptr;
}

void LayoutDoc::buildUi()
{
    setFrameShape(QFrame::NoFrame);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // The toolbar.
    a_toolbar = new QWidget(this);
    a_toolbar->setObjectName(QStringLiteral("layoutToolbar"));
    auto* bar = new QHBoxLayout(a_toolbar);
    bar->setContentsMargins(6, 3, 6, 3);
    bar->setSpacing(2);
    a_sidebarButton = toolButton(a_toolbar, glyph(GlyphIcon::Sidebar), tr("Show or hide the cells and the layers"));
    a_sidebarButton->setCheckable(true);
    a_cellLabel = new ElidedLabel(a_toolbar);
    a_cellLabel->setObjectName(QStringLiteral("layoutCell"));
    a_cellLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    a_fitButton = toolButton(a_toolbar, glyph(GlyphIcon::Fit), tr("Show the whole cell (F)"));
    a_zoomOutButton = toolButton(a_toolbar, glyph(GlyphIcon::Minus), tr("Zoom out (-)"));
    a_zoomInButton = toolButton(a_toolbar, glyph(GlyphIcon::Plus), tr("Zoom in (+)"));
    auto* depthLabel = new QLabel(tr("Levels"), a_toolbar);
    a_depthBox = new DepthBox(a_toolbar);
    a_depthBox->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    a_depthBox->setToolTip(tr("How many levels of the cell's hierarchy are drawn; the cells below them as their frames"));
    depthLabel->setBuddy(a_depthBox);
    a_rulerButton = toolButton(a_toolbar, glyph(GlyphIcon::Ruler), tr("Ruler: drag to measure, snapped to corners and edges (Shift: across or up only; Escape clears)"));
    a_rulerButton->setCheckable(true);
    a_penButton = new markup::PenButton(tr("Cell"), a_toolbar);
    a_penButton->setProperty("layoutTool", true);
    a_labelsButton = toolButton(a_toolbar, glyph(GlyphIcon::Text), tr("Show the texts"));
    a_labelsButton->setCheckable(true);
    a_gridButton = toolButton(a_toolbar, glyph(GlyphIcon::Grid), tr("Show the grid (G, or View > Show Grid)"));
    a_gridButton->setCheckable(true);
    a_routeButton = toolButton(a_toolbar, glyph(GlyphIcon::Route), tr("Route: lines on the metals from contacts to pads, before they are written (the metal router)"));
    a_routeButton->setCheckable(true);
    a_sketchButton = new QToolButton(a_toolbar);
    a_sketchButton->setText(tr("Clear Claude's Sketch"));
    a_sketchButton->setToolTip(tr("Take away what Claude drew over the layout to show what it means to do"));
    a_sketchButton->setAutoRaise(true);
    a_sketchButton->setVisible(false);
    a_findButton = toolButton(a_toolbar, glyph(GlyphIcon::Search), tr("Find a cell"));
    a_menuButton = toolButton(a_toolbar, glyph(GlyphIcon::More), tr("More"));
    a_menuButton->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(a_menuButton);
    // The layouts opened lately, to open again - each in a tab of its own.
    a_recentMenu = menu->addMenu(tr("Recent"));
    a_recentMenu->setObjectName(QStringLiteral("layoutRecent"));
    a_recentMenu->setToolTipsVisible(true);
    connect(a_recentMenu, &QMenu::aboutToShow, this, &LayoutDoc::fillRecentMenu);
    fillRecentMenu();
    menu->addSeparator();
    QAction* kLayout = menu->addAction(tr("Open in KLayout"), this, &LayoutDoc::openInKLayout);
    connect(menu, &QMenu::aboutToShow, this, [kLayout] { kLayout->setEnabled(!kLayoutProgram().isEmpty()); });
    menu->addAction(tr("Open with the System's Application"), this, &LayoutDoc::openExternally);
    menu->addAction(tr("Show in File Manager"), this, &LayoutDoc::revealInFileManager);
    menu->addAction(tr("Copy Path"), this, [this] { QApplication::clipboard()->setText(QDir::toNativeSeparators(a_DocName)); });
    menu->addSeparator();
    menu->addAction(tr("Load Layer Properties…"), this, &LayoutDoc::chooseLayerProperties);
    menu->addAction(tr("Colours of the Palette"), this, &LayoutDoc::usePalette);
    // A .lyp drawn as KLayout draws it, or the viewer's own way.
    QAction* look = menu->addAction(tr("Draw the .lyp as KLayout Does"), this, [this](bool on) { setKLayoutLook(on); });
    look->setObjectName(QStringLiteral("layoutKLayoutLook"));
    look->setCheckable(true);
    look->setToolTip(tr("The layers in the .lyp's own patterns, frames, transparency, groups and order, as KLayout shows them - "
                        "else in its colours on the viewer's patterns, made to stand out from the background"));
    menu->setToolTipsVisible(true);
    connect(menu, &QMenu::aboutToShow, this, [this, look] {
        look->setChecked(klayoutLook());
        look->setEnabled(!a_lyp.isEmpty());
    });
    // The canvas light or dark whatever the application's theme.
    QMenu* background = menu->addMenu(tr("Background"));
    background->setObjectName(QStringLiteral("layoutBackground"));
    auto* themes = new QActionGroup(background);
    for (const auto& [theme, text] : {std::pair{LayoutView::Theme::Application, tr("Like the Application")},
                                      std::pair{LayoutView::Theme::Light, tr("Light")},
                                      std::pair{LayoutView::Theme::Dark, tr("Dark")}}) {
        QAction* a = background->addAction(text, this, [this, theme = theme] { setCanvasTheme(theme); });
        a->setCheckable(true);
        a->setData(nameOf(theme));
        themes->addAction(a);
    }
    background->addSeparator();
    QAction* contrast = background->addAction(tr("Colours in Contrast to It"), this, [this](bool on) { setColorsAdapted(on); });
    contrast->setCheckable(true);
    contrast->setToolTip(tr("The layers' colours darkened on a light background, lightened on a dark one, till they stand out from it"));
    connect(background, &QMenu::aboutToShow, this, [this, themes, contrast] {
        for (QAction* a : themes->actions()) a->setChecked(a->data().toString() == nameOf(a_view->theme()));
        contrast->setChecked(a_view->colorsAdapted());
    });
    // The grid: shown or not, and how.
    QMenu* grid = menu->addMenu(tr("Grid"));
    grid->setObjectName(QStringLiteral("layoutGrid"));
    QAction* showGrid = grid->addAction(tr("Show the Grid"), this, [this](bool on) { setGridShown(on); });
    showGrid->setCheckable(true);
    grid->addSeparator();
    auto* gridStyles = new QActionGroup(grid);
    for (const auto& [style, text] : {std::pair{LayoutView::GridStyle::Dots, tr("Dots")},
                                      std::pair{LayoutView::GridStyle::Lines, tr("Lines")},
                                      std::pair{LayoutView::GridStyle::Crosses, tr("Crosses")}}) {
        QAction* a = grid->addAction(text, this, [this, style = style] { setGridStyle(style); });
        a->setCheckable(true);
        a->setData(nameOf(style));
        gridStyles->addAction(a);
    }
    connect(grid, &QMenu::aboutToShow, this, [this, showGrid, gridStyles] {
        showGrid->setChecked(a_view->gridShown());
        for (QAction* a : gridStyles->actions()) a->setChecked(a->data().toString() == nameOf(a_view->gridStyle()));
    });
    menu->addSeparator();
    menu->addAction(tr("Clear the Rulers"), this, [this] { a_view->clearRulers(); });
    menu->addAction(tr("Reload"), this, [this] { reload(); });
    a_menuButton->setMenu(menu);

    bar->addWidget(a_sidebarButton);
    bar->addSpacing(8);
    bar->addWidget(a_cellLabel);
    bar->addSpacing(12);
    bar->addWidget(a_fitButton);
    bar->addWidget(a_zoomOutButton);
    bar->addWidget(a_zoomInButton);
    bar->addSpacing(12);
    bar->addWidget(depthLabel);
    bar->addWidget(a_depthBox);
    bar->addSpacing(12);
    bar->addWidget(a_rulerButton);
    bar->addWidget(a_penButton);
    bar->addWidget(a_labelsButton);
    bar->addWidget(a_gridButton);
    bar->addWidget(a_routeButton);
    bar->addWidget(a_sketchButton);
    bar->addStretch(1);
    bar->addWidget(a_findButton);
    bar->addWidget(a_menuButton);
    layout->addWidget(a_toolbar);

    // The search for a cell, under it when asked for.
    a_searchBar = new QWidget(this);
    a_searchBar->setObjectName(QStringLiteral("layoutSearch"));
    auto* findRow = new QHBoxLayout(a_searchBar);
    findRow->setContentsMargins(6, 2, 6, 3);
    findRow->setSpacing(2);
    a_findField = new QLineEdit(a_searchBar);
    a_findField->setPlaceholderText(tr("Find a cell by its name (* and ? as wildcards)"));
    a_findField->setClearButtonEnabled(true);
    auto* findPrev = toolButton(a_searchBar, glyph(GlyphIcon::Up), tr("Previous cell (Shift+Enter)"));
    auto* findNextButton = toolButton(a_searchBar, glyph(GlyphIcon::Down), tr("Next cell (Enter)"));
    a_findLabel = new QLabel(a_searchBar);
    a_findLabel->setMinimumWidth(a_findLabel->fontMetrics().horizontalAdvance(QStringLiteral("0000 of 0000")));
    auto* findClose = toolButton(a_searchBar, glyph(GlyphIcon::Close), tr("Close (Escape)"));
    findRow->addWidget(a_findField, 1);
    findRow->addWidget(findPrev);
    findRow->addWidget(findNextButton);
    findRow->addWidget(a_findLabel);
    findRow->addWidget(findClose);
    a_searchBar->hide();
    layout->addWidget(a_searchBar);

    // The layout, its cells and layers beside it; while it is read, how
    // far; or why there is none.
    a_stack = new QStackedWidget(this);
    a_splitter = new QSplitter(Qt::Horizontal, a_stack);
    a_splitter->setChildrenCollapsible(false);
    a_side = new QSplitter(Qt::Vertical, a_splitter);
    a_side->setChildrenCollapsible(false);
    a_cells = new QTreeWidget(a_side);
    a_cells->setHeaderLabels({tr("Cell"), tr("Placed")});
    a_cells->setToolTip(tr("The cells: the top ones, and in each what it places and how often. A click shows one."));
    qucs_s::makeColumnsResizable(a_cells, a_cells->header(), 0);
    a_cells->setUniformRowHeights(true);
    a_layers = new QTreeWidget(a_side);
    a_layers->setHeaderLabels({tr("Layer"), tr("Shapes")});
    a_layers->setToolTip(tr("The layers: tick to show. Right-click for more."));
    a_layers->setRootIsDecorated(false);
    qucs_s::makeColumnsResizable(a_layers, a_layers->header(), 0);
    a_layers->setUniformRowHeights(true);
    a_layers->setContextMenuPolicy(Qt::CustomContextMenu);
    a_nets = new QTreeWidget(a_side);
    a_nets->setObjectName(QStringLiteral("layoutNets"));
    a_nets->setHeaderLabels({tr("Net"), tr("Length µm"), tr("Vias")});
    a_nets->setToolTip(tr("The nets lit (right-click a shape: Highlight Net). A click shows one; Escape in the layout takes them all away."));
    a_nets->setRootIsDecorated(false);
    qucs_s::makeColumnsResizable(a_nets, a_nets->header(), 0);
    a_nets->setUniformRowHeights(true);
    a_nets->setContextMenuPolicy(Qt::CustomContextMenu);
    a_nets->hide();
    a_side->addWidget(a_cells);
    a_side->addWidget(a_layers);
    a_side->addWidget(a_nets);

    auto* right = new QWidget(a_splitter);
    auto* rightLayout = new QVBoxLayout(right);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(0);
    a_view = new LayoutView(right);
    rightLayout->addWidget(a_view, 1);
    auto* infoBar = new QWidget(right);
    infoBar->setObjectName(QStringLiteral("layoutInfo"));
    auto* infoRow = new QHBoxLayout(infoBar);
    infoRow->setContentsMargins(6, 2, 6, 2);
    // What is selected or measured (else what the layout has), and at the
    // right where the pointer is: the first takes the room there is.
    a_info = new ElidedLabel(infoBar);
    a_info->setObjectName(QStringLiteral("layoutInfoText"));
    a_info->setTextInteractionFlags(Qt::TextSelectableByMouse);
    a_info->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    a_position = new QLabel(infoBar);
    a_position->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    infoRow->addWidget(a_info, 1);
    infoRow->addWidget(a_position);
    rightLayout->addWidget(infoBar);
    a_splitter->addWidget(a_side);
    a_splitter->addWidget(right);
    a_splitter->setStretchFactor(1, 1);
    a_splitter->setSizes({220, 800});
    a_stack->addWidget(a_splitter);

    auto* loading = new QWidget(a_stack);
    auto* loadingLayout = new QVBoxLayout(loading);
    loadingLayout->addStretch(1);
    a_loadingLabel = new QLabel(loading);
    a_loadingLabel->setAlignment(Qt::AlignCenter);
    a_loadingLabel->setWordWrap(true);
    loadingLayout->addWidget(a_loadingLabel);
    auto* progressRow = new QHBoxLayout();
    a_progress = new QProgressBar(loading);
    a_progress->setMaximumWidth(360);
    a_progress->setTextVisible(false);
    a_cancel = new QPushButton(tr("Cancel"), loading);
    progressRow->addStretch(1);
    progressRow->addWidget(a_progress, 1);
    progressRow->addWidget(a_cancel);
    progressRow->addStretch(1);
    loadingLayout->addLayout(progressRow);
    loadingLayout->addStretch(2);
    a_stack->addWidget(loading);

    auto* problem = new QWidget(a_stack);
    auto* problemLayout = new QVBoxLayout(problem);
    problemLayout->addStretch(1);
    a_problemLabel = new QLabel(problem);
    a_problemLabel->setWordWrap(true);
    a_problemLabel->setAlignment(Qt::AlignCenter);
    a_problemLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    problemLayout->addWidget(a_problemLabel);
    auto* retryRow = new QHBoxLayout();
    a_retry = new QPushButton(tr("Read It Again"), problem);
    retryRow->addStretch(1);
    retryRow->addWidget(a_retry);
    retryRow->addStretch(1);
    problemLayout->addLayout(retryRow);
    problemLayout->addStretch(2);
    a_stack->addWidget(problem);
    layout->addWidget(a_stack, 1);
    setFocusProxy(a_view);

    // What the controls do.
    const QucsSettingsFile settings;
    setSidebarShown(settings.value(QLatin1String(kSidebarKey), true).toBool());
    a_view->setTheme(themeNamed(settings.value(QLatin1String(kBackgroundKey)).toString()));
    const bool labels = settings.value(QLatin1String(kLabelsKey), true).toBool();
    a_labelsButton->setChecked(labels);
    a_view->setLabelsShown(labels);
    a_view->setColorsAdapted(settings.value(QLatin1String(kContrastKey), true).toBool());
    const bool gridShown = settings.value(QLatin1String(kGridKey), true).toBool();
    a_gridButton->setChecked(gridShown);
    a_view->setGridShown(gridShown);
    a_view->setGridStyle(gridStyleNamed(settings.value(QLatin1String(kGridStyleKey)).toString()));
    connect(a_sidebarButton, &QToolButton::toggled, this, [this](bool on) {
        setSidebarShown(on);
        QucsSettingsFile().setValue(QLatin1String(kSidebarKey), on);
    });
    connect(a_labelsButton, &QToolButton::toggled, this, [this](bool on) {
        a_view->setLabelsShown(on);
        QucsSettingsFile().setValue(QLatin1String(kLabelsKey), on);
    });
    connect(a_gridButton, &QToolButton::toggled, this, &LayoutDoc::setGridShown);
    connect(a_routeButton, &QToolButton::toggled, this, &LayoutDoc::setRoutingShown);
    connect(a_sketchButton, &QToolButton::clicked, a_view, &LayoutView::clearSketches);
    connect(a_view, &LayoutView::sketchChanged, this, [this] { a_sketchButton->setVisible(a_view->hasSketch()); });
    connect(a_view, &LayoutView::gridToggleRequested, this, [this] { setGridShown(!a_view->gridShown()); });
    connect(a_view, &LayoutView::colorsChanged, this, &LayoutDoc::updateSwatches);
    connect(a_fitButton, &QToolButton::clicked, this, [this] { a_view->fit(); });
    connect(a_zoomOutButton, &QToolButton::clicked, this, [this] { a_view->zoomBy(1 / 1.25); });
    connect(a_zoomInButton, &QToolButton::clicked, this, [this] { a_view->zoomBy(1.25); });
    connect(a_depthBox, &QSpinBox::valueChanged, this, [this](int v) {
        a_view->setDepth(v >= AllLevels ? (1 << 20) : v);
    });
    connect(a_rulerButton, &QToolButton::toggled, this, [this](bool on) {
        a_view->setMode(on ? LayoutView::Mode::Ruler : LayoutView::Mode::Select);
        a_view->setFocus();
    });
    // The pen taken up and put down; its menu's undo and clearing.
    connect(a_penButton, &QToolButton::toggled, this, [this](bool on) {
        a_view->setMode(on ? LayoutView::Mode::Draw : LayoutView::Mode::Select);
        a_view->setFocus();
    });
    a_penButton->setColorChooser([this](const QColor& now) {
        const InADialog inADialog(this);   // (not freed under its own dialog)
        return QColorDialog::getColor(now, this, tr("The Pen's Colour"));
    });
    connect(a_penButton, &markup::PenButton::undoRequested, this, [this] { a_view->undoDrawing(); });
    connect(a_penButton, &markup::PenButton::clearPartRequested, this, [this] { a_view->clearDrawing(); });
    connect(a_penButton, &markup::PenButton::clearAllRequested, this, [this] { a_view->clearDrawing(true); });
    connect(a_view, &LayoutView::drawingChanged, this, &LayoutDoc::updatePen);
    connect(a_view, &LayoutView::drawingNotKept, this, [this](const QString& why) { a_info->setText(why); });
    // (Kept again: what the line says otherwise - it was left empty.)
    connect(a_view, &LayoutView::drawingKept, this, &LayoutDoc::updateInfo);
    connect(a_view, &LayoutView::modeChanged, this, [this](LayoutView::Mode mode) {
        const QSignalBlocker block(a_rulerButton), blockPen(a_penButton);
        a_rulerButton->setChecked(mode == LayoutView::Mode::Ruler);
        a_penButton->setChecked(mode == LayoutView::Mode::Draw);
    });
    connect(a_findButton, &QToolButton::clicked, this, [this] { a_searchBar->isVisible() ? hideSearch() : showSearch(); });
    connect(a_findField, &QLineEdit::textChanged, this, [this](const QString& text) { find(text); });
    connect(a_findField, &QLineEdit::returnPressed, this, [this] {
        findNext(QApplication::keyboardModifiers() & Qt::ShiftModifier);
    });
    connect(findPrev, &QToolButton::clicked, this, [this] { findNext(true); });
    connect(findNextButton, &QToolButton::clicked, this, [this] { findNext(false); });
    connect(findClose, &QToolButton::clicked, this, &LayoutDoc::hideSearch);
    auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), a_findField);
    escape->setContext(Qt::WidgetShortcut);
    connect(escape, &QShortcut::activated, this, &LayoutDoc::hideSearch);
    connect(a_cancel, &QPushButton::clicked, this, &LayoutDoc::cancelLoading);
    connect(a_retry, &QPushButton::clicked, this, [this] {
        a_keepView = a_layout != nullptr;
        startReading();
    });

    connect(a_cells, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) {
        fillCellChildren(item);
        if (a_found.isEmpty()) a_openRows.insert(rowPath(item));
    });
    connect(a_cells, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem* item) { a_openRows.remove(rowPath(item)); });
    connect(a_cells, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
        const int cell = item->data(0, Qt::UserRole).toInt();
        if (cell != shownCell()) showCell(cell);
    });
    connect(a_layers, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem* item, int column) {
        if (column != 0) return;
        const int layer = item->data(0, Qt::UserRole).toInt();
        const bool on = item->checkState(0) == Qt::Checked;
        if (layer < 0) {
            // A group (KLayout's look): its layers all shown or hidden.
            QList<int> layers;
            const std::function<void(QTreeWidgetItem*)> collect = [&](QTreeWidgetItem* it) {
                for (int i = 0; i < it->childCount(); ++i) {
                    const int l = it->child(i)->data(0, Qt::UserRole).toInt();
                    if (l >= 0) layers << l;
                    else collect(it->child(i));
                }
            };
            collect(item);
            setLayersVisible(layers, on);
            return;
        }
        if (layer < a_view->styles().size() && a_view->styles().at(layer).visible != on) setLayerVisible(layer, on);
    });
    connect(a_layers, &QTreeWidget::customContextMenuRequested, this, [this](QPoint at) {
        QTreeWidgetItem* item = a_layers->itemAt(at);
        const int layer = item != nullptr ? item->data(0, Qt::UserRole).toInt() : -1;
        auto* menu = new QMenu(this);
        // (All at once: one by one, each went through every row - 1.1 s
        //  for 4000 layers.)
        menu->addAction(tr("Show All"), this, [this] { setLayersVisible(allLayers(), true); });
        menu->addAction(tr("Hide All"), this, [this] { setLayersVisible(allLayers(), false); });
        if (layer >= 0) {
            menu->addAction(tr("Show Only This"), this, [this, layer] { showOnly(layer); });
            menu->addAction(tr("Colour…"), this, [this, layer] {
                const InADialog inADialog(this);   // (not freed under its own dialog)
                QVector<LayerStyle> styles = a_view->styles();
                const QColor c = QColorDialog::getColor(styles[layer].frame, this, tr("The Colour of %1").arg(a_layout->layers.at(layer).key.text()));
                if (c.isValid()) setLayerColour(layer, c);
            });
        }
        menu->addSeparator();
        menu->addAction(tr("Load Layer Properties…"), this, &LayoutDoc::chooseLayerProperties);
        menu->addAction(tr("Colours of the Palette"), this, &LayoutDoc::usePalette);
        QAction* look = menu->addAction(tr("Draw the .lyp as KLayout Does"), this, [this](bool on) { setKLayoutLook(on); });
        look->setCheckable(true);
        look->setChecked(klayoutLook());
        look->setEnabled(!a_lyp.isEmpty());
        qucs_s::popUp(menu, a_layers->viewport()->mapToGlobal(at));
    });

    connect(a_view, &LayoutView::pointerMoved, this, [this](QPointF at, bool inside) {
        if (!inside || !a_layout) {
            a_position->clear();
            return;
        }
        a_position->setText(tr("x %1  y %2 µm").arg(micrometres(*a_layout, at.x()), micrometres(*a_layout, at.y())));
    });
    connect(a_view, &LayoutView::selectionChanged, this, &LayoutDoc::updateInfo);
    connect(a_view, &LayoutView::rulersChanged, this, &LayoutDoc::updateInfo);
    connect(a_view, &LayoutView::drawnInPartChanged, this, &LayoutDoc::updateInfo);
    connect(a_view, &LayoutView::cellRequested, this, [this](int cell) { showCell(cell); });
    // The nets lit: taken away in the view (Escape, another cell, the file
    // read again), gone from the list too.
    connect(a_view, &LayoutView::highlightsChanged, this, [this] {
        if (a_view->highlights().isEmpty() && !a_lit.isEmpty()) {
            a_lit.clear();
            a_litNumbers.clear();
            fillNetList();
        }
    });
    connect(a_view, &LayoutView::stopRequested, this, &LayoutDoc::stopTracingNets);
    connect(a_nets, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
        const int i = a_nets->indexOfTopLevelItem(item);
        if (i < 0 || i >= a_lit.size()) return;
        const QRectF b = a_lit.at(i).bounds;
        const double m = std::max(b.width(), b.height()) * 0.05 + 1;
        a_view->showRegion(b.adjusted(-m, -m, m, m));
    });
    connect(a_nets, &QWidget::customContextMenuRequested, this, [this](QPoint at) {
        auto* menu = new QMenu(this);
        const int i = a_nets->indexOfTopLevelItem(a_nets->itemAt(at));
        if (i >= 0 && i < a_lit.size())
            // (A name's & doubled: a menu took it for a shortcut's mark.)
            menu->addAction(tr("Take %1 Away").arg(QString(highlightedNetName(i)).replace(QLatin1Char('&'), QStringLiteral("&&"))), this, [this, i] {
                if (i >= a_lit.size()) return;
                a_lit.removeAt(i);
                a_litNumbers.removeAt(i);
                fillNetList();
            });
        menu->addAction(tr("Take Every Net Away"), this, &LayoutDoc::clearHighlightedNets);
        qucs_s::popUp(menu, a_nets->viewport()->mapToGlobal(at));
    });
    connect(a_view, &LayoutView::menuRequested, this, [this](QPoint at) {
        // The shape right-clicked selected, when nothing was - before the
        // menu is made: selected after it, it had no Zoom to the Selection.
        if (!a_view->selection()) a_view->selectAt(a_view->mapFromGlobal(at));
        auto* menu = new QMenu(this);
        QAction* copy = menu->addAction(tr("Copy"), this, &LayoutDoc::copySelection);
        copy->setShortcut(QKeySequence::Copy);
        menu->addAction(tr("Show the Whole Cell"), this, [this] { a_view->fit(); });
        if (a_view->selection()) menu->addAction(tr("Zoom to the Selection"), this, &LayoutDoc::zoomToSelection);
        // The net of the shape selected.
        QAction* net = menu->addAction(tr("Highlight Net"), this, [this] { highlightSelectedNet(); });
        net->setEnabled(a_view->selection() && !a_view->selection()->isText());
        net->setToolTip(tr("The metal joined to the shape selected, through the vias, lit over the layout"));
        if (!a_lit.isEmpty()) menu->addAction(tr("Take the Nets Lit Away"), this, &LayoutDoc::clearHighlightedNets);
        menu->addSeparator();
        QAction* ruler = menu->addAction(tr("Ruler"), this, [this](bool on) { a_rulerButton->setChecked(on); });
        ruler->setCheckable(true);
        ruler->setChecked(a_view->mode() == LayoutView::Mode::Ruler);
        QAction* pen = menu->addAction(tr("Pen"), this, [this](bool on) { a_penButton->setChecked(on); });
        pen->setCheckable(true);
        pen->setChecked(a_view->mode() == LayoutView::Mode::Draw);
        QAction* grid = menu->addAction(tr("Grid"), this, [this](bool on) { setGridShown(on); });
        grid->setCheckable(true);
        grid->setChecked(a_view->gridShown());
        if (a_view->drawing().count(a_view->drawingPart()) > 0)
            menu->addAction(tr("Clear the Drawings on This Cell"), this, [this] { a_view->clearDrawing(); });
        if (!a_view->rulers().isEmpty()) {
            menu->addAction(tr("Clear the Rulers"), this, [this] { a_view->clearRulers(); });
            menu->addAction(tr("Cross-Section to Multiphysics…"), this, &LayoutDoc::crossSectionFromRuler);
            menu->addAction(tr("Process Flow to Multiphysics"), this, &LayoutDoc::processFlowFromRuler);
        }
        menu->addSeparator();
        menu->addAction(tr("Find a Cell…"), this, &LayoutDoc::showSearch);
        if (a_layout && shownCell() >= 0 && a_layout->cells.at(shownCell()).parents > 0) {
            const int top = a_layout->mainCell();
            menu->addAction(tr("Show %1").arg(QString(a_layout->cells.at(top).name).replace(QLatin1Char('&'), QStringLiteral("&&"))), this,
                            [this, top] { showCell(top); });
        }
        qucs_s::popUp(menu, at);
    });
    restyle();
}

QIcon LayoutDoc::toolIcon(ToolIcon which)
{
    switch (which) {
    case ToolIcon::Fit: return glyph(GlyphIcon::Fit);
    case ToolIcon::Ruler: return glyph(GlyphIcon::Ruler);
    case ToolIcon::Picture: return glyph(GlyphIcon::Picture);
    case ToolIcon::Reload: break;
    }
    return glyph(GlyphIcon::Reload);
}

void LayoutDoc::makeToolButton(QToolButton* button)
{
    button->setAutoRaise(true);
    button->setIconSize(QSize(16, 16));
    button->setFocusPolicy(Qt::NoFocus);
    button->setToolButtonStyle(Qt::ToolButtonIconOnly);
    button->setProperty("layoutTool", true);
}

QString LayoutDoc::toolButtonRules(const QPalette& pal)
{
    return QStringLiteral("QToolButton[layoutTool=\"true\"] { padding: 3px; border: none; border-radius: 4px; }"
                          "QToolButton[layoutTool=\"true\"]:hover { background: %1; }"
                          "QToolButton[layoutTool=\"true\"]:checked { background: %2; }"
                          "QToolButton[layoutTool=\"true\"]::menu-indicator { image: none; }")
               .arg(pal.color(QPalette::Midlight).name(), pal.color(QPalette::Mid).name())
        + qucs_s::apptheme::menuButtonRules(QStringLiteral("QToolButton[layoutTool=\"true\"]"));
}

void LayoutDoc::restyle()
{
    const QPalette pal = palette();
    const QColor line = pal.color(QPalette::Mid);
    const QString sheet = QStringLiteral(
                              "#layoutToolbar, #layoutSearch { border-bottom: 1px solid %1; }"
                              "#layoutInfo { border-top: 1px solid %1; }")
                              .arg(line.name())
        + toolButtonRules(pal);
    if (sheet != styleSheet()) setStyleSheet(sheet);
    a_view->update();
}

void LayoutDoc::changeEvent(QEvent* event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
        QTimer::singleShot(0, this, [this] {
            restyle();
            a_view->setStyles(a_view->styles());   // (drawn again in the theme's colours)
            updateSwatches();
        });
}

QWidget* LayoutDoc::sidebar() const
{
    return a_side;
}

void LayoutDoc::setSidebarShown(bool shown)
{
    a_side->setVisible(shown);
    const QSignalBlocker block(a_sidebarButton);
    a_sidebarButton->setChecked(shown);
}

void LayoutDoc::setName(const QString& name)
{
    // Saved under another name (Save As): the file is copied by save().
    if (!a_DocName.isEmpty()) a_watcher->removePath(a_DocName);
    if (!a_watcher->directories().isEmpty()) a_watcher->removePaths(a_watcher->directories());
    a_DocName = QFileInfo(name).absoluteFilePath();
}

int LayoutDoc::save()
{
    // A copy of the file, when it is saved under another name; nothing
    // else to write.
    if (a_source.isEmpty() || misc::isSameFile(a_source, a_DocName)) {
        if (!a_DocName.isEmpty() && QFileInfo::exists(a_DocName) && !a_watcher->files().contains(a_DocName))
            a_watcher->addPath(a_DocName);
        return 0;
    }
    QString error;
    if (!misc::copyFileOver(a_source, a_DocName, &error)) {
        misc::reportError(tr("%1 could not be copied to %2.").arg(QDir::toNativeSeparators(a_source), QDir::toNativeSeparators(a_DocName))
                          + QLatin1Char('\n') + error);
        return -1;
    }
    a_source = a_DocName;
    a_watcher->addPath(a_DocName);
    a_view->keepDrawingIn(a_DocName + QStringLiteral(".drawings"), false);   // (with the copy: written there)
    return 0;
}

bool LayoutDoc::load()
{
    if (!QFileInfo(a_DocName).isFile()) {
        misc::reportError(tr("There is no file %1.").arg(QDir::toNativeSeparators(a_DocName)));
        return false;
    }
    if (!a_watcher->files().contains(a_DocName)) a_watcher->addPath(a_DocName);
    // Its colours: a .lyp beside it.
    a_lyp = LayerProperties();
    a_lypFile = layerPropertiesBeside(a_DocName);
    if (!a_lypFile.isEmpty()) {
        QString error;
        a_lyp = readLayerPropertiesFile(a_lypFile, &error);
        if (a_lyp.isEmpty()) a_lypFile.clear();
    }
    a_keepView = false;
    // The pen's strokes on it, kept beside it
    // (a tab closed, they were lost).
    a_view->keepDrawingIn(a_DocName + QStringLiteral(".drawings"));
    startReading();
    return true;
}

void LayoutDoc::startReading()
{
    if (a_job) a_job->cancelled = true;
    auto job = std::make_shared<Job>();
    job->path = a_DocName;
    job->size = QFileInfo(a_DocName).size();
    a_job = job;
    a_problem.clear();
    a_loadingLabel->setText(tr("Reading %1 (%2)…").arg(QFileInfo(a_DocName).fileName(), QLocale().formattedDataSize(job->size)));
    a_progress->setRange(0, 0);
    // A reload keeps what is shown until the new one is there.
    if (!a_keepView || !a_layout) {
        a_stack->setCurrentIndex(1);
        a_toolbar->setEnabled(false);
    }
    QThread* thread = QThread::create([job] {
        while (readingHeld().load() && !job->cancelled.load()) QThread::msleep(2);
        job->result = read(job->path, &job->error, &job->cancelled, &job->progress);
    });
    // (A main thread's stack, 8 MB: a thread's is 512 kB on macOS, where a
    // layout's hierarchy was walked by recursion.)
    thread->setStackSize(8u << 20);
    connect(thread, &QThread::finished, this, [this, job] {
        if (job == a_job) readingDone();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
    a_progressTimer->start();
}

std::atomic_bool& LayoutDoc::readingHeld()
{
    static std::atomic_bool held{false};
    return held;
}

bool LayoutDoc::waitForLoaded(int ms)
{
    // (In an event loop that sleeps, woken as the read ends: a loop of
    //  processEvents never slept, and a Save panel opened while a layout
    //  tool waited for a large file never reached the screen on macOS.)
    misc::waitWhile([this] { return a_job != nullptr; }, ms, [this](QObject* context, const std::function<void()>& look) {
        connect(this, &LayoutDoc::loaded, context, look, Qt::QueuedConnection);
    });
    return !a_job;
}

void LayoutDoc::cancelLoading()
{
    if (!a_job) return;
    a_job->cancelled = true;
    a_job.reset();
    a_progressTimer->stop();
    if (a_layout) {   // (a reload: what was there stays)
        a_stack->setCurrentIndex(0);
        a_toolbar->setEnabled(true);
        return;
    }
    showProblem(tr("The reading of %1 was cancelled.").arg(QFileInfo(a_DocName).fileName()));
    emit loaded(false);
}

void LayoutDoc::readingDone()
{
    const std::shared_ptr<Job> job = a_job;
    a_job.reset();
    a_progressTimer->stop();
    if (!job->result) {
        if (a_keepView && a_layout) {
            a_stack->setCurrentIndex(0);
            a_toolbar->setEnabled(true);
            a_info->setText(tr("%1 could not be read again: %2 It is shown as it was.").arg(QFileInfo(a_DocName).fileName(), job->error));
            a_problem = job->error;
            emit loaded(false);
            return;
        }
        showProblem(job->error.isEmpty() ? tr("%1 could not be read.").arg(QFileInfo(a_DocName).fileName()) : job->error);
        emit loaded(false);
        return;
    }
    const bool keep = a_keepView && a_layout;
    a_layout = job->result;
    if (!keep) noteRecentLayout(a_DocName);
    layoutReady(keep);
    emit loaded(true);
    if (keep) emit reloaded();
}

void LayoutDoc::layoutReady(bool keepView)
{
    const QString oldCell = keepView && a_view->layout() && a_view->cell() >= 0 ? a_view->layout()->cells.at(a_view->cell()).name : QString();
    const QPointF center = a_view->center();
    const double scale = a_view->scale();
    QHash<LayerKey, bool> shown;
    if (keepView && a_view->layout())
        for (int i = 0; i < a_view->layout()->layers.size() && i < a_view->styles().size(); ++i)
            shown.insert(a_view->layout()->layers.at(i).key, a_view->styles().at(i).visible);
    a_plan = planLayers(*a_layout, a_lyp, drawsKLayoutLook());
    QVector<LayerStyle>& styles = a_plan.styles;
    for (int i = 0; i < styles.size(); ++i)
        if (shown.contains(a_layout->layers.at(i).key)) styles[i].visible = shown.value(a_layout->layers.at(i).key);
    stopTracingNets();
    // (Read again: its rulers kept, as the view and the pen's strokes are -
    // a layout written again at each run of its generator lost them.)
    const QList<QLineF> rulers = keepView ? a_view->rulers() : QList<QLineF>();
    a_view->setLayout(a_layout);
    for (const QLineF& r : rulers) a_view->addRuler(r);
    a_view->setStyles(styles);
    a_stack->setCurrentIndex(0);
    a_toolbar->setEnabled(true);
    if (!keepView) a_openRows.clear();
    // (The old layout's search found by its cells' numbers: found again
    // below.)
    a_found.clear();
    a_foundAt = -1;
    fillCells();
    const int again = oldCell.isEmpty() ? -1 : a_layout->cellIndex(oldCell);
    if (keepView && again >= 0) {
        showCell(again, false);
        a_view->setView(center, scale);
    } else {
        showCell(a_layout->mainCell(), true);
    }
    fillLayers();
    if (a_searchBar->isVisible() && !a_findField->text().isEmpty()) find(a_findField->text());
    updateInfo();
}

int LayoutDoc::shownCell() const
{
    return a_view->cell();
}

void LayoutDoc::showCell(int cell, bool fit)
{
    if (!a_layout || cell < 0 || cell >= a_layout->cells.size()) {
        a_cellLabel->setText(a_layout && a_layout->cells.isEmpty() ? tr("No cells") : QString());
        return;
    }
    if (cell != a_view->cell()) stopTracingNets();
    a_view->setCell(cell);
    if (fit) a_view->fit();
    const Cell& c = a_layout->cells.at(cell);
    a_cellLabel->setText(tr("Cell %1").arg(c.name));
    a_cellLabel->setToolTip(tr("%1: %2 × %3 µm").arg(c.name, micrometres(*a_layout, c.bounds.width()), micrometres(*a_layout, c.bounds.height())));
    // (The tree is not filled again here: that closed every row opened
    // to reach a cell placed below the top.)
    markShownCell(cell);
    updateInfo();
    updatePen();
}

void LayoutDoc::updatePen()
{
    const markup::Drawing& d = a_view->drawing();
    a_penButton->setDrawingState(d.canUndo(), d.count(a_view->drawingPart()), int(d.strokes().size()));
}

int LayoutDoc::depth() const
{
    return a_view->depth() >= (1 << 20) ? -1 : a_view->depth();
}

void LayoutDoc::setDepth(int depth)
{
    a_depthBox->setValue(depth < 0 || depth >= AllLevels ? AllLevels : depth);
    a_view->setDepth(depth < 0 || depth >= AllLevels ? (1 << 20) : depth);
}

void LayoutDoc::markShownCell(int cell)
{
    const QSignalBlocker block(a_cells);
    QTreeWidgetItem* current = a_cells->currentItem();
    QTreeWidgetItem* inSight = nullptr;
    for (QTreeWidgetItemIterator it(a_cells); *it; ++it) {
        QTreeWidgetItem* item = *it;
        if (!item->data(0, Qt::UserRole).isValid()) continue;   // a closed row's "…"
        QFont f = item->font(0);
        f.setBold(item->data(0, Qt::UserRole).toInt() == cell);
        item->setFont(0, f);
        if (!f.bold() || inSight) continue;
        bool shown = true;   // every row above it open
        for (QTreeWidgetItem* up = item->parent(); up && shown; up = up->parent()) shown = up->isExpanded();
        if (shown) inSight = item;
    }
    // The row clicked stays current; else one in sight (making a row
    // current opens the rows above it, so a hidden one is not chosen).
    if (current && current->data(0, Qt::UserRole).isValid() && current->data(0, Qt::UserRole).toInt() == cell) return;
    if (inSight) a_cells->setCurrentItem(inSight);
    else a_cells->setCurrentItem(nullptr);
}

QString LayoutDoc::rowPath(const QTreeWidgetItem* item)
{
    QString path;
    for (; item; item = item->parent()) path.prepend(QChar(0x1f) + item->text(0));
    return path;
}

void LayoutDoc::fillCells()
{
    const QSignalBlocker block(a_cells);
    a_cells->clear();
    if (!a_layout) return;
    const auto row = [this](int cell, const QString& placed) {
        auto* item = new QTreeWidgetItem({a_layout->cells.at(cell).name, placed});
        item->setData(0, Qt::UserRole, cell);
        item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
        if (!a_layout->cells.at(cell).instances.isEmpty()) item->addChild(new QTreeWidgetItem({QStringLiteral("…")}));
        return item;
    };
    if (!a_found.isEmpty() || (a_searchBar->isVisible() && !a_findField->text().isEmpty())) {
        // A search: its cells, flat.
        for (int cell : a_found) {
            QTreeWidgetItem* item = row(cell, QString());
            qDeleteAll(item->takeChildren());
            a_cells->addTopLevelItem(item);
        }
        return;
    }
    for (int cell : a_layout->topCells) a_cells->addTopLevelItem(row(cell, QString()));
    // The rows that were open, open again (those whose cells are still
    // there).
    const std::function<void(QTreeWidgetItem*)> reopen = [&](QTreeWidgetItem* item) {
        if (!a_openRows.contains(rowPath(item))) return;
        fillCellChildren(item);
        item->setExpanded(true);
        for (int i = 0; i < item->childCount(); ++i) reopen(item->child(i));
    };
    for (int i = 0; i < a_cells->topLevelItemCount(); ++i) reopen(a_cells->topLevelItem(i));
}

void LayoutDoc::fillCellChildren(QTreeWidgetItem* item)
{
    if (!a_layout || item->childCount() != 1 || item->child(0)->data(0, Qt::UserRole).isValid()) return;
    const QSignalBlocker block(a_cells);
    qDeleteAll(item->takeChildren());
    const Cell& cell = a_layout->cells.at(item->data(0, Qt::UserRole).toInt());
    // Each cell it places once, with how many times; by name.
    QMap<QString, QPair<int, quint64>> placed;
    for (const Instance& inst : cell.instances) {
        if (inst.cell < 0) continue;
        auto& entry = placed[a_layout->cells.at(inst.cell).name];
        entry.first = inst.cell;
        entry.second += inst.repetition >= 0 ? cell.repetitions.at(inst.repetition).count() : 1;
    }
    for (auto it = placed.cbegin(); it != placed.cend(); ++it) {
        auto* child = new QTreeWidgetItem({it.key(), QStringLiteral("×%1").arg(QLocale().toString(it.value().second))});
        child->setData(0, Qt::UserRole, it.value().first);
        child->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
        if (!a_layout->cells.at(it.value().first).instances.isEmpty()) child->addChild(new QTreeWidgetItem({QStringLiteral("…")}));
        item->addChild(child);
    }
}

QPixmap LayoutDoc::swatchPixmap(const LayerStyle& style, const QColor& background, qreal ratio)
{
    if (style.klayout) {
        // As the canvas draws it: the pattern at the screen's pixels, the
        // frame a pixel wide (dashed as it is) round it.
        const int k = stipplePixels(ratio);
        QImage image((QSizeF(16, 12) * ratio).toSize(), QImage::Format_ARGB32_Premultiplied);
        image.fill(background);
        const int w = image.width(), h = image.height();
        const QRgb fill = style.fill.rgba(), frame = style.frame.rgba();
        for (int y = k; y < h - k; ++y)
            for (int x = k; x < w - k; ++x)
                if (style.stipple && style.stipple->at(x / k, y / k)) image.setPixel(x, y, fill);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool edge = x < k || y < k || x >= w - k || y >= h - k;
                const bool across = y < k || y >= h - k;
                if (edge && style.line.on(across ? x / k : (h - 1 - y) / k)) image.setPixel(x, y, frame);
            }
        QPixmap pm = QPixmap::fromImage(image);
        pm.setDevicePixelRatio(ratio);
        return pm;
    }
    // (Its frame filled, a pixel wide at its edge, whole at any ratio:
    // stroked - a rectangle through the pixels' centres - at a Retina
    // screen's 2, its left corners' outer device pixels stayed the
    // background.)
    QPixmap pm(QSize(16, 12) * ratio);
    pm.setDevicePixelRatio(ratio);
    pm.fill(style.frame);
    QPainter p(&pm);
    const QRectF inside(1, 1, 14, 10);
    p.fillRect(inside, background);
    if (style.pattern != Qt::NoBrush) p.fillRect(inside, QBrush(style.fill, style.pattern));
    return pm;
}

QIcon LayoutDoc::swatch(const LayerStyle& given) const
{
    // As the canvas draws it, on the canvas's background.
    return QIcon(swatchPixmap(a_view->shownStyle(given), a_view->colors().background, devicePixelRatioF()));
}

void LayoutDoc::updateSwatches()
{
    for (int i = 0; i < a_layerItems.size(); ++i) updateLayerItem(i);
}

void LayoutDoc::fillLayers()
{
    const QSignalBlocker block(a_layers);
    a_layers->clear();
    a_layerItems.clear();
    if (!a_layout) return;
    a_layerItems.resize(a_layout->layers.size(), nullptr);
    const auto layerRow = [this](int i) {
        auto* item = new QTreeWidgetItem();
        item->setData(0, Qt::UserRole, i);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
        a_layerItems[i] = item;
        return item;
    };
    bool groups = false;
    if (!a_plan.rows.isEmpty()) {
        // KLayout's look: the .lyp's groups and layers in its order.
        const std::function<QTreeWidgetItem*(const LayerPlan::Row&)> build = [&](const LayerPlan::Row& row) -> QTreeWidgetItem* {
            if (row.layer >= 0) return row.layer < a_layerItems.size() ? layerRow(row.layer) : nullptr;
            groups = true;
            auto* item = new QTreeWidgetItem({row.name});
            item->setData(0, Qt::UserRole, -1);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
            for (const LayerPlan::Row& child : row.children)
                if (QTreeWidgetItem* c = build(child)) item->addChild(c);
            return item;
        };
        for (const LayerPlan::Row& row : std::as_const(a_plan.rows))
            if (QTreeWidgetItem* item = build(row)) a_layers->addTopLevelItem(item);
    } else {
        for (int i = 0; i < a_layout->layers.size(); ++i) a_layers->addTopLevelItem(layerRow(i));
    }
    a_layers->setRootIsDecorated(groups);
    if (groups) a_layers->expandAll();
    for (int i = 0; i < a_layout->layers.size(); ++i) updateLayerItem(i);
    updateGroupItems();
}

void LayoutDoc::updateLayerItem(int layer)
{
    QTreeWidgetItem* item = layerItem(layer);
    if (!a_layout || item == nullptr || layer >= a_view->styles().size()) return;
    const QSignalBlocker block(a_layers);
    const LayerInfo& info = a_layout->layers.at(layer);
    const LayerStyle& style = a_view->styles().at(layer);
    item->setText(0, style.name.isEmpty() ? info.key.text() : QStringLiteral("%1  %2").arg(info.key.text(), style.name));
    item->setText(1, QLocale().toString(info.shapes + info.labels));
    item->setToolTip(1, tr("%1 shapes, %2 texts").arg(QLocale().toString(info.shapes), QLocale().toString(info.labels)));
    // (Not valid, the .lyp says: KLayout shows it so, and draws it all the same.)
    QFont font = item->font(0);
    font.setItalic(!style.valid);
    item->setFont(0, font);
    item->setToolTip(0, style.valid ? QString() : tr("Not valid, the layer properties file says; drawn all the same, as KLayout draws it"));
    item->setIcon(0, swatch(style));
    item->setCheckState(0, style.visible ? Qt::Checked : Qt::Unchecked);
}

void LayoutDoc::updateGroupItems()
{
    const QSignalBlocker block(a_layers);
    // Each group as its layers are: all shown, none, or some; its shapes
    // theirs together.
    const std::function<QPair<int, int>(QTreeWidgetItem*, quint64*)> update = [&](QTreeWidgetItem* item, quint64* shapes) -> QPair<int, int> {
        const int layer = item->data(0, Qt::UserRole).toInt();
        if (layer >= 0) {
            *shapes += a_layout->layers.at(layer).shapes + a_layout->layers.at(layer).labels;
            return {item->checkState(0) == Qt::Checked ? 1 : 0, 1};
        }
        QPair<int, int> n{0, 0};
        quint64 mine = 0;
        for (int i = 0; i < item->childCount(); ++i) {
            const QPair<int, int> c = update(item->child(i), &mine);
            n.first += c.first;
            n.second += c.second;
        }
        item->setCheckState(0, n.first == 0 ? Qt::Unchecked : n.first == n.second ? Qt::Checked : Qt::PartiallyChecked);
        item->setText(1, QLocale().toString(mine));
        *shapes += mine;
        return n;
    };
    if (!a_layout) return;
    for (int i = 0; i < a_layers->topLevelItemCount(); ++i) {
        quint64 shapes = 0;
        update(a_layers->topLevelItem(i), &shapes);
    }
}

void LayoutDoc::setLayerVisible(int layer, bool visible)
{
    setLayersVisible({layer}, visible);
}

void LayoutDoc::setLayersVisible(const QList<int>& layers, bool visible)
{
    QVector<LayerStyle> styles = a_view->styles();
    bool changed = false;
    for (int layer : layers) {
        if (layer < 0 || layer >= styles.size() || styles[layer].visible == visible) continue;
        styles[layer].visible = visible;
        changed = true;
    }
    if (!changed) {
        updateGroupItems();
        return;
    }
    a_view->setStyles(styles);
    for (int layer : layers) updateLayerItem(layer);
    updateGroupItems();
}

QList<int> LayoutDoc::allLayers() const
{
    QList<int> all(a_view->styles().size());
    std::iota(all.begin(), all.end(), 0);
    return all;
}

void LayoutDoc::showOnly(int layer)
{
    QList<int> others = allLayers();
    others.removeOne(layer);
    setLayersVisible(others, false);
    setLayersVisible({layer}, true);
}

void LayoutDoc::setLayerColour(int layer, const QColor& colour)
{
    QVector<LayerStyle> styles = a_view->styles();
    if (layer < 0 || layer >= styles.size() || !colour.isValid()) return;
    styles[layer].frame = styles[layer].fill = colour;
    a_view->setStyles(styles);
    updateLayerItem(layer);
}

bool LayoutDoc::loadLayerProperties(const QString& path, QString* error)
{
    QString why;
    const LayerProperties lyp = readLayerPropertiesFile(path, &why);
    if (lyp.isEmpty()) {
        if (error != nullptr) *error = why;
        return false;
    }
    a_lyp = lyp;
    a_lypFile = QFileInfo(path).absoluteFilePath();
    applyStyles(false);
    return true;
}

void LayoutDoc::usePalette()
{
    a_lyp = LayerProperties();
    a_lypFile.clear();
    applyStyles(false);
}

void LayoutDoc::applyStyles(bool keepShown)
{
    if (!a_layout) return;
    QHash<LayerKey, bool> shown;
    if (keepShown && a_view->layout() == a_layout)
        for (int i = 0; i < a_layout->layers.size() && i < a_view->styles().size(); ++i) shown.insert(a_layout->layers.at(i).key, a_view->styles().at(i).visible);
    a_plan = planLayers(*a_layout, a_lyp, drawsKLayoutLook());
    for (int i = 0; i < a_plan.styles.size(); ++i)
        if (shown.contains(a_layout->layers.at(i).key)) a_plan.styles[i].visible = shown.value(a_layout->layers.at(i).key);
    a_view->setStyles(a_plan.styles);
    fillLayers();
}

bool LayoutDoc::klayoutLook()
{
    return QucsSettingsFile().value(QLatin1String(kLookKey), QStringLiteral("klayout")).toString() != QLatin1String("viewer");
}

void LayoutDoc::setKLayoutLook(bool on)
{
    QucsSettingsFile().setValue(QLatin1String(kLookKey), on ? QStringLiteral("klayout") : QStringLiteral("viewer"));
    everyLayoutTab([](LayoutDoc* doc) { doc->applyStyles(true); });
}

bool LayoutDoc::drawsKLayoutLook() const
{
    return !a_lyp.isEmpty() && klayoutLook();
}

QStringList LayoutDoc::recentLayouts()
{
    return QucsSettingsFile().value(QLatin1String(kRecentKey)).toStringList();
}

void LayoutDoc::noteRecentLayout(const QString& file)
{
    if (file.isEmpty()) return;
    const QString path = QFileInfo(file).absoluteFilePath();
    QStringList list = recentLayouts();
    list.removeAll(path);
    list.prepend(path);
    while (list.size() > MostRecent) list.removeLast();
    QucsSettingsFile().setValue(QLatin1String(kRecentKey), list);
}

void LayoutDoc::clearRecentLayouts()
{
    QucsSettingsFile().remove(QLatin1String(kRecentKey));
}

void LayoutDoc::fillRecentMenu()
{
    a_recentMenu->clear();
    const QStringList list = recentLayouts();
    if (list.isEmpty()) {
        a_recentMenu->addAction(tr("No Layouts Opened Lately"))->setEnabled(false);
    } else {
        const QFontMetrics fm(a_recentMenu->font());
        for (const QString& file : list) {
            const QFileInfo info(file);
            const bool there = info.isFile();
            // Its name, its folder beside it (where the shortcut would be);
            // one no longer there said so, and not to be chosen.
            QString text = info.fileName();
            text.replace(QLatin1Char('&'), QStringLiteral("&&"));
            if (!there) text += QLatin1Char(' ') + tr("(missing)");
            QString folder = info.absolutePath();
            if (const QString home = QDir::homePath(); folder == home || folder.startsWith(home + QLatin1Char('/')))
                folder = QLatin1Char('~') + folder.mid(home.size());
            text += QLatin1Char('\t') + fm.elidedText(QDir::toNativeSeparators(folder), Qt::ElideMiddle, 280).replace(QLatin1Char('&'), QStringLiteral("&&"));
            QAction* a = a_recentMenu->addAction(text, this, [this, file] { openRecent(file); });
            a->setData(file);
            a->setEnabled(there);
            a->setToolTip(there ? QDir::toNativeSeparators(file) : tr("%1 is no longer there").arg(QDir::toNativeSeparators(file)));
        }
    }
    a_recentMenu->addSeparator();
    QAction* clear = a_recentMenu->addAction(tr("Clear the List"), this, [] { clearRecentLayouts(); });
    clear->setObjectName(QStringLiteral("layoutRecentClear"));
    clear->setEnabled(!list.isEmpty());
}

bool LayoutDoc::openRecent(const QString& file)
{
    if (a_App == nullptr) return false;
    const QString path = QFileInfo(file).absoluteFilePath();
    if (!QFileInfo(path).isFile()) {
        a_App->statusBar()->showMessage(tr("%1 is no longer there.").arg(QDir::toNativeSeparators(path)), 6000);
        return false;
    }
    // As File > Open does: open already, its tab brought to the front;
    // else in a new tab.
    return a_App->gotoPage(path);
}

void LayoutDoc::everyLayoutTab(const std::function<void(LayoutDoc*)>& apply)
{
    apply(this);
    if (a_App != nullptr)
        for (QucsDoc* doc : a_App->allDocuments())
            if (auto* other = dynamic_cast<LayoutDoc*>(doc); other != nullptr && other != this) apply(other);
}

void LayoutDoc::setCanvasTheme(LayoutView::Theme theme)
{
    QucsSettingsFile().setValue(QLatin1String(kBackgroundKey), nameOf(theme));
    everyLayoutTab([theme](LayoutDoc* doc) { doc->a_view->setTheme(theme); });
}

void LayoutDoc::setColorsAdapted(bool adapted)
{
    QucsSettingsFile().setValue(QLatin1String(kContrastKey), adapted);
    everyLayoutTab([adapted](LayoutDoc* doc) { doc->a_view->setColorsAdapted(adapted); });
}

void LayoutDoc::setLabelsShown(bool shown)
{
    // (The button's toggle draws and keeps it.)
    a_labelsButton->setChecked(shown);
}

void LayoutDoc::setGridShown(bool shown)
{
    QucsSettingsFile().setValue(QLatin1String(kGridKey), shown);
    everyLayoutTab([shown](LayoutDoc* doc) {
        doc->a_view->setGridShown(shown);
        const QSignalBlocker block(doc->a_gridButton);
        doc->a_gridButton->setChecked(shown);
    });
    if (a_App != nullptr) a_App->updateGridAction();   // View > Show Grid
}

void LayoutDoc::setGridStyle(LayoutView::GridStyle style)
{
    QucsSettingsFile().setValue(QLatin1String(kGridStyleKey), nameOf(style));
    everyLayoutTab([style](LayoutDoc* doc) { doc->a_view->setGridStyle(style); });
}

void LayoutDoc::showRouting()
{
    a_routeButton->setChecked(true);   // (setRoutingShown makes it)
    if (a_routerPanel) a_routerPanel->refresh();
}

void LayoutDoc::setRoutingShown(bool shown)
{
    if (shown && !a_routerPanel) {
        a_routerPanel = new qucs_s::routing::RouterPanel(this, a_splitter);
        a_splitter->addWidget(a_routerPanel);
        QList<int> sizes = a_splitter->sizes();
        if (sizes.size() == 3) {
            const int panel = 300;
            sizes[1] = std::max(200, sizes[1] - panel);
            sizes[2] = panel;
            a_splitter->setSizes(sizes);
        }
    }
    if (a_routerPanel) {
        a_routerPanel->setVisible(shown);
        if (shown) a_routerPanel->refresh();
        else a_view->setOverlays({});
    }
    if (a_routeButton->isChecked() != shown) a_routeButton->setChecked(shown);
}

void LayoutDoc::chooseLayerProperties()
{
    const InADialog inADialog(this);   // (not freed under its own dialogs)
    const QString path = QFileDialog::getOpenFileName(this, tr("Layer Properties"), QFileInfo(a_DocName).absolutePath(),
                                                      tr("KLayout Layer Properties") + QStringLiteral(" (*.lyp);;") + tr("Any File") + QStringLiteral(" (*)"));
    if (path.isEmpty()) return;
    QString error;
    if (!loadLayerProperties(path, &error))
        QMessageBox::warning(this, tr("Layer Properties"), tr("%1 could not be read: %2").arg(QFileInfo(path).fileName(), error));
}

QString LayoutDoc::describe(const Found& found) const
{
    if (!a_layout) return QString();
    const Cell& cell = a_layout->cells.at(found.cell);
    const auto um = [this](double v) { return micrometres(*a_layout, v); };
    const auto layerText = [this](quint32 layer) {
        const LayerInfo& info = a_layout->layers.at(int(layer));
        const QString name = int(layer) < a_view->styles().size() ? a_view->styles().at(int(layer)).name : info.name;
        return name.isEmpty() ? info.key.text() : QStringLiteral("%1 (%2)").arg(info.key.text(), name);
    };
    QStringList via;
    for (int c : found.via) via << a_layout->cells.at(c).name;
    const QString where = found.via.size() > 1 ? tr("in %1 (%2)").arg(cell.name, via.join(QStringLiteral(" › "))) : tr("in %1").arg(cell.name);
    if (found.isText()) {
        const Label& l = cell.labels.at(found.label);
        const QPointF at = found.transform.map(l.origin);
        return tr("Text \"%1\" on %2 %3, at %4, %5 µm").arg(l.text, layerText(l.layer), where, um(at.x()), um(at.y()));
    }
    const qucs_s::layout::Shape& sh = cell.shapes.at(found.shape);
    const QRectF b = outlineOf(*a_layout, found).boundingRect();
    QString text;
    if (sh.kind == ShapeKind::Path && sh.path >= 0) {
        const PathInfo& path = cell.paths.at(sh.path);
        // (Its width as placed, as its points are: a magnified placement's
        // path was said as wide as in its cell.)
        const double width = path.width * std::sqrt(std::abs(found.transform.determinant()));
        // (In one arg(): a cell or a layer named with "%3" took the count in.)
        text = tr("Path on %1 %2: %3 points, %4 µm wide%5")
                   .arg(layerText(sh.layer), where, QString::number(path.count), um(width), path.ends.isEmpty() ? QString() : tr(", ends %1").arg(path.ends));
    } else {
        text = tr("Polygon on %1 %2: %3 points").arg(layerText(sh.layer), where, QString::number(sh.count));
    }
    text += tr(", %1 × %2 µm from %3, %4 to %5, %6")
                .arg(um(b.width()), um(b.height()), um(b.left()), um(b.top()), um(b.right()), um(b.bottom()));
    if (sh.properties >= 0) {
        QStringList props;
        for (const auto& [name, value] : cell.properties.at(sh.properties)) props << QStringLiteral("%1 = %2").arg(name, value);
        text += tr("; properties: %1").arg(props.join(QStringLiteral(", ")));
    }
    return text;
}

QString LayoutDoc::rulerSaid() const
{
    if (!a_layout || a_view->rulers().isEmpty()) return QString();
    const QLineF r = a_view->rulers().last();
    const QPointF d = r.p2() - r.p1();
    return tr("Ruler: %1 µm (dx %2, dy %3) from %4, %5 to %6, %7")
        .arg(micrometres(*a_layout, std::hypot(d.x(), d.y())), micrometres(*a_layout, d.x()), micrometres(*a_layout, d.y()),
             micrometres(*a_layout, r.p1().x()), micrometres(*a_layout, r.p1().y()), micrometres(*a_layout, r.p2().x()))
        .arg(micrometres(*a_layout, r.p2().y()));
}

void LayoutDoc::updateInfo()
{
    if (!a_layout) {
        a_info->clear();
        a_info->setToolTip(QString());
        return;
    }
    // A net being traced: said, with how to stop it.
    if (!a_tracing.isEmpty()) {
        a_info->setText(tr("Tracing the net… (Escape stops it)"));
        a_info->setToolTip(QString());   // (not the selection's, from before)
        return;
    }
    if (a_view->selection()) {
        QString text = describe(*a_view->selection());
        // (A shape's layer a process flow's mask: its steps, in the open
        // models of this layout.)
        const Found& f = *a_view->selection();
        if (!f.isText() && f.cell >= 0 && f.shape >= 0 && a_App != nullptr) {
            const quint32 index = a_layout->cells.at(f.cell).shapes.at(f.shape).layer;
            if (index < quint32(a_layout->layers.size())) {
                const LayerKey key = a_layout->layers.at(int(index)).key;
                QStringList steps;
                for (QucsDoc* d : a_App->allDocuments()) {
                    auto* m = dynamic_cast<MultiphysicsDoc*>(d);
                    if (m == nullptr) continue;
                    const qucs_s::fem::Model& model = m->model();
                    for (const qucs_s::fem::Node& flow : model.geometry().children) {
                        if (flow.type != QLatin1String("process") || !flow.enabled) continue;
                        QString file = flow.text(QStringLiteral("file")).trimmed();
                        if (file.isEmpty()) continue;
                        if (QFileInfo(file).isRelative() && !model.fileName.isEmpty()) file = QFileInfo(model.fileName).absoluteDir().absoluteFilePath(file);
                        if (QFileInfo(file).canonicalFilePath() != QFileInfo(getDocName()).canonicalFilePath()) continue;
                        for (const qucs_s::fem::Node& step : flow.children) {
                            qucs_s::fem::LayoutLayer l;
                            if (step.enabled && step.text(QStringLiteral("mask")) == QLatin1String("layer")
                                && qucs_s::fem::layoutLayerNamed(step.text(QStringLiteral("layer")), file, &l) && l.layer == key.layer
                                && l.datatype == key.datatype)
                                steps << tr("%1 (%2)").arg(step.name(), QFileInfo(model.fileName).fileName().isEmpty() ? tr("an untitled model") : QFileInfo(model.fileName).fileName());
                        }
                    }
                }
                if (!steps.isEmpty()) text += tr(" - the mask of %1").arg(steps.join(QLatin1String(", ")));
            }
        }
        a_info->setText(text);
        a_info->setToolTip(a_info->text());
        return;
    }
    if (!a_view->rulers().isEmpty()) {
        a_info->setText(rulerSaid());
        a_info->setToolTip(QString());
        return;
    }
    QString text = tr("%1, %2 and %3 on %4; a database unit of %5 µm")
                       .arg(counted(quint64(a_layout->shownCellCount()), QT_TRANSLATE_NOOP("LayoutDoc", "%1 cell"), QT_TRANSLATE_NOOP("LayoutDoc", "%1 cells")),
                            counted(a_layout->shapeCount, QT_TRANSLATE_NOOP("LayoutDoc", "%1 shape"), QT_TRANSLATE_NOOP("LayoutDoc", "%1 shapes")),
                            counted(a_layout->labelCount, QT_TRANSLATE_NOOP("LayoutDoc", "%1 text"), QT_TRANSLATE_NOOP("LayoutDoc", "%1 texts")),
                            counted(quint64(a_layout->layers.size()), QT_TRANSLATE_NOOP("LayoutDoc", "%1 layer"), QT_TRANSLATE_NOOP("LayoutDoc", "%1 layers")),
                            micrometres(*a_layout, a_layout->dbu));
    if (a_view->drawnInPart()) text += tr(" - drawn in part: too much in sight, zoom in");
    if (!a_layout->warnings.isEmpty()) text += tr(" - %1").arg(a_layout->warnings.first());
    a_info->setText(text);
    a_info->setToolTip(a_layout->warnings.join(QLatin1Char('\n')));
}

void LayoutDoc::showProblem(const QString& text)
{
    a_problem = text;
    a_problemLabel->setText(text);
    a_stack->setCurrentIndex(2);
    a_toolbar->setEnabled(false);
}

bool LayoutDoc::reload()
{
    a_keepView = true;
    // Its .lyp too, which may have changed with it.
    if (!a_lypFile.isEmpty()) {
        QString error;
        const LayerProperties lyp = readLayerPropertiesFile(a_lypFile, &error);
        if (!lyp.isEmpty()) a_lyp = lyp;
    }
    startReading();
    return true;
}

void LayoutDoc::showSearch()
{
    a_searchBar->show();
    a_findField->setFocus();
    a_findField->selectAll();
    if (!a_side->isVisible()) setSidebarShown(true);
    if (!a_findField->text().isEmpty()) find(a_findField->text());
}

void LayoutDoc::hideSearch()
{
    a_searchBar->hide();
    a_found.clear();
    a_foundAt = -1;
    fillCells();
    showCell(shownCell(), false);
    a_view->setFocus();
}

void LayoutDoc::find(const QString& text)
{
    a_found.clear();
    a_foundAt = -1;
    const QString t = text.trimmed();
    if (a_layout && !t.isEmpty()) {
        const bool wild = t.contains(QLatin1Char('*')) || t.contains(QLatin1Char('?'));
        const QRegularExpression pattern(wild ? QRegularExpression::wildcardToRegularExpression(t, QRegularExpression::UnanchoredWildcardConversion)
                                              : QRegularExpression::escape(t),
                                         QRegularExpression::CaseInsensitiveOption);
        for (int c = 0; c < a_layout->cells.size(); ++c)
            if (c != a_layout->contextCell && pattern.match(a_layout->cells.at(c).name).hasMatch()) a_found.append(c);
        std::sort(a_found.begin(), a_found.end(), [this](int a, int b) { return a_layout->cells.at(a).name < a_layout->cells.at(b).name; });
    }
    fillCells();
    if (!a_found.isEmpty()) {
        a_foundAt = 0;
        showCell(a_found.first());
        a_cells->setCurrentItem(a_cells->topLevelItem(0));
    }
    a_findLabel->setText(t.isEmpty() ? QString() : a_found.isEmpty() ? tr("none") : tr("%1 of %2").arg(1).arg(a_found.size()));
}

void LayoutDoc::findNext(bool backwards)
{
    if (a_found.isEmpty()) return;
    a_foundAt = (a_foundAt + (backwards ? a_found.size() - 1 : 1)) % a_found.size();
    showCell(a_found.at(a_foundAt));
    a_cells->setCurrentItem(a_cells->topLevelItem(a_foundAt));
    a_findLabel->setText(tr("%1 of %2").arg(a_foundAt + 1).arg(a_found.size()));
}

void LayoutDoc::copySelection()
{
    if (!a_layout) return;
    if (a_view->selection()) {
        const QPolygonF outline = outlineOf(*a_layout, *a_view->selection());
        QStringList points;
        for (const QPointF& p : outline) points << QStringLiteral("%1, %2").arg(micrometres(*a_layout, p.x()), micrometres(*a_layout, p.y()));
        QApplication::clipboard()->setText(describe(*a_view->selection()) + QLatin1Char('\n') + tr("points (µm): %1").arg(points.join(QStringLiteral("; "))));
        return;
    }
    if (!a_view->rulers().isEmpty()) {
        // (The ruler's own words: the info line's were the trace's, or the
        // pen's strokes not kept, while those were said.)
        QApplication::clipboard()->setText(rulerSaid());
        return;
    }
    QApplication::clipboard()->setImage(a_view->picture());
}

void LayoutDoc::openExternally()
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(a_DocName));
}

QString LayoutDoc::kLayoutProgram()
{
    return foundKLayout();
}

void LayoutDoc::openInKLayout()
{
    const InADialog inADialog(this);
    const QString program = kLayoutProgram();
    if (program.isEmpty()) {
        QMessageBox::information(this, tr("Open in KLayout"), tr("KLayout is not installed here (klayout.de)."));
        return;
    }
    if (!QProcess::startDetached(program, {a_DocName}))
        QMessageBox::warning(this, tr("Open in KLayout"), tr("KLayout could not be started: %1").arg(QDir::toNativeSeparators(program)));
}

void LayoutDoc::revealInFileManager()
{
    qucs_s::links::reveal(a_DocName);
}

void LayoutDoc::becomeCurrent(bool)
{
    // Nothing to undo in a document that is only read.
    if (a_App != nullptr) {
        a_App->undo->setEnabled(false);
        a_App->redo->setEnabled(false);
    }
    a_view->setFocus();
}

double LayoutDoc::zoomBy(double factor)
{
    a_view->zoomBy(factor > 1 ? 1.25 : factor < 1 ? 1 / 1.25 : 1.0);
    return a_view->scale();
}

void LayoutDoc::showAll()
{
    a_view->fit();
}

qucs_s::layout::NetConnectivity LayoutDoc::netConnectivity(QString* why) const
{
    qucs_s::layout::NetConnectivity c;
    QString reason;
    if (!a_layout || !qucs_s::layout::connectivityBeside(*a_layout, &c, &reason)) {
        c = {};
        c.source = tr("none: each shape's own layer only (%1)").arg(reason.isEmpty() ? tr("no layout") : reason);
    }
    if (why != nullptr) *why = c.source;
    return c;
}

void LayoutDoc::highlightNetLater(const QVector<Found>& seeds, const qucs_s::layout::NetConnectivity* connectivity, const QVector<bool>& stopAt,
                                  int maxShapes, std::function<void(const qucs_s::layout::TracedNet&, int)> then)
{
    if (!a_layout || shownCell() < 0 || seeds.isEmpty()) {
        if (then) then({}, -1);
        return;
    }
    qucs_s::layout::NetTrace trace;
    trace.cell = shownCell();
    trace.seeds = seeds;
    trace.connectivity = connectivity != nullptr ? *connectivity : netConnectivity();
    trace.stopAt = stopAt;
    trace.maxShapes = maxShapes;
    const std::shared_ptr<const Layout> traced = a_layout;
    const int cell = shownCell();
    auto going = std::make_shared<qucs_s::layout::NetTracing>();
    *going = qucs_s::layout::traceNetLater(traced, trace, this, [this, traced, cell, going, then](const qucs_s::layout::TracedNet& net) {
        a_tracing.removeIf([&](const qucs_s::layout::NetTracing& t) { return t.cancel == going->cancel; });
        a_view->setTracing(!a_tracing.isEmpty());
        updateInfo();
        // Stopped, or of a layout or a cell no longer shown: not lit.
        if (net.cancelled || traced != a_layout || cell != shownCell() || net.shapes.isEmpty()) {
            if (then) then(net, -1);
            return;
        }
        // Lit already (a shape of it a shape of one lit): that one, once.
        const auto same = [](const Found& a, const Found& b) { return a.cell == b.cell && a.shape == b.shape && a.copy == b.copy && a.transform == b.transform; };
        for (int i = 0; i < a_lit.size(); ++i)
            for (const qucs_s::layout::NetShape& s : a_lit.at(i).shapes)
                if (same(s.found, net.shapes.first().found)) {
                    if (then) then(a_lit.at(i), i);
                    return;
                }
        // (Its number the least not in use: its name and colour kept while
        // it is lit - by its place in the list, the nets after one taken
        // away were named and coloured again.)
        int number = 1;
        while (a_litNumbers.contains(number)) ++number;
        a_lit.append(net);
        a_litNumbers.append(number);
        fillNetList();
        if (then) then(net, int(a_lit.size()) - 1);
    });
    a_tracing.append(*going);
    a_view->setTracing(true);
    updateInfo();
}

void LayoutDoc::stopTracingNets()
{
    for (const qucs_s::layout::NetTracing& t : std::as_const(a_tracing)) t.stop();
}

bool LayoutDoc::highlightSelectedNet()
{
    const std::optional<Found>& sel = a_view->selection();
    if (!sel || sel->isText()) return false;
    highlightNetLater({*sel});
    return true;
}

QString LayoutDoc::highlightedNetName(int index) const
{
    if (index < 0 || index >= a_lit.size()) return {};
    const QVector<qucs_s::layout::NetLabel>& labels = a_lit.at(index).labels;
    return labels.isEmpty() ? tr("net %1").arg(index < a_litNumbers.size() ? a_litNumbers.at(index) : index + 1) : labels.first().text;
}

QColor LayoutDoc::highlightedNetColor(int index) const
{
    return LayoutView::highlightColor(index >= 0 && index < a_litNumbers.size() ? a_litNumbers.at(index) - 1 : index);
}

void LayoutDoc::clearHighlightedNets()
{
    a_lit.clear();
    a_litNumbers.clear();
    fillNetList();
}

void LayoutDoc::fillNetList()
{
    QList<LayoutView::NetHighlight> lit;
    a_nets->clear();
    for (int i = 0; i < a_lit.size(); ++i) {
        const qucs_s::layout::TracedNet& net = a_lit.at(i);
        LayoutView::NetHighlight h;
        h.name = highlightedNetName(i);
        h.color = highlightedNetColor(i);
        h.bounds = net.bounds;
        for (const qucs_s::layout::NetShape& s : net.shapes) h.shapes << s.outline;
        lit << h;
        auto* item = new QTreeWidgetItem(a_nets, {h.name, micrometres(*a_layout, net.length), QString::number(net.vias.size())});
        QPixmap swatch(12, 12);
        swatch.fill(h.color);
        item->setIcon(0, QIcon(swatch));
        QStringList texts, layers;
        for (const qucs_s::layout::NetLabel& l : net.labels)
            if (!texts.contains(l.text)) texts << l.text;
        // (Each layer once, by its index: its name made and looked for in
        // the list for every shape took a while for a net of 200,000.)
        QVector<bool> onLayer(a_layout->layers.size(), false);
        for (const qucs_s::layout::NetShape& s : net.shapes)
            if (s.layer >= 0 && s.layer < onLayer.size()) onLayer[s.layer] = true;
        for (int l = 0; l < onLayer.size(); ++l)
            if (onLayer.at(l)) layers << a_layout->layers.at(l).key.text();
        QString tip = tr("%n shape(s) on %1", "", int(net.shapes.size())).arg(layers.join(QStringLiteral(", ")));
        if (!texts.isEmpty()) tip += QLatin1Char('\n') + tr("Texts: %1").arg(texts.join(QStringLiteral(", ")));
        if (texts.size() > 1) tip += QLatin1Char('\n') + tr("More than one text on it: joined on purpose, or a short.");
        if (net.stopped) tip += QLatin1Char('\n') + tr("Followed no further than %n shape(s).", "", int(net.shapes.size()));
        item->setToolTip(0, tip);
    }
    a_nets->setVisible(!a_lit.isEmpty());   // (the side's splitter shares its room with it)
    a_view->setHighlights(lit);
}

void LayoutDoc::zoomToSelection()
{
    if (a_view->selection() && a_layout) {
        const QRectF b = outlineOf(*a_layout, *a_view->selection()).boundingRect();
        const double m = std::max(b.width(), b.height()) * 0.25 + a_layout->dbu * 10;
        a_view->showRegion(b.adjusted(-m, -m, m, m));
        return;
    }
    a_view->fit();
}

void LayoutDoc::showNoZoom()
{
    a_view->fit();
}

void LayoutDoc::print(QPrinter*, QPainter* painter, bool, bool)
{
    // What is in sight, as large as the sheet takes it, on white.
    if (!a_layout || shownCell() < 0) return;
    const QRect area = painter->viewport();
    const QRectF region = a_view->visibleRegion();
    if (area.isEmpty() || region.isEmpty()) return;
    const double scale = std::min(area.width() / region.width(), area.height() / region.height());
    painter->save();
    painter->fillRect(area, Qt::white);
    RenderOptions o;
    o.cell = shownCell();
    o.depth = a_view->depth();
    o.device = QRectF(area);
    o.toDevice = viewTransform(region.center(), scale, o.device);
    o.styles = &a_view->styles();
    o.labels = a_view->labelsShown();
    o.frames = QColor(90, 90, 90);
    o.text = Qt::black;
    if (a_view->colorsAdapted()) o.background = Qt::white;
    qucs_s::layout::render(*painter, *a_layout, o);
    // What the pen drew on it, as the view has it.
    markup::paint(*painter, a_view->drawing().on(a_view->drawingPart()), [&o](QPointF pt) { return o.toDevice.map(pt); }, scale);
    painter->restore();
}

// ----------------------------------------------------------------------
// A cut across the layout as a multiphysics model

namespace {

/// The layer stack of a cross-section, as the user gives it: a row for each
/// object - its name, its layer (or none: all along the cut), its bottom and
/// thickness in µm, its material.
bool askStack(QWidget* parent, const QString& title, QList<qucs_s::fem::StackRow>& rows)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(title);
    auto* v = new QVBoxLayout(&dialog);
    auto* about = new QLabel(QCoreApplication::translate(
                                 "LayoutDoc", "Each row an object of the model: where its layer is under the cut (no layer: all along it), "
                                              "from z to z + its thickness, in µm. A later row lies over an earlier one where they meet; "
                                              "each named material goes on its rows."),
                             &dialog);
    about->setWordWrap(true);
    v->addWidget(about);
    auto* table = new QTableWidget(int(rows.size()), 5, &dialog);
    table->setObjectName(QStringLiteral("crossSectionStack"));
    table->setHorizontalHeaderLabels({QCoreApplication::translate("LayoutDoc", "Name"), QCoreApplication::translate("LayoutDoc", "Layer"),
                                      QCoreApplication::translate("LayoutDoc", "z (µm)"),
                                      QCoreApplication::translate("LayoutDoc", "Thickness (µm)"),
                                      QCoreApplication::translate("LayoutDoc", "Material")});
    qucs_s::makeColumnsResizable(table, table->horizontalHeader(), 4);
    QStringList materials{QString()};
    for (const qucs_s::fem::MaterialEntry& e : qucs_s::fem::builtinMaterials()) materials << e.name;
    auto setRow = [&](int r, const qucs_s::fem::StackRow& row) {
        table->setItem(r, 0, new QTableWidgetItem(row.name));
        table->setItem(r, 1, new QTableWidgetItem(row.layer));
        table->setItem(r, 2, new QTableWidgetItem(QString::number(row.z, 'g', 12)));
        table->setItem(r, 3, new QTableWidgetItem(QString::number(row.thickness, 'g', 12)));
        auto* box = new QComboBox(table);
        box->setEditable(true);
        box->addItems(materials);
        box->setCurrentText(row.material);
        table->setCellWidget(r, 4, box);
    };
    // (Its columns fitted by makeColumnsResizable: sized here too, they were
    // taken for dragged, and stayed so.)
    for (int r = 0; r < int(rows.size()); ++r) setRow(r, rows[r]);
    v->addWidget(table, 1);
    auto* buttons = new QHBoxLayout;
    auto* add = new QPushButton(QCoreApplication::translate("LayoutDoc", "Add a Row"), &dialog);
    auto* remove = new QPushButton(QCoreApplication::translate("LayoutDoc", "Remove the Row"), &dialog);
    buttons->addWidget(add);
    buttons->addWidget(remove);
    buttons->addStretch(1);
    v->addLayout(buttons);
    QObject::connect(add, &QPushButton::clicked, &dialog, [&] {
        const int r = table->rowCount();
        table->insertRow(r);
        setRow(r, {QStringLiteral("layer%1").arg(r + 1), QString(), 0, 1, QString()});
    });
    QObject::connect(remove, &QPushButton::clicked, &dialog, [&] {
        if (table->currentRow() >= 0) table->removeRow(table->currentRow());
    });
    auto* box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(box, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    v->addWidget(box);
    dialog.resize(640, 420);
    if (dialog.exec() != QDialog::Accepted) return false;
    rows.clear();
    for (int r = 0; r < table->rowCount(); ++r) {
        auto cell = [&](int c) { return table->item(r, c) ? table->item(r, c)->text().trimmed() : QString(); };
        qucs_s::fem::StackRow row;
        row.name = cell(0);
        if (row.name.isEmpty()) continue;
        row.layer = cell(1);
        row.z = cell(2).toDouble();
        row.thickness = cell(3).toDouble();
        if (auto* m = qobject_cast<QComboBox*>(table->cellWidget(r, 4))) row.material = m->currentText().trimmed();
        rows << row;
    }
    return !rows.isEmpty();
}

} // namespace

void LayoutDoc::crossSectionFromRuler()
{
    const InADialog inADialog(this);
    if (a_view->rulers().isEmpty()) {
        QMessageBox::information(this, tr("Cross-Section"), tr("Draw a ruler across the layout first: the cut is along it."));
        return;
    }
    QString why;
    if (!crossSection(a_view->rulers().last(), nullptr, &why) && !why.isEmpty())
        QMessageBox::warning(this, tr("Cross-Section"), why);
}

void LayoutDoc::processFlowFromRuler()
{
    const InADialog inADialog(this);
    if (a_view->rulers().isEmpty()) {
        QMessageBox::information(this, tr("Process Flow"), tr("Draw a ruler across the layout first: the flow's cut is along it."));
        return;
    }
    QString why;
    if (!processFlow(a_view->rulers().last(), &why) && !why.isEmpty()) QMessageBox::warning(this, tr("Process Flow"), why);
}

MultiphysicsDoc* LayoutDoc::processFlow(const QLineF& cut, QString* error)
{
    auto fail = [&](const QString& why) -> MultiphysicsDoc* {
        if (error) *error = why;
        return nullptr;
    };
    if (!a_layout || shownCell() < 0) return fail(tr("the layout is not read yet"));
    if (cut.length() <= 0) return fail(tr("the cut has no length"));
    if (a_App == nullptr) return fail(tr("no window to open the model in"));
    const QString cell = a_layout->cells.at(shownCell()).name;
    const qucs_s::fem::Model model = qucs_s::fem::processFlowModel(QFileInfo(getDocName()).absoluteFilePath(), cell, cut);
    MultiphysicsDoc* doc = a_App->newMultiphysicsModel();
    if (!doc) return fail(tr("no model could be made"));
    doc->setModel(model, tr("Process Flow on %1").arg(cell));
    return doc;
}

QString LayoutDoc::shownCellName() const
{
    return a_layout && shownCell() >= 0 ? a_layout->cells.at(shownCell()).name : QString();
}

void LayoutDoc::showCut(const QLineF& cut)
{
    a_view->clearRulers();
    a_view->addRuler(cut);
    const QRectF around = QRectF(cut.p1(), cut.p2()).normalized();
    const double margin = std::max(cut.length() * 0.15, 1e-3);
    a_view->showRegion(around.adjusted(-margin, -margin, margin, margin));
    updateInfo();
}

bool LayoutDoc::showLayerAlone(const LayerKey& key, const QLineF& cut)
{
    if (!a_layout) return false;
    int found = -1;
    for (int i = 0; i < a_layout->layers.size(); ++i)
        if (a_layout->layers.at(i).key == key) found = i;
    if (found < 0) return false;
    showOnly(found);
    if (cut.length() > 0) showCut(cut);
    return true;
}

void LayoutDoc::probe(QPointF point, const QLineF& cut)
{
    showCut(cut);
    // (A short ruler across the cut at the point: where it is.)
    QPointF across(-(cut.p2().y() - cut.p1().y()), cut.p2().x() - cut.p1().x());
    const double n = std::hypot(across.x(), across.y());
    if (n > 0) {
        across *= cut.length() * 0.03 / n;
        a_view->addRuler(QLineF(point - across, point + across));
    }
    a_view->selectAt(a_view->toPixel(point));
    updateInfo();
}

MultiphysicsDoc* LayoutDoc::crossSection(const QLineF& cut, const QList<qucs_s::fem::StackRow>* given, QString* error)
{
    auto fail = [&](const QString& why) -> MultiphysicsDoc* {
        if (error) *error = why;
        return nullptr;
    };
    if (!a_layout || shownCell() < 0) return fail(tr("the layout is not read yet"));
    if (cut.length() <= 0) return fail(tr("the cut has no length"));
    const QString cell = a_layout->cells.at(shownCell()).name;
    QList<qucs_s::fem::StackRow> rows;
    if (given) {
        rows = *given;
    } else {
        // Its layers under the cut, as a stack to begin with.
        const qucs_s::fem::LayoutShapes shapes = qucs_s::fem::readLayoutShapes(getDocName(), cell, QString(),
                                                                               QRectF(cut.p1(), cut.p2()).normalized().adjusted(-1e-3, -1e-3, 1e-3, 1e-3));
        if (!shapes.error.isEmpty()) return fail(shapes.error);
        rows = qucs_s::fem::suggestedStack(shapes, cut);
        // (Its dialog the tab's child, on the stack: the tab freed under it -
        // closed by a tool, or with every document - freed the dialog twice.)
        const InADialog inADialog(this);
        if (!askStack(this, tr("Cross-Section of %1 to Multiphysics").arg(cell), rows)) return fail(QString());
    }
    if (a_App == nullptr) return fail(tr("no window to open the model in"));
    const qucs_s::fem::Model model = qucs_s::fem::crossSectionModel(QFileInfo(getDocName()).absoluteFilePath(), cell, cut, rows);
    MultiphysicsDoc* doc = a_App->newMultiphysicsModel();
    if (!doc) return fail(tr("no model could be made"));
    doc->setModel(model, tr("Cross-Section of %1").arg(cell));
    return doc;
}
