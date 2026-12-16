/*
 * multiphysicsview.cpp - a multiphysics model's Graphics view
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "multiphysicsview.h"

#include "gpurendering.h"

#include "ink.h"
#include "misc.h"
#include "popupmenu.h"
#include "settings.h"
#ifdef QUCS_GPU_VIEW
#include "multiphysicsviewgpu.h"
#include "rhicanvas.h"
#endif

#include <QApplication>
#include <QContextMenuEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QPainter>
#include <QPalette>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cmath>
#include <thread>
#include <tuple>

namespace qucs_s::fem {

namespace {

struct Stop {
    double at;
    double r, g, b;
};

std::vector<QRgb> makeTable(std::initializer_list<Stop> stops)
{
    std::vector<QRgb> out(256);
    const std::vector<Stop> s(stops);
    for (int i = 0; i < 256; ++i) {
        const double t = i / 255.0;
        std::size_t k = 1;
        while (k + 1 < s.size() && s[k].at < t) ++k;
        const Stop& a = s[k - 1];
        const Stop& b = s[k];
        const double u = b.at > a.at ? std::clamp((t - a.at) / (b.at - a.at), 0.0, 1.0) : 0;
        out[std::size_t(i)] = qRgb(int(std::lround(255 * (a.r + u * (b.r - a.r)))), int(std::lround(255 * (a.g + u * (b.g - a.g)))),
                                   int(std::lround(255 * (a.b + u * (b.b - a.b)))));
    }
    return out;
}

/// A 1, 2 or 5 times a power of ten at least \a least.
double niceStep(double least)
{
    if (!(least > 0) || !std::isfinite(least)) return 1;
    const double p = std::pow(10.0, std::floor(std::log10(least)));
    for (double m : {1.0, 2.0, 5.0, 10.0})
        if (m * p >= least) return m * p;
    return 10 * p;
}

QColor domainColor(int d, bool dark)
{
    // Soft colors, one a domain.
    static const QRgb light[] = {0xc9d9ec, 0xe8d5b5, 0xc8e3c8, 0xe6c8d6, 0xd6d0ea, 0xcfe6e4, 0xeedcc4, 0xd9e2c0};
    static const QRgb darkPalette[] = {0x38506b, 0x6b5733, 0x3d6640, 0x66435a, 0x4f4a72, 0x3f6663, 0x6e5b3c, 0x58643b};
    const int n = int(sizeof(light) / sizeof(light[0]));
    return QColor::fromRgb(dark ? darkPalette[d % n] : light[d % n]);
}

/// Domain \a d's outline, to be filled: the edges of its triangles that no
/// other of them shares, chained into loops - its own counter-clockwise, its
/// holes' clockwise. (Filled as its triangles, a ring's hundreds of slivers
/// took half a second a frame.)
QPainterPath outlineOf(const Topology& t, const Topology::Domain& d)
{
    const auto at = [&t](int v) { return t.vertices[std::size_t(v)]; };
    // Each edge from its lower vertex, once for each triangle on it: +1
    // walked that way, -1 walked back, every triangle the same way round.
    std::vector<std::tuple<int, int, int>> edges;
    edges.reserve(d.triangles.size() * 3);
    for (auto tri : d.triangles) {
        const QPointF a = at(tri[0]), u = at(tri[1]) - a, v = at(tri[2]) - a;
        if (u.x() * v.y() - u.y() * v.x() < 0) std::swap(tri[1], tri[2]);
        for (std::size_t k = 0; k < 3; ++k) {
            const int from = tri[k], to = tri[(k + 1) % 3];
            if (from < to) edges.emplace_back(from, to, 1);
            else edges.emplace_back(to, from, -1);
        }
    }
    std::sort(edges.begin(), edges.end());
    // What is left of each, as it is walked, by the vertex it leaves.
    std::vector<std::pair<int, int>> left;
    for (std::size_t i = 0; i < edges.size();) {
        const auto [a, b, first] = edges[i];
        int net = 0;
        for (; i < edges.size() && std::get<0>(edges[i]) == a && std::get<1>(edges[i]) == b; ++i) net += std::get<2>(edges[i]);
        for (; net > 0; --net) left.emplace_back(a, b);
        for (; net < 0; ++net) left.emplace_back(b, a);
    }
    std::sort(left.begin(), left.end());
    // As many edges leave a vertex as come to it: each walk ends where it
    // began.
    QPainterPath path;
    path.setFillRule(Qt::WindingFill);
    std::vector<char> walked(left.size(), 0);
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (walked[i]) continue;
        path.moveTo(at(left[i].first));
        for (std::size_t k = i; k < left.size();) {
            walked[k] = 1;
            const int to = left[k].second;
            if (to == left[i].first) break;
            path.lineTo(at(to));
            k = std::size_t(std::lower_bound(left.begin(), left.end(), std::pair{to, -1}) - left.begin());
            while (k < left.size() && left[k].first == to && walked[k]) ++k;
            if (k < left.size() && left[k].first != to) break;
        }
        path.closeSubpath();
    }
    return path;
}

} // namespace

const std::vector<QRgb>& colorTable(const QString& name)
{
    static const std::vector<QRgb> rainbow = makeTable({{0.0, 0.0, 0.0, 0.55}, {0.13, 0.0, 0.15, 1.0}, {0.34, 0.0, 0.8, 1.0},
                                                        {0.5, 0.25, 1.0, 0.45}, {0.66, 1.0, 1.0, 0.0}, {0.86, 1.0, 0.4, 0.0},
                                                        {1.0, 0.72, 0.0, 0.0}});
    static const std::vector<QRgb> viridis = makeTable({{0.0, 0.267, 0.005, 0.329}, {0.25, 0.229, 0.322, 0.546}, {0.5, 0.128, 0.567, 0.551},
                                                        {0.75, 0.369, 0.789, 0.383}, {1.0, 0.993, 0.906, 0.144}});
    static const std::vector<QRgb> thermal = makeTable({{0.0, 0.0, 0.0, 0.0}, {0.35, 0.62, 0.0, 0.0}, {0.65, 1.0, 0.5, 0.0},
                                                        {0.85, 1.0, 0.9, 0.2}, {1.0, 1.0, 1.0, 1.0}});
    static const std::vector<QRgb> coolwarm = makeTable({{0.0, 0.23, 0.30, 0.75}, {0.5, 0.87, 0.87, 0.87}, {1.0, 0.71, 0.016, 0.15}});
    static const std::vector<QRgb> gray = makeTable({{0.0, 0.0, 0.0, 0.0}, {1.0, 1.0, 1.0, 1.0}});
    if (name == QLatin1String("viridis")) return viridis;
    if (name == QLatin1String("thermal")) return thermal;
    if (name == QLatin1String("coolwarm")) return coolwarm;
    if (name == QLatin1String("gray")) return gray;
    return rainbow;
}

GraphicsView::GraphicsView(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("multiphysicsGraphics"));
    // (Settings… > Viewers, Multiphysics > Settings…: drawn so.)
    connect(gpu::Notifier::instance(), &gpu::Notifier::changed, this, [this](gpu::Viewer viewer) {
        if (viewer == gpu::Viewer::Multiphysics) setGpu(gpu::wanted(gpu::Viewer::Multiphysics));
    });
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(200, 150);
#ifdef QUCS_GPU_VIEW
    // The GPU's canvas over it, where there can be one and it is wanted.
    if (gpu::wanted(gpu::Viewer::Multiphysics) && gpuAvailable()) a_canvas = new GpuCanvas(this);
#endif
}

GraphicsView::~GraphicsView()
{
#ifdef QUCS_GPU_VIEW
    // (Its canvas first: its last frame paints through the view.)
    delete a_canvas;
    a_canvas = nullptr;
#endif
}

bool GraphicsView::gpuAvailable()
{
    // (Nothing in its way: a backend here, and QUCS_GPU=0 not set - its
    // menu, Settings… > Viewers and Multiphysics > Settings… put the view on
    // the GPU whatever the variable said.)
    return gpu::hindrance().isEmpty();
}

void GraphicsView::setGpu(bool on)
{
    QucsSettingsFile().setValue(gpu::settingKey(gpu::Viewer::Multiphysics), on);
#ifdef QUCS_GPU_VIEW
    if (on && !a_canvas && !a_gpuBroken && gpuAvailable()) {
        a_canvas = new GpuCanvas(this);
        a_canvas->setGeometry(rect());
        a_canvas->show();
    } else if (!on && a_canvas) {
        delete a_canvas;
        a_canvas = nullptr;
    }
#endif
    a_rasterDirty = true;
    redraw();
}

int GraphicsView::gpuFrames() const
{
#ifdef QUCS_GPU_VIEW
    return a_canvas ? a_canvas->frames() : 0;
#else
    return 0;
#endif
}

void GraphicsView::canvasFailed()
{
#ifdef QUCS_GPU_VIEW
    // (Its shaders did not build: the CPU draws it from now on.)
    if (!a_canvas) return;
    a_gpuBroken = true;
    a_canvas->deleteLater();
    a_canvas = nullptr;
#endif
    a_rasterDirty = true;
    redraw();
}

void GraphicsView::redraw()
{
    update();
#ifdef QUCS_GPU_VIEW
    if (a_canvas) a_canvas->update();
#endif
}

void GraphicsView::setShow(Show show)
{
    if (a_show == show) return;
    a_show = show;
    a_rasterDirty = true;
    redraw();
}

void GraphicsView::setTopology(std::shared_ptr<const Topology> topology)
{
    const bool first = !a_topology && topology;
    a_topology = std::move(topology);
    ++a_topologyStamp;
    rebuildPaths();
    if (first || !a_fitted) fit();
    redraw();
}

void GraphicsView::setMesh(std::shared_ptr<const Mesh> mesh)
{
    a_mesh = std::move(mesh);
    ++a_meshStamp;
    a_meshEdges.clear();
    a_meshPath = QPainterPath();
    a_meshPathBuilt = false;
    if (a_mesh) {
        a_meshEdges.reserve(a_mesh->triangles.size() * 3);
        for (const auto& t : a_mesh->triangles)
            for (int k = 0; k < 3; ++k) {
                const int a = t[std::size_t(k)], b = t[std::size_t((k + 1) % 3)];
                a_meshEdges.emplace_back(std::min(a, b), std::max(a, b));
            }
        std::sort(a_meshEdges.begin(), a_meshEdges.end());
        a_meshEdges.erase(std::unique(a_meshEdges.begin(), a_meshEdges.end()), a_meshEdges.end());
    }
    a_qualityRaster = QImage();
    a_rasterDirty = true;
    redraw();
}

void GraphicsView::buildMeshPath()
{
    if (a_meshPathBuilt || !a_mesh) return;
    for (const auto& [a, b] : a_meshEdges) {
        a_meshPath.moveTo(a_mesh->nodes[std::size_t(a)]);
        a_meshPath.lineTo(a_mesh->nodes[std::size_t(b)]);
    }
    a_meshPathBuilt = true;
}

void GraphicsView::setPlot(std::shared_ptr<const PlotScene> plot)
{
    a_plot = std::move(plot);
    ++a_plotStamp;
    a_contourPaths.clear();
    a_contourColors.clear();
    if (a_plot) {
        for (const PlotScene::Contours& c : a_plot->contours) {
            const std::vector<QRgb>& table = colorTable(c.colors);
            for (std::size_t l = 0; l < c.data.levels.size(); ++l) {
                QPainterPath path;
                for (const QLineF& line : c.data.lines[l]) {
                    path.moveTo(line.p1());
                    path.lineTo(line.p2());
                }
                a_contourPaths.push_back(path);
                if (c.colors == QLatin1String("single")) a_contourColors.push_back(c.color);
                else {
                    const double span = c.max > c.min ? c.max - c.min : 1;
                    const int i = std::clamp(int((c.data.levels[l] - c.min) / span * 255), 0, 255);
                    a_contourColors.push_back(QColor::fromRgb(table[std::size_t(i)]));
                }
            }
        }
    }
    a_rasterDirty = true;
    redraw();
}

void GraphicsView::setHighlight(Level level, const QVector<int>& entities)
{
    if (a_highlightLevel == level && a_highlight == entities) return;
    a_highlightLevel = level;
    a_highlight = entities;
    redraw();
}

void GraphicsView::setDomainColors(const std::vector<QColor>& colors)
{
    if (colors == a_domainColors) return;
    a_domainColors = colors;
    // (The GPU's fills follow domainFill() at each frame.)
    redraw();
}

void GraphicsView::setDrawn(const Drawn& drawn)
{
    if (a_drawn == drawn) return;
    a_drawn = drawn;
    redraw();
}

void GraphicsView::setMarks(const QVector<QPointF>& at)
{
    if (a_marks == at) return;
    a_marks = at;
    redraw();
}

void GraphicsView::setPickLevel(Level level)
{
    a_pickLevel = level;
    a_hovered = -1;
    setCursor(restingCursor());
    redraw();
}

void GraphicsView::rebuildPaths()
{
    a_domainPaths.clear();
    a_boundaryPaths.clear();
    if (!a_topology) return;
    const Topology& t = *a_topology;
    for (const Topology::Domain& d : t.domains) {
        a_domainPaths.push_back(outlineOf(t, d));
    }
    for (const Topology::Boundary& b : t.boundaries) {
        QPainterPath path;
        const std::vector<QPointF> pts = b.polyline(t);
        if (!pts.empty()) path.moveTo(pts.front());
        for (std::size_t i = 1; i < pts.size(); ++i) path.lineTo(pts[i]);
        a_boundaryPaths.push_back(path);
    }
}

GraphicsView::Colors GraphicsView::colors() const
{
    const QPalette pal = palette();
    Colors c;
    c.background = pal.color(QPalette::Base);
    c.ink = pal.color(QPalette::Text);
    const bool dark = qucs_s::ink::isDark(c.background);
    c.faint = dark ? QColor(255, 255, 255, 28) : QColor(0, 0, 0, 22);
    c.boundary = dark ? QColor(200, 205, 215) : QColor(60, 64, 72);
    c.highlight = dark ? QColor(80, 160, 255) : QColor(0, 102, 214);
    c.hover = dark ? QColor(255, 190, 70) : QColor(232, 120, 0);
    return c;
}

QRectF GraphicsView::contentBounds() const
{
    if (a_topology && !a_topology->bounds.isNull()) return a_topology->bounds;
    if (a_mesh) return a_mesh->bounds();
    return QRectF(-1, -1, 2, 2);
}

QTransform GraphicsView::modelToPixel() const
{
    QTransform m;
    m.translate(width() / 2.0, height() / 2.0);
    m.scale(a_scale, -a_scale);
    m.translate(-a_center.x(), -a_center.y());
    return m;
}

QPointF GraphicsView::toModel(QPointF pixel) const
{
    return QPointF((pixel.x() - width() / 2.0) / a_scale + a_center.x(), -(pixel.y() - height() / 2.0) / a_scale + a_center.y());
}

QPointF GraphicsView::toPixel(QPointF point) const
{
    return QPointF((point.x() - a_center.x()) * a_scale + width() / 2.0, height() / 2.0 - (point.y() - a_center.y()) * a_scale);
}

void GraphicsView::setView(QPointF center, double scale)
{
    if (!std::isfinite(scale) || scale <= 0) return;
    a_center = center;
    a_scale = std::clamp(scale, 1e-12, 1e15);
    a_rasterDirty = true;
    redraw();
    emit viewChanged();
}

void GraphicsView::fit()
{
    const QRectF b = contentBounds();
    const double w = std::max(b.width(), 1e-12), h = std::max(b.height(), 1e-12);
    // Room for the legend on the right, the scale's labels below.
    const double sx = (width() - 110.0) / w, sy = (height() - 60.0) / h;
    a_fitted = width() > 10 && height() > 10;
    setView(b.center() + QPointF(26.0 / std::max(1e-12, std::min(sx, sy)), 0), std::max(1e-12, std::min(sx, sy) * 0.92));
}

void GraphicsView::zoomBy(double factor, QPointF anchor)
{
    if (anchor.x() < 0) anchor = QPointF(width() / 2.0, height() / 2.0);
    const QPointF at = toModel(anchor);
    const double scale = std::clamp(a_scale * factor, 1e-12, 1e15);
    // The point under the anchor stays there.
    const QPointF center(at.x() - (anchor.x() - width() / 2.0) / scale, at.y() + (anchor.y() - height() / 2.0) / scale);
    setView(center, scale);
}

int GraphicsView::entityAt(Level level, QPointF pixel) const
{
    if (!a_topology) return -1;
    const Topology& t = *a_topology;
    const QPointF m = toModel(pixel);
    if (level == Level::Point) return t.pointAt(m, 8 / a_scale);
    if (level == Level::Boundary) return t.boundaryAt(m, 6 / a_scale);
    if (level == Level::Domain) return t.domainAt(m);
    return -1;
}

void GraphicsView::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
#ifdef QUCS_GPU_VIEW
    if (a_canvas) a_canvas->setGeometry(rect());
#endif
    if (!a_fitted) fit();
    a_rasterDirty = true;
}

void GraphicsView::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange) {
        a_rasterDirty = true;
        redraw();
    }
}

void GraphicsView::wheelEvent(QWheelEvent* event)
{
    // As the layout viewer: a wheel zooms or pans as the settings say, with
    // Ctrl the other way; a trackpad's two fingers pan, and zoom with Ctrl;
    // sideways - a wheel tilted, or turned with Shift - pans. (Every wheel
    // and scroll zoomed: a trackpad's scroll could not pan.)
    const QPoint angle = event->angleDelta();
    const bool shift = event->modifiers() & Qt::ShiftModifier;
    if (!shift && angle.x() == 0 && misc::wheelZooms(event)) {
        if (angle.y() != 0) zoomBy(std::pow(1.2, angle.y() / 120.0), event->position());
    } else {
        // A trackpad's pixels, or half a wheel's angle.
        QPoint d = event->pixelDelta().isNull() ? angle / 2 : event->pixelDelta();
        if (shift && d.x() == 0) d = QPoint(d.y(), 0);
        if (!d.isNull()) setView(a_center + QPointF(-d.x() / a_scale, d.y() / a_scale), a_scale);
    }
    event->accept();
}

bool GraphicsView::event(QEvent* event)
{
    // The pen's Escape and Ctrl+Z before the window's: its Undo would take
    // back an edit of the model, its Escape end what it is doing.
    if (event->type() == QEvent::ShortcutOverride && (a_pen || a_inking || a_erasing)) {
        auto* key = static_cast<QKeyEvent*>(event);
        if ((key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier) || key->matches(QKeySequence::Undo)) {
            event->accept();
            return true;
        }
    }
    // The ruler's Escape too: the one being drawn, the rulers, the ruler.
    if (event->type() == QEvent::ShortcutOverride && (a_ruler || a_measuring || !a_rulers.isEmpty())) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier) {
            event->accept();
            return true;
        }
    }
    if (event->type() == QEvent::NativeGesture) {
        auto* g = static_cast<QNativeGestureEvent*>(event);
        if (g->gestureType() == Qt::ZoomNativeGesture) {
            zoomBy(1 + g->value(), mapFromGlobal(g->globalPosition().toPoint()));
            return true;
        }
    }
    return QWidget::event(event);
}

void GraphicsView::mousePressEvent(QMouseEvent* event)
{
    // With the pen up, the left button draws or erases, before it picks or
    // pans (a double click: two dots, QWidget's two presses).
    if (a_pen && event->button() == Qt::LeftButton) {
        if (a_inking || a_erasing) return;
        setFocus(Qt::MouseFocusReason);
        const qucs_s::markup::Pen pen = qucs_s::markup::currentPen();
        if (pen.tool == qucs_s::markup::Tool::Eraser) {
            a_erasing = true;
            a_erased = false;
            a_beforeErase = a_drawing.strokes();
            eraseAt(event->position());
        } else {
            a_stroke = qucs_s::markup::begin(pen, penPart(), toModel(event->position()), a_scale);
            a_inking = true;
            redraw();
        }
        event->accept();
        return;
    }
    // With the ruler up, the left button measures from where it is
    // pressed, snapped (another button pressed meanwhile changes nothing).
    if (a_measuring) return;
    if (a_ruler && event->button() == Qt::LeftButton && (a_topology || a_mesh)) {
        setFocus(Qt::MouseFocusReason);
        const QPointF start = snapped(toModel(event->position()));
        a_rulers.append(QLineF(start, start));
        a_measuring = true;
        redraw();
        emit rulersChanged();
        event->accept();
        return;
    }
    a_pressPos = a_lastPos = event->position().toPoint();
    a_pressed = event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton;
    a_dragging = event->button() == Qt::MiddleButton;
    setFocus();
}

void GraphicsView::mouseMoveEvent(QMouseEvent* event)
{
    const QPoint pos = event->position().toPoint();
    // The pen and the eraser follow every move, the least of them too.
    if (a_inking) {
        if (QLineF(toPixel(a_stroke.points.last()), event->position()).length() >= qucs_s::markup::LeastStep) {
            a_stroke.points << toModel(event->position());
            redraw();
        }
        emit pointerMoved(toModel(pos), true);
        return;
    }
    if (a_erasing) {
        eraseAt(event->position());
        emit pointerMoved(toModel(pos), true);
        return;
    }
    if (a_measuring && !a_rulers.isEmpty()) {
        QPointF end = snapped(toModel(event->position()));
        // With Shift: across or up only.
        if (event->modifiers() & Qt::ShiftModifier) {
            const QPointF start = a_rulers.last().p1();
            if (std::abs(end.x() - start.x()) >= std::abs(end.y() - start.y())) end.setY(start.y());
            else end.setX(start.x());
        }
        a_rulers.last().setP2(end);
        redraw();
        emit rulersChanged();
        emit pointerMoved(toModel(pos), true);
        return;
    }
    if (a_pressed && (event->buttons() & (Qt::LeftButton | Qt::MiddleButton))) {
        if (!a_dragging && (pos - a_pressPos).manhattanLength() > 4) a_dragging = true;
        if (a_dragging) {
            const QPoint d = pos - a_lastPos;
            setView(a_center - QPointF(d.x() / a_scale, -d.y() / a_scale), a_scale);
            setCursor(Qt::ClosedHandCursor);
        }
        a_lastPos = pos;
        return;
    }
    // (With the pen or the ruler up nothing is picked: nothing lit under
    // the pointer.)
    if (a_pickLevel != Level::None && !a_pen && !a_ruler) {
        const int h = entityAt(a_pickLevel, pos);
        if (h != a_hovered) {
            a_hovered = h;
            redraw();
        }
    }
    emit pointerMoved(toModel(pos), true);
}

void GraphicsView::mouseReleaseEvent(QMouseEvent* event)
{
    if ((a_inking || a_erasing) && event->button() == Qt::LeftButton) {
        if (a_inking) a_drawing.add(a_stroke);
        else if (a_erased) a_drawing.changed(a_beforeErase);
        a_stroke = qucs_s::markup::Stroke();
        a_inking = a_erasing = a_erased = false;
        a_beforeErase.clear();
        redraw();
        emit drawingChanged();
        return;
    }
    if (a_measuring) {
        if (event->button() == Qt::LeftButton) endMeasuring();
        return;
    }
    const bool click = a_pressed && !a_dragging && event->button() == Qt::LeftButton;
    a_pressed = false;
    if (a_dragging) {
        a_dragging = false;
        setCursor(restingCursor());
    }
    if (click && a_pickLevel != Level::None) emit picked(a_pickLevel, entityAt(a_pickLevel, event->position()));
}

void GraphicsView::keyPressEvent(QKeyEvent* event)
{
    // With the pen up, Ctrl+Z is its own; Escape lets go of the stroke
    // being drawn, then puts the pen down - one thing at a time. (Both
    // claimed ahead of the window's shortcuts: event().)
    if (a_pen && event->matches(QKeySequence::Undo)) {
        if (!a_inking && !a_erasing) undoDrawing();
        return;
    }
    // Escape, as a layout's tab has it: the stroke or the ruler being
    // drawn, the rulers, then the pen or the ruler put down.
    if (event->key() == Qt::Key_Escape && event->modifiers() == Qt::NoModifier
        && (a_inking || a_erasing || a_pen || a_ruler || a_measuring || !a_rulers.isEmpty())) {
        if (a_inking) {
            a_inking = false;
            a_stroke = qucs_s::markup::Stroke();
            redraw();
        } else if (a_erasing) {
            endInking();
        } else if (a_measuring) {
            a_measuring = false;
            if (!a_rulers.isEmpty()) a_rulers.removeLast();
            redraw();
            emit rulersChanged();
        } else if (!a_rulers.isEmpty()) {
            clearRulers();
        } else if (a_pen) {
            setPenActive(false);
        } else {
            setRulerActive(false);
        }
        return;
    }
    switch (event->key()) {
    case Qt::Key_F:
    case Qt::Key_Home: fit(); return;
    case Qt::Key_Plus:
    case Qt::Key_Equal: zoomBy(1.25); return;
    case Qt::Key_Minus: zoomBy(1 / 1.25); return;
    case Qt::Key_Left: setView(a_center - QPointF(width() / 8.0 / a_scale, 0), a_scale); return;
    case Qt::Key_Right: setView(a_center + QPointF(width() / 8.0 / a_scale, 0), a_scale); return;
    case Qt::Key_Up: setView(a_center + QPointF(0, height() / 8.0 / a_scale), a_scale); return;
    case Qt::Key_Down: setView(a_center - QPointF(0, height() / 8.0 / a_scale), a_scale); return;
    default: QWidget::keyPressEvent(event);
    }
}

void GraphicsView::leaveEvent(QEvent* event)
{
    QWidget::leaveEvent(event);
    if (a_hovered >= 0) {
        a_hovered = -1;
        redraw();
    }
    emit pointerMoved({}, false);
}

void GraphicsView::contextMenuEvent(QContextMenuEvent* event)
{
    auto* menu = new QMenu(this);
    menu->addAction(tr("Fit"), this, [this] { fit(); });
    QAction* rulerAction = menu->addAction(tr("Ruler"));
    rulerAction->setCheckable(true);
    rulerAction->setChecked(a_ruler);
    connect(rulerAction, &QAction::toggled, this, &GraphicsView::setRulerActive);
    if (!a_rulers.isEmpty()) menu->addAction(tr("Clear the Rulers"), this, [this] { clearRulers(); });
    QAction* gpuAction = menu->addAction(tr("Draw with the GPU"));
    gpuAction->setCheckable(true);
    gpuAction->setChecked(gpu());
    gpuAction->setEnabled(gpuAvailable() && !a_gpuBroken);
    // (The setting, every open view told: set here alone, the others kept
    // theirs.)
    connect(gpuAction, &QAction::toggled, this, [](bool on) { gpu::setWanted(gpu::Viewer::Multiphysics, on); });
    qucs_s::popUp(menu, event->globalPos());
}

QImage GraphicsView::picture()
{
    QImage image(size() * devicePixelRatioF(), QImage::Format_ARGB32_Premultiplied);
    image.setDevicePixelRatio(devicePixelRatioF());
    image.fill(Qt::transparent);
    QPainter p(&image);
    a_exporting = true;
    paintFrame(p, nullptr);
    a_exporting = false;
    return image;
}

// ------------------------------------------------------------------ Painting

void GraphicsView::paintEvent(QPaintEvent*)
{
#ifdef QUCS_GPU_VIEW
    // (The GPU's canvas over it draws it.)
    if (a_canvas) return;
#endif
    QPainter p(this);
    paintFrame(p, nullptr);
}

void GraphicsView::paintFrame(QPainter& p, GpuCanvas* gl)
{
    a_gl = gl;
    p.setFont(font());
    const Colors c = colors();
#ifdef QUCS_GPU_VIEW
    if (gl) gl->fillBackground(p, c.background);
    else
#endif
        p.fillRect(rect(), c.background);
    p.setRenderHint(QPainter::Antialiasing, true);
    if (!a_topology && !a_mesh) {
        p.setPen(c.ink);
        p.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap,
                   tr("Build the geometry to see it here: its features in the Multiphysics panel, then Build All."));
        paintStrokes(p);
        a_gl = nullptr;
        return;
    }
    paintGrid(p, c);
    switch (a_show) {
    case Show::Geometry: paintGeometry(p, c, false); break;
    case Show::Mesh:
        paintGeometry(p, c, true);
        paintMesh(p, c, false);
        paintChosen(p, c);   // (the mesh's lines and dots hid it)
        break;
    case Show::Results: paintResults(p, c); break;
    }
    // A word on what is shown, top left.
    QString title;
    if (a_show == Show::Geometry && a_topology)
        title = tr("%1 domains, %2 boundaries, %3 points")
                    .arg(a_topology->domains.size())
                    .arg(a_topology->boundaries.size())
                    .arg(a_topology->points.size());
    else if (a_show == Show::Mesh && a_mesh)
        title = tr("%1 triangles, %2 nodes; smallest angle %3°, mean quality %4")
                    .arg(QLocale().toString(qlonglong(a_mesh->triangles.size())))
                    .arg(QLocale().toString(qlonglong(a_mesh->nodes.size())))
                    .arg(a_mesh->minAngle, 0, 'f', 1)
                    .arg(a_mesh->meanQuality, 0, 'f', 3);
    else if (a_show == Show::Results && a_plot)
        title = a_plot->title;
    if (!title.isEmpty()) {
        p.setPen(c.ink);
        QFont f = font();
        f.setBold(true);
        p.setFont(f);
        p.drawText(QRectF(10, 6, width() - 20, 20), Qt::AlignLeft | Qt::AlignVCenter, title);
        p.setFont(font());
    }
    if (a_show == Show::Results && a_plot && !a_plot->problems.isEmpty()) {
        p.setPen(QColor(200, 40, 40));
        p.drawText(QRectF(10, 26, width() - 20, 40), Qt::AlignLeft | Qt::TextWordWrap, a_plot->problems.join(QLatin1Char('\n')));
    }
    // The rulers, then what the pen drew, over all of it.
    paintRulers(p, c);
    paintStrokes(p);
    a_gl = nullptr;
}

void GraphicsView::paintStrokes(QPainter& p)
{
    QList<qucs_s::markup::Stroke> strokes = a_drawing.on(penPart());
    if (a_inking) strokes << a_stroke;
    if (strokes.isEmpty()) return;
    p.save();
    qucs_s::markup::paint(p, strokes, [this](QPointF pt) { return toPixel(pt); }, a_scale);
    p.restore();
}

// ----------------------------------------------------------------------
// The pen

void GraphicsView::setPenActive(bool active)
{
    if (active == a_pen) return;
    // (One at a time: the ruler put down.)
    if (active) setRulerActive(false);
    a_pen = active;
    // Put down mid-stroke: the stroke let go, what an eraser took kept.
    if (!active) endInking();
    if (active && a_hovered >= 0) {
        a_hovered = -1;
        redraw();
    }
    setCursor(restingCursor());
    emit penActiveChanged(active);
}

void GraphicsView::endInking()
{
    if (!a_inking && !a_erasing) return;
    if (a_erasing && a_erased) a_drawing.changed(a_beforeErase);
    a_inking = a_erasing = a_erased = false;
    a_stroke = qucs_s::markup::Stroke();
    a_beforeErase.clear();
    redraw();
    emit drawingChanged();
}

void GraphicsView::addStroke(const qucs_s::markup::Stroke& stroke)
{
    if (stroke.points.isEmpty()) return;
    a_drawing.add(stroke);
    redraw();
    emit drawingChanged();
}

bool GraphicsView::undoDrawing()
{
    if (!a_drawing.undo()) return false;
    redraw();
    emit drawingChanged();
    return true;
}

bool GraphicsView::clearDrawing()
{
    endInking();
    if (!a_drawing.clear()) return false;
    redraw();
    emit drawingChanged();
    return true;
}

int GraphicsView::setAddressed(const QList<int>& ids, bool addressed)
{
    const int changed = a_drawing.setAddressed(penPart(), ids, addressed);
    if (changed > 0) {
        redraw();
        emit drawingChanged();
    }
    return changed;
}

void GraphicsView::eraseAt(QPointF pixel)
{
    bool erased = false;
    while (a_drawing.eraseAt(penPart(), toModel(pixel), qucs_s::markup::EraserReach / a_scale)) erased = true;
    if (erased) {
        a_erased = true;
        redraw();
        emit drawingChanged();
    }
}

// ----------------------------------------------------------------------
// The ruler

Qt::CursorShape GraphicsView::restingCursor() const
{
    return a_pen || a_ruler ? Qt::CrossCursor : a_pickLevel == Level::None ? Qt::ArrowCursor : Qt::PointingHandCursor;
}

void GraphicsView::setRulerActive(bool active)
{
    if (active == a_ruler) return;
    // (One at a time: the pen put down.)
    if (active) setPenActive(false);
    a_ruler = active;
    // Put down mid-drag: the ruler kept as far as it was drawn.
    if (!active) endMeasuring();
    if (active && a_hovered >= 0) {
        a_hovered = -1;
        redraw();
    }
    setCursor(restingCursor());
    emit rulerActiveChanged(active);
}

void GraphicsView::endMeasuring()
{
    if (!a_measuring) return;
    a_measuring = false;
    if (!a_rulers.isEmpty() && a_rulers.last().length() == 0) a_rulers.removeLast();
    redraw();
    emit rulersChanged();
}

void GraphicsView::addRuler(const QLineF& ruler)
{
    // (While one is drawn, before it: the drag's is the last.)
    if (a_measuring && !a_rulers.isEmpty()) a_rulers.insert(a_rulers.size() - 1, ruler);
    else a_rulers.append(ruler);
    redraw();
    emit rulersChanged();
}

bool GraphicsView::clearRulers()
{
    a_measuring = false;
    if (a_rulers.isEmpty()) return false;
    a_rulers.clear();
    redraw();
    emit rulersChanged();
    return true;
}

QPointF GraphicsView::snapped(QPointF point) const
{
    if (!a_topology) return point;
    const Topology& t = *a_topology;
    const double reach = 6 / a_scale;
    // A corner of the geometry first, then the nearest point of an edge.
    if (const int i = t.pointAt(point, reach); i >= 0) return t.vertices[std::size_t(t.points[std::size_t(i)].vertex)];
    double best = reach;
    QPointF edge = point;
    for (const Topology::Segment& seg : t.segments) {
        if (seg.v0 < 0 || seg.v1 < 0) continue;
        const QPointF a = t.vertices[std::size_t(seg.v0)], b = t.vertices[std::size_t(seg.v1)];
        const QPointF ab = b - a;
        const double len2 = QPointF::dotProduct(ab, ab);
        const double u = len2 > 0 ? std::clamp(QPointF::dotProduct(point - a, ab) / len2, 0.0, 1.0) : 0.0;
        const QPointF n = a + u * ab;
        const double d = std::hypot(point.x() - n.x(), point.y() - n.y());
        if (d <= best) {
            best = d;
            edge = n;
        }
    }
    return edge;
}

QString GraphicsView::unitName() const
{
    if (!a_topology) return QString();
    return a_topology->unitName == QLatin1String("um") ? QStringLiteral("µm") : a_topology->unitName;
}

QString GraphicsView::rulerText(const QLineF& ruler) const
{
    const QString length = formatNumber(ruler.length(), 6);
    const QString unit = unitName();
    return unit.isEmpty() ? length : tr("%1 %2").arg(length, unit);
}

static QFont rulerFont(QFont font)
{
    font.setPixelSize(11);
    return font;
}

QList<QRectF> GraphicsView::rulerLabels() const
{
    const QFontMetricsF fm(rulerFont(font()));
    QList<QRectF> labels;
    for (const QLineF& r : std::as_const(a_rulers)) {
        const QRectF box = fm.boundingRect(rulerText(r)).adjusted(-3, -1, 3, 1);
        QRectF at((toPixel(r.p1()) + toPixel(r.p2())) / 2 + QPointF(6, -6), box.size());
        // Down past any label before it that it would cover.
        for (int moved = 0; moved < 50; ++moved) {
            const auto over = std::find_if(labels.cbegin(), labels.cend(), [&](const QRectF& l) { return l.intersects(at); });
            if (over == labels.cend()) break;
            at.moveTop(over->bottom() + 1);
        }
        labels << at;
    }
    return labels;
}

void GraphicsView::paintRulers(QPainter& p, const Colors& c)
{
    if (a_rulers.isEmpty()) return;
    p.save();
    p.setFont(rulerFont(font()));
    const QList<QRectF> labels = rulerLabels();
    for (qsizetype i = 0; i < a_rulers.size(); ++i) {
        const QLineF& r = a_rulers.at(i);
        const QPointF a = toPixel(r.p1()), b = toPixel(r.p2());
        p.setPen(QPen(c.ink, 1.2));
        p.drawLine(a, b);
        // A tick across each end.
        const QLineF line(a, b);
        const QPointF normal = line.length() > 0 ? QPointF(-(b.y() - a.y()), b.x() - a.x()) / line.length() * 5 : QPointF(0, 5);
        p.drawLine(a - normal, a + normal);
        p.drawLine(b - normal, b + normal);
        QColor paper = c.background;
        paper.setAlpha(220);
        p.fillRect(labels.at(i), paper);
        p.drawText(labels.at(i), Qt::AlignCenter, rulerText(r));
    }
    p.restore();
}

void GraphicsView::setAxisymmetric(bool on)
{
    if (a_axisymmetric == on) return;
    a_axisymmetric = on;
    redraw();
}

void GraphicsView::paintGrid(QPainter& p, const Colors& c) const
{
    const double step = niceStep(70 / a_scale);
    const QPointF lo = toModel(QPointF(0, height())), hi = toModel(QPointF(width(), 0));
    p.save();
    p.setPen(QPen(c.faint, 1));
    p.setRenderHint(QPainter::Antialiasing, false);
    const double x0 = std::ceil(lo.x() / step) * step, y0 = std::ceil(lo.y() / step) * step;
    QFont small = font();
    small.setPointSizeF(std::max(7.0, small.pointSizeF() * 0.82));
    p.setFont(small);
    const QColor label = QColor(c.ink.red(), c.ink.green(), c.ink.blue(), 140);
    int guard = 0;
    for (double x = x0; x <= hi.x() && guard < 400; x += step, ++guard) {
        const double px = toPixel(QPointF(x, 0)).x();
        p.setPen(QPen(c.faint, 1));
        p.drawLine(QPointF(px, 0), QPointF(px, height()));
        p.setPen(label);
        p.drawText(QRectF(px + 3, height() - 16, 80, 14), Qt::AlignLeft | Qt::AlignVCenter, formatNumber(std::abs(x) < step * 1e-9 ? 0 : x, 6));
    }
    guard = 0;
    for (double y = y0; y <= hi.y() && guard < 400; y += step, ++guard) {
        const double py = toPixel(QPointF(0, y)).y();
        p.setPen(QPen(c.faint, 1));
        p.drawLine(QPointF(0, py), QPointF(width(), py));
        p.setPen(label);
        p.drawText(QRectF(3, py - 15, 80, 14), Qt::AlignLeft | Qt::AlignVCenter, formatNumber(std::abs(y) < step * 1e-9 ? 0 : y, 6));
    }
    if (a_axisymmetric) {
        // The axis, dashed and dotted.
        const double px = toPixel(QPointF(0, 0)).x();
        QPen axis(QColor(c.ink.red(), c.ink.green(), c.ink.blue(), 170), 1.2, Qt::DashDotLine);
        p.setPen(axis);
        p.drawLine(QPointF(px, 0), QPointF(px, height()));
    }
    if (a_topology && !a_topology->unitName.isEmpty()) {
        // The unit, in the lower left corner, over the labels there.
        QString unit = a_topology->unitName == QLatin1String("um") ? QStringLiteral("µm") : a_topology->unitName;
        if (a_axisymmetric) unit = tr("r, z in %1").arg(unit);
        const QRectF box(0, height() - 16, p.fontMetrics().horizontalAdvance(unit) + 10, 16);
        p.fillRect(box, c.background);
        p.setPen(label);
        p.drawText(box.adjusted(3, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, unit);
    }
    p.restore();
}

void GraphicsView::paintGeometry(QPainter& p, const Colors& c, bool faded)
{
    if (!a_topology) return;
#ifdef QUCS_GPU_VIEW
    if (a_gl) {
        std::vector<QColor> fills(a_domainPaths.size());
        for (int d = 0; d < int(fills.size()); ++d) fills[std::size_t(d)] = domainFill(d, c, faded);
        a_gl->drawDomains(p, fills);
    } else
#endif
    {
        p.save();
        p.setTransform(modelToPixel());
        for (int d = 0; d < int(a_domainPaths.size()); ++d) p.fillPath(a_domainPaths[std::size_t(d)], domainFill(d, c, faded));
        p.restore();
    }
    paintBoundaries(p, c, false);
    paintPoints(p, c);
}

bool GraphicsView::boundaryStandsOut(int b) const
{
    if (a_pickLevel == Level::Boundary && a_hovered == b) return true;
    if (a_highlightLevel == Level::Boundary) return a_highlight.contains(b);
    // A chosen domain drawn in a colour of its own keeps it: its outline is
    // what tells it chosen.
    if (a_highlightLevel != Level::Domain || b < 0 || b >= int(a_topology->boundaries.size())) return false;
    const Topology::Boundary& of = a_topology->boundaries[std::size_t(b)];
    for (const int d : {of.up, of.down})
        if (d >= 0 && a_highlight.contains(d) && ownColor(d).isValid()) return true;
    return false;
}

std::pair<QColor, double> GraphicsView::boundaryStroke(int b, const Colors& c) const
{
    // (Edges not drawn: one chosen or under the pointer all the same.)
    if (!boundaryStandsOut(b)) return {a_drawn.edges ? c.boundary : QColor(Qt::transparent), 1.2};
    return {a_pickLevel == Level::Boundary && a_hovered == b ? c.hover : c.highlight, 3.0};
}

void GraphicsView::paintBoundaries(QPainter& p, const Colors& c, bool chosen)
{
    const auto stroke = [this, &c, chosen](int b) {
        return chosen && !boundaryStandsOut(b) ? std::pair<QColor, double>{Qt::transparent, 1.2} : boundaryStroke(b, c);
    };
#ifdef QUCS_GPU_VIEW
    if (a_gl) {
        std::vector<GpuCanvas::Stroke> strokes(a_boundaryPaths.size());
        for (int b = 0; b < int(strokes.size()); ++b) {
            const auto [color, w] = stroke(b);
            strokes[std::size_t(b)] = {color, float(w)};
        }
        a_gl->drawBoundaries(p, strokes);
        return;
    }
#endif
    p.save();
    p.setTransform(modelToPixel());
    for (int b = 0; b < int(a_boundaryPaths.size()); ++b) {
        const auto [color, w] = stroke(b);
        if (color.alpha() == 0) continue;
        QPen pen(color, w);
        pen.setCosmetic(true);
        pen.setCapStyle(Qt::RoundCap);
        p.setPen(pen);
        p.drawPath(a_boundaryPaths[std::size_t(b)]);
    }
    p.restore();
}

void GraphicsView::paintPoints(QPainter& p, const Colors& c)
{
    const Topology& t = *a_topology;
    // Points, in pixels.
    for (int i = 0; i < int(t.points.size()); ++i) {
        const bool chosen = a_highlightLevel == Level::Point && a_highlight.contains(i);
        const bool hover = a_pickLevel == Level::Point && a_hovered == i;
        if (!a_drawn.vertices && !chosen && !hover) continue;
        const QPointF at = toPixel(t.vertices[std::size_t(t.points[std::size_t(i)].vertex)]);
        p.setPen(Qt::NoPen);
        p.setBrush(hover ? c.hover : chosen ? c.highlight : c.boundary);
        const double r = hover || chosen ? 4.5 : 2.2;
        p.drawEllipse(at, r, r);
    }
    p.setBrush(Qt::NoBrush);
    // A point source: a circle and its cross.
    QPen mark(c.highlight, 2);
    mark.setCosmetic(true);
    p.setPen(mark);
    for (const QPointF& m : a_marks) {
        const QPointF at = toPixel(m);
        p.drawEllipse(at, 7.0, 7.0);
        p.drawLine(at - QPointF(5, 5), at + QPointF(5, 5));
        p.drawLine(at - QPointF(5, -5), at + QPointF(5, -5));
    }
}

void GraphicsView::paintChosen(QPainter& p, const Colors& c)
{
    if (!a_topology) return;
    bool boundaries = false;
    for (int b = 0; b < int(a_boundaryPaths.size()) && !boundaries; ++b) boundaries = boundaryStandsOut(b);
    const bool points = (a_highlightLevel == Level::Point && !a_highlight.isEmpty()) || (a_pickLevel == Level::Point && a_hovered >= 0);
    // (Nothing of them: the mesh stays as it was drawn.)
    if (!boundaries && !points && a_marks.isEmpty()) return;
    if (boundaries) paintBoundaries(p, c, true);
    paintPoints(p, c);   // (a chosen boundary's ends over it)
}

QColor GraphicsView::ownColor(int d) const
{
    return d >= 0 && d < int(a_domainColors.size()) ? a_domainColors[std::size_t(d)] : QColor();
}

QColor GraphicsView::domainFill(int d, const Colors& c, bool faded) const
{
    const bool dark = qucs_s::ink::isDark(c.background);
    // Its own colour where the model gives one, else the view's by domain.
    const QColor own = ownColor(d);
    QColor fill = own.isValid() ? own : domainColor(d, dark);
    if (faded) fill.setAlpha(110);
    // (Chosen, a domain of its own colour keeps it - the colour just chosen
    //  is seen at once -, outlined in the highlight's colour instead.)
    if (a_highlightLevel == Level::Domain && a_highlight.contains(d) && !own.isValid()) fill = c.highlight.lighter(dark ? 100 : 160);
    if (a_pickLevel == Level::Domain && a_hovered == d) fill = c.hover.lighter(dark ? 110 : 150);
    return fill;
}

QColor GraphicsView::qualityColor(double quality)
{
    // Red poor, green good.
    return QColor::fromHsvF(float(std::clamp((quality - 0.3) / 0.7, 0.0, 1.0) * 0.33), 0.55f, 0.95f);
}

void GraphicsView::paintMesh(QPainter& p, const Colors& c, bool quality)
{
    if (!a_mesh) return;
    QColor ink = c.ink;
    ink.setAlpha(a_show == Show::Results ? 70 : 150);
    const double node = 3;   // a node's dot across, in pixels
#ifdef QUCS_GPU_VIEW
    if (a_gl) {
        if (quality) a_gl->drawQuality(p);
        if (a_drawn.meshEdges) a_gl->drawMesh(p, ink, 0.6f);
        if (a_drawn.meshNodes) a_gl->drawNodes(p, c.boundary, float(node));
        return;
    }
#endif
    if (quality) {
        // Each triangle in the color of its quality.
        p.save();
        p.setTransform(modelToPixel());
        p.setPen(Qt::NoPen);
        for (int t = 0; t < int(a_mesh->triangles.size()); ++t) {
            const auto& v = a_mesh->triangles[std::size_t(t)];
            QPolygonF poly;
            poly << a_mesh->nodes[std::size_t(v[0])] << a_mesh->nodes[std::size_t(v[1])] << a_mesh->nodes[std::size_t(v[2])];
            p.setBrush(qualityColor(a_mesh->quality(t)));
            p.drawPolygon(poly);
        }
        p.restore();
    }
    if (a_drawn.meshEdges) {
        buildMeshPath();
        p.save();
        p.setTransform(modelToPixel());
        // (A large mesh's edges antialiased only in a picture: on screen, the
        // CPU strokes them some six times faster without.)
        p.setRenderHint(QPainter::Antialiasing, a_exporting || a_meshEdges.size() < 60000);
        QPen pen(ink, 0.6);
        pen.setCosmetic(true);
        p.setPen(pen);
        p.drawPath(a_meshPath);
        p.restore();
    }
    if (a_drawn.meshNodes) paintNodes(p, c.boundary, node);
}

void GraphicsView::paintNodes(QPainter& p, const QColor& color, double across) const
{
    // Each dot's pixels written into a picture of the view, covered by their
    // distance from it, as the GPU's lines' shader covers them; the picture
    // drawn once. (A dot at a time, QPainter took five seconds a frame for a
    // million of them.)
    const double dpr = devicePixelRatioF();
    const int W = std::max(1, int(width() * dpr)), H = std::max(1, int(height() * dpr));
    QImage dots(W, H, QImage::Format_ARGB32_Premultiplied);
    dots.fill(Qt::transparent);
    std::array<QRgb, 256> shade;
    for (int a = 0; a < 256; ++a) shade[std::size_t(a)] = qPremultiply(qRgba(color.red(), color.green(), color.blue(), a * color.alpha() / 255));
    uchar* const bits = dots.bits();
    const qsizetype stride = dots.bytesPerLine();
    const double reach = 0.5 * across * dpr + 0.5;   // (to a pixel not covered)
    for (const QPointF& n : a_mesh->nodes) {
        const QPointF at = toPixel(n) * dpr;
        if (!(at.x() > -reach && at.x() < W + reach && at.y() > -reach && at.y() < H + reach)) continue;
        const int x0 = std::max(0, int(std::floor(at.x() - reach))), x1 = std::min(W - 1, int(std::floor(at.x() + reach)));
        const int y0 = std::max(0, int(std::floor(at.y() - reach))), y1 = std::min(H - 1, int(std::floor(at.y() + reach)));
        for (int y = y0; y <= y1; ++y) {
            QRgb* const line = reinterpret_cast<QRgb*>(bits + y * stride);
            const double dy = y + 0.5 - at.y();
            for (int x = x0; x <= x1; ++x) {
                const double dx = x + 0.5 - at.x();
                const double cover = std::clamp(reach - std::sqrt(dx * dx + dy * dy), 0.0, 1.0);
                const QRgb ink = shade[std::size_t(int(cover * 255 + 0.5))];
                // (Dots over one another: the most covered, no darker rim.)
                if (qAlpha(ink) > qAlpha(line[x])) line[x] = ink;
            }
        }
    }
    dots.setDevicePixelRatio(dpr);
    p.drawImage(QPointF(0, 0), dots);
}

void GraphicsView::rasterize()
{
    const double dpr = devicePixelRatioF();
    const QSize px(std::max(1, int(width() * dpr)), std::max(1, int(height() * dpr)));
    a_raster = QImage(px, QImage::Format_ARGB32_Premultiplied);
    a_raster.fill(Qt::transparent);
    a_rasterDirty = false;
    ++a_rasters;
    if (!a_plot || !a_plot->surface) return;
    const SurfaceData& s = a_plot->values;
    const std::vector<QRgb>& table = colorTable(a_plot->colors);
    const double lo = a_plot->min, hi = a_plot->max;
    const double span = hi > lo ? hi - lo : 1;
    const double sx = a_scale * dpr, ox = width() / 2.0 * dpr - a_center.x() * sx;
    const double sy = -a_scale * dpr, oy = height() / 2.0 * dpr - a_center.y() * sy;
    const int W = px.width(), H = px.height();
    const std::size_t n = s.points.size() / 3;
    // (Its bits once: scanLine() would detach the image in each thread.)
    uchar* const bits = a_raster.bits();
    const qsizetype stride = a_raster.bytesPerLine();
    auto band = [&s, &table, lo, span, sx, ox, sy, oy, W, n, bits, stride](int bandLo, int bandHi) {
        for (std::size_t t = 0; t < n; ++t) {
            const double v0 = s.values[t * 3], v1 = s.values[t * 3 + 1], v2 = s.values[t * 3 + 2];
            if (!std::isfinite(v0) || !std::isfinite(v1) || !std::isfinite(v2)) continue;
            const QPointF& a = s.points[t * 3];
            const QPointF& b = s.points[t * 3 + 1];
            const QPointF& c = s.points[t * 3 + 2];
            const double x0 = a.x() * sx + ox, y0 = a.y() * sy + oy;
            const double x1 = b.x() * sx + ox, y1 = b.y() * sy + oy;
            const double x2 = c.x() * sx + ox, y2 = c.y() * sy + oy;
            const int minX = std::max(0, int(std::floor(std::min({x0, x1, x2}))));
            const int maxX = std::min(W - 1, int(std::ceil(std::max({x0, x1, x2}))));
            const int minY = std::max(bandLo, int(std::floor(std::min({y0, y1, y2}))));
            const int maxY = std::min(bandHi - 1, int(std::ceil(std::max({y0, y1, y2}))));
            if (minX > maxX || minY > maxY) continue;
            const double det = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
            if (std::abs(det) < 1e-12) continue;
            const double inv = 1 / det;
            const double eps = 1e-7;
            for (int y = minY; y <= maxY; ++y) {
                QRgb* line = reinterpret_cast<QRgb*>(bits + y * stride);
                const double py = y + 0.5;
                for (int x = minX; x <= maxX; ++x) {
                    const double pxl = x + 0.5;
                    const double l1 = ((pxl - x0) * (y2 - y0) - (x2 - x0) * (py - y0)) * inv;
                    const double l2 = ((x1 - x0) * (py - y0) - (pxl - x0) * (y1 - y0)) * inv;
                    const double l0 = 1 - l1 - l2;
                    if (l0 < -eps || l1 < -eps || l2 < -eps) continue;
                    const double v = l0 * v0 + l1 * v1 + l2 * v2;
                    const int i = std::clamp(int((v - lo) / span * 255.0 + 0.5), 0, 255);
                    line[x] = table[std::size_t(i)];
                }
            }
        }
    };
    // (Each band its rows: no pixel written by two threads.)
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 16);
    if (threads == 1 || n < 2000 || H < 64) {
        band(0, H);
        return;
    }
    std::vector<std::thread> pool;
    const int rows = (H + threads - 1) / threads;
    for (int k = 0; k < threads; ++k) {
        const int b = k * rows, e = std::min(H, b + rows);
        if (b < e) pool.emplace_back(band, b, e);
    }
    for (std::thread& t : pool) t.join();
}

void GraphicsView::paintResults(QPainter& p, const Colors& c)
{
    if (!a_plot) {
        paintGeometry(p, c, true);
        return;
    }
    if (a_plot->surface) {
        // (See-through: the geometry under its colours.)
        if (a_plot->opacity < 1) paintGeometry(p, c, true);
#ifdef QUCS_GPU_VIEW
        if (a_gl) {
            a_gl->drawSurface(p);
        } else
#endif
        {
            if (a_rasterDirty || a_raster.size() != QSize(int(width() * devicePixelRatioF()), int(height() * devicePixelRatioF())))
                rasterize();
            QImage shown = a_raster;
            shown.setDevicePixelRatio(devicePixelRatioF());
            p.save();
            p.setOpacity(a_plot->opacity);
            p.drawImage(QPointF(0, 0), shown);
            p.restore();
        }
    } else {
        paintGeometry(p, c, true);
    }
    if (a_plot->mesh) paintMesh(p, c, a_plot->quality);
    // The boundaries, thin, over the colors.
    QColor edge = c.boundary;
    edge.setAlpha(a_plot->surface ? 150 : 255);
    auto boundaryPen = [this, &c, &edge](int b) {
        const bool chosen = a_highlightLevel == Level::Boundary && a_highlight.contains(b);
        const QColor plain = a_drawn.edges ? edge : QColor(Qt::transparent);
        return std::make_pair(chosen ? c.highlight : plain, chosen ? 2.5 : 0.8);
    };
#ifdef QUCS_GPU_VIEW
    if (a_gl) {
        std::vector<GpuCanvas::Stroke> strokes(a_boundaryPaths.size());
        for (int b = 0; b < int(strokes.size()); ++b) {
            const auto [color, w] = boundaryPen(b);
            strokes[std::size_t(b)] = {color, float(w)};
        }
        a_gl->drawBoundaries(p, strokes);
        a_gl->drawContours(p);
        a_gl->drawRays(p);
    } else
#endif
    {
        p.save();
        p.setTransform(modelToPixel());
        for (int b = 0; b < int(a_boundaryPaths.size()); ++b) {
            const auto [color, w] = boundaryPen(b);
            if (color.alpha() == 0) continue;
            QPen pen(color, w);
            pen.setCosmetic(true);
            p.setPen(pen);
            p.drawPath(a_boundaryPaths[std::size_t(b)]);
        }
        for (std::size_t k = 0; k < a_contourPaths.size(); ++k) {
            QPen pen(a_contourColors[k], 1.3);
            pen.setCosmetic(true);
            p.setPen(pen);
            p.drawPath(a_contourPaths[k]);
        }
        p.restore();
        for (const PlotScene::Rays& r : a_plot->rays) paintRays(p, r);
    }
    for (const PlotScene::Arrows& a : a_plot->arrows) paintArrows(p, a);
    if (a_plot->surface) {
        paintLegend(p, c, a_plot->surfaceLabel, a_plot->colors, a_plot->min, a_plot->max);
        return;
    }
    for (const PlotScene::Contours& k : a_plot->contours)
        if (k.colors != QLatin1String("single")) {
            paintLegend(p, c, QString(), k.colors, k.min, k.max);
            return;
        }
    for (const PlotScene::Rays& r : a_plot->rays)
        if (r.by == QLatin1String("power") || r.by == QLatin1String("release")) {
            paintLegend(p, c, r.by == QLatin1String("power") ? tr("power (W)") : tr("release"), r.colors, r.min, r.max);
            return;
        }
}

namespace {

/// The color of light of a wavelength (m): the spectrum from violet to red,
/// gray beyond it.
QColor spectral(double lambda)
{
    const double nm = lambda * 1e9;
    double r = 0, g = 0, b = 0;
    if (nm >= 380 && nm < 440) {
        r = -(nm - 440) / 60;
        b = 1;
    } else if (nm >= 440 && nm < 490) {
        g = (nm - 440) / 50;
        b = 1;
    } else if (nm >= 490 && nm < 510) {
        g = 1;
        b = -(nm - 510) / 20;
    } else if (nm >= 510 && nm < 580) {
        r = (nm - 510) / 70;
        g = 1;
    } else if (nm >= 580 && nm < 645) {
        r = 1;
        g = -(nm - 645) / 65;
    } else if (nm >= 645 && nm <= 780) {
        r = 1;
    } else {
        return nm > 780 ? QColor(150, 40, 40) : QColor(120, 60, 160);   // infrared, ultraviolet
    }
    // (Dimmer at the spectrum's ends.)
    const double f = nm < 420 ? 0.3 + 0.7 * (nm - 380) / 40 : nm > 700 ? 0.3 + 0.7 * (780 - nm) / 80 : 1.0;
    return QColor::fromRgbF(float(r * f), float(g * f), float(b * f));
}

} // namespace

QColor GraphicsView::rayColor(const PlotScene::Rays& rays, std::size_t ray, std::size_t point)
{
    const std::vector<QRgb>& table = colorTable(rays.colors);
    const double span = rays.max > rays.min ? rays.max - rays.min : 1;
    auto fromTable = [&](double v) { return QColor::fromRgb(table[std::size_t(std::clamp(int((v - rays.min) / span * 255 + 0.5), 0, 255))]); };
    if (rays.by == QLatin1String("wavelength")) return spectral(rays.lambda[ray]);
    if (rays.by == QLatin1String("release")) return fromTable(rays.release[ray]);
    if (rays.by == QLatin1String("power")) return fromTable(rays.power[ray][point]);
    return rays.single;
}

void GraphicsView::paintRays(QPainter& p, const PlotScene::Rays& rays)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    for (std::size_t k = 0; k < rays.paths.size(); ++k) {
        const std::vector<QPointF>& path = rays.paths[k];
        if (path.size() < 2) continue;
        for (std::size_t i = 0; i + 1 < path.size(); ++i) {
            QPen pen(rayColor(rays, k, i), 1.1);
            p.setPen(pen);
            p.drawLine(toPixel(path[i]), toPixel(path[i + 1]));
        }
    }
    p.restore();
}

void GraphicsView::paintArrows(QPainter& p, const PlotScene::Arrows& arrows)
{
    if (arrows.data.at.empty() || !(arrows.data.longest > 0)) return;
    const double cell = arrows.spacing * a_scale;
    const double longest = std::max(4.0, 0.9 * cell);
    p.save();
    QPen pen(arrows.color, 1.2);
    p.setPen(pen);
    for (std::size_t i = 0; i < arrows.data.at.size(); ++i) {
        const QPointF v = arrows.data.vector[i];
        const double mag = std::hypot(v.x(), v.y());
        if (!(mag > 0)) continue;
        const double len = arrows.normalized ? 0.75 * longest : longest * mag / arrows.data.longest;
        if (len < 1.5) continue;
        const QPointF dir(v.x() / mag, -v.y() / mag);   // y up
        const QPointF from = toPixel(arrows.data.at[i]) - dir * len / 2;
        const QPointF to = from + dir * len;
        p.drawLine(from, to);
        const double head = std::min(7.0, len * 0.35);
        const QPointF back = -dir * head;
        const double cs = std::cos(0.45), sn = std::sin(0.45);
        p.drawLine(to, to + QPointF(back.x() * cs - back.y() * sn, back.x() * sn + back.y() * cs));
        p.drawLine(to, to + QPointF(back.x() * cs + back.y() * sn, -back.x() * sn + back.y() * cs));
    }
    p.restore();
}

void GraphicsView::paintLegend(QPainter& p, const Colors& c, const QString& label, const QString& colors, double lo, double hi)
{
    const std::vector<QRgb>& table = colorTable(colors);
    const int barW = 16;
    const int top = 40, bottom = height() - 40;
    const int left = width() - 86;
    if (bottom - top < 40) return;
    const int h = bottom - top;
    QImage bar(1, 256, QImage::Format_RGB32);
    for (int i = 0; i < 256; ++i) bar.setPixel(0, 255 - i, table[std::size_t(i)]);
    p.drawImage(QRect(left, top, barW, h), bar);
    p.setPen(QPen(c.ink, 1));
    p.drawRect(QRect(left, top, barW, h));
    QFont small = font();
    small.setPointSizeF(std::max(7.0, small.pointSizeF() * 0.85));
    p.setFont(small);
    const int ticks = 6;
    for (int k = 0; k < ticks; ++k) {
        const double v = lo + (hi - lo) * k / (ticks - 1);
        const int y = bottom - int(std::lround(double(h) * k / (ticks - 1)));
        p.drawLine(left + barW, y, left + barW + 4, y);
        p.drawText(QRect(left + barW + 6, y - 8, 64, 16), Qt::AlignLeft | Qt::AlignVCenter, formatNumber(v, 4));
    }
    if (!label.isEmpty()) p.drawText(QRect(left - 60, top - 24, 140, 18), Qt::AlignRight | Qt::AlignVCenter, label);
    p.setFont(font());
}

} // namespace qucs_s::fem
