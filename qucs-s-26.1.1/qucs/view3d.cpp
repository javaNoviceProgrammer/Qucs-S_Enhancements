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

#include "gpurendering.h"
#include "popupmenu.h"
#include "settings.h"
#ifdef QUCS_GPU_VIEW
#include "view3dgpu.h"
#endif

#include <QContextMenuEvent>
#include <QEvent>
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
    redraw();
}

void View3D::render(QImage& image, std::vector<int>* ids) const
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
    a_press = a_last = event->position().toPoint();
    a_button = event->button();
    a_dragged = false;
    event->accept();
}

void View3D::mouseMoveEvent(QMouseEvent* event)
{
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
