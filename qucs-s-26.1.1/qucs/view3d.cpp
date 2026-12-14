/*
 * view3d.cpp - a 3D view drawn on the CPU (a depth buffer of our own under
 *              shaded triangles, lines and dots) or by the GPU's canvas over
 *              it (view3dgpu.cpp)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "view3d.h"

#include "fem_expr.h"
#include "gpurendering.h"
#include "popupmenu.h"
#include "settings.h"
#ifdef QUCS_GPU_VIEW
#include "view3dgpu.h"
#endif

#include <QContextMenuEvent>
#include <QEvent>
#include <QFontMetricsF>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_map>

using qucs_s::fem::Box3;
using qucs_s::fem::Vec3;

namespace {

double edgeFunction(const Vec3& a, const Vec3& b, double px, double py)
{
    return (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
}

int clampByte(double v)
{
    return std::clamp(int(std::lround(v)), 0, 255);
}

bool same(const Vec3& a, const Vec3& b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

} // namespace

View3D::View3D(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("View3D"));
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
    // (Settings… > Viewers, Multiphysics 3D > Settings…, its menu: drawn so.)
    connect(qucs_s::gpu::Notifier::instance(), &qucs_s::gpu::Notifier::changed, this, [this](qucs_s::gpu::Viewer viewer) {
        if (viewer == qucs_s::gpu::Viewer::Multiphysics3D) setGpu(qucs_s::gpu::wanted(qucs_s::gpu::Viewer::Multiphysics3D));
    });
#ifdef QUCS_GPU_VIEW
    // The GPU's canvas over it, where there can be one and it is wanted.
    if (qucs_s::gpu::wanted(qucs_s::gpu::Viewer::Multiphysics3D) && gpuAvailable()) a_canvas = new View3DCanvas(this);
#endif
}

View3D::~View3D()
{
#ifdef QUCS_GPU_VIEW
    // (Its canvas first: its last frame paints through the view.)
    delete a_canvas;
    a_canvas = nullptr;
#endif
}

bool View3D::gpuAvailable()
{
    return qucs_s::gpu::hindrance().isEmpty();
}

void View3D::setGpu(bool on)
{
#ifdef QUCS_GPU_VIEW
    if (on && !a_canvas && !a_gpuBroken && gpuAvailable()) {
        a_canvas = new View3DCanvas(this);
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

int View3D::gpuFrames() const
{
#ifdef QUCS_GPU_VIEW
    return a_canvas ? a_canvas->frames() : 0;
#else
    return 0;
#endif
}

int View3D::gpuBuilds() const
{
#ifdef QUCS_GPU_VIEW
    return a_canvas ? a_canvas->builds() : 0;
#else
    return 0;
#endif
}

QWidget* View3D::gpuCanvas() const
{
#ifdef QUCS_GPU_VIEW
    return a_canvas;
#else
    return nullptr;
#endif
}

void View3D::canvasFailed()
{
#ifdef QUCS_GPU_VIEW
    if (!a_canvas) return;
    a_gpuBroken = true;
    a_canvas->deleteLater();
    a_canvas = nullptr;
#endif
    invalidate();
}

void View3D::paintFrame(QPainter& p, View3DCanvas* canvas)
{
#ifdef QUCS_GPU_VIEW
    canvas->fillBackground(p, palette().color(QPalette::Base));
    canvas->drawScene(p);
#else
    Q_UNUSED(canvas);
#endif
    paintOverlay(p, QSizeF(size()));
}

void View3D::contextMenuEvent(QContextMenuEvent* event)
{
    auto* menu = new QMenu(this);
    menu->addAction(tr("Fit"), this, [this] { fit(); });
    QAction* perspectiveAction = menu->addAction(tr("Perspective"));
    perspectiveAction->setCheckable(true);
    perspectiveAction->setChecked(a_perspective);
    connect(perspectiveAction, &QAction::toggled, this, [this](bool on) { setPerspective(on); });
    QAction* rulerAction = menu->addAction(tr("Ruler"));
    rulerAction->setCheckable(true);
    rulerAction->setChecked(a_ruler);
    connect(rulerAction, &QAction::toggled, this, &View3D::setRulerActive);
    if (!a_rulers.isEmpty()) menu->addAction(tr("Clear the Rulers"), this, [this] { clearRulers(); });
    QAction* gpuAction = menu->addAction(tr("Draw with the GPU"));
    gpuAction->setCheckable(true);
    gpuAction->setChecked(gpu());
    gpuAction->setEnabled(gpuAvailable() && !a_gpuBroken);
    // (The setting, every open view told.)
    connect(gpuAction, &QAction::toggled, this, [](bool on) { qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Multiphysics3D, on); });
    qucs_s::popUp(menu, event->globalPos());
}

void View3D::redraw()
{
    update();
#ifdef QUCS_GPU_VIEW
    if (a_canvas) a_canvas->update();
#endif
}

void View3D::setScene(Scene scene, bool fitIt)
{
    a_scene = std::move(scene);
    ++a_sceneStamp;
    if (a_scene.bounds.isEmpty()) {
        for (const Triangle& t : a_scene.triangles)
            for (const Vec3& p : t.p) a_scene.bounds.add(p);
        for (const Line& l : a_scene.lines) {
            a_scene.bounds.add(l.a);
            a_scene.bounds.add(l.b);
        }
        for (const Dot& d : a_scene.dots) a_scene.bounds.add(d.p);
    }
    if (fitIt) fit();
    else invalidate();
}

void View3D::setEmptyText(const QString& text)
{
    a_emptyText = text;
    redraw();
}

void View3D::viewFrom(Preset preset)
{
    switch (preset) {
    case Preset::Top: setDirection(-90, 90); break;
    case Preset::Front: setDirection(-90, 0); break;
    case Preset::Side: setDirection(0, 0); break;
    case Preset::Iso: setDirection(-55, 30); break;
    }
    fit();
}

void View3D::setDirection(double azimuth, double elevation)
{
    a_azimuth = azimuth;
    a_elevation = std::clamp(elevation, -90.0, 90.0);
    invalidate();
    emit cameraChanged();
}

View3D::Camera View3D::camera() const
{
    const double phi = qDegreesToRadians(a_azimuth), theta = qDegreesToRadians(a_elevation);
    Camera c;
    c.toward = Vec3{std::cos(theta) * std::cos(phi), std::cos(theta) * std::sin(phi), std::sin(theta)};
    c.right = Vec3{-std::sin(phi), std::cos(phi), 0};
    c.up = Vec3{-std::sin(theta) * std::cos(phi), -std::sin(theta) * std::sin(phi), std::cos(theta)};
    // The key light above the eye and to its left, turned with the camera;
    // its highlight's direction halfway between it and the eye.
    c.key = (c.right * -0.45 + c.up * 0.55 + c.toward * 0.70).normalized();
    c.halfway = (c.key + c.toward).normalized();
    if (a_perspective) c.eye = 1.75 * (a_scene.bounds.isEmpty() ? 1.0 : std::max(a_scene.bounds.diagonal(), 1e-300));
    return c;
}

View3D::Projected View3D::project(const Vec3& q, const Camera& c, double w, double h, double dpr, double bias) const
{
    const Vec3 d = q - a_center;
    const double k = a_scale * dpr, x = d.dot(c.right), y = d.dot(c.up), t = d.dot(c.toward);
    if (c.eye > 0) {
        // (Seen from the eye at c.eye toward the centre: a pixel the
        // centre's at its distance, larger nearer.)
        const double e = c.eye - t, f = c.eye / e, eb = e - bias * e / c.eye;
        return Projected{w / 2 + k * x * f, h / 2 - k * y * f, 1 / eb, 1 / e, e};
    }
    return Projected{w / 2 + k * x, h / 2 - k * y, t + bias, 1, 1};
}

QRgb View3D::lit(double r, double g, double b, const Vec3& n, const Camera& c, const Shade& s)
{
    // (Both sides alike: a face between two domains is seen from either.)
    const double len = n.norm();
    const Vec3 u = len > 0 ? n / len : n, m = u.dot(c.toward) < 0 ? u * -1.0 : u;
    const double head = std::max(0.0, m.dot(c.toward)), key = std::max(0.0, m.dot(c.key));
    double spec = std::max(0.0, m.dot(c.halfway));
    static_assert(kShininess == 32);
    for (int i = 0; i < 5; ++i) spec *= spec;
    const double light = s.ambient + s.head * head + s.key * key, add = 255 * s.highlight * spec;
    return qRgb(clampByte(r * light + add), clampByte(g * light + add), clampByte(b * light + add));
}

namespace {

/// A corner's place, to a billionth of the scene's size (a curve's seam
/// closed by rounding, its last point a hair from its first), and what it is
/// of: its neighbours' corners share both.
struct CornerKey {
    long long x, y, z;
    int id;
    bool operator==(const CornerKey& o) const { return x == o.x && y == o.y && z == o.z && id == o.id; }
};
struct CornerHash {
    std::size_t operator()(const CornerKey& k) const
    {
        auto bits = [](long long v) { return std::uint64_t(v); };
        std::uint64_t h = bits(k.x) * 0x9E3779B97F4A7C15ull;
        h ^= bits(k.y) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h ^= bits(k.z) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h ^= std::uint64_t(std::uint32_t(k.id)) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return std::size_t(h);
    }
};

} // namespace

const std::vector<std::array<Vec3, 3>>& View3D::normals() const
{
    if (a_normalsStamp == a_sceneStamp) return a_normals;
    a_normalsStamp = a_sceneStamp;
    const std::size_t n = a_scene.triangles.size();
    // Each face's normal, and each corner's angle: a neighbour weighed by
    // its angle at the place, so a quad's two triangles count as one.
    std::vector<Vec3> face(n);
    std::vector<std::array<double, 3>> angle(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& p = a_scene.triangles[i].p;
        const Vec3 w = (p[1] - p[0]).cross(p[2] - p[0]);
        const double len = w.norm();
        const bool ok = len > 0 && std::isfinite(len);
        face[i] = ok ? w / len : Vec3{};
        for (int k = 0; k < 3; ++k) {
            const Vec3 u = (p[std::size_t((k + 1) % 3)] - p[std::size_t(k)]).normalized();
            const Vec3 v = (p[std::size_t((k + 2) % 3)] - p[std::size_t(k)]).normalized();
            angle[i][std::size_t(k)] = ok ? std::acos(std::clamp(u.dot(v), -1.0, 1.0)) : 0;
        }
    }
    // The corners at a place, of one id, grouped.
    const double grain = 1e-9 * (a_scene.bounds.isEmpty() ? 1.0 : std::max(a_scene.bounds.diagonal(), 1e-300));
    auto cell = [grain](double v) { return std::llround(v / grain); };
    std::unordered_map<CornerKey, int, CornerHash> groups;
    groups.reserve(n * 2);
    std::vector<int> groupOf(3 * n);
    for (std::size_t i = 0; i < n; ++i)
        for (int k = 0; k < 3; ++k) {
            const Vec3& q = a_scene.triangles[i].p[std::size_t(k)];
            const CornerKey key{cell(q.x), cell(q.y), cell(q.z), a_scene.triangles[i].id};
            groupOf[3 * i + std::size_t(k)] = groups.try_emplace(key, int(groups.size())).first->second;
        }
    std::vector<int> start(groups.size() + 1, 0), members(3 * n);
    for (int g : groupOf) ++start[std::size_t(g) + 1];
    for (std::size_t g = 0; g < groups.size(); ++g) start[g + 1] += start[g];
    {
        std::vector<int> at(start.begin(), start.end() - 1);
        for (std::size_t c = 0; c < groupOf.size(); ++c) members[std::size_t(at[std::size_t(groupOf[c])]++)] = int(c);
    }
    // Each corner's normal: its face's and its group's within 40° of it,
    // weighed by their angles there - a curved face's triangles smooth, an
    // edge between two faces kept.
    const double crease = std::cos(qDegreesToRadians(40.0));
    a_normals.assign(n, {});
    for (std::size_t c = 0; c < groupOf.size(); ++c) {
        const std::size_t i = c / 3;
        const int g = groupOf[c];
        Vec3 sum{};
        for (int m = start[std::size_t(g)]; m < start[std::size_t(g) + 1]; ++m) {
            const std::size_t mc = std::size_t(members[std::size_t(m)]), j = mc / 3;
            if (j == i || face[j].dot(face[i]) >= crease) sum = sum + face[j] * angle[j][mc % 3];
        }
        const double len = sum.norm();
        a_normals[i][c % 3] = len > 0 && std::isfinite(len) ? sum / len : face[i];
    }
    return a_normals;
}

std::vector<int> View3D::backToFront(const Camera& c) const
{
    std::vector<int> order;
    std::vector<double> depth;
    for (int i = 0; i < int(a_scene.triangles.size()); ++i)
        if (a_scene.triangles[std::size_t(i)].opacity < 1) order.push_back(i);
    if (order.empty()) return order;
    depth.resize(a_scene.triangles.size());
    for (int i : order) {
        const auto& p = a_scene.triangles[std::size_t(i)].p;
        depth[std::size_t(i)] = (p[0] + p[1] + p[2]).dot(c.toward);
    }
    std::stable_sort(order.begin(), order.end(), [&depth](int a, int b) { return depth[std::size_t(a)] < depth[std::size_t(b)]; });
    return order;
}

void View3D::setPerspective(bool on)
{
    if (on == a_perspective) return;
    a_perspective = on;
    invalidate();
    emit cameraChanged();
    emit perspectiveChanged(on);
}

void View3D::fit()
{
    const Box3& b = a_scene.bounds;
    if (b.isEmpty()) {
        a_center = Vec3{};
        a_scale = 1;
        invalidate();
        emit cameraChanged();
        return;
    }
    a_center = b.center();
    const Camera c = camera();
    // (Centred on what is seen of it, not on the box's middle alone: in
    // perspective, its near corners larger - a few steps to it.)
    double sr = 1e-300, su = 1e-300;
    for (int step = 0; step < (c.eye > 0 ? 4 : 1); ++step) {
        double r0 = INFINITY, r1 = -INFINITY, u0 = INFINITY, u1 = -INFINITY;
        for (int i = 0; i < 8; ++i) {
            const Vec3 corner{i & 1 ? b.x1 : b.x0, i & 2 ? b.y1 : b.y0, i & 4 ? b.z1 : b.z0};
            const Vec3 d = corner - a_center;
            const double f = c.eye > 0 ? c.eye / (c.eye - d.dot(c.toward)) : 1;
            r0 = std::min(r0, f * d.dot(c.right));
            r1 = std::max(r1, f * d.dot(c.right));
            u0 = std::min(u0, f * d.dot(c.up));
            u1 = std::max(u1, f * d.dot(c.up));
        }
        a_center = a_center + c.right * ((r0 + r1) / 2) + c.up * ((u0 + u1) / 2);
        sr = std::max(r1 - r0, 1e-300);
        su = std::max(u1 - u0, 1e-300);
    }
    a_scale = 0.88 * std::min(std::max(width(), 1) / sr, std::max(height(), 1) / su);
    if (!std::isfinite(a_scale) || a_scale <= 0) a_scale = 1;
    invalidate();
    emit cameraChanged();
}

void View3D::zoomBy(double factor)
{
    if (!(factor > 0)) return;
    a_scale *= factor;
    invalidate();
    emit cameraChanged();
}

void View3D::setClip(int axis, double at)
{
    a_clipAxis = axis >= 0 && axis <= 2 ? axis : -1;
    a_clipAt = std::clamp(at, 0.0, 1.0);
    invalidate();
}

void View3D::invalidate()
{
    a_dirty = true;
    a_look.made = false;
    redraw();
}

void View3D::render(QImage& image, std::vector<int>* ids, std::vector<float>* depthOut) const
{
    const int W = image.width(), H = image.height();
    const double dpr = image.devicePixelRatio();
    image.fill(palette().color(QPalette::Base));
    if (W <= 0 || H <= 0) return;
    std::vector<float> depth(std::size_t(W) * std::size_t(H), -std::numeric_limits<float>::infinity());
    if (ids) ids->assign(std::size_t(W) * std::size_t(H), -1);
    const Camera c = camera();
    const Box3& b = a_scene.bounds;
    const bool clipping = a_clipAxis >= 0 && !b.isEmpty();
    const double clipValue = clipping ? cutValue() : 0;
    const double near = nearest(c);
    auto along = [this](const Vec3& p) { return a_clipAxis == 0 ? p.x : a_clipAxis == 1 ? p.y : p.z; };
    auto line = [&](int y) { return reinterpret_cast<QRgb*>(image.scanLine(y)); };
    const std::vector<std::array<Vec3, 3>>& nrm = normals();
    // A triangle: lit at each pixel by its normal there, what is blended
    // across it weighed by the distance in perspective. Opaque, its depth
    // written; see-through, blended over what is there, in front of it.
    auto triangle = [&](std::size_t index, bool seeThrough) {
        const Triangle& t = a_scene.triangles[index];
        const Projected s0 = project(t.p[0], c, W, H, dpr), s1 = project(t.p[1], c, W, H, dpr), s2 = project(t.p[2], c, W, H, dpr);
        if (c.eye > 0 && (s0.e < near || s1.e < near || s2.e < near)) return;
        double c0 = 0, c1 = 0, c2 = 0;
        if (clipping) {
            c0 = along(t.p[0]);
            c1 = along(t.p[1]);
            c2 = along(t.p[2]);
            if (c0 > clipValue && c1 > clipValue && c2 > clipValue) return;
        }
        const Vec3 a0{s0.x, s0.y, 0}, a1{s1.x, s1.y, 0}, a2{s2.x, s2.y, 0};
        const double area = edgeFunction(a0, a1, s2.x, s2.y);
        if (!(std::abs(area) > 1e-12)) return;
        const std::array<Vec3, 3>& n = nrm[index];
        const Shade& shade = t.shaded ? kFieldShade : kPartShade;
        const QColor k0 = t.shaded ? t.colors[0] : t.color, k1 = t.shaded ? t.colors[1] : t.color, k2 = t.shaded ? t.colors[2] : t.color;
        // (One colour where nothing changes across it: a flat face's.)
        const bool flat = !t.shaded && same(n[0], n[1]) && same(n[1], n[2]);
        const QRgb flatRgb = flat ? lit(k0.red(), k0.green(), k0.blue(), n[0], c, shade) : 0;
        const double alpha = std::clamp(double(t.opacity), 0.0, 1.0);
        // Its pixels' bounds kept to the picture as doubles first: a model of
        // 1e30 µm drew at -4.8e30, past an int. Off the picture, or not a
        // number: nothing drawn.
        const double fx0 = std::floor(std::min({s0.x, s1.x, s2.x})), fx1 = std::ceil(std::max({s0.x, s1.x, s2.x}));
        const double fy0 = std::floor(std::min({s0.y, s1.y, s2.y})), fy1 = std::ceil(std::max({s0.y, s1.y, s2.y}));
        if (!(fx0 <= W - 1) || !(fx1 >= 0) || !(fy0 <= H - 1) || !(fy1 >= 0)) return;
        const int x0 = int(std::max(0.0, fx0)), x1 = int(std::min(double(W - 1), fx1));
        const int y0 = int(std::max(0.0, fy0)), y1 = int(std::min(double(H - 1), fy1));
        for (int y = y0; y <= y1; ++y) {
            QRgb* row = line(y);
            const double py = y + 0.5;
            for (int x = x0; x <= x1; ++x) {
                const double px = x + 0.5;
                const double w0 = edgeFunction(a1, a2, px, py) / area;
                const double w1 = edgeFunction(a2, a0, px, py) / area;
                const double w2 = 1 - w0 - w1;
                if (w0 < -1e-9 || w1 < -1e-9 || w2 < -1e-9) continue;
                // (Weighed by 1 / the distance: as the GPU blends across it.)
                const double q0 = w0 * s0.w, q1 = w1 * s1.w, q2 = w2 * s2.w, qs = q0 + q1 + q2;
                const double b0 = q0 / qs, b1 = q1 / qs, b2 = q2 / qs;
                if (clipping && b0 * c0 + b1 * c1 + b2 * c2 > clipValue) continue;
                const float z = float(w0 * s0.z + w1 * s1.z + w2 * s2.z);
                const std::size_t at = std::size_t(y) * std::size_t(W) + std::size_t(x);
                float& d = depth[at];
                if (z <= d) continue;
                if (ids) {
                    // (Through a see-through part to what is behind it; where
                    // nothing is, its own.)
                    if (!seeThrough || d == -std::numeric_limits<float>::infinity()) (*ids)[at] = t.id;
                    if (!seeThrough) d = z;
                    continue;
                }
                const QRgb rgb = flat ? flatRgb
                                      : lit(b0 * k0.red() + b1 * k1.red() + b2 * k2.red(), b0 * k0.green() + b1 * k1.green() + b2 * k2.green(),
                                            b0 * k0.blue() + b1 * k1.blue() + b2 * k2.blue(), n[0] * b0 + n[1] * b1 + n[2] * b2, c, shade);
                if (seeThrough) {
                    const QRgb under = row[x];
                    auto mix = [alpha](int over, int behind) { return clampByte(alpha * over + (1 - alpha) * behind); };
                    row[x] = qRgb(mix(qRed(rgb), qRed(under)), mix(qGreen(rgb), qGreen(under)), mix(qBlue(rgb), qBlue(under)));
                } else {
                    d = z;
                    row[x] = rgb;
                }
            }
        }
    };
    for (std::size_t i = 0; i < a_scene.triangles.size(); ++i)
        if (!(a_scene.triangles[i].opacity < 1)) triangle(i, false);
    const std::vector<int> seeThrough = backToFront(c);
    if (ids) {
        if (depthOut) *depthOut = depth;
        for (int i : seeThrough) triangle(std::size_t(i), true);
        return;
    }
    // Lines and dots over them: hidden where a triangle is in front, a
    // little drawn toward the eye so that an edge on a face shows.
    const double pixel = 1 / std::max(a_scale * dpr, 1e-300);
    const double bias = 2.5 * pixel + 1e-9 * std::max(1.0, b.diagonal());
    auto plot = [&](int x, int y, double z, QRgb rgb) {
        if (x < 0 || y < 0 || x >= W || y >= H) return;
        float& d = depth[std::size_t(y) * std::size_t(W) + std::size_t(x)];
        if (z < d) return;
        d = std::max(d, float(z));
        line(y)[x] = rgb;
    };
    for (const Line& l : a_scene.lines) {
        Vec3 pa = l.a, pb = l.b;
        if (clipping) {
            const double ca = along(pa), cb = along(pb);
            if (ca > clipValue && cb > clipValue) continue;
            if (ca > clipValue) pa = pb + (pa - pb) * ((clipValue - cb) / (ca - cb));
            else if (cb > clipValue) pb = pa + (pb - pa) * ((clipValue - ca) / (cb - ca));
        }
        if (c.eye > 0) {
            // (Its part nearer the eye than the nearest left out.)
            const double ea = c.eye - (pa - a_center).dot(c.toward), eb = c.eye - (pb - a_center).dot(c.toward);
            if (ea < near && eb < near) continue;
            if (ea < near) pa = pb + (pa - pb) * ((near - eb) / (ea - eb));
            else if (eb < near) pb = pa + (pb - pa) * ((near - ea) / (eb - ea));
        }
        const Projected a = project(pa, c, W, H, dpr, bias), e = project(pb, c, W, H, dpr, bias);
        const QRgb rgb = l.color.rgb();
        // (Its ends a billion pixels off at most, its steps counted as a
        // double first.)
        const auto within = [](double v) { return std::abs(v) < 1e9; };
        if (!within(a.x) || !within(a.y) || !within(e.x) || !within(e.y)) continue;
        const double span = std::ceil(std::max(std::abs(e.x - a.x), std::abs(e.y - a.y)));
        if (span > 100000) continue;
        const int steps = std::max(1, int(span));
        const int thick = std::max(1, int(std::lround(l.width * dpr)));
        for (int i = 0; i <= steps; ++i) {
            const double u = double(i) / steps;
            const int x = int(std::floor(a.x + (e.x - a.x) * u)), y = int(std::floor(a.y + (e.y - a.y) * u));
            const double z = a.z + (e.z - a.z) * u;
            for (int dy = 0; dy < thick; ++dy)
                for (int dx = 0; dx < thick; ++dx) plot(x + dx - thick / 2, y + dy - thick / 2, z, rgb);
        }
    }
    for (const Dot& dot : a_scene.dots) {
        if (clipping && along(dot.p) > clipValue) continue;
        const int r = std::max(1, int(std::lround(dot.radius * dpr)));
        const Projected s = project(dot.p, c, W, H, dpr, bias + 2 * r * pixel);
        if (c.eye > 0 && s.e < near) continue;
        if (!(std::abs(s.x) < 1e9) || !(std::abs(s.y) < 1e9)) continue;   // (as a triangle's)
        const QRgb rgb = dot.color.rgb();
        for (int dy = -r; dy <= r; ++dy)
            for (int dx = -r; dx <= r; ++dx)
                if (dx * dx + dy * dy <= r * r) plot(int(std::floor(s.x)) + dx, int(std::floor(s.y)) + dy, s.z, rgb);
    }
    // The see-through triangles last, farthest first: what is behind them -
    // a part, a line, a dot - seen through them.
    for (int i : seeThrough) triangle(std::size_t(i), true);
}

void View3D::paintEvent(QPaintEvent*)
{
#ifdef QUCS_GPU_VIEW
    // (The GPU's canvas over it draws it.)
    if (a_canvas) return;
#endif
    const qreal dpr = devicePixelRatioF();
    const QSize pixels = (QSizeF(size()) * dpr).toSize();
    if (a_dirty || a_cache.size() != pixels) {
        a_cache = QImage(pixels, QImage::Format_RGB32);
        a_cache.setDevicePixelRatio(dpr);
        render(a_cache, nullptr);
        a_dirty = false;
    }
    QPainter p(this);
    p.drawImage(QPointF(0, 0), a_cache);
    paintOverlay(p, QSizeF(size()));
}

void View3D::paintOverlay(QPainter& p, const QSizeF& size) const
{
    p.setRenderHint(QPainter::Antialiasing);
    const QColor text = palette().color(QPalette::Text);
    if (a_scene.triangles.empty() && a_scene.lines.empty() && !a_emptyText.isEmpty()) {
        p.setPen(palette().color(QPalette::Disabled, QPalette::Text));
        p.drawText(QRectF(QPointF(0, 0), size).adjusted(20, 20, -20, -20), Qt::AlignCenter | Qt::TextWordWrap, a_emptyText);
    }
    // The axes as the camera turns them, at the bottom left.
    const Camera c = camera();
    const QPointF origin(42, size.height() - 42);
    struct Axis {
        Vec3 v;
        QColor color;
        QString name;
    };
    const Axis axes[3] = {{{1, 0, 0}, QColor(214, 48, 49), QStringLiteral("x")},
                          {{0, 1, 0}, QColor(46, 160, 67), QStringLiteral("y")},
                          {{0, 0, 1}, QColor(41, 98, 255), QStringLiteral("z")}};
    for (const Axis& a : axes) {
        const QPointF along(a.v.dot(c.right), -a.v.dot(c.up));
        const QPointF tip = origin + along * 24;
        p.setPen(QPen(a.color, 2));
        p.drawLine(origin, tip);
        // Its letter beyond its tip, clear of the line: along it, or - an
        // axis toward the eye, its line a dot - away from the other two.
        const double length = std::hypot(along.x(), along.y());
        QPointF away = length > 0.2 ? along / length : QPointF(-0.7, 0.7);
        if (length <= 0.2) {
            QPointF others;
            for (const Axis& b : axes)
                if (&b != &a) others += QPointF(b.v.dot(c.right), -b.v.dot(c.up));
            const double n = std::hypot(others.x(), others.y());
            if (n > 0.2) away = -others / n;
        }
        p.setPen(a.color);
        p.drawText(QRectF(tip + away * 9 - QPointF(8, 8), QSizeF(16, 16)), Qt::AlignCenter, a.name);
    }
    // (The Cut's place, beside the axes: clear of the legend's title.)
    if (a_clipAxis >= 0) {
        p.setPen(text);
        p.drawText(QRectF(84, size.height() - 30, std::max(0.0, size.width() - 92), 18), Qt::AlignLeft | Qt::AlignVCenter,
                   tr("Cut at %1 of %2").arg(QStringLiteral("%1 %").arg(qRound(a_clipAt * 100)),
                                             a_clipAxis == 0 ? QStringLiteral("x") : a_clipAxis == 1 ? QStringLiteral("y") : QStringLiteral("z")));
    }
    // The legends: colour bars at the right, each its title over it and its
    // values at its ends - several one under another.
    std::vector<const Legend*> bars;
    if (a_legend.shown && !a_legend.table.empty()) {
        bars.push_back(&a_legend);
        for (const Legend& l : a_legend.more)
            if (l.shown && !l.table.empty()) bars.push_back(&l);
    }
    if (!bars.empty()) {
        const double top = 40, gap = 34;
        const double whole = std::max(60.0 * double(bars.size()), size.height() - 110);
        const double barH = (whole - gap * double(bars.size() - 1)) / double(bars.size());
        for (std::size_t k = 0; k < bars.size(); ++k) {
            const Legend& l = *bars[k];
            const double at = top + double(k) * (barH + gap);
            const QRectF bar(size.width() - 30, at, 14, barH);
            const int n = int(l.table.size());
            for (int i = 0; i < n; ++i) {
                const double y0 = bar.bottom() - barH * (i + 1) / n, y1 = bar.bottom() - barH * i / n;
                p.fillRect(QRectF(bar.left(), y0, bar.width(), y1 - y0 + 0.5), QColor::fromRgb(l.table[std::size_t(i)]));
            }
            p.setPen(text);
            p.drawRect(bar);
            const QRectF labels(8, 0, size.width() - 44, 0);
            p.drawText(QRectF(labels.left(), bar.top() - 2, labels.width(), 16), Qt::AlignRight | Qt::AlignVCenter, l.high);
            p.drawText(QRectF(labels.left(), bar.bottom() - 14, labels.width(), 16), Qt::AlignRight | Qt::AlignVCenter, l.low);
            p.drawText(QRectF(8, at - 22, size.width() - 16, 16), Qt::AlignRight | Qt::AlignVCenter, l.title);
        }
    }
    // The rulers, then what the pen drew, over all of it.
    paintRulers(p);
    paintStrokes(p);
}

QImage View3D::picture(double scale)
{
    const double k = scale > 0 ? scale : 1;
    QImage image((QSizeF(size()) * k).toSize(), QImage::Format_RGB32);
    image.setDevicePixelRatio(k);
    render(image, nullptr);
    // (The axes and the legend too: a picture of what the tab shows.)
    QPainter p(&image);
    paintOverlay(p, QSizeF(size()));
    return image;
}

void View3D::setLegend(Legend legend)
{
    a_legend = std::move(legend);
    redraw();
}

double View3D::cutValue() const
{
    const Box3& b = a_scene.bounds;
    if (a_clipAxis < 0 || b.isEmpty()) return 0;
    const double lo = a_clipAxis == 0 ? b.x0 : a_clipAxis == 1 ? b.y0 : b.z0;
    const double hi = a_clipAxis == 0 ? b.x1 : a_clipAxis == 1 ? b.y1 : b.z1;
    // (A hair beyond the cut kept: a face on it - its cut face, a slice
    // there - kept whole, not each pixel by its rounding.)
    return lo + (hi - lo) * a_clipAt + 1e-9 * (hi - lo);
}

double View3D::clipValue() const
{
    const Box3& b = a_scene.bounds;
    if (a_clipAxis < 0 || b.isEmpty()) return 0;
    const double lo = a_clipAxis == 0 ? b.x0 : a_clipAxis == 1 ? b.y0 : b.z0;
    const double hi = a_clipAxis == 0 ? b.x1 : a_clipAxis == 1 ? b.y1 : b.z1;
    return lo + (hi - lo) * a_clipAt;
}

int View3D::idAt(QPoint at)
{
    const qreal dpr = devicePixelRatioF();
    QImage image((QSizeF(size()) * dpr).toSize(), QImage::Format_RGB32);
    image.setDevicePixelRatio(dpr);
    std::vector<int> ids;
    render(image, &ids);
    const int x = int(at.x() * dpr), y = int(at.y() * dpr);
    if (x < 0 || y < 0 || x >= image.width() || y >= image.height()) return -1;
    return ids[std::size_t(y) * std::size_t(image.width()) + std::size_t(x)];
}

void View3D::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    a_dirty = true;
    a_look.made = false;
#ifdef QUCS_GPU_VIEW
    if (a_canvas) a_canvas->setGeometry(rect());
#endif
}

void View3D::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange) invalidate();
}

void View3D::mousePressEvent(QMouseEvent* event)
{
    // With the pen up, the left button draws or erases, before it turns the
    // model or picks.
    if (a_pen && event->button() == Qt::LeftButton) {
        event->accept();
        if (a_inking || a_erasing) return;
        setFocus(Qt::MouseFocusReason);
        const qucs_s::markup::Pen pen = qucs_s::markup::currentPen();
        if (pen.tool == qucs_s::markup::Tool::Eraser) {
            a_erasing = true;
            a_erased = false;
            a_beforeErase = a_drawing.strokes();
            eraseAt(event->position());
        } else {
            a_stroke = qucs_s::markup::begin(pen, penPart(), QPointF(), a_scale);
            a_live = QPolygonF{event->position()};
            a_inking = true;
            redraw();
        }
        return;
    }
    // With the ruler up, the left button measures from where it is
    // pressed, snapped (another button pressed meanwhile changes nothing).
    if (a_measuring) {
        event->accept();
        return;
    }
    if (a_ruler && event->button() == Qt::LeftButton && !a_scene.bounds.isEmpty()) {
        event->accept();
        setFocus(Qt::MouseFocusReason);
        const Vec3 start = rulerPoint(event->position(), nullptr, event->modifiers());
        a_rulers.append(Ruler{start, start});
        a_measuring = true;
        redraw();
        emit rulersChanged();
        return;
    }
    a_press = a_last = event->position().toPoint();
    a_button = event->button();
    a_dragged = false;
    event->accept();
}

void View3D::mouseMoveEvent(QMouseEvent* event)
{
    // The pen and the eraser follow every move, the least of them too.
    if (a_inking) {
        if (QLineF(a_live.last(), event->position()).length() >= qucs_s::markup::LeastStep) {
            a_live << event->position();
            redraw();
        }
        return;
    }
    if (a_erasing) {
        eraseAt(event->position());
        return;
    }
    if (a_measuring && !a_rulers.isEmpty()) {
        const Vec3 from = a_rulers.last().from;
        a_rulers.last().to = rulerPoint(event->position(), &from, event->modifiers());
        redraw();
        emit rulersChanged();
        return;
    }
    if (a_button == Qt::NoButton) return;
    const QPoint now = event->position().toPoint();
    const QPoint d = now - a_last;
    a_last = now;
    if ((now - a_press).manhattanLength() > 3) a_dragged = true;
    if (!a_dragged) return;
    const bool pan = a_button == Qt::RightButton || a_button == Qt::MiddleButton || (event->modifiers() & Qt::ShiftModifier);
    if (pan) {
        const Camera c = camera();
        a_center = a_center - (c.right * double(d.x()) - c.up * double(d.y())) / a_scale;
        invalidate();
        emit cameraChanged();
    } else {
        // Turned as if the scene were held: dragged right, it turns right.
        setDirection(a_azimuth - 0.4 * d.x(), a_elevation + 0.4 * d.y());
    }
}

void View3D::mouseReleaseEvent(QMouseEvent* event)
{
    if ((a_inking || a_erasing) && event->button() == Qt::LeftButton) {
        if (a_inking) endStroke();
        else endInking();
        return;
    }
    if (a_measuring) {
        if (event->button() == Qt::LeftButton) endMeasuring();
        return;
    }
    const bool click = !a_dragged && event->button() == a_button && a_button == Qt::LeftButton;
    a_button = Qt::NoButton;
    if (click) emit clicked(idAt(event->position().toPoint()), event->position().toPoint(), event->modifiers());
}

void View3D::wheelEvent(QWheelEvent* event)
{
    const double factor = std::pow(1.0015, event->angleDelta().y());
    if (!(factor > 0) || factor == 1) return;
    // The point under the pointer stays there.
    const Camera c = camera();
    const QPointF at = event->position() - QPointF(width() / 2.0, height() / 2.0);
    const Vec3 offset = c.right * at.x() - c.up * at.y();
    const Vec3 point = a_center + offset / a_scale;
    a_scale *= factor;
    a_center = point - offset / a_scale;
    invalidate();
    emit cameraChanged();
    event->accept();
}

// ----------------------------------------------------------------------
// The pen

bool View3D::event(QEvent* event)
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
    return QWidget::event(event);
}

void View3D::keyPressEvent(QKeyEvent* event)
{
    // With the pen up, Ctrl+Z is its own; Escape lets go of the stroke
    // being drawn, then puts the pen down - one thing at a time. The
    // ruler's, as the 2D tab's: the ruler being drawn, the rulers, then the
    // ruler put down.
    if (a_pen && event->matches(QKeySequence::Undo)) {
        if (!a_inking && !a_erasing) undoDrawing();
        return;
    }
    if (event->key() == Qt::Key_Escape && event->modifiers() == Qt::NoModifier
        && (a_inking || a_erasing || a_pen || a_ruler || a_measuring || !a_rulers.isEmpty())) {
        if (a_inking) {
            a_inking = false;
            a_live.clear();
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
    QWidget::keyPressEvent(event);
}

void View3D::setPenActive(bool active)
{
    if (active == a_pen) return;
    // (One at a time: the ruler put down.)
    if (active) setRulerActive(false);
    a_pen = active;
    // Put down mid-stroke: the stroke let go, what an eraser took kept.
    if (!active) endInking();
    // (A turn the left button began goes on no further.)
    if (active) a_button = Qt::NoButton;
    setCursor(active || a_ruler ? Qt::CrossCursor : Qt::ArrowCursor);
    emit penActiveChanged(active);
}

void View3D::endInking()
{
    if (!a_inking && !a_erasing) return;
    if (a_erasing && a_erased) a_drawing.changed(a_beforeErase);
    const bool changed = a_erasing && a_erased;
    a_inking = a_erasing = a_erased = false;
    a_live.clear();
    a_stroke = qucs_s::markup::Stroke();
    a_beforeErase.clear();
    redraw();
    if (changed) emit drawingChanged();
}

QPointF View3D::pixelOf(const Vec3& q) const
{
    const Projected s = project(q, camera(), width(), height(), 1);
    return QPointF(s.x, s.y);
}

const View3D::Ink* View3D::inkOf(int id) const
{
    const auto it = a_ink.constFind(id);
    return it == a_ink.constEnd() ? nullptr : &it.value();
}

void View3D::endStroke()
{
    const QPolygonF pixels = a_live;
    qucs_s::markup::Stroke stroke = a_stroke;
    a_inking = false;
    a_live.clear();
    a_stroke = qucs_s::markup::Stroke();
    if (pixels.isEmpty()) {
        redraw();
        return;
    }
    // What lies under it: the faces and their depth, as the view shows them
    // now (the CPU's, either way).
    const qreal dpr = devicePixelRatioF();
    QImage image((QSizeF(size()) * dpr).toSize(), QImage::Format_RGB32);
    image.setDevicePixelRatio(dpr);
    std::vector<int> ids;
    std::vector<float> depth;
    render(image, &ids, &depth);
    const int W = image.width(), H = image.height();
    const Camera c = camera();
    const double w = width(), h = height(), k = a_scale;
    const int n = int(pixels.size());
    // Each point's depth along the view - orthographic, toward the eye
    // from the centre; in perspective, the distance from the eye -, the
    // face's where one is under it.
    // (Where a face is under it, at the middle of the pixel its depth is
    // of: on the face, not a slope's half a pixel off it.)
    std::vector<double> along(std::size_t(n), std::numeric_limits<double>::quiet_NaN());
    QPolygonF where = pixels;
    Ink ink;
    ink.faces.assign(std::size_t(n), -1);
    for (int i = 0; i < n; ++i) {
        const int x = int(pixels[i].x() * dpr), y = int(pixels[i].y() * dpr);
        if (x < 0 || y < 0 || x >= W || y >= H) continue;
        const std::size_t at = std::size_t(y) * std::size_t(W) + std::size_t(x);
        const float z = depth.empty() ? -std::numeric_limits<float>::infinity() : depth[at];
        if (!std::isfinite(z)) continue;
        along[std::size_t(i)] = c.eye > 0 ? 1.0 / double(z) : double(z);
        ink.faces[std::size_t(i)] = ids[at];
        where[i] = QPointF(x + 0.5, y + 0.5) / dpr;
    }
    // Off the model: between its neighbours' depths along the stroke, the
    // nearest's beyond its last; with none, the centre's.
    int last = -1;
    for (int i = 0; i < n; ++i) {
        if (std::isnan(along[std::size_t(i)])) continue;
        for (int j = last + 1; j < i; ++j)
            along[std::size_t(j)] = last < 0 ? along[std::size_t(i)]
                                             : along[std::size_t(last)] + (along[std::size_t(i)] - along[std::size_t(last)]) * (j - last) / double(i - last);
        last = i;
    }
    for (int j = last + 1; j < n; ++j) along[std::size_t(j)] = last < 0 ? (c.eye > 0 ? c.eye : 0.0) : along[std::size_t(last)];
    // (A point of the widget at \a a along the view, on the model.)
    const auto onModel = [&](QPointF pixel, double a) {
        const double f = c.eye > 0 ? c.eye / a : 1;
        const double x = (pixel.x() - w / 2) / (k * f), y = (h / 2 - pixel.y()) / (k * f), t = c.eye > 0 ? c.eye - a : a;
        return a_center + c.right * x + c.up * y + c.toward * t;
    };
    ink.points.reserve(std::size_t(n));
    for (int i = 0; i < n; ++i) {
        const double a = along[std::size_t(i)];
        ink.points.push_back(onModel(where[i], a));
        ink.sizes.push_back(c.eye > 0 ? a / c.eye : 1.0);
    }
    // The faces that show, and those it goes round: of each, the share of
    // what shows of it that lies inside it closed - and what shows inside
    // it, on a grid.
    QPolygonF ring;
    if (n >= 3)
        for (const QPointF& q : pixels) ring << q * dpr;
    const QRect box = n >= 3 ? ring.boundingRect().toAlignedRect().intersected(QRect(0, 0, W, H)) : QRect();
    std::unordered_map<int, int> in, all;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const int id = ids[std::size_t(y) * std::size_t(W) + std::size_t(x)];
            if (id < 0) continue;
            ++all[id];
            if (box.contains(x, y) && ring.containsPoint(QPointF(x + 0.5, y + 0.5), Qt::OddEvenFill)) ++in[id];
        }
    for (const auto& [id, count] : all) ink.visible.push_back(id);
    std::sort(ink.visible.begin(), ink.visible.end());
    for (const auto& [id, count] : in) ink.inside.emplace_back(id, double(count) / double(all[id]));
    std::sort(ink.inside.begin(), ink.inside.end(), [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    if (!box.isEmpty() && !depth.empty()) {
        constexpr int grid = 24;
        for (int i = 0; i < grid; ++i)
            for (int j = 0; j < grid; ++j) {
                const QPointF q(box.left() + box.width() * (i + 0.5) / grid, box.top() + box.height() * (j + 0.5) / grid);
                const int x = int(q.x()), y = int(q.y());
                if (x < 0 || y < 0 || x >= W || y >= H || !ring.containsPoint(q, Qt::OddEvenFill)) continue;
                const float z = depth[std::size_t(y) * std::size_t(W) + std::size_t(x)];
                if (!std::isfinite(z)) continue;
                ink.within.push_back(onModel(QPointF(x + 0.5, y + 0.5) / dpr, c.eye > 0 ? 1.0 / double(z) : double(z)));
            }
    }
    // Its points as drawn on the screen, in its measures (over the scale,
    // y up): its gesture's.
    stroke.points.clear();
    for (const QPointF& q : pixels) stroke.points << QPointF(q.x() / k, -q.y() / k);
    a_drawing.add(stroke);
    a_ink.insert(a_drawing.strokes().last().id, std::move(ink));
    redraw();
    emit drawingChanged();
}

void View3D::eraseAt(QPointF pixel)
{
    bool erased = false;
    for (bool again = true; again;) {
        again = false;
        const QList<qucs_s::markup::Stroke>& strokes = a_drawing.strokes();
        for (int i = int(strokes.size()) - 1; i >= 0 && !again; --i) {
            const qucs_s::markup::Stroke& s = strokes.at(i);
            const Ink* ink = inkOf(s.id);
            if (s.on != penPart() || !ink || ink->points.empty()) continue;
            const double near = qucs_s::markup::EraserReach + s.width * a_scale / 2;
            QPointF before = pixelOf(ink->points.front());
            bool hit = QLineF(before, pixel).length() <= near;
            for (std::size_t k = 1; k < ink->points.size() && !hit; ++k) {
                const QPointF now = pixelOf(ink->points[k]);
                // (Its distance from the segment.)
                const QPointF d = now - before;
                const double l2 = d.x() * d.x() + d.y() * d.y();
                const double u = l2 > 0 ? std::clamp(((pixel.x() - before.x()) * d.x() + (pixel.y() - before.y()) * d.y()) / l2, 0.0, 1.0) : 0;
                hit = QLineF(before + d * u, pixel).length() <= near;
                before = now;
            }
            if (hit) again = erased = a_drawing.remove(penPart(), s.id);
        }
    }
    if (erased) {
        a_erased = true;
        redraw();
        emit drawingChanged();
    }
}

bool View3D::drawThrough(const QList<QPointF>& pixels, const qucs_s::markup::Pen& pen)
{
    if (pixels.isEmpty()) return false;
    endInking();
    if (pen.tool == qucs_s::markup::Tool::Eraser) {
        a_erasing = true;
        a_erased = false;
        a_beforeErase = a_drawing.strokes();
        for (const QPointF& q : pixels) eraseAt(q);
        const bool erased = a_erased;
        endInking();
        return erased;
    }
    a_stroke = qucs_s::markup::begin(pen, penPart(), QPointF(), a_scale);
    a_live = QPolygonF(pixels.toVector());
    a_inking = true;
    endStroke();
    return true;
}

bool View3D::undoDrawing()
{
    if (!a_drawing.undo()) return false;
    redraw();
    emit drawingChanged();
    return true;
}

bool View3D::clearDrawing()
{
    endInking();
    if (!a_drawing.clear()) return false;
    redraw();
    emit drawingChanged();
    return true;
}

int View3D::setAddressed(const QList<int>& ids, bool addressed)
{
    const int changed = a_drawing.setAddressed(penPart(), ids, addressed);
    if (changed > 0) {
        redraw();
        emit drawingChanged();
    }
    return changed;
}

void View3D::paintStrokes(QPainter& p) const
{
    // Each stroke where its ink shows now - as broad as it was drawn at the
    // zoom it was drawn at, turning and zooming with the model -, then the
    // one being drawn, where the pointer took it.
    QList<qucs_s::markup::Stroke> shown;
    const Camera c = camera();
    const double w = width(), h = height();
    for (const qucs_s::markup::Stroke& s : a_drawing.strokes()) {
        const Ink* ink = inkOf(s.id);
        if (s.on != penPart() || !ink) continue;
        qucs_s::markup::Stroke one = s;
        one.points.clear();
        for (const Vec3& q : ink->points) {
            const Projected at = project(q, c, w, h, 1);
            // (In perspective, a point behind the eye left out.)
            if (c.eye > 0 && at.e < nearest(c)) continue;
            one.points << QPointF(at.x, at.y);
        }
        if (!one.points.isEmpty()) shown << one;
    }
    if (a_inking && !a_live.isEmpty()) {
        qucs_s::markup::Stroke one = a_stroke;
        one.points = a_live;
        shown << one;
    }
    if (shown.isEmpty()) return;
    qucs_s::markup::paint(p, shown, [](QPointF q) { return q; }, a_scale);
}

// ----------------------------------------------------------------------
// The ruler

namespace {

double coordOf(const Vec3& q, int axis)
{
    return axis == 0 ? q.x : axis == 1 ? q.y : q.z;
}

void setCoord(Vec3& q, int axis, double v)
{
    (axis == 0 ? q.x : axis == 1 ? q.y : q.z) = v;
}

QFont rulerFont(QFont font)
{
    font.setPixelSize(11);
    return font;
}

} // namespace

int View3D::planeAxis() const
{
    if (a_perspective) return -1;
    const Vec3 t = camera().toward;
    for (int k = 0; k < 3; ++k)
        if (std::abs(coordOf(t, k)) >= 1 - 1e-9) return k;
    return -1;
}

void View3D::setRulerActive(bool active)
{
    if (active == a_ruler) return;
    // (One at a time: the pen put down.)
    if (active) setPenActive(false);
    a_ruler = active;
    // Put down mid-drag: the ruler kept as far as it was drawn.
    if (!active) endMeasuring();
    // (A turn the left button began goes on no further.)
    if (active) a_button = Qt::NoButton;
    setCursor(active || a_pen ? Qt::CrossCursor : Qt::ArrowCursor);
    emit rulerActiveChanged(active);
}

void View3D::endMeasuring()
{
    if (!a_measuring) return;
    a_measuring = false;
    if (!a_rulers.isEmpty() && !(a_rulers.last().length() > 0)) a_rulers.removeLast();
    redraw();
    emit rulersChanged();
}

void View3D::addRuler(const Ruler& ruler)
{
    // (While one is drawn, before it: the drag's is the last.)
    if (a_measuring && !a_rulers.isEmpty()) a_rulers.insert(a_rulers.size() - 1, ruler);
    else a_rulers.append(ruler);
    redraw();
    emit rulersChanged();
}

bool View3D::clearRulers()
{
    a_measuring = false;
    if (a_rulers.isEmpty()) return false;
    a_rulers.clear();
    redraw();
    emit rulersChanged();
    return true;
}

void View3D::setSnaps(std::vector<Vec3> corners, std::vector<std::vector<Vec3>> edges)
{
    a_snapCorners = std::move(corners);
    a_snapEdges = std::move(edges);
}

void View3D::setUnitName(const QString& unit)
{
    if (unit == a_unitName) return;
    a_unitName = unit;
    redraw();
}

QString View3D::rulerText(const Ruler& ruler) const
{
    const QString length = qucs_s::fem::formatNumber(ruler.length(), 6);
    return a_unitName.isEmpty() ? length : tr("%1 %2").arg(length, a_unitName);
}

QString View3D::rulerSaid() const
{
    if (a_rulers.isEmpty()) return QString();
    const Ruler& r = a_rulers.last();
    const auto n = [](double v) { return qucs_s::fem::formatNumber(v, 6); };
    const auto point = [&n](const Vec3& q) { return QStringLiteral("%1, %2, %3").arg(n(q.x), n(q.y), n(q.z)); };
    const Vec3 d = r.to - r.from;
    return tr("Ruler: %1 (dx %2, dy %3, dz %4)").arg(rulerText(r), n(d.x), n(d.y), n(d.z))
           + tr(" from %1 to %2").arg(point(r.from), point(r.to));
}

void View3D::makeRulerLook()
{
    if (a_look.made) return;
    a_look = RulerLook();
    // The faces' depth, as the view shows them now (the CPU's, either way).
    const qreal dpr = devicePixelRatioF();
    QImage image((QSizeF(size()) * dpr).toSize(), QImage::Format_RGB32);
    image.setDevicePixelRatio(dpr);
    std::vector<int> ids;
    render(image, &ids, &a_look.depth);
    a_look.w = image.width();
    a_look.h = image.height();
    a_look.dpr = dpr;
    // Looking along the Cut's axis from the side it cuts away, its face
    // shows: its outline, where the faces cross it.
    const int axis = planeAxis();
    if (axis >= 0 && axis == a_clipAxis && !a_scene.bounds.isEmpty() && coordOf(camera().toward, axis) > 0) {
        const double at = clipValue();
        for (const Triangle& t : a_scene.triangles) {
            Vec3 cross[3];
            int n = 0;
            for (int k = 0; k < 3; ++k) {
                const Vec3& p = t.p[std::size_t(k)];
                const Vec3& q = t.p[std::size_t((k + 1) % 3)];
                const double vp = coordOf(p, axis) - at, vq = coordOf(q, axis) - at;
                if ((vp < 0) != (vq < 0)) cross[n++] = p + (q - p) * (vp / (vp - vq));
            }
            if (n != 2) continue;
            a_look.outline.push_back({cross[0], cross[1]});
            const bool between = t.id >= 0 && std::size_t(t.id) < a_scene.between.size() && a_scene.between[std::size_t(t.id)];
            if (!between) a_look.sides.push_back({cross[0], cross[1]});
        }
        for (const std::vector<Vec3>& line : a_snapEdges)
            for (std::size_t i = 0; i + 1 < line.size(); ++i) {
                const double vp = coordOf(line[i], axis) - at, vq = coordOf(line[i + 1], axis) - at;
                if ((vp < 0) != (vq < 0)) a_look.corners.push_back(line[i] + (line[i + 1] - line[i]) * (vp / (vp - vq)));
            }
    }
    a_look.made = true;
}

Vec3 View3D::rulerPoint(QPointF pixel, const Vec3* start, Qt::KeyboardModifiers modifiers)
{
    makeRulerLook();
    const Camera c = camera();
    const double w = width(), h = height(), k = a_scale;
    const int axis = planeAxis();
    const Box3& b = a_scene.bounds;
    const double size = b.isEmpty() ? 1.0 : std::max(b.diagonal(), 1e-300);
    // (Within this many pixels a corner or an edge is snapped to.)
    constexpr double reach = 6;
    const bool clipping = a_clipAxis >= 0 && !b.isEmpty();
    const double cut = clipping ? cutValue() : 0;
    const auto kept = [&](const Vec3& q) { return !clipping || coordOf(q, a_clipAxis) <= cut; };
    // Along the view: toward the eye from the centre, orthographic; the
    // distance from the eye, in perspective (as the pen's points are).
    const auto alongOf = [&](const Vec3& q) {
        const double t = (q - a_center).dot(c.toward);
        return c.eye > 0 ? c.eye - t : t;
    };
    const auto onModel = [&](QPointF at, double a) {
        const double f = c.eye > 0 ? c.eye / a : 1;
        const double x = (at.x() - w / 2) / (k * f), y = (h / 2 - at.y()) / (k * f), t = c.eye > 0 ? c.eye - a : a;
        return a_center + c.right * x + c.up * y + c.toward * t;
    };
    const auto pixelAt = [&](const Vec3& q) {
        const Projected s = project(q, c, w, h, 1);
        return QPointF(s.x, s.y);
    };
    // The faces' depth (along the view) at a point of the widget: NaN where
    // none is.
    const auto depthAt = [&](QPointF at) {
        const double fx = std::floor(at.x() * a_look.dpr), fy = std::floor(at.y() * a_look.dpr);
        if (!(fx >= 0 && fy >= 0 && fx < a_look.w && fy < a_look.h) || a_look.depth.empty()) return std::numeric_limits<double>::quiet_NaN();
        const float z = a_look.depth[std::size_t(fy) * std::size_t(a_look.w) + std::size_t(fx)];
        if (!std::isfinite(z)) return std::numeric_limits<double>::quiet_NaN();
        return c.eye > 0 ? 1.0 / double(z) : double(z);
    };
    // Whether \a q shows: a face drawn within two pixels of it is at its
    // depth (nothing in front of it, and something there).
    const auto shows = [&](const Vec3& q) {
        if (!kept(q)) return false;
        const QPointF at = pixelAt(q);
        const double a = alongOf(q);
        const double tol = 3 / k * (c.eye > 0 ? a / c.eye : 1.0) + 1e-9 * size;
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx)
                if (std::abs(depthAt(at + QPointF(dx, dy)) - a) <= tol) return true;
        return false;
    };
    // In the screen's plane whatever is in front of it is snapped to;
    // turned, only what shows.
    const auto snappable = [&](const Vec3& q) { return axis >= 0 ? kept(q) : shows(q); };

    Vec3 q;
    // (Snapped to a corner or an edge.)
    bool snapped = false;
    // The nearest within reach - of two as near (a corner over another, in
    // the screen's plane), the one nearer the eye.
    double best = reach, bestAlong = -std::numeric_limits<double>::infinity();
    const auto nearer = [&](double d, const Vec3& p) {
        if (d > reach) return false;
        const double a = alongOf(p);
        return !snapped || d < best - 1e-6 || (d <= best + 1e-6 && a > bestAlong);
    };
    const auto take = [&](double d, const Vec3& p) {
        best = d;
        bestAlong = alongOf(p);
        q = p;
        snapped = true;
    };
    // (Snapped to the Cut's outline.)
    bool onCut = false;
    // A corner first - the Cut's face's too, over one below it at the same
    // point of the screen (the nearer the eye).
    for (const Vec3& corner : a_snapCorners) {
        const double d = QLineF(pixelAt(corner), pixel).length();
        if (nearer(d, corner) && snappable(corner)) take(d, corner);
    }
    for (const Vec3& corner : a_look.corners) {
        const double d = QLineF(pixelAt(corner), pixel).length();
        if (nearer(d, corner)) {
            take(d, corner);
            onCut = true;
        }
    }
    // Else a point of an edge (the part of it the Cut keeps).
    if (!snapped) {
        const auto segment = [&](Vec3 a, Vec3 e, bool ofCut) {
            if (clipping) {
                const double ca = coordOf(a, a_clipAxis), ce = coordOf(e, a_clipAxis);
                if (ca > cut && ce > cut) return;
                if (ca > cut) a = e + (a - e) * ((cut - ce) / (ca - ce));
                else if (ce > cut) e = a + (e - a) * ((cut - ca) / (ce - ca));
            }
            const Projected pa = project(a, c, w, h, 1), pe = project(e, c, w, h, 1);
            if (c.eye > 0 && (pa.e < nearest(c) || pe.e < nearest(c))) return;
            const QPointF A(pa.x, pa.y), AE = QPointF(pe.x, pe.y) - A;
            const double l2 = QPointF::dotProduct(AE, AE);
            const double u = l2 > 0 ? std::clamp(QPointF::dotProduct(pixel - A, AE) / l2, 0.0, 1.0) : 0.0;
            const double d = QLineF(A + AE * u, pixel).length();
            if (!(d <= reach)) return;
            // (Its point there: in perspective, as the screen weighs it.)
            const double s = c.eye > 0 ? u * pe.w / ((1 - u) * pa.w + u * pe.w) : u;
            const Vec3 p = a + (e - a) * s;
            if (nearer(d, p) && (axis >= 0 || shows(p))) {
                take(d, p);
                onCut = ofCut;
            }
        };
        for (const std::vector<Vec3>& line : a_snapEdges)
            for (std::size_t i = 0; i + 1 < line.size(); ++i) segment(line[i], line[i + 1], false);
        for (const auto& o : a_look.outline) segment(o[0], o[1], true);
        for (const auto& o : a_scene.outlines) segment(o[0], o[1], false);
    }
    // Whether the pointer is on the Cut's face: inside its outline on the
    // screen (a ray to the right crossing it an odd number of times) - the
    // model's sides alone, not a border between two of its parts.
    const auto insideCut = [&] {
        bool inside = false;
        for (const auto& o : a_look.sides) {
            const QPointF a = pixelAt(o[0]), e = pixelAt(o[1]);
            if ((a.y() > pixel.y()) != (e.y() > pixel.y()) && pixel.x() < a.x() + (e.x() - a.x()) * (pixel.y() - a.y()) / (e.y() - a.y()))
                inside = !inside;
        }
        return inside;
    };
    if (axis >= 0) {
        // In the screen's plane: its start's - the Cut's face where it
        // starts on it (snapped to its outline, or inside it), else the
        // face under it, else the corner or edge it is snapped to, else the
        // centre's. (Beside the Cut's face, a face below it is its own
        // depth, as without the Cut.)
        double plane = 0;
        const double d = depthAt(pixel);
        if (start) plane = coordOf(*start, axis);
        else if (!a_look.outline.empty() && (onCut || insideCut())) plane = clipValue();
        else if (!std::isnan(d)) plane = coordOf(onModel(pixel, d), axis);
        else if (snapped) plane = coordOf(q, axis);
        else plane = coordOf(a_center, axis);
        if (!snapped) q = onModel(pixel, 0);
        setCoord(q, axis, plane);
    } else if (!snapped) {
        // Turned: the face under the pointer (at the middle of the pixel its
        // depth is of), else off the model at its start's depth.
        const double d = depthAt(pixel);
        if (!std::isnan(d)) {
            const QPointF middle = (QPointF(std::floor(pixel.x() * a_look.dpr), std::floor(pixel.y() * a_look.dpr)) + QPointF(0.5, 0.5)) / a_look.dpr;
            q = onModel(middle, d);
        } else {
            q = onModel(pixel, start ? alongOf(*start) : (c.eye > 0 ? c.eye : 0.0));
        }
    }
    // With Shift: straight along x, y or z from its start.
    if (start && (modifiers & Qt::ShiftModifier)) {
        const Vec3 d = q - *start;
        if (axis >= 0) {
            // (Across or up only: the plane's axis it runs more along.)
            const int a0 = (axis + 1) % 3, a1 = (axis + 2) % 3;
            const int along = std::abs(coordOf(d, a0)) >= std::abs(coordOf(d, a1)) ? a0 : a1;
            const double run = coordOf(d, along);
            q = *start;
            setCoord(q, along, coordOf(*start, along) + run);
        } else {
            // The axis the drag runs most along on the screen: its run to the
            // corner or edge snapped to, else as far as the drag goes along
            // it (over a face too: a face's point is no farther along it).
            const QPointF from = pixelAt(*start), drag = pixel - from;
            const double step = 1e-3 * size;
            int along = -1;
            double most = -1, run = 0;
            for (int a = 0; a < 3; ++a) {
                Vec3 unit{};
                setCoord(unit, a, 1);
                const QPointF v = (pixelAt(*start + unit * step) - from) / step;
                const double length = std::hypot(v.x(), v.y());
                if (!(length > 1e-9)) continue;
                const double by = std::abs(QPointF::dotProduct(drag, v)) / length;
                if (by > most) {
                    most = by;
                    along = a;
                    run = snapped ? coordOf(d, a) : QPointF::dotProduct(drag, v) / (length * length);
                }
            }
            if (along >= 0) {
                q = *start;
                setCoord(q, along, coordOf(*start, along) + run);
            }
        }
    }
    return q;
}

QList<QRectF> View3D::rulerLabels() const
{
    const QFontMetricsF fm(rulerFont(font()));
    const Camera c = camera();
    QList<QRectF> labels;
    for (const Ruler& r : std::as_const(a_rulers)) {
        const Projected a = project(r.from, c, width(), height(), 1), b = project(r.to, c, width(), height(), 1);
        // (An end behind the eye: not drawn.)
        if (c.eye > 0 && (a.e < nearest(c) || b.e < nearest(c))) {
            labels << QRectF();
            continue;
        }
        const QRectF box = fm.boundingRect(rulerText(r)).adjusted(-3, -1, 3, 1);
        QRectF at((QPointF(a.x, a.y) + QPointF(b.x, b.y)) / 2 + QPointF(6, -6), box.size());
        // Down past any label before it that it would cover.
        for (int moved = 0; moved < 50; ++moved) {
            const auto over = std::find_if(labels.cbegin(), labels.cend(), [&](const QRectF& l) { return !l.isNull() && l.intersects(at); });
            if (over == labels.cend()) break;
            at.moveTop(over->bottom() + 1);
        }
        labels << at;
    }
    return labels;
}

void View3D::paintRulers(QPainter& p) const
{
    if (a_rulers.isEmpty()) return;
    p.save();
    p.setFont(rulerFont(font()));
    const QColor ink = palette().color(QPalette::Text);
    QColor paper = palette().color(QPalette::Base);
    paper.setAlpha(220);
    const Camera c = camera();
    const QList<QRectF> labels = rulerLabels();
    for (qsizetype i = 0; i < a_rulers.size(); ++i) {
        if (labels.at(i).isNull()) continue;
        const Ruler& r = a_rulers.at(i);
        const Projected pa = project(r.from, c, width(), height(), 1), pb = project(r.to, c, width(), height(), 1);
        const QPointF a(pa.x, pa.y), b(pb.x, pb.y);
        p.setPen(QPen(ink, 1.2));
        p.drawLine(a, b);
        // A tick across each end.
        const QLineF line(a, b);
        const QPointF normal = line.length() > 0 ? QPointF(-(b.y() - a.y()), b.x() - a.x()) / line.length() * 5 : QPointF(0, 5);
        p.drawLine(a - normal, a + normal);
        p.drawLine(b - normal, b + normal);
        p.fillRect(labels.at(i), paper);
        p.drawText(labels.at(i), Qt::AlignCenter, rulerText(r));
    }
    // The last one said at the top left, cut at its end where the view is
    // narrower.
    const QString said = rulerSaid();
    if (!said.isEmpty()) {
        const QFontMetricsF fm(p.font());
        const double room = std::max(0.0, width() - 16.0);
        const QString shown = fm.elidedText(said, Qt::ElideRight, std::max(0.0, room - 8));
        const QRectF box(8, 6, std::min(room, fm.horizontalAdvance(shown) + 8), fm.height() + 4);
        p.fillRect(box, paper);
        p.setPen(ink);
        p.drawText(box.adjusted(4, 0, -4, 0), Qt::AlignLeft | Qt::AlignVCenter, shown);
    }
    p.restore();
}
