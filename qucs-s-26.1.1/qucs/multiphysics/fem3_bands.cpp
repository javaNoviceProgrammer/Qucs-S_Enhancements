/*
 * fem3_bands.cpp - a 3D mesh by band of layers: its interfaces joined
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_bands.h"

#include "fem_edge.h"
#include "fem_fe.h"

#include <Eigen/Dense>

#include <QCoreApplication>
#include <QRectF>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <unordered_set>

namespace qucs_s::fem {

namespace {

double cross2(QPointF a, QPointF b)
{
    return a.x() * b.y() - a.y() * b.x();
}

/// Twice a triangle's signed area.
double twiceArea(const Corners& c)
{
    return cross2(c[1] - c[0], c[2] - c[0]);
}

/// \a p's (ξ, η) in triangle \a c: p = c0 + ξ (c1 - c0) + η (c2 - c0).
void barycentric(const Corners& c, QPointF p, double* xi, double* eta)
{
    const double d = twiceArea(c);
    *xi = cross2(p - c[0], c[2] - c[0]) / d;
    *eta = cross2(c[1] - c[0], p - c[0]) / d;
}

double polygonArea(const std::vector<QPointF>& p)
{
    double a = 0;
    for (std::size_t i = 0; i < p.size(); ++i) a += cross2(p[i], p[(i + 1) % p.size()]);
    return a / 2;
}

/// Gauss-Legendre's 4 points on [0, 1] and their weights (exact to degree 7).
const std::array<std::array<double, 2>, 4>& gauss4()
{
    static const std::array<std::array<double, 2>, 4> g = [] {
        const double a = std::sqrt(3.0 / 7 - 2.0 / 7 * std::sqrt(6.0 / 5)), b = std::sqrt(3.0 / 7 + 2.0 / 7 * std::sqrt(6.0 / 5));
        const double wa = (18 + std::sqrt(30.0)) / 36, wb = (18 - std::sqrt(30.0)) / 36;
        return std::array<std::array<double, 2>, 4>{{{0.5 - b / 2, wb / 2}, {0.5 - a / 2, wa / 2}, {0.5 + a / 2, wa / 2}, {0.5 + b / 2, wb / 2}}};
    }();
    return g;
}

/// A combination of degrees of freedom: dof -> weight.
using Combination = std::map<int, double>;

void addTo(Combination& to, const Combination& from, double scale)
{
    for (const auto& [d, w] : from) to[d] += scale * w;
}

/// The layer of band \a band beside its height \a height (its bottom's or
/// top's).
int layerBeside(const Mesh3& m, int band, int height)
{
    return height == m.bands[std::size_t(band)].first ? height : height - 1;
}

/// The plan triangles of band \a band with a prism in layer \a layer.
std::vector<int> trianglesIn(const Mesh3& m, int band, int layer)
{
    std::vector<int> out;
    for (std::size_t e = 0; e < m.prisms.size(); ++e)
        if (m.prismBand[e] == band && m.prismLayer[e] == layer) out.push_back(m.prismTriangle[e]);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Corners cornersOf(const AffineMap& am)
{
    return {am.p0, am.p1, am.p2};
}

double sizeOf(const Corners& c)
{
    return std::sqrt(std::abs(twiceArea(c)) / 2);
}

/// A reference triangle's corners.
constexpr double kRef[3][2] = {{0, 0}, {1, 0}, {0, 1}};

/// An edge space's moments on a triangle, in order: each edge l (corner l
/// to l + 1) against 1 (and order 2, 2s - 1), then (order 2) the triangle's
/// two components. A field's at (ξ, η) given by \a at (the triangle's own
/// functions or another's).
template <typename Value, typename At>
std::vector<Value> edgeMoments(int order, const Corners& c, double det, At at, Value zero)
{
    std::vector<Value> out;
    for (int l = 0; l < 3; ++l) {
        const QPointF d = c[std::size_t((l + 1) % 3)] - c[std::size_t(l)];
        Value m0 = zero, m1 = zero;
        for (const auto& [s, w] : gauss4()) {
            const double xi = kRef[l][0] + s * (kRef[(l + 1) % 3][0] - kRef[l][0]);
            const double eta = kRef[l][1] + s * (kRef[(l + 1) % 3][1] - kRef[l][1]);
            const auto [vx, vy] = at(xi, eta);
            m0 += w * (vx * d.x() + vy * d.y());
            m1 += w * (2 * s - 1) * (vx * d.x() + vy * d.y());
        }
        out.push_back(m0);
        if (order == 2) out.push_back(m1);
    }
    if (order == 2) {
        Value fx = zero, fy = zero;
        for (const auto& q : triangleRule(4).points) {
            const auto [vx, vy] = at(q[0], q[1]);
            fx += q[2] * std::abs(det) * vx;
            fy += q[2] * std::abs(det) * vy;
        }
        out.push_back(fx);
        out.push_back(fy);
    }
    return out;
}

/// Triangle \a t's moment matrix: [moment i][local function k] of its
/// own edge functions - its coefficients from moments by its inverse.
Eigen::MatrixXd momentMatrix(const EdgeSpace& edges, int t, const AffineMap& am)
{
    const int n = edges.perElement();
    Eigen::MatrixXd M(n, n);
    for (int k = 0; k < n; ++k) {
        const std::vector<double> col = edgeMoments<double>(
            edges.order(), cornersOf(am), am.det,
            [&](double xi, double eta) {
                EdgeSpace::Basis b;
                edges.basis(t, am, xi, eta, b);
                return std::pair<double, double>(b.vx[k], b.vy[k]);
            },
            0.0);
        for (int i = 0; i < n; ++i) M(i, k) = col[std::size_t(i)];
    }
    return M;
}

/// A point's (ξ, η) in a (perhaps curved) plan triangle of a nodal space:
/// the straight one's, then Newton's steps on the map.
void locateIn(const Space& space, int t, const Corners& c, QPointF p, double* xi, double* eta)
{
    barycentric(c, p, xi, eta);
    for (int it = 0; it < 4; ++it) {
        const Space::Map m = space.map(t, *xi, *eta);
        const QPointF r = p - m.x;
        if (std::hypot(r.x(), r.y()) < 1e-14 * sizeOf(c)) break;
        *xi += m.invT[0][0] * r.x() + m.invT[1][0] * r.y();
        *eta += m.invT[0][1] * r.x() + m.invT[1][1] * r.y();
    }
}

/// The two sides of an interface: its height, the constrained (finer) band
/// and the other.
struct Interface {
    int height = 0, fine = 0, coarse = 0;
};

std::vector<Interface> interfacesOf(const Mesh3& m)
{
    std::vector<Interface> out;
    for (std::size_t i = 0; i + 1 < m.bands.size(); ++i) {
        Interface f;
        f.height = m.bands[i].last;
        f.fine = i < m.interfaceFiner.size() ? m.interfaceFiner[i] : int(i);
        f.coarse = f.fine == int(i) ? int(i) + 1 : int(i);
        out.push_back(f);
    }
    return out;
}

void prune(std::vector<std::pair<int, double>>& row)
{
    double largest = 0;
    for (const auto& [d, w] : row) largest = std::max(largest, std::abs(w));
    row.erase(std::remove_if(row.begin(), row.end(), [largest](const std::pair<int, double>& x) { return std::abs(x.second) <= 1e-13 * largest; }),
              row.end());
}

Constraints3 finish(std::map<int, Combination>& rows)
{
    Constraints3 out;
    for (auto& [d, c] : rows) {
        out.dofs.push_back(d);
        std::vector<std::pair<int, double>> row(c.begin(), c.end());
        prune(row);
        out.rows.push_back(std::move(row));
    }
    return out;
}

} // namespace

// ------------------------------------------------------------- the plans

PlanLocator::PlanLocator(const Mesh& plan, double scale)
{
    // (Its box by its corners' least and greatest: a QRectF of one point is
    // null, and united() leaves a null one out.)
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (const std::array<int, 3>& tri : plan.triangles) {
        Corners c;
        for (int k = 0; k < 3; ++k) c[std::size_t(k)] = plan.nodes[std::size_t(tri[std::size_t(k)])] * scale;
        a_corners.push_back(c);
        for (const QPointF& q : c) {
            x0 = std::min(x0, q.x());
            y0 = std::min(y0, q.y());
            x1 = std::max(x1, q.x());
            y1 = std::max(y1, q.y());
        }
    }
    a_box = a_corners.empty() ? QRectF(0, 0, 1, 1) : QRectF(QPointF(x0, y0), QPointF(x1, y1));
    const int n = std::clamp(int(std::sqrt(double(a_corners.size()))), 1, 1024);
    a_nx = a_ny = n;
    a_cw = std::max(a_box.width() / n, 1e-300);
    a_ch = std::max(a_box.height() / n, 1e-300);
    a_cells.resize(std::size_t(n) * std::size_t(n));
    for (int t = 0; t < int(a_corners.size()); ++t) {
        const Corners& c = a_corners[std::size_t(t)];
        const double x0 = std::min({c[0].x(), c[1].x(), c[2].x()}), x1 = std::max({c[0].x(), c[1].x(), c[2].x()});
        const double y0 = std::min({c[0].y(), c[1].y(), c[2].y()}), y1 = std::max({c[0].y(), c[1].y(), c[2].y()});
        const int i0 = std::clamp(int((x0 - a_box.left()) / a_cw), 0, a_nx - 1), i1 = std::clamp(int((x1 - a_box.left()) / a_cw), 0, a_nx - 1);
        const int j0 = std::clamp(int((y0 - a_box.top()) / a_ch), 0, a_ny - 1), j1 = std::clamp(int((y1 - a_box.top()) / a_ch), 0, a_ny - 1);
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) a_cells[std::size_t(j) * std::size_t(a_nx) + std::size_t(i)].push_back(t);
    }
}

std::vector<int> PlanLocator::near(QPointF a, QPointF b) const
{
    const double x0 = std::min(a.x(), b.x()), x1 = std::max(a.x(), b.x()), y0 = std::min(a.y(), b.y()), y1 = std::max(a.y(), b.y());
    const int i0 = std::clamp(int((x0 - a_box.left()) / a_cw) - 1, 0, a_nx - 1), i1 = std::clamp(int((x1 - a_box.left()) / a_cw) + 1, 0, a_nx - 1);
    const int j0 = std::clamp(int((y0 - a_box.top()) / a_ch) - 1, 0, a_ny - 1), j1 = std::clamp(int((y1 - a_box.top()) / a_ch) + 1, 0, a_ny - 1);
    std::vector<int> out;
    for (int j = j0; j <= j1; ++j)
        for (int i = i0; i <= i1; ++i)
            for (int t : a_cells[std::size_t(j) * std::size_t(a_nx) + std::size_t(i)]) out.push_back(t);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

int PlanLocator::locate(QPointF p, double* xi, double* eta) const
{
    int best = -1;
    double bestMargin = -1e300;
    for (int t : near(p, p)) {
        double a = 0, b = 0;
        barycentric(a_corners[std::size_t(t)], p, &a, &b);
        const double margin = std::min({a, b, 1 - a - b});
        if (margin > bestMargin) {
            bestMargin = margin;
            best = t;
            *xi = a;
            *eta = b;
        }
    }
    return bestMargin >= -1e-7 ? best : -1;
}

int PlanLocator::nearest(QPointF p, const std::vector<char>& among, double* xi, double* eta) const
{
    const auto toSide = [p](QPointF a, QPointF b) {
        const QPointF d = b - a, r = p - a;
        const double l2 = d.x() * d.x() + d.y() * d.y();
        const double s = l2 > 0 ? std::clamp((r.x() * d.x() + r.y() * d.y()) / l2, 0.0, 1.0) : 0.0;
        return std::hypot(r.x() - s * d.x(), r.y() - s * d.y());
    };
    // (Boxes about it, each twice the last, until one holds all that could
    // be nearer than the nearest found.)
    const double all = 2 * (a_box.width() + a_box.height());
    for (double reach = std::max(a_cw, a_ch);; reach *= 2) {
        int best = -1;
        double bestOff = 1e300;
        for (int t : near(p - QPointF(reach, reach), p + QPointF(reach, reach))) {
            if (!among[std::size_t(t)]) continue;
            const Corners& c = a_corners[std::size_t(t)];
            double a = 0, b = 0, off = 0, longest = 0;
            barycentric(c, p, &a, &b);
            for (int k = 0; k < 3; ++k) {
                const QPointF q = c[std::size_t(k)], r = c[std::size_t((k + 1) % 3)];
                const double side = toSide(q, r);
                off = k == 0 ? side : std::min(off, side);
                longest = std::max(longest, std::hypot(r.x() - q.x(), r.y() - q.y()));
            }
            if (std::min({a, b, 1 - a - b}) >= 0) off = 0;
            if (off < bestOff && off <= 0.5 * longest) {
                bestOff = off;
                best = t;
                *xi = a;
                *eta = b;
            }
        }
        if (best >= 0 && bestOff <= reach) return best;
        if (reach > all) return best;
    }
}

std::vector<QPointF> clipTriangle(const Corners& c, const Corners& p, double tol)
{
    std::vector<QPointF> poly(p.begin(), p.end());
    if (twiceArea(p) < 0) std::reverse(poly.begin(), poly.end());
    const bool ccw = twiceArea(c) > 0;
    for (int i = 0; i < 3 && !poly.empty(); ++i) {
        const QPointF a = c[std::size_t(ccw ? i : 2 - i)], b = c[std::size_t(ccw ? (i + 1) % 3 : (4 - i) % 3)];
        const QPointF e = b - a;
        const double len = std::hypot(e.x(), e.y());
        // (Inside: on the side's left - not widened: two triangles beside a
        // side would both take a strip of it.)
        auto side = [&](QPointF q) { return cross2(e, q - a) / std::max(len, 1e-300); };
        std::vector<QPointF> out;
        for (std::size_t k = 0; k < poly.size(); ++k) {
            const QPointF q = poly[k], r = poly[(k + 1) % poly.size()];
            const double sq = side(q), sr = side(r);
            if (sq >= 0) out.push_back(q);
            if ((sq >= 0) != (sr >= 0)) out.push_back(q + (r - q) * (sq / (sq - sr)));
        }
        poly = std::move(out);
    }
    if (poly.size() < 3 || polygonArea(poly) <= tol * tol * 1e-6) return {};
    return poly;
}

double overlayArea(const PlanLocator& at, const Corners& p)
{
    const QPointF lo(std::min({p[0].x(), p[1].x(), p[2].x()}), std::min({p[0].y(), p[1].y(), p[2].y()}));
    const QPointF hi(std::max({p[0].x(), p[1].x(), p[2].x()}), std::max({p[0].y(), p[1].y(), p[2].y()}));
    const double tol = 1e-9 * sizeOf(p);
    double area = 0;
    for (int t : at.near(lo, hi)) area += polygonArea(clipTriangle(at.corners(t), p, tol));
    return area;
}

// ------------------------------------------------------- the constraints

namespace {

/// The segment from \a a to \a b in the located triangles' pieces: cut where
/// it crosses their sides, each piece the triangle \a find gives for its
/// middle (-1: left out) - one, also where it runs along a side two triangles
/// share (a tangential trace the same from either).
struct Piece {
    double s0, s1;
    int t;
};
template <typename Find>
std::vector<Piece> piecesOf(const PlanLocator& at, QPointF a, QPointF b, Find find)
{
    std::vector<double> cuts{0.0, 1.0};
    const QPointF d = b - a;
    for (int t : at.near(a, b)) {
        const Corners& c = at.corners(t);
        for (int k = 0; k < 3; ++k) {
            const QPointF p = c[std::size_t(k)], e = c[std::size_t((k + 1) % 3)] - p;
            const double den = cross2(d, e);
            if (std::abs(den) <= 1e-14 * std::hypot(d.x(), d.y()) * std::hypot(e.x(), e.y())) continue;
            const double s = cross2(p - a, e) / den, u = cross2(p - a, d) / den;
            if (s > 0 && s < 1 && u >= -1e-12 && u <= 1 + 1e-12) cuts.push_back(s);
        }
    }
    std::sort(cuts.begin(), cuts.end());
    std::vector<Piece> out;
    for (std::size_t i = 0; i + 1 < cuts.size(); ++i) {
        if (cuts[i + 1] - cuts[i] <= 1e-12) continue;
        const int t = find(a + d * (0.5 * (cuts[i] + cuts[i + 1])));
        if (t >= 0) out.push_back({cuts[i], cuts[i + 1], t});
    }
    return out;
}

/// An edge space's interface pieces: band \a band's plan as located, its
/// edge functions' degrees of freedom at the interface's level.
struct EdgeSide {
    const EdgeSpace3& space;
    int band, level;
    PlanLocator at;
    EdgeSide(const EdgeSpace3& s, int b, int height)
        : space(s), band(b), level(s.levelOfHeight(height)), at(*s.mesh().bands[std::size_t(b)].plan, s.mesh().unitScale)
    {
    }
    AffineMap mapOf(int t) const { return affineMap(space.planNodes(band), t); }
};

/// The coarse side's tangential trace's moments along the segment from \a a
/// to \a b (against 1 and 2s - 1, \a d its direction a -> b in metres), each
/// a combination of its degrees of freedom.
void segmentMoments(const EdgeSide& coarse, QPointF a, QPointF b, Combination& m0, Combination& m1)
{
    const QPointF d = b - a;
    const EdgeSpace& edges = coarse.space.planEdges(coarse.band);
    const auto holding = [&coarse](QPointF p) {
        double xi = 0, eta = 0;
        return coarse.at.locate(p, &xi, &eta);
    };
    for (const Piece& piece : piecesOf(coarse.at, a, b, holding)) {
        const int t = piece.t;
        const double s0 = piece.s0, s1 = piece.s1;
        const AffineMap am = coarse.mapOf(t);
        const int* ed = edges.dofs(t);
        for (const auto& [g, w] : gauss4()) {
            const double s = s0 + g * (s1 - s0), ww = w * (s1 - s0);
            double xi = 0, eta = 0;
            barycentric(cornersOf(am), a + d * s, &xi, &eta);
            EdgeSpace::Basis eb;
            edges.basis(t, am, xi, eta, eb);
            for (int k = 0; k < eb.count; ++k) {
                const int dof = coarse.space.acrossDof(coarse.band, ed[k], coarse.level);
                if (dof < 0) continue;
                const double v = eb.vx[k] * d.x() + eb.vy[k] * d.y();
                m0[dof] += ww * v;
                m1[dof] += ww * (2 * s - 1) * v;
            }
        }
    }
}

/// The coarse side's trace's integral over triangle \a p (its x and y
/// components), over the overlay.
void triangleMoments(const EdgeSide& coarse, const Corners& p, Combination& fx, Combination& fy)
{
    const QPointF lo(std::min({p[0].x(), p[1].x(), p[2].x()}), std::min({p[0].y(), p[1].y(), p[2].y()}));
    const QPointF hi(std::max({p[0].x(), p[1].x(), p[2].x()}), std::max({p[0].y(), p[1].y(), p[2].y()}));
    const double tol = 1e-9 * sizeOf(p);
    const EdgeSpace& edges = coarse.space.planEdges(coarse.band);
    for (int t : coarse.at.near(lo, hi)) {
        const std::vector<QPointF> poly = clipTriangle(coarse.at.corners(t), p, tol);
        if (poly.empty()) continue;
        const AffineMap am = coarse.mapOf(t);
        const int* ed = edges.dofs(t);
        for (std::size_t i = 1; i + 1 < poly.size(); ++i) {
            const QPointF q0 = poly[0], q1 = poly[i], q2 = poly[i + 1];
            const double jac = std::abs(cross2(q1 - q0, q2 - q0));
            for (const auto& q : triangleRule(4).points) {
                const QPointF x = q0 + (q1 - q0) * q[0] + (q2 - q0) * q[1];
                double xi = 0, eta = 0;
                barycentric(cornersOf(am), x, &xi, &eta);
                EdgeSpace::Basis eb;
                edges.basis(t, am, xi, eta, eb);
                for (int k = 0; k < eb.count; ++k) {
                    const int dof = coarse.space.acrossDof(coarse.band, ed[k], coarse.level);
                    if (dof < 0) continue;
                    fx[dof] += q[2] * jac * eb.vx[k];
                    fy[dof] += q[2] * jac * eb.vy[k];
                }
            }
        }
    }
}

/// A nodal space's interface side.
struct NodeSide {
    const Space3& space;
    int band, height, level;
    PlanLocator at;
    std::vector<char> beside;   // by plan triangle: whether it has a prism beside the interface
    NodeSide(const Space3& s, int b, int h)
        : space(s), band(b), height(h), level(s.order() == 2 ? 2 * h : h), at(*s.mesh().bands[std::size_t(b)].plan, s.mesh().unitScale),
          beside(std::size_t(at.triangles()), 0)
    {
        for (int t : trianglesIn(s.mesh(), b, layerBeside(s.mesh(), b, h))) beside[std::size_t(t)] = 1;
    }
    /// The triangle whose trace is read at \a p: the one holding it, or (on
    /// an arc at the outline, outside them all or in one of no prism there)
    /// the nearest.
    int find(QPointF p) const
    {
        double xi = 0, eta = 0;
        const int t = at.locate(p, &xi, &eta);
        return t >= 0 && beside[std::size_t(t)] ? t : at.nearest(p, beside, &xi, &eta);
    }
};

/// The coarse side's trace at \a p, a combination of its degrees of freedom.
Combination traceAt(const NodeSide& coarse, QPointF p)
{
    Combination out;
    double xi = 0, eta = 0;
    const int t = coarse.find(p);
    if (t < 0) return out;   // (constraintsWhole() refuses it)
    const Space& plan = coarse.space.plan(coarse.band);
    locateIn(plan, t, coarse.at.corners(t), p, &xi, &eta);
    Shape sh;
    shapeAt(coarse.space.order(), xi, eta, sh);
    const int* d2 = plan.dofs(t);
    for (int k = 0; k < sh.count; ++k) {
        const int dof = coarse.space.dofAt(coarse.band, d2[k], coarse.level);
        if (dof >= 0) out[dof] += sh.n[k];
    }
    return out;
}

/// Its mean along the segment from \a a to \a b - all of it: where a round
/// outline crosses another or a wall, a piece of the segment reaches past
/// this side's triangles, or into one of no prism there (left out, the
/// piece's weight was lost, and the row's sum off from 1).
Combination traceMean(const NodeSide& coarse, QPointF a, QPointF b)
{
    Combination out;
    const QPointF d = b - a;
    const Space& plan = coarse.space.plan(coarse.band);
    for (const Piece& piece : piecesOf(coarse.at, a, b, [&coarse](QPointF p) { return coarse.find(p); })) {
        const int t = piece.t;
        const double s0 = piece.s0, s1 = piece.s1;
        const int* d2 = plan.dofs(t);
        for (const auto& [g, w] : gauss4()) {
            const double s = s0 + g * (s1 - s0);
            double xi = 0, eta = 0;
            locateIn(plan, t, coarse.at.corners(t), a + d * s, &xi, &eta);
            Shape sh;
            shapeAt(coarse.space.order(), xi, eta, sh);
            for (int k = 0; k < sh.count; ++k) {
                const int dof = coarse.space.dofAt(coarse.band, d2[k], coarse.level);
                if (dof >= 0) out[dof] += w * (s1 - s0) * sh.n[k];
            }
        }
    }
    return out;
}

/// The degrees of freedom of band \a band's prisms beside height \a height.
std::unordered_set<int> usedBeside(const Space3& space, int band, int height)
{
    std::unordered_set<int> out;
    const Mesh3& m = space.mesh();
    const int layer = layerBeside(m, band, height);
    for (int e = 0; e < space.elements(); ++e)
        if (m.prismBand[std::size_t(e)] == band && m.prismLayer[std::size_t(e)] == layer)
            for (int k = 0; k < space.perElement(); ++k) out.insert(space.dofs(e)[k]);
    return out;
}

} // namespace

Constraints3 edgeConstraints(const EdgeSpace3& space)
{
    const Mesh3& m = space.mesh();
    std::map<int, Combination> rows;
    if (!m.byBand()) return {};
    for (const Interface& f : interfacesOf(m)) {
        const EdgeSide fine(space, f.fine, f.height), coarse(space, f.coarse, f.height);
        const EdgeSpace& edges = space.planEdges(f.fine);
        const int n = edges.perElement(), order = space.order();
        for (int t : trianglesIn(m, f.fine, layerBeside(m, f.fine, f.height))) {
            const int* ed = edges.dofs(t);
            bool wanted = false;
            for (int k = 0; k < n; ++k) {
                const int dof = space.acrossDof(f.fine, ed[k], fine.level);
                wanted = wanted || (dof >= 0 && !rows.count(dof));
            }
            if (!wanted) continue;
            const AffineMap am = fine.mapOf(t);
            const Corners c = cornersOf(am);
            // The coarse trace's moments on this triangle, in its moment
            // matrix's order.
            std::vector<Combination> mu;
            for (int l = 0; l < 3; ++l) {
                Combination m0, m1;
                segmentMoments(coarse, c[std::size_t(l)], c[std::size_t((l + 1) % 3)], m0, m1);
                mu.push_back(m0);
                if (order == 2) mu.push_back(m1);
            }
            if (order == 2) {
                Combination fx, fy;
                triangleMoments(coarse, c, fx, fy);
                mu.push_back(fx);
                mu.push_back(fy);
            }
            const Eigen::MatrixXd inv = momentMatrix(edges, t, am).inverse();
            for (int k = 0; k < n; ++k) {
                const int dof = space.acrossDof(f.fine, ed[k], fine.level);
                if (dof < 0 || rows.count(dof)) continue;
                Combination row;
                for (int i = 0; i < n; ++i) addTo(row, mu[std::size_t(i)], inv(k, i));
                rows[dof] = row;
            }
        }
    }
    return finish(rows);
}

namespace {

/// The interpolated rows of one interface (nodalConstraints()).
std::map<int, Combination> interpolatedRows(const Space3& space, const Interface& f, const NodeSide& fine, const NodeSide& coarse)
{
    const Mesh3& m = space.mesh();
    std::map<int, Combination> rows;
    const std::unordered_set<int> shared = usedBeside(space, f.coarse, f.height);
    const Space& plan = space.plan(f.fine);
    for (int t : trianglesIn(m, f.fine, layerBeside(m, f.fine, f.height))) {
        const int* d2 = plan.dofs(t);
        const int corners = 3, per = space.order() == 2 ? 6 : 3;
        for (int a = 0; a < per; ++a) {
            const int dof = space.dofAt(f.fine, d2[a], fine.level);
            if (dof < 0 || rows.count(dof) || shared.count(dof)) continue;
            const QPointF p = plan.point(d2[a]);
            if (a < corners) {
                rows[dof] = traceAt(coarse, p);
                continue;
            }
            // An edge's middle: from the trace's mean along it (a
            // straight edge's), its value there on a curved one.
            const QPointF pa = plan.point(d2[a - 3]), pb = plan.point(d2[(a - 3 + 1) % 3]);
            const QPointF mid = (pa + pb) * 0.5;
            if (std::hypot(p.x() - mid.x(), p.y() - mid.y()) > 1e-9 * std::hypot(pb.x() - pa.x(), pb.y() - pa.y())) {
                rows[dof] = traceAt(coarse, p);
                continue;
            }
            Combination row;
            addTo(row, traceMean(coarse, pa, pb), 6.0 / 4);
            addTo(row, traceAt(coarse, pa), -1.0 / 4);
            addTo(row, traceAt(coarse, pb), -1.0 / 4);
            rows[dof] = row;
        }
    }
    return rows;
}

/// A region of an interface's finer side: its triangles joined through
/// their edges, of one domain.
struct Region {
    std::vector<int> triangles;
    int domain = -1;
};

/// The finer side's regions beside the interface.
std::vector<Region> regionsOf(const Mesh3& m, const Mesh& plan, int band, int layer)
{
    std::map<int, int> domainOf;   // by plan triangle
    for (std::size_t e = 0; e < m.prisms.size(); ++e)
        if (m.prismBand[e] == band && m.prismLayer[e] == layer) domainOf[m.prismTriangle[e]] = m.domain[e];
    std::map<std::pair<int, int>, std::vector<int>> beside;
    const auto edge = [&plan](int t, int k) {
        const std::array<int, 3>& v = plan.triangles[std::size_t(t)];
        return std::minmax(v[std::size_t(k)], v[std::size_t((k + 1) % 3)]);
    };
    for (const auto& [t, d] : domainOf)
        for (int k = 0; k < 3; ++k) beside[edge(t, k)].push_back(t);
    std::vector<Region> out;
    std::set<int> taken;
    for (const auto& [first, domain] : domainOf) {
        if (!taken.insert(first).second) continue;
        Region r;
        r.domain = domain;
        r.triangles.push_back(first);
        for (std::size_t i = 0; i < r.triangles.size(); ++i)
            for (int k = 0; k < 3; ++k)
                for (int o : beside[edge(r.triangles[i], k)])
                    if (domainOf[o] == domain && taken.insert(o).second) r.triangles.push_back(o);
        out.push_back(std::move(r));
    }
    return out;
}

/// The weights that give a held vertex's share at \a p to the free ones
/// \a at (points and measures): their sum 1, and with \a linear their
/// centre \a p too; empty where they cannot, or only by large ones.
std::vector<double> sharesOf(QPointF p, const std::vector<std::pair<QPointF, double>>& at, bool linear)
{
    const int n = int(at.size()), c = linear ? 3 : 1;
    if (n < c) return {};
    double size = 0;
    for (const auto& [x, w] : at) size = std::max(size, std::hypot(x.x() - p.x(), x.y() - p.y()));
    Eigen::MatrixXd A(c, n);
    Eigen::VectorXd W(n), r = Eigen::VectorXd::Zero(c);
    r(0) = 1;
    for (int i = 0; i < n; ++i) {
        const auto& [x, w] = at[std::size_t(i)];
        A(0, i) = 1;
        if (linear) {
            A(1, i) = (x.x() - p.x()) / size;
            A(2, i) = (x.y() - p.y()) / size;
        }
        W(i) = w;
    }
    const Eigen::MatrixXd AW = A * W.asDiagonal();
    const Eigen::FullPivLU<Eigen::MatrixXd> lu(AW * A.transpose());
    if (lu.rcond() < 1e-8) return {};
    const Eigen::VectorXd w = AW.transpose() * lu.solve(r);
    if (w.lpNorm<1>() > 8) return {};
    return std::vector<double>(w.data(), w.data() + n);
}

/// One region's rows changed so that each coarse function's integral over
/// it is its fine one's (fluxConstraints()).
void keepIntegrals(const Space3& space, const Interface& f, const NodeSide& fine, const NodeSide& coarse, const Region& region,
                   const std::vector<int>& coarseDomain, std::map<int, Combination>& rows)
{
    const Mesh3& m = space.mesh();
    const Space& plan = space.plan(f.fine);
    const Space& other = space.plan(f.coarse);
    const bool quadratic = space.order() == 2;
    const Mesh& pm = *m.bands[std::size_t(f.fine)].plan;
    // Its rim's vertices: on an edge of one of its triangles alone.
    std::map<std::pair<int, int>, int> uses;
    for (int t : region.triangles) {
        const std::array<int, 3>& v = pm.triangles[std::size_t(t)];
        for (int k = 0; k < 3; ++k) ++uses[std::minmax(v[std::size_t(k)], v[std::size_t((k + 1) % 3)])];
    }
    std::set<int> rim;
    for (const auto& [e, n] : uses)
        if (n == 1) {
            rim.insert(e.first);
            rim.insert(e.second);
        }
    // Each vertex: its degree of freedom, its point, its measure (a third of
    // its triangles' areas), its neighbours, and its share's moments.
    struct Vertex {
        int dof = -1;
        QPointF at;
        double measure = 0;
        bool free = false;
        std::set<int> beside;
        std::vector<int> middles;   // order 2: its edges' dofs
        Combination moment;
    };
    std::map<int, Vertex> vertices;
    const auto dofOf = [&](int planDof) { return space.dofAt(f.fine, planDof, fine.level); };
    // (A fine dof's value: its constraint's row, or itself.)
    const auto valueOf = [&rows](int dof) {
        const auto it = rows.find(dof);
        return it != rows.end() ? it->second : Combination{{dof, 1.0}};
    };
    for (int t : region.triangles) {
        const std::array<int, 3>& v = pm.triangles[std::size_t(t)];
        const int* d2 = plan.dofs(t);
        const Corners& c = fine.at.corners(t);
        const double area = std::abs(twiceArea(c)) / 2;
        for (int k = 0; k < 3; ++k) {
            Vertex& x = vertices[v[std::size_t(k)]];
            x.dof = dofOf(d2[k]);
            x.at = c[std::size_t(k)];
            x.measure += area / 3;
            x.beside.insert(v[std::size_t((k + 1) % 3)]);
            x.beside.insert(v[std::size_t((k + 2) % 3)]);
            if (quadratic)
                for (int e : {k, (k + 2) % 3}) x.middles.push_back(dofOf(d2[3 + e]));
        }
        // The coarse trace less its interpolant, against each corner's
        // weight, over the pieces the two plans' triangles share.
        const QPointF lo(std::min({c[0].x(), c[1].x(), c[2].x()}), std::min({c[0].y(), c[1].y(), c[2].y()}));
        const QPointF hi(std::max({c[0].x(), c[1].x(), c[2].x()}), std::max({c[0].y(), c[1].y(), c[2].y()}));
        std::array<std::vector<double>, 3> held;   // the interpolant's, by local function
        for (auto& h : held) h.assign(quadratic ? 6 : 3, 0.0);
        std::array<Combination, 3> moment;
        for (int u : coarse.at.near(lo, hi)) {
            if (coarseDomain[std::size_t(u)] != region.domain) continue;
            const std::vector<QPointF> piece = clipTriangle(coarse.at.corners(u), c, 1e-9 * sizeOf(c));
            const int* du = other.dofs(u);
            for (std::size_t i = 1; i + 1 < piece.size(); ++i) {
                const Corners part{piece[0], piece[i], piece[i + 1]};
                const double det = std::abs(twiceArea(part));
                for (const auto& q : triangleRule(4).points) {
                    const QPointF p = part[0] + (part[1] - part[0]) * q[0] + (part[2] - part[0]) * q[1];
                    double xi = 0, eta = 0;
                    barycentric(c, p, &xi, &eta);
                    const double hat[3] = {1 - xi - eta, xi, eta};
                    locateIn(plan, t, c, p, &xi, &eta);
                    Shape own, its;
                    shapeAt(space.order(), xi, eta, own);
                    locateIn(other, u, coarse.at.corners(u), p, &xi, &eta);
                    shapeAt(space.order(), xi, eta, its);
                    for (int k = 0; k < 3; ++k) {
                        const double w = q[2] * det * hat[k];
                        for (int a = 0; a < its.count; ++a) {
                            const int dof = space.dofAt(f.coarse, du[a], coarse.level);
                            if (dof >= 0) moment[std::size_t(k)][dof] += w * its.n[a];
                        }
                        for (int a = 0; a < own.count; ++a) held[std::size_t(k)][std::size_t(a)] += w * own.n[a];
                    }
                }
            }
        }
        for (int k = 0; k < 3; ++k) {
            for (int a = 0; a < int(held[std::size_t(k)].size()); ++a) addTo(moment[std::size_t(k)], valueOf(dofOf(d2[a])), -held[std::size_t(k)][std::size_t(a)]);
            addTo(vertices[v[std::size_t(k)]].moment, moment[std::size_t(k)], 1.0);
        }
    }
    bool any = false;
    for (auto& [v, x] : vertices) {
        x.free = !rim.count(v) && rows.count(x.dof);
        for (int d : x.middles) x.free = x.free && rows.count(d);
        any = any || x.free;
    }
    if (!any) return;
    // A held vertex's share to the free ones nearest it, through the
    // region's edges.
    std::map<int, Combination> given;
    for (const auto& [v, x] : vertices) {
        double largest = 0;
        for (const auto& [d, w] : x.moment) largest = std::max(largest, std::abs(w));
        if (largest <= 1e-13 * x.measure) continue;   // (the two sides' triangles the same)
        if (x.free) {
            addTo(given[v], x.moment, 1.0);
            continue;
        }
        std::set<int> seen{v};
        std::vector<int> ring{v}, near;
        std::vector<std::pair<QPointF, double>> at;
        std::vector<double> share;
        // (Three rings past the first that has one, at most: else too few,
        // or all on a line, and their sum alone.)
        for (int past = 0; !ring.empty() && share.empty() && past < 4; past += near.empty() ? 0 : 1) {
            std::vector<int> next;
            for (int r : ring)
                for (int o : vertices[r].beside)
                    if (seen.insert(o).second) next.push_back(o);
            for (int o : next)
                if (vertices[o].free) {
                    near.push_back(o);
                    at.emplace_back(vertices[o].at, vertices[o].measure);
                }
            ring = std::move(next);
            share = sharesOf(x.at, at, quadratic);
        }
        if (share.empty()) share = sharesOf(x.at, at, false);
        for (std::size_t i = 0; i < share.size(); ++i) addTo(given[near[i]], x.moment, share[i]);
    }
    // Each free vertex's function that gives its moment back: order 1 its hat
    // (its integral its measure, the hats' sum 1: the whole's integral kept),
    // order 2 six of its own and a half of each of its edges' (χ_i, with
    // ∫ χ_i λ_j = δ_ij |T|/3: those against linear functions too).
    for (const auto& [v, moment] : given) {
        const Vertex& x = vertices[v];
        addTo(rows[x.dof], moment, (quadratic ? 6.0 : 1.0) / x.measure);
        // (Each edge inside twice in the list, by its two triangles.)
        for (int d : x.middles) addTo(rows[d], moment, 0.25 / x.measure);
    }
}

} // namespace

Constraints3 nodalConstraints(const Space3& space)
{
    const Mesh3& m = space.mesh();
    if (!m.byBand()) return {};
    std::map<int, Combination> rows;
    for (const Interface& f : interfacesOf(m)) rows.merge(interpolatedRows(space, f, NodeSide(space, f.fine, f.height), NodeSide(space, f.coarse, f.height)));
    return finish(rows);
}

Constraints3 fluxConstraints(const Space3& space)
{
    const Mesh3& m = space.mesh();
    if (!m.byBand()) return {};
    std::map<int, Combination> rows;
    for (const Interface& f : interfacesOf(m)) {
        const NodeSide fine(space, f.fine, f.height), coarse(space, f.coarse, f.height);
        std::map<int, Combination> here = interpolatedRows(space, f, fine, coarse);
        std::vector<int> coarseDomain(std::size_t(coarse.at.triangles()), -1);
        const int layer = layerBeside(m, f.coarse, f.height);
        for (std::size_t e = 0; e < m.prisms.size(); ++e)
            if (m.prismBand[e] == f.coarse && m.prismLayer[e] == layer) coarseDomain[std::size_t(m.prismTriangle[e])] = m.domain[e];
        for (const Region& region : regionsOf(m, *m.bands[std::size_t(f.fine)].plan, f.fine, layerBeside(m, f.fine, f.height)))
            keepIntegrals(space, f, fine, coarse, region, coarseDomain, here);
        rows.merge(here);
    }
    return finish(rows);
}

bool constraintsUnchained(const Constraints3& c, int n, QString* why)
{
    std::vector<char> constrained(std::size_t(std::max(n, 0)), 0);
    for (int d : c.dofs)
        if (d >= 0 && d < n) constrained[std::size_t(d)] = 1;
    for (std::size_t k = 0; k < c.dofs.size(); ++k)
        for (const auto& [m, w] : c.rows[k])
            if (m < 0 || m >= n || constrained[std::size_t(m)]) {
                if (why)
                    *why = QCoreApplication::translate("fem3", "the interfaces' constraints chain: degree of freedom %1's master %2 is "
                                                               "constrained itself")
                               .arg(c.dofs[k])
                               .arg(m);
                return false;
            }
    return true;
}

bool constraintsWhole(const Constraints3& c, const Space3& space, QString* why)
{
    // (The plan's size: what a place's rounding is against, where a value's
    // one master is at its own.)
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (int d : c.dofs) {
        const Vec3 p = space.point(d);
        x0 = std::min(x0, p.x);
        y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x);
        y1 = std::max(y1, p.y);
    }
    const double rounding = c.empty() ? 0 : 1e-10 * std::hypot(x1 - x0, y1 - y0);
    for (std::size_t k = 0; k < c.dofs.size(); ++k) {
        const Vec3 at = space.point(c.dofs[k]);
        double sum = 0, x = 0, y = 0, farthest = 0;
        for (const auto& [m, w] : c.rows[k]) {
            const Vec3 d = space.point(m) - at;
            sum += w;
            x += w * d.x;
            y += w * d.y;
            farthest = std::max(farthest, std::hypot(d.x, d.y));
        }
        if (std::abs(sum - 1) <= 1e-6 && std::hypot(x, y) <= 1e-6 * farthest + rounding) continue;
        if (why) {
            const Vec3 p = at / space.mesh().unitScale;
            *why = QCoreApplication::translate("fem3", "the mesh by band does not join at (%1, %2, %3): the two bands' triangles do not "
                                                       "meet there - set the mesh's Plan to one for every layer")
                       .arg(p.x)
                       .arg(p.y)
                       .arg(p.z);
        }
        return false;
    }
    return true;
}

Eigen::SparseMatrix<double> reductionMatrix(int n, const Constraints3& c, std::vector<int>* reduced, QString* why)
{
    // (A master constrained: not taken - its weight dropped silently, else,
    // where Q_ASSERT is not compiled.)
    if (!constraintsUnchained(c, n, why)) {
        if (reduced) reduced->clear();
        return Eigen::SparseMatrix<double>();
    }
    std::vector<int> red(std::size_t(n), 0);
    for (int d : c.dofs) red[std::size_t(d)] = -1;
    int next = 0;
    for (int& r : red)
        if (r == 0) r = next++;
        else r = -1;
    // (Rebuilt: the first pass marked; the second numbered.)
    next = 0;
    std::vector<char> constrained(std::size_t(n), 0);
    for (int d : c.dofs) constrained[std::size_t(d)] = 1;
    for (int i = 0; i < n; ++i) red[std::size_t(i)] = constrained[std::size_t(i)] ? -1 : next++;
    std::vector<Eigen::Triplet<double>> t;
    for (int i = 0; i < n; ++i)
        if (red[std::size_t(i)] >= 0) t.emplace_back(i, red[std::size_t(i)], 1.0);
    for (std::size_t k = 0; k < c.dofs.size(); ++k)
        for (const auto& [master, w] : c.rows[k]) t.emplace_back(c.dofs[k], red[std::size_t(master)], w);
    Eigen::SparseMatrix<double> C(n, next);
    C.setFromTriplets(t.begin(), t.end());
    if (reduced) *reduced = red;
    return C;
}

void interpolateEdges(const EdgeSpace3& space, int band, int height, const std::function<void(QPointF, double[2])>& field,
                      std::vector<double>& values)
{
    const Mesh3& m = space.mesh();
    const EdgeSpace& edges = space.planEdges(band);
    const int level = space.levelOfHeight(height), n = edges.perElement();
    for (int t : trianglesIn(m, band, layerBeside(m, band, height))) {
        const AffineMap am = affineMap(space.planNodes(band), t);
        const std::vector<double> mu = edgeMoments<double>(
            space.order(), cornersOf(am), am.det,
            [&](double xi, double eta) {
                double f[2] = {0, 0};
                field(am.at(xi, eta), f);
                return std::pair<double, double>(f[0], f[1]);
            },
            0.0);
        const Eigen::VectorXd coef = momentMatrix(edges, t, am).inverse() * Eigen::Map<const Eigen::VectorXd>(mu.data(), n);
        const int* ed = edges.dofs(t);
        for (int k = 0; k < n; ++k) {
            const int dof = space.acrossDof(band, ed[k], level);
            if (dof >= 0 && dof < int(values.size())) values[std::size_t(dof)] = coef(k);
        }
    }
}

void interpolateNodes(const Space3& space, int band, int height, const std::function<double(QPointF)>& f, std::vector<double>& values)
{
    const Mesh3& m = space.mesh();
    const Space& plan = space.plan(band);
    const int level = space.order() == 2 ? 2 * height : height, per = space.order() == 2 ? 6 : 3;
    for (int t : trianglesIn(m, band, layerBeside(m, band, height))) {
        const int* d2 = plan.dofs(t);
        for (int a = 0; a < per; ++a) {
            const int dof = space.dofAt(band, d2[a], level);
            if (dof < 0 || dof >= int(values.size())) continue;
            const QPointF p = plan.point(d2[a]);
            if (a < 3) {
                values[std::size_t(dof)] = f(p);
                continue;
            }
            const QPointF pa = plan.point(d2[a - 3]), pb = plan.point(d2[(a - 3 + 1) % 3]);
            const QPointF mid = (pa + pb) * 0.5;
            if (std::hypot(p.x() - mid.x(), p.y() - mid.y()) > 1e-9 * std::hypot(pb.x() - pa.x(), pb.y() - pa.y())) {
                values[std::size_t(dof)] = f(p);
                continue;
            }
            double mean = 0;
            for (const auto& [s, w] : gauss4()) mean += w * f(pa + (pb - pa) * s);
            values[std::size_t(dof)] = (6 * mean - f(pa) - f(pb)) / 4;
        }
    }
}

} // namespace qucs_s::fem
