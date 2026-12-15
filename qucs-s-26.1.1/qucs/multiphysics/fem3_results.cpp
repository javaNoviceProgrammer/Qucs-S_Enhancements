/*
 * fem3_results.cpp - a 3D solution's results: nodal values, slices, a
 *                    study's instances and derived values
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_results.h"

#include "fem3_geometry.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QSet>

#include <algorithm>
#include <set>
#include <tuple>
#include <cmath>
#include <limits>

namespace qucs_s::fem {

namespace {

const double NaN = std::numeric_limits<double>::quiet_NaN();

/// The field whose own variable \a e is alone (ht.T, T, solid.w), or -1;
/// its component in \a part.
int ownVariable(const Solution3& s, const Expression& e, int* part)
{
    if (e.variables().size() != 1) return -1;
    const int slot = e.variables().front();
    const Solution3::VariableDef& d = s.definitions()[std::size_t(slot)];
    if (d.kind != Solution3::VariableDef::Value) return -1;
    *part = d.part;
    return e.text().trimmed() == d.info.name ? d.field : -1;
}

/// How near a cut a node counts as on it: 1e-12 of the mesh's largest
/// coordinate. (A wall at -2.3 + 4.1 is at 1.7999999999999998: a cut asked
/// at 1.8 is that wall's, not one just past it.)
double onCutWithin(const Mesh3& m)
{
    double largest = 0;
    for (const Vec3& x : m.nodes) largest = std::max({largest, std::abs(x.x), std::abs(x.y), std::abs(x.z)});
    return 1e-12 * largest;
}

/// Triangles in a plane, found by place: whether a point lies on one of
/// them (on an edge counts), through a grid over their bounds.
class TriangleCover {
public:
    explicit TriangleCover(std::vector<std::array<QPointF, 3>> triangles) : a_triangles(std::move(triangles))
    {
        if (a_triangles.empty()) return;
        a_x0 = a_y0 = std::numeric_limits<double>::infinity();
        a_x1 = a_y1 = -a_x0;
        for (const auto& q : a_triangles)
            for (const QPointF& v : q) {
                a_x0 = std::min(a_x0, v.x());
                a_x1 = std::max(a_x1, v.x());
                a_y0 = std::min(a_y0, v.y());
                a_y1 = std::max(a_y1, v.y());
            }
        a_n = std::max(1, int(std::sqrt(double(a_triangles.size()))));
        a_dx = a_x1 > a_x0 ? (a_x1 - a_x0) / a_n : 1;
        a_dy = a_y1 > a_y0 ? (a_y1 - a_y0) / a_n : 1;
        a_cells.resize(std::size_t(a_n) * std::size_t(a_n));
        for (int k = 0; k < int(a_triangles.size()); ++k) {
            const auto& q = a_triangles[std::size_t(k)];
            const int c0 = cellOf(std::min({q[0].x(), q[1].x(), q[2].x()}), std::min({q[0].y(), q[1].y(), q[2].y()}));
            const int c1 = cellOf(std::max({q[0].x(), q[1].x(), q[2].x()}), std::max({q[0].y(), q[1].y(), q[2].y()}));
            for (int r = c0 / a_n; r <= c1 / a_n; ++r)
                for (int c = c0 % a_n; c <= c1 % a_n; ++c) a_cells[std::size_t(r * a_n + c)].push_back(k);
        }
    }

    bool covers(const QPointF& x) const
    {
        if (a_cells.empty() || x.x() < a_x0 || x.x() > a_x1 || x.y() < a_y0 || x.y() > a_y1) return false;
        for (int k : a_cells[std::size_t(cellOf(x.x(), x.y()))]) {
            const auto& q = a_triangles[std::size_t(k)];
            const auto side = [&x](const QPointF& a, const QPointF& b) {
                return (b.x() - a.x()) * (x.y() - a.y()) - (b.y() - a.y()) * (x.x() - a.x());
            };
            const double s0 = side(q[0], q[1]), s1 = side(q[1], q[2]), s2 = side(q[2], q[0]);
            // (A point on an edge two triangles share is on one of them
            // whatever the rounding: a little slack, by the triangle's area.)
            const double slack = 1e-9 * std::abs(s0 + s1 + s2);
            if ((s0 >= -slack && s1 >= -slack && s2 >= -slack) || (s0 <= slack && s1 <= slack && s2 <= slack)) return true;
        }
        return false;
    }

private:
    int cellOf(double x, double y) const
    {
        return std::clamp(int((y - a_y0) / a_dy), 0, a_n - 1) * a_n + std::clamp(int((x - a_x0) / a_dx), 0, a_n - 1);
    }

    std::vector<std::array<QPointF, 3>> a_triangles;
    std::vector<std::vector<int>> a_cells;
    double a_x0 = 0, a_y0 = 0, a_x1 = 0, a_y1 = 0, a_dx = 1, a_dy = 1;
    int a_n = 1;
};

} // namespace

std::vector<double> nodalValues(const Solution3& s, const Expression& e)
{
    const Mesh3& m = s.mesh();
    std::vector<double> out(m.nodes.size(), NaN);
    if (!e.isValid()) return out;
    // (A field's own variable: its values at the nodes, the first of its
    // degrees of freedom, where it is solved.)
    int part = 0;
    if (const int f = ownVariable(s, e, &part); f >= 0) {
        const Field3& field = s.fields()[std::size_t(f)];
        // (At a phase, its real and imaginary parts turned - as
        // PointEvaluator3::field() reads them.)
        const double phi = s.phase();
        const bool turned = phi != 0 && harmonicLayout(field) && part < field.count();
        const double swing = phi != 0 && field.mode && !harmonicLayout(field) ? std::cos(phi) : 1.0;   // (an eigenmode's)
        const std::size_t size = field.space ? std::size_t(field.space->size()) : 0;
        const std::size_t offset = std::size_t(part) * size, offsetIm = std::size_t(part + field.count()) * size;
        const double c = std::cos(phi), sn = std::sin(phi);
        for (std::size_t p = 0; p < m.prisms.size(); ++p) {
            const int d = m.domain[p];
            if (d < 0 || d >= int(field.domains.size()) || !field.domains[std::size_t(d)]) continue;
            for (int n : m.prisms[p]) {
                if (offset + std::size_t(n) >= field.values.size()) continue;
                double v = field.values[offset + std::size_t(n)];
                if (turned) v = c * v - sn * field.values[offsetIm + std::size_t(n)];
                out[std::size_t(n)] = swing * v;
            }
        }
        return out;
    }
    std::vector<double> sum(m.nodes.size(), 0);
    std::vector<int> count(m.nodes.size(), 0);
    PointEvaluator3 ev(s);
    static const double corner[6][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 0, 1}, {0, 1, 1}};
    for (int p = 0; p < int(m.prisms.size()); ++p)
        for (int k = 0; k < 6; ++k) {
            ev.at(p, corner[k][0], corner[k][1], corner[k][2]);
            const double v = ev.eval(e);
            if (!std::isfinite(v)) continue;
            const int n = m.prisms[std::size_t(p)][std::size_t(k)];
            sum[std::size_t(n)] += v;
            ++count[std::size_t(n)];
        }
    for (std::size_t n = 0; n < out.size(); ++n)
        if (count[n] > 0) out[n] = sum[n] / count[n];
    return out;
}

std::vector<SliceTriangle> slice(const Solution3& s, const Expression& e, int axis, double at)
{
    std::vector<SliceTriangle> out;
    const Mesh3& m = s.mesh();
    if (!e.isValid() || !m.plan || m.heights.size() < 2 || axis < 0 || axis > 2) return out;
    PointEvaluator3 ev(s);
    auto value = [&ev, &e](int p, double xi, double eta, double zeta) {
        ev.at(p, xi, eta, zeta);
        return ev.eval(e);
    };
    const std::vector<double>& h = m.heights;
    const double near = onCutWithin(m);
    if (axis == 2) {
        // (At a height, where it is one's to rounding.)
        const auto next = std::lower_bound(h.begin(), h.end(), at);
        if (next != h.end() && *next - at <= near) at = *next;
        else if (next != h.begin() && at - *(next - 1) <= near) at = *(next - 1);
        // The layer the plane is in (on a height: the one above it, or the
        // top one's; where the one above has no prism, the one below's top -
        // a part on part of another).
        if (at < h.front() || at > h.back()) return out;
        int j = int(std::upper_bound(h.begin(), h.end(), at) - h.begin()) - 1;
        j = std::clamp(j, 0, int(h.size()) - 2);
        const double zeta = (at - h[std::size_t(j)]) / (h[std::size_t(j) + 1] - h[std::size_t(j)]);
        const bool onHeight = j > 0 && at == h[std::size_t(j)];
        std::vector<std::array<QPointF, 3>> above;
        const auto take = [&](int p, double z) {
            // (By band: its band's plan.)
            const Mesh& plan = m.bands.empty() ? *m.plan : m.planOf(p);
            const std::array<int, 3>& tri = plan.triangles[std::size_t(m.prismTriangle[std::size_t(p)])];
            SliceTriangle t;
            t.domain = m.domain[std::size_t(p)];
            t.prism = p;
            const double ref[3][2] = {{0, 0}, {1, 0}, {0, 1}};
            std::array<QPointF, 3> q;
            for (int k = 0; k < 3; ++k) {
                q[std::size_t(k)] = plan.nodes[std::size_t(tri[std::size_t(k)])];
                t.p[std::size_t(k)] = Vec3{q[std::size_t(k)].x(), q[std::size_t(k)].y(), at};
                t.value[std::size_t(k)] = value(p, ref[k][0], ref[k][1], z);
                t.ref[std::size_t(k)] = {ref[k][0], ref[k][1], z};
            }
            out.push_back(t);
            return q;
        };
        for (int p = 0; p < int(m.prisms.size()); ++p) {
            if (m.prismLayer[std::size_t(p)] != j) continue;
            const std::array<QPointF, 3> q = take(p, zeta);
            if (onHeight) above.push_back(q);
        }
        if (!onHeight) return out;
        // The layer below: each of its triangles where none above covers its
        // centre (its band's plan may be another: by place, not index).
        const TriangleCover cover(std::move(above));
        for (int p = 0; p < int(m.prisms.size()); ++p) {
            if (m.prismLayer[std::size_t(p)] != j - 1) continue;
            const Mesh& plan = m.bands.empty() ? *m.plan : m.planOf(p);
            const std::array<int, 3>& tri = plan.triangles[std::size_t(m.prismTriangle[std::size_t(p)])];
            const QPointF centre = (plan.nodes[std::size_t(tri[0])] + plan.nodes[std::size_t(tri[1])] + plan.nodes[std::size_t(tri[2])]) / 3.0;
            if (!cover.covers(centre)) take(p, 1.0);
        }
        return out;
    }
    // Across x or y: each prism's triangle cut by the line, the cut swept
    // between its heights. (A line along a triangle's edge: the prisms on
    // both sides of it give the same strip, taken once - from the one past
    // the line, else the one before it where none is past it, as across z
    // the layer above.)
    using EdgeKey = std::tuple<double, double, double, double, int>;
    std::set<EdgeKey> alongTaken;
    std::vector<std::pair<EdgeKey, std::array<SliceTriangle, 2>>> alongBefore;
    for (int p = 0; p < int(m.prisms.size()); ++p) {
        const Mesh& plan = m.bands.empty() ? *m.plan : m.planOf(p);
        const std::array<int, 3>& tri = plan.triangles[std::size_t(m.prismTriangle[std::size_t(p)])];
        double c[3];
        QPointF v[3];
        for (int k = 0; k < 3; ++k) {
            v[k] = plan.nodes[std::size_t(tri[std::size_t(k)])];
            c[k] = axis == 0 ? v[k].x() : v[k].y();
            if (std::abs(c[k] - at) <= near) c[k] = at;
        }
        if (at < std::min({c[0], c[1], c[2]}) || at > std::max({c[0], c[1], c[2]})) continue;
        // Where the line crosses its edges: their points, by reference
        // coordinates, once each.
        struct Cut {
            QPointF x;
            double xi, eta;
        };
        std::vector<Cut> cuts;
        static const double ref[3][2] = {{0, 0}, {1, 0}, {0, 1}};
        const double size = std::max(std::abs(c[0] - c[1]), std::max(std::abs(c[1] - c[2]), std::abs(c[2] - c[0])));
        for (int k = 0; k < 3; ++k) {
            const int a = k, b = (k + 1) % 3;
            if ((c[a] - at) * (c[b] - at) > 0 || c[a] == c[b]) continue;
            const double u = std::clamp((at - c[a]) / (c[b] - c[a]), 0.0, 1.0);
            Cut cut{v[a] + (v[b] - v[a]) * u, ref[a][0] + u * (ref[b][0] - ref[a][0]), ref[a][1] + u * (ref[b][1] - ref[a][1])};
            bool seen = false;
            for (const Cut& o : cuts) seen = seen || std::hypot(o.x.x() - cut.x.x(), o.x.y() - cut.x.y()) <= 1e-12 * std::max(size, 1e-300);
            if (!seen) cuts.push_back(cut);
        }
        if (cuts.size() != 2) continue;
        const int j = m.prismLayer[std::size_t(p)];
        // (Along its edge: two corners on the line.)
        int off = -1, on = 0;
        for (int k = 0; k < 3; ++k) {
            if (c[k] == at) ++on;
            else off = k;
        }
        EdgeKey along;
        if (on == 2) {
            QPointF e0 = v[(off + 1) % 3], e1 = v[(off + 2) % 3];
            if (std::make_pair(e1.x(), e1.y()) < std::make_pair(e0.x(), e0.y())) std::swap(e0, e1);
            along = {e0.x(), e0.y(), e1.x(), e1.y(), j};
        }
        const double z0 = h[std::size_t(j)], z1 = h[std::size_t(j) + 1];
        const Cut& A = cuts[0];
        const Cut& B = cuts[1];
        const Vec3 a0{A.x.x(), A.x.y(), z0}, b0{B.x.x(), B.x.y(), z0}, b1{B.x.x(), B.x.y(), z1}, a1{A.x.x(), A.x.y(), z1};
        const double va0 = value(p, A.xi, A.eta, 0), vb0 = value(p, B.xi, B.eta, 0), vb1 = value(p, B.xi, B.eta, 1), va1 = value(p, A.xi, A.eta, 1);
        const int d = m.domain[std::size_t(p)];
        const std::array<double, 3> ra0{A.xi, A.eta, 0}, rb0{B.xi, B.eta, 0}, rb1{B.xi, B.eta, 1}, ra1{A.xi, A.eta, 1};
        const SliceTriangle first{{a0, b0, b1}, {va0, vb0, vb1}, d, p, {ra0, rb0, rb1}};
        const SliceTriangle second{{a0, b1, a1}, {va0, vb1, va1}, d, p, {ra0, rb1, ra1}};
        if (on == 2) {
            if (c[off] < at) {
                alongBefore.push_back({along, {first, second}});
                continue;
            }
            alongTaken.insert(along);
        }
        out.push_back(first);
        out.push_back(second);
    }
    for (const auto& [along, strip] : alongBefore)
        if (alongTaken.insert(along).second) out.insert(out.end(), strip.begin(), strip.end());
    return out;
}

// ------------------------------------------------- Isosurfaces, any slice

namespace {

/// A prism's three tetrahedra - its corners 0, 1, 2 its floor and 3, 4, 5
/// above them, as Mesh3 numbers them -, each wall split along its diagonal
/// through its corner of the least global number, as the prism beside it
/// splits the wall they share: an isosurface without cracks (Dompierre,
/// Labbé, Vallet and Camarero, "How to subdivide pyramids, prisms and
/// hexahedra into tetrahedra", 1999).
std::array<std::array<int, 4>, 3> prismTets(const std::array<int, 6>& g)
{
    int least = 0;
    for (int i = 1; i < 6; ++i)
        if (g[std::size_t(i)] < g[std::size_t(least)]) least = i;
    // Its corners turned so the least is a: a, b, c a floor (or the top)
    // and d, e, f across from them.
    static const int turn[6][6] = {{0, 1, 2, 3, 4, 5}, {1, 2, 0, 4, 5, 3}, {2, 0, 1, 5, 3, 4},
                                   {3, 4, 5, 0, 1, 2}, {4, 5, 3, 1, 2, 0}, {5, 3, 4, 2, 0, 1}};
    const int* t = turn[least];
    const int a = t[0], b = t[1], c = t[2], d = t[3], e = t[4], f = t[5];
    // The walls by a split through it; the third through its least corner.
    if (std::min(g[std::size_t(b)], g[std::size_t(f)]) < std::min(g[std::size_t(c)], g[std::size_t(e)]))
        return {{{a, b, c, f}, {a, b, f, e}, {a, e, f, d}}};
    return {{{a, b, c, e}, {a, e, c, f}, {a, e, f, d}}};
}

constexpr double CornerRef[6][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 0, 1}, {0, 1, 1}};

/// A point where a tetrahedron's edge crosses a level: its place (the
/// geometry's unit) and its reference coordinates in the prism.
struct Crossing {
    Vec3 x;
    double ref[3];
};

/// The triangles where the linear function of \a v (at a tetrahedron's
/// corners \a p, reference coordinates \a r) is nought: none, one or two.
void marchTet(const std::array<Vec3, 4>& p, const std::array<std::array<double, 3>, 4>& r, const std::array<double, 4>& v,
              std::vector<std::array<Crossing, 3>>& out)
{
    int above[4], na = 0, below[4], nb = 0;
    for (int i = 0; i < 4; ++i) {
        if (!std::isfinite(v[std::size_t(i)])) return;
        if (v[std::size_t(i)] > 0) above[na++] = i;
        else below[nb++] = i;
    }
    if (na == 0 || nb == 0) return;
    auto cross = [&](int i, int j) {
        const double a = v[std::size_t(i)], b = v[std::size_t(j)];
        const double u = a == b ? 0.5 : a / (a - b);
        Crossing c;
        const Vec3& pi = p[std::size_t(i)];
        const Vec3& pj = p[std::size_t(j)];
        c.x = Vec3{pi.x + u * (pj.x - pi.x), pi.y + u * (pj.y - pi.y), pi.z + u * (pj.z - pi.z)};
        for (int k = 0; k < 3; ++k) c.ref[k] = r[std::size_t(i)][std::size_t(k)] + u * (r[std::size_t(j)][std::size_t(k)] - r[std::size_t(i)][std::size_t(k)]);
        return c;
    };
    if (na == 1 || nb == 1) {
        // One corner alone on its side: a triangle about it.
        const int lone = na == 1 ? above[0] : below[0];
        const int* rest = na == 1 ? below : above;
        out.push_back({cross(lone, rest[0]), cross(lone, rest[1]), cross(lone, rest[2])});
        return;
    }
    // Two and two: a quadrilateral, as two triangles.
    const Crossing q0 = cross(above[0], below[0]), q1 = cross(above[0], below[1]), q2 = cross(above[1], below[1]), q3 = cross(above[1], below[0]);
    out.push_back({q0, q1, q2});
    out.push_back({q0, q2, q3});
}

} // namespace

std::vector<IsoTriangle> isosurfaces(const Solution3& s, const std::vector<double>& nodal, const std::vector<double>& levels)
{
    std::vector<IsoTriangle> out;
    const Mesh3& m = s.mesh();
    if (nodal.size() != m.nodes.size()) return out;
    std::vector<std::array<Crossing, 3>> cut;
    for (int p = 0; p < int(m.prisms.size()); ++p) {
        const std::array<int, 6>& g = m.prisms[std::size_t(p)];
        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
        for (int n : g) {
            lo = std::min(lo, nodal[std::size_t(n)]);
            hi = std::max(hi, nodal[std::size_t(n)]);
        }
        if (!(hi >= lo)) continue;
        const auto tets = prismTets(g);
        for (int l = 0; l < int(levels.size()); ++l) {
            const double level = levels[std::size_t(l)];
            if (level < lo || level > hi) continue;
            for (const auto& t : tets) {
                std::array<Vec3, 4> x;
                std::array<std::array<double, 3>, 4> r;
                std::array<double, 4> v;
                for (int k = 0; k < 4; ++k) {
                    const int corner = t[std::size_t(k)];
                    x[std::size_t(k)] = m.nodes[std::size_t(g[std::size_t(corner)])];
                    r[std::size_t(k)] = {CornerRef[corner][0], CornerRef[corner][1], CornerRef[corner][2]};
                    v[std::size_t(k)] = nodal[std::size_t(g[std::size_t(corner)])] - level;
                }
                cut.clear();
                marchTet(x, r, v, cut);
                for (const auto& tri : cut) {
                    IsoTriangle it{{tri[0].x, tri[1].x, tri[2].x}, l, m.domain[std::size_t(p)], p, {}};
                    for (int k = 0; k < 3; ++k) it.ref[std::size_t(k)] = {tri[std::size_t(k)].ref[0], tri[std::size_t(k)].ref[1], tri[std::size_t(k)].ref[2]};
                    out.push_back(it);
                }
            }
        }
    }
    return out;
}

std::vector<SliceTriangle> slicePlane(const Solution3& s, const Expression& e, const Vec3& origin, const Vec3& normal)
{
    std::vector<SliceTriangle> out;
    const Mesh3& m = s.mesh();
    const double len = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
    if (!e.isValid() || !(len > 0)) return out;
    const Vec3 n{normal.x / len, normal.y / len, normal.z / len};
    const double near = onCutWithin(m);
    std::vector<double> distance(m.nodes.size());
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        const Vec3& x = m.nodes[i];
        distance[i] = (x.x - origin.x) * n.x + (x.y - origin.y) * n.y + (x.z - origin.z) * n.z;
        if (std::abs(distance[i]) <= near) distance[i] = 0;
    }
    PointEvaluator3 ev(s);
    std::vector<std::array<Crossing, 3>> cut;
    // A tetrahedron's face in the plane: marchTet() draws it from the
    // tetrahedron on the normal's side (a corner on the plane counted below
    // it); where none is there (the model's side), from the one on the
    // other. By place, not by nodes: across a by-band mesh's interface the
    // two bands' plans differ, and the faces below share few nodes with
    // the ones above.
    Vec3 u = n.cross(std::abs(n.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0});
    u = u / u.norm();
    const Vec3 w = n.cross(u);
    const auto inPlane = [&](const Vec3& x) { return QPointF((x - origin).dot(u), (x - origin).dot(w)); };
    std::vector<std::array<QPointF, 3>> inPlaneTaken;
    struct InPlane {
        int prism;
        std::array<int, 3> corners;
    };
    std::vector<InPlane> inPlaneBelow;
    for (int p = 0; p < int(m.prisms.size()); ++p) {
        const std::array<int, 6>& g = m.prisms[std::size_t(p)];
        bool pos = false, neg = false, on = false;
        for (int k : g) {
            const double d = distance[std::size_t(k)];
            (d > 0 ? pos : d < 0 ? neg : on) = true;
        }
        if (!on && (!pos || !neg)) continue;
        for (const auto& t : prismTets(g)) {
            std::array<Vec3, 4> x;
            std::array<std::array<double, 3>, 4> r;
            std::array<double, 4> v;
            for (int k = 0; k < 4; ++k) {
                const int corner = t[std::size_t(k)];
                x[std::size_t(k)] = m.nodes[std::size_t(g[std::size_t(corner)])];
                r[std::size_t(k)] = {CornerRef[corner][0], CornerRef[corner][1], CornerRef[corner][2]};
                v[std::size_t(k)] = distance[std::size_t(g[std::size_t(corner)])];
            }
            int onPlane = 0, off = -1;
            for (int k = 0; k < 4; ++k) {
                if (v[std::size_t(k)] == 0) ++onPlane;
                else off = k;
            }
            if (onPlane == 3) {
                InPlane face{p, {}};
                std::array<QPointF, 3> q;
                for (int k = 0, i = 0; k < 4; ++k)
                    if (k != off) {
                        face.corners[std::size_t(i)] = t[std::size_t(k)];
                        q[std::size_t(i++)] = inPlane(x[std::size_t(k)]);
                    }
                if (v[std::size_t(off)] > 0) inPlaneTaken.push_back(q);
                else inPlaneBelow.push_back(face);
            }
            cut.clear();
            marchTet(x, r, v, cut);
            // (A plane through the tetrahedron's corners gives triangles of
            // no area there - on its edges, which would hide the slice's
            // outline: left out.)
            double reach = 0;
            for (int a = 0; a < 4; ++a)
                for (int b = a + 1; b < 4; ++b) reach = std::max(reach, (x[std::size_t(a)] - x[std::size_t(b)]).norm());
            for (const auto& tri : cut) {
                if (!((tri[1].x - tri[0].x).cross(tri[2].x - tri[0].x).norm() > 1e-12 * reach * reach)) continue;
                SliceTriangle st;
                st.domain = m.domain[std::size_t(p)];
                st.prism = p;
                for (int k = 0; k < 3; ++k) {
                    st.p[std::size_t(k)] = tri[std::size_t(k)].x;
                    st.ref[std::size_t(k)] = {tri[std::size_t(k)].ref[0], tri[std::size_t(k)].ref[1], tri[std::size_t(k)].ref[2]};
                    ev.at(p, tri[std::size_t(k)].ref[0], tri[std::size_t(k)].ref[1], tri[std::size_t(k)].ref[2]);
                    st.value[std::size_t(k)] = ev.eval(e);
                }
                out.push_back(st);
            }
        }
    }
    const TriangleCover taken(std::move(inPlaneTaken));
    for (const InPlane& face : inPlaneBelow) {
        const std::array<int, 6>& g = m.prisms[std::size_t(face.prism)];
        Vec3 centre{0, 0, 0};
        for (int corner : face.corners) centre = centre + m.nodes[std::size_t(g[std::size_t(corner)])];
        if (taken.covers(inPlane(centre / 3.0))) continue;
        SliceTriangle st;
        st.domain = m.domain[std::size_t(face.prism)];
        st.prism = face.prism;
        for (int k = 0; k < 3; ++k) {
            const int corner = face.corners[std::size_t(k)];
            st.p[std::size_t(k)] = m.nodes[std::size_t(g[std::size_t(corner)])];
            st.ref[std::size_t(k)] = {CornerRef[corner][0], CornerRef[corner][1], CornerRef[corner][2]};
            ev.at(face.prism, CornerRef[corner][0], CornerRef[corner][1], CornerRef[corner][2]);
            st.value[std::size_t(k)] = ev.eval(e);
        }
        out.push_back(st);
    }
    return out;
}

std::vector<Arrow3> arrows3(const Solution3& s, const std::array<Expression, 3>& v, const Box3& box, int nx, int ny, int nz)
{
    std::vector<Arrow3> out;
    for (const Expression& e : v)
        if (!e.isValid()) return out;
    nx = std::clamp(nx, 1, 200);
    ny = std::clamp(ny, 1, 200);
    nz = std::clamp(nz, 1, 200);
    const double k = s.mesh().unitScale;
    PointEvaluator3 ev(s);
    for (int i = 0; i < nx; ++i)
        for (int j = 0; j < ny; ++j)
            for (int l = 0; l < nz; ++l) {
                const Vec3 at{box.x0 + (i + 0.5) * (box.x1 - box.x0) / nx, box.y0 + (j + 0.5) * (box.y1 - box.y0) / ny,
                              box.z0 + (l + 0.5) * (box.z1 - box.z0) / nz};
                if (!ev.at(Vec3{k * at.x, k * at.y, k * at.z})) continue;
                const Vec3 a{ev.eval(v[0]), ev.eval(v[1]), ev.eval(v[2])};
                if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(a.z)) continue;
                out.push_back({at, a, ev.prism(), {ev.xi(), ev.eta(), ev.zeta()}});
            }
    return out;
}

// ------------------------------------------------------------ Streamlines

std::vector<Seed3> seedsOnFaces(const Mesh3& m, const QVector<int>& faces, int count)
{
    std::vector<Seed3> out;
    count = std::clamp(count, 1, 500);
    // The mesh's triangles on those faces, each its area's share of the whole.
    struct Tri {
        Vec3 a, b, c, normal;
        double area;
    };
    std::vector<Tri> tris;
    const QSet<int> on(faces.begin(), faces.end());
    double total = 0;
    for (const Mesh3::Face& f : m.faces) {
        if (!on.contains(f.face)) continue;
        const int n = f.quad ? 4 : 3;
        for (int k = 1; k + 1 < n; ++k) {
            const Vec3 a = m.nodes[std::size_t(f.nodes[0])], b = m.nodes[std::size_t(f.nodes[std::size_t(k)])],
                       c = m.nodes[std::size_t(f.nodes[std::size_t(k + 1)])];
            const Vec3 w = (b - a).cross(c - a);
            const double area = 0.5 * w.norm();
            if (!(area > 0) || !std::isfinite(area)) continue;
            tris.push_back({a, b, c, w.normalized(), area});
            total += area;
        }
    }
    if (tris.empty() || !(total > 0)) return out;
    // Point i at (i + ½) / count of the area summed in the triangles' order,
    // within its triangle by the low-discrepancy pair of its rank there.
    std::size_t at = 0;
    double before = 0;
    for (int i = 0; i < count; ++i) {
        const double target = (i + 0.5) / count * total;
        while (at + 1 < tris.size() && before + tris[at].area < target) before += tris[at++].area;
        const Tri& t = tris[at];
        // (A square's point, folded into the triangle.)
        double u = std::fmod(0.5 + i * 0.6180339887498949, 1.0), w = std::clamp((target - before) / t.area, 0.0, 1.0);
        if (u + w > 1) {
            u = 1 - u;
            w = 1 - w;
        }
        out.push_back({t.a + (t.b - t.a) * u + (t.c - t.a) * w, t.normal});
    }
    return out;
}

std::vector<Seed3> seedsOnLine(const Vec3& from, const Vec3& to, int count)
{
    std::vector<Seed3> out;
    count = std::clamp(count, 1, 500);
    for (int i = 0; i < count; ++i) out.push_back({from + (to - from) * ((i + 0.5) / count), Vec3{}});
    return out;
}

std::vector<Streamline3> streamlines3(const Solution3& s, const std::array<Expression, 3>& v, const std::vector<Seed3>& seeds, int direction,
                                      const Expression& colour)
{
    std::vector<Streamline3> out;
    for (const Expression& e : v)
        if (!e.isValid()) return out;
    const Mesh3& m = s.mesh();
    if (m.prisms.empty() || !m.topology) return out;
    const double k = m.unitScale;
    const Box3& box = m.topology->bounds;
    const double volume = std::max((box.x1 - box.x0) * (box.y1 - box.y0) * (box.z1 - box.z0), 1e-300);
    const double h = std::cbrt(volume / double(m.prisms.size())) / 3;   // (the geometry's unit)
    const double hair = 1e-6 * std::max(box.diagonal(), 1e-300);
    PointEvaluator3 ev(s);
    // v and the colour at the nodes - each prism's corners averaged, as a
    // surface is coloured -, blended across each prism: a field of order 1
    // (constant in each prism) followed smoothly, not turned at each face.
    const std::array<std::vector<double>, 3> nodal{nodalValues(s, v[0]), nodalValues(s, v[1]), nodalValues(s, v[2])};
    const std::vector<double> nodalColour = colour.isValid() ? nodalValues(s, colour) : std::vector<double>();
    auto blend = [&](const std::vector<double>& at, double* out) {
        const int e = ev.prism();
        if (e < 0 || e >= int(m.prisms.size()) || at.size() != m.nodes.size()) return false;
        const double l[3] = {1 - ev.xi() - ev.eta(), ev.xi(), ev.eta()}, z = ev.zeta();
        double sum = 0;
        for (int c = 0; c < 6; ++c) {
            const double value = at[std::size_t(m.prisms[std::size_t(e)][std::size_t(c)])];
            if (!std::isfinite(value)) return false;
            sum += l[c % 3] * (c < 3 ? 1 - z : z) * value;
        }
        *out = sum;
        return true;
    };
    // v where the evaluator stands: blended, or read there where a corner
    // has none.
    auto vectorHere = [&] {
        Vec3 a;
        if (!blend(nodal[0], &a.x) || !blend(nodal[1], &a.y) || !blend(nodal[2], &a.z)) a = Vec3{ev.eval(v[0]), ev.eval(v[1]), ev.eval(v[2])};
        return a;
    };
    // v's direction at x (the geometry's unit), and whether it is defined.
    auto field = [&](const Vec3& x, Vec3* d) {
        if (!ev.at(Vec3{k * x.x, k * x.y, k * x.z})) return false;
        const Vec3 a = vectorHere();
        const double n = a.norm();
        if (!std::isfinite(n) || !(n > 0)) return false;
        *d = a / n;
        return true;
    };
    // The point's place and value, read where the evaluator stands.
    auto record = [&](Streamline3& line, const Vec3& x) {
        if (!ev.at(Vec3{k * x.x, k * x.y, k * x.z})) return false;
        double value = std::numeric_limits<double>::quiet_NaN();
        if (colour.isValid() && !blend(nodalColour, &value)) value = ev.eval(colour);
        if (!colour.isValid()) value = vectorHere().norm();
        line.points.push_back(x);
        line.prism.push_back(ev.prism());
        line.ref.push_back({ev.xi(), ev.eta(), ev.zeta()});
        line.value.push_back(value);
        return true;
    };
    // One way from the seed: its points after the seed; whether it closed.
    auto trace = [&](const Vec3& seed, double sign, bool* closed) {
        Streamline3 line;
        *closed = false;
        Vec3 x = seed;
        double travelled = 0;
        for (int step = 0; step < 4000; ++step) {
            Vec3 k1, k2, k3, k4;
            if (!field(x, &k1)) break;
            if (!field(x + k1 * (0.5 * sign * h), &k2) || !field(x + k2 * (0.5 * sign * h), &k3) || !field(x + k3 * (sign * h), &k4)) {
                // (Its last part to the edge of where v is: along its direction
                // there, the edge found by halving.)
                Vec3 last = x;
                double part = 0.5 * h;
                for (int i = 0; i < 30; ++i, part *= 0.5) {
                    const Vec3 next = last + k1 * (sign * part);
                    Vec3 d;
                    if (field(next, &d)) last = next;
                }
                if ((last - x).norm() > 0) record(line, last);
                break;
            }
            const Vec3 next = x + (k1 + k2 * 2 + k3 * 2 + k4) * (sign * h / 6);
            if (!record(line, next)) break;
            travelled += (next - x).norm();
            x = next;
            // (Back at its seed: closed.)
            if (travelled > 4 * h && (x - seed).norm() < 0.75 * h) {
                record(line, seed);
                *closed = true;
                break;
            }
        }
        return line;
    };
    for (const Seed3& seed : seeds) {
        // Where a prism holds it, or a hair to either side of its face.
        Vec3 start = seed.at, d;
        bool in = field(start, &d);
        for (double side : {1.0, -1.0}) {
            if (in || seed.normal.norm() == 0) break;
            start = seed.at + seed.normal * (side * hair * 10);
            in = field(start, &d);
        }
        if (!in) continue;
        Streamline3 line;
        bool closed = false;
        if (direction <= 0) {
            const Streamline3 back = trace(start, -1, &closed);
            for (std::size_t i = back.points.size(); i-- > 0;) {
                line.points.push_back(back.points[i]);
                line.prism.push_back(back.prism[i]);
                line.ref.push_back(back.ref[i]);
                line.value.push_back(back.value[i]);
            }
        }
        if (!record(line, start)) continue;
        // (Closed against the field: the whole loop already, not again.)
        if (direction >= 0 && !closed) {
            bool closedAhead = false;
            const Streamline3 ahead = trace(start, 1, &closedAhead);
            line.points.insert(line.points.end(), ahead.points.begin(), ahead.points.end());
            line.prism.insert(line.prism.end(), ahead.prism.begin(), ahead.prism.end());
            line.ref.insert(line.ref.end(), ahead.ref.begin(), ahead.ref.end());
            line.value.insert(line.value.end(), ahead.value.begin(), ahead.value.end());
        }
        if (line.points.size() >= 2) out.push_back(std::move(line));
    }
    return out;
}

// ------------------------------------------------------------ Deformation

double largestPhase(const Solution3& s, int f)
{
    // Σ |Re(û e^{jφ})|² = a cos² φ + b sin² φ - 2 c sin φ cos φ (a = Σ re²,
    // b = Σ im², c = Σ re im): greatest at φ = ½ atan2(-2c, a - b).
    if (f < 0 || f >= int(s.fields().size())) return 0;
    const Field3& field = s.fields()[std::size_t(f)];
    if (!harmonicLayout(field)) return 0;
    const std::size_t half = std::size_t(field.space->size()) * std::size_t(field.count());
    double a = 0, b = 0, c = 0;
    for (std::size_t k = 0; k < half; ++k) {
        const double re = field.values[k], im = field.values[k + half];
        a += re * re;
        b += im * im;
        c += re * im;
    }
    return 0.5 * std::atan2(-2 * c, a - b);
}

Vec3 Deformation3::node(const Mesh3& m, int n) const
{
    const Vec3& x = m.nodes[std::size_t(n)];
    if (nodal[0].size() != m.nodes.size() || used == 0 || !std::isfinite(used)) return x;
    const double s = used / m.unitScale;
    return Vec3{x.x + s * nodal[0][std::size_t(n)], x.y + s * nodal[1][std::size_t(n)], x.z + s * nodal[2][std::size_t(n)]};
}

Vec3 Deformation3::at(const Mesh3& m, int prism, const std::array<double, 3>& ref, const Vec3& x) const
{
    if (nodal[0].size() != m.nodes.size() || used == 0 || !std::isfinite(used) || prism < 0 || prism >= int(m.prisms.size())) return x;
    // The linear prism's six: the triangle's (1 - ξ - η, ξ, η) times
    // (1 - ζ) below, ζ above.
    const double l[3] = {1 - ref[0] - ref[1], ref[0], ref[1]}, z = ref[2];
    const std::array<int, 6>& g = m.prisms[std::size_t(prism)];
    Vec3 d{0, 0, 0};
    for (int k = 0; k < 6; ++k) {
        const double w = l[k % 3] * (k < 3 ? 1 - z : z);
        const std::size_t n = std::size_t(g[std::size_t(k)]);
        d.x += w * nodal[0][n];
        d.y += w * nodal[1][n];
        d.z += w * nodal[2][n];
    }
    const double s = used / m.unitScale;
    return Vec3{x.x + s * d.x, x.y + s * d.y, x.z + s * d.z};
}

Deformation3 deformation3(const Solution3& s, const std::array<Expression, 3>& u, std::optional<double> scale)
{
    Deformation3 out;
    const Mesh3& m = s.mesh();
    for (int c = 0; c < 3; ++c) {
        if (!u[std::size_t(c)].isValid()) {
            out.error = u[std::size_t(c)].error();
            return out;
        }
        out.nodal[std::size_t(c)] = nodalValues(s, u[std::size_t(c)]);
        for (double& v : out.nodal[std::size_t(c)])
            if (!std::isfinite(v)) v = 0;
    }
    for (std::size_t n = 0; n < m.nodes.size(); ++n)
        out.largest = std::max(out.largest, std::sqrt(out.nodal[0][n] * out.nodal[0][n] + out.nodal[1][n] * out.nodal[1][n]
                                                      + out.nodal[2][n] * out.nodal[2][n]));
    if (scale) {
        out.used = std::isfinite(*scale) ? *scale : 0.0;
    } else if (out.largest > 0 && m.topology) {
        const Box3& b = m.topology->bounds;
        const double side = std::max({b.x1 - b.x0, b.y1 - b.y0, b.z1 - b.z0}) * m.unitScale;
        out.used = 0.1 * side / out.largest;
    }
    return out;
}

// --------------------------------------------------------- Instances

QString studyEnd3(const Solution3& s)
{
    const std::vector<int> times = s.outputTimes();
    const int end = s.endSnapshot();
    if (end < 0 || (!times.empty() && end == times.back())) return {};
    const QString f = formatQuantity(s.snapshotFrequency(end), Dim::of(0, 0, -1));
    if (s.snapshotMode(end))
        return QCoreApplication::translate("Results3", "mode %1 of its last Eigenfrequency step (%2)").arg(s.snapshotModeNumber(end)).arg(f);
    if (s.snapshotFrequencyDomain(end)) return QCoreApplication::translate("Results3", "its Frequency Domain step's %1").arg(f);
    if (s.snapshotAtRest(end)) return QCoreApplication::translate("Results3", "its step at rest's");
    return {};
}

std::optional<double> frequencyAsked3(const QString& text, const Solution3& s, QString* why, bool* hertz)
{
    if (hertz) *hertz = false;
    const Dim hertz3 = Dim::of(0, 0, -1);
    const Scope& scope = s.parameters().scope;
    const bool wavelengths = s.spectral && !s.inHertz;
    auto fail = [why](const QString& said) {
        if (why) *why = said;
        return std::nullopt;
    };
    const Expression e = Expression::compile(text, scope);
    // (A unit of neither: refused, not read as one with a warning - 1 V was
    // taken as 1 m.)
    if (e.isValid() && !e.dim().isNone() && !(e.dim() == Dim::length()) && !(e.dim() == hertz3))
        return fail(QCoreApplication::translate("Results3", "its unit is %1, not a wavelength's nor a frequency's").arg(dimName(e.dim())));
    auto read = [&text, &scope, hertz3](bool length, QString* whyNot) -> std::optional<double> {
        const std::optional<double> v = evaluateConstant(text, scope, length ? Dim::length() : hertz3, whyNot);
        if (v && !(*v > 0)) {
            *whyNot = QCoreApplication::translate("Results3", "it must be more than 0");
            return std::nullopt;
        }
        if (!v) return std::nullopt;
        return length ? 299792458.0 / *v : *v;
    };
    QString whyNot;
    if (e.isValid() && !e.dim().isNone()) {
        if (hertz) *hertz = e.dim() == hertz3;
        const std::optional<double> f = read(e.dim() == Dim::length(), &whyNot);
        return f ? f : fail(whyNot);
    }
    // A plain number: in the study's own kind where it comes near what it
    // solved, else in the other where that does - not the nearest of the
    // spectrum taken without a word for a number a billion times off it.
    const std::optional<double> own = read(wavelengths, &whyNot);
    if (!own) return fail(whyNot);
    double lowest = 0, highest = 0;
    // (The spectrum's alone where it has one: a Frequency Domain step's kHz
    // beside it took 1550 in as 1550 m.)
    for (int i = 0; i < s.snapshotCount(); ++i)
        if (!s.snapshotAtRest(i) && !s.snapshotMode(i) && !(s.spectral && s.snapshotFrequencyDomain(i)) && s.snapshotFrequency(i) > 0) {
            const double f = s.snapshotFrequency(i);
            lowest = lowest > 0 ? std::min(lowest, f) : f;
            highest = std::max(highest, f);
        }
    auto near = [lowest, highest](double f) { return lowest <= 0 || (f >= lowest / 1000 && f <= highest * 1000); };
    if (near(*own)) return own;
    QString whyOther;
    if (const std::optional<double> other = read(!wavelengths, &whyOther); other && near(*other)) return other;
    const QString range = wavelengths ? QCoreApplication::translate("Results3", "%1 to %2")
                                            .arg(formatQuantity(299792458.0 / highest, Dim::length()), formatQuantity(299792458.0 / lowest, Dim::length()))
                                      : QCoreApplication::translate("Results3", "%1 to %2").arg(formatQuantity(lowest, hertz3), formatQuantity(highest, hertz3));
    return fail(QCoreApplication::translate("Results3", "a number with no unit, as a wavelength (%1) or a frequency (%2) far from those solved (%3): "
                                                        "write its unit, as %4")
                    .arg(formatQuantity(e.constant(), Dim::length()), formatQuantity(e.constant(), hertz3), range,
                         wavelengths ? QStringLiteral("1550[nm]") : QStringLiteral("2[GHz]")));
}

int spectralSnapshotNear3(const Solution3& s, double f, bool withHarmonics)
{
    // The kind by ratio - the spectrum's or the Frequency Domain step's (in
    // absolute hertz the solid's 3 kHz was nearer 400 MHz than 1 GHz) -,
    // then within it the nearest in hertz, as over a spectrum alone (by
    // ratio 1.45 GHz went to 2 GHz of 1, 2 and 3).
    int nearest[2] = {-1, -1};
    double ratio[2] = {0, 0};
    auto kindOf = [&s, withHarmonics](int i) {
        if (s.snapshotAtRest(i) || s.snapshotMode(i) || !(s.snapshotFrequency(i) > 0)) return -1;
        if (s.snapshotFrequencyDomain(i)) return withHarmonics ? 1 : -1;
        return 0;
    };
    for (int i = 0; i < s.snapshotCount(); ++i) {
        const int g = kindOf(i);
        if (g < 0) continue;
        const double d = std::abs(std::log(s.snapshotFrequency(i) / f));
        if (nearest[g] < 0 || d < ratio[g]) {
            nearest[g] = i;
            ratio[g] = d;
        }
    }
    const int g = nearest[1] >= 0 && (nearest[0] < 0 || ratio[1] < ratio[0]) ? 1 : 0;
    if (nearest[g] < 0) return -1;
    int k = -1;
    double best = 0;
    for (int i = 0; i < s.snapshotCount(); ++i) {
        if (kindOf(i) != g) continue;
        const double d = std::abs(s.snapshotFrequency(i) - f);
        if (k < 0 || d < best) {
            k = i;
            best = d;
        }
    }
    return k;
}

int lastAtRest3(const Solution3& s)
{
    for (int i = s.snapshotCount() - 1; i >= 0; --i)
        if (s.snapshotAtRest(i)) return i;
    return -1;
}

std::vector<Instance3> instances3(const Solutions3& set, bool all, int point, const QString& time, QString* error)
{
    std::vector<Instance3> out;
    if (set.empty()) return out;
    const bool swept = set.size() > 1;
    auto add = [&out, &set, swept, all](int p, int snapshot) {
        const Solution3& s = *set[std::size_t(p)];
        Instance3 in;
        in.point = p;
        in.snapshot = snapshot;
        in.time = snapshot >= 0 ? s.snapshotTime(snapshot) : 0;
        if (all) {
            QStringList label;
            if (swept) label << s.label;
            // (Each snapshot by its own step's kind: a mode by its number, a
            // Frequency Domain step's by its frequency, in time by its time.)
            const bool mode = snapshot >= 0 && s.snapshotMode(snapshot);
            // (A Frequency Domain step's beside a spectrum too: by its
            // frequency, not as a wavelength.)
            const bool harmonic = snapshot >= 0 && !mode && s.snapshotFrequencyDomain(snapshot);
            const bool rest = snapshot >= 0 && s.snapshotAtRest(snapshot);
            if (snapshot >= 0 && s.timeDependent && !mode && !harmonic && !rest) label << QStringLiteral("t = %1").arg(formatQuantity(in.time, Dim::of(0, 0, 1)));
            if ((snapshot >= 0 && !rest && s.spectral && s.inHertz) || harmonic)
                label << QStringLiteral("f = %1").arg(formatQuantity(s.snapshotFrequency(snapshot), Dim::of(0, 0, -1)));
            else if (snapshot >= 0 && !rest && s.spectral)
                label << QStringLiteral("λ = %1").arg(formatQuantity(299792458.0 / s.snapshotFrequency(snapshot), Dim::length()));
            // (A step at rest's among modes or frequencies: said so.)
            if (rest) label << QCoreApplication::translate("Results3", "at rest");
            if (mode)
                label << QCoreApplication::translate("Results3", "mode %1 (%2)").arg(s.snapshotModeNumber(snapshot)).arg(formatQuantity(s.snapshotFrequency(snapshot), Dim::of(0, 0, -1)));
            in.label = label.join(QLatin1String(", "));
        }
        out.push_back(in);
    };
    if (all) {
        for (int p = 0; p < int(set.size()); ++p) {
            const int n = set[std::size_t(p)]->snapshotCount();
            if (n == 0) add(p, -1);
            for (int i = 0; i < n; ++i) add(p, i);
        }
        return out;
    }
    const int p = point <= 0 || point > int(set.size()) ? int(set.size()) - 1 : point - 1;
    const Solution3& s = *set[std::size_t(p)];
    // (None asked: the one the study shows at its end.)
    int snapshot = s.snapshotCount() > 0 ? s.endSnapshot() : -1;
    if (!time.trimmed().isEmpty() && s.snapshotCount() > 0 && s.spectral) {
        // (Over wavelengths: the one nearest a wavelength or a frequency, by
        // its unit - a plain number an RF solve's frequency -; a step at
        // rest's after them is none, its 0 Hz not a frequency asked.)
        QString why;
        bool hertz = false;
        const std::optional<double> f = frequencyAsked3(time, s, &why, &hertz);
        if (!f) {
            if (error)
                *error = s.inHertz ? QCoreApplication::translate("Results3", "the frequency %1: %2").arg(time, why)
                                   : QCoreApplication::translate("Results3", "the wavelength %1: %2").arg(time, why);
            return out;
        }
        snapshot = spectralSnapshotNear3(s, *f, hertz);
        add(p, snapshot);
        return out;
    }
    if (!time.trimmed().isEmpty() && s.snapshotCount() > 0) {
        QString why;
        const std::optional<double> t = evaluateConstant(time, s.parameters().scope, Dim::of(0, 0, 1), &why);
        if (!t) {
            if (error) *error = QCoreApplication::translate("Results3", "the time %1: %2").arg(time, why);
            return out;
        }
        snapshot = s.snapshotAt(*t);
    }
    add(p, snapshot);
    return out;
}

Solution3* select3(const Solutions3& set, const Instance3& at)
{
    if (at.point < 0 || at.point >= int(set.size()) || !set[std::size_t(at.point)]) return nullptr;
    Solution3* s = set[std::size_t(at.point)].get();
    if (at.snapshot >= 0) s->select(at.snapshot);
    return s;
}

// ------------------------------------------------------- Derived values

namespace {

QString tr3(const char* text)
{
    return QCoreApplication::translate("Results3", text);
}

/// The space a solution's points are mapped by: its highest order's (an
/// order 2 one curved where its triangle is), null without a field.
const Space3* mapSpace(const Solution3& s)
{
    const Space3* best = nullptr;
    for (const Field3& f : s.fields())
        if (f.space && (!best || f.space->order() > best->order())) best = f.space.get();
    return best;
}

/// Gauss's 3 points on [0, 1]: where, and their weights.
constexpr double GaussAt[3] = {0.5 - 0.3872983346207417, 0.5, 0.5 + 0.3872983346207417};
constexpr double GaussWeight[3] = {5.0 / 18, 8.0 / 18, 5.0 / 18};

} // namespace

std::optional<double> evaluateAt3(const Solution3& s, const Expression& e, const Vec3& x)
{
    if (!e.isValid()) return std::nullopt;
    PointEvaluator3 ev(s);
    if (!ev.at(x)) return std::nullopt;
    const double v = ev.eval(e);
    if (!std::isfinite(v)) return std::nullopt;
    return v;
}

Over3 over3(const Solution3& s, const Expression& e, Level level, const QVector<int>& picked)
{
    Over3 o;
    const Space3* sp = mapSpace(s);
    if (!sp || !e.isValid()) return o;
    const Mesh3& m = s.mesh();
    const Topology3& topo = s.topology();
    const QSet<int> on(picked.begin(), picked.end());
    PointEvaluator3 ev(s);
    auto take = [&o](double w, double v) {
        if (!std::isfinite(v)) return;
        o.integral += w * v;
        o.measure += w;
        o.min = std::min(o.min, v);
        o.max = std::max(o.max, v);
        o.any = true;
    };
    auto extreme = [&o](double v) {
        if (!std::isfinite(v)) return;
        o.min = std::min(o.min, v);
        o.max = std::max(o.max, v);
    };
    if (level == Level::Domain) {
        const PrismRule& rule = prismRule(4, 3);
        static const double corner[6][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 0, 1}, {0, 1, 1}};
        for (int p = 0; p < int(m.prisms.size()); ++p) {
            if (!on.contains(m.domain[std::size_t(p)])) continue;
            for (const auto& q : rule.points) {
                const Space3::Map map = sp->map(p, q[0], q[1], q[2]);
                ev.at(p, q[0], q[1], q[2], map.x);
                take(q[3] * std::abs(map.det), ev.eval(e));
            }
            for (const auto& c : corner) {
                ev.at(p, c[0], c[1], c[2]);
                extreme(ev.eval(e));
            }
        }
        return o;
    }
    if (level == Level::Boundary) {
        // Each of the mesh's faces on a face picked, read on the side behind
        // it (in front where nothing is behind, or it is not defined there).
        for (int fi = 0; fi < int(m.faces.size()); ++fi) {
            const int face = m.faces[std::size_t(fi)].face;
            if (!on.contains(face)) continue;
            const Topology3::Face& tf = topo.faces[std::size_t(face)];
            for (int side : {tf.back, tf.front}) {
                if (side < 0) continue;
                const std::vector<Space3::FacePoint> points = sp->facePoints(fi, 4, side);
                bool defined = false;
                std::vector<std::pair<double, double>> got;
                for (const Space3::FacePoint& fp : points) {
                    if (fp.prism < 0) continue;
                    ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
                    const double v = ev.eval(e);
                    defined = defined || std::isfinite(v);
                    got.emplace_back(fp.weight, v);
                }
                if (!defined) continue;
                for (const auto& [w, v] : got) take(w, v);
                break;
            }
        }
        return o;
    }
    if (level == Level::Edge) {
        // Each edge picked, segment by segment of its polyline, by Gauss's
        // three points, each found in the mesh.
        const double k = topo.unitScale;
        for (int edge : picked) {
            if (edge < 0 || edge >= int(topo.edges.size())) continue;
            const std::vector<Vec3> line = topo.edgePolyline(edge);
            for (std::size_t i = 0; i + 1 < line.size(); ++i) {
                const Vec3 a = line[i], b = line[i + 1];
                const double length = k * std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y) + (b.z - a.z) * (b.z - a.z));
                for (int g = 0; g < 3; ++g) {
                    const double t = GaussAt[g];
                    const Vec3 x{k * (a.x + t * (b.x - a.x)), k * (a.y + t * (b.y - a.y)), k * (a.z + t * (b.z - a.z))};
                    if (ev.at(x)) take(GaussWeight[g] * length, ev.eval(e));
                }
                for (const Vec3& end : {a, b})
                    if (ev.at(Vec3{k * end.x, k * end.y, k * end.z})) extreme(ev.eval(e));
            }
        }
        return o;
    }
    return o;
}

DerivedResult evaluateDerived3(const Solution3& s, const Node& node)
{
    DerivedResult out;
    const QString type = node.type;
    const QString unitText = node.text(QStringLiteral("unit"));
    auto add = [&](const QString& name, double value, const Dim& dim, const QString& expression = {}) {
        QString warning;
        DisplayUnit unit = displayUnit(unitText, dim, &warning);
        if (unit.name.isEmpty() && unitText.trimmed().isEmpty() && !expression.isEmpty()) unit = quotientUnit(expression, dim, s.scope());
        out.values << DerivedValue{name, value, dim, shown(value, dim, unit)};
        if (!warning.isEmpty() && out.error.isEmpty()) out.error = warning;
    };
    if (type == QLatin1String("global")) {
        QStringList problems;
        for (const QString& raw : node.text(QStringLiteral("expression")).split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            const NamedExpression item = namedExpression(raw);
            if (item.expression.isEmpty()) continue;
            const Expression e = Expression::compile(item.expression, s.scope());
            if (!e.isValid()) {
                problems << tr3("%1: %2").arg(item.expression, e.error());
                continue;
            }
            if (!e.isConstant()) {
                problems << tr3("%1 varies over the model: evaluate it at a point, or integrate it").arg(item.expression);
                continue;
            }
            add(item.name, e.constant(), e.dim(), item.expression);
        }
        if (!problems.isEmpty()) out.error = problems.join(QLatin1String("; "));
        return out;
    }
    if (type == QLatin1String("integral") || type == QLatin1String("average") || type == QLatin1String("maximum")
        || type == QLatin1String("minimum")) {
        const QString text = node.text(QStringLiteral("expression"));
        const Expression e = Expression::compile(text, s.scope());
        if (!e.isValid()) {
            out.error = tr3("%1: %2").arg(text, e.error());
            return out;
        }
        const Level level = levelOf(node.text(QStringLiteral("level")));
        QString why;
        const QVector<int> picked = resolveSelection3(s.topology(), s.model(), level, node.selection(), &why);
        if (!why.isEmpty()) {
            out.error = why;
            return out;
        }
        const Over3 o = over3(s, e, level, picked);
        if (!o.any) {
            out.error = tr3("%1 is defined on none of them").arg(text);
            return out;
        }
        const Dim measure = level == Level::Edge ? Dim::length() : level == Level::Boundary ? Dim::area() : Dim::of(3);
        if (type == QLatin1String("integral")) add(text, o.integral, e.dim() * measure);
        else if (type == QLatin1String("average")) add(text, o.integral / o.measure, e.dim(), text);
        else if (type == QLatin1String("maximum")) add(text, o.max, e.dim(), text);
        else add(text, o.min, e.dim(), text);
        return out;
    }
    if (type == QLatin1String("pointeval")) {
        const QString text = node.text(QStringLiteral("expression"));
        const Expression e = Expression::compile(text, s.scope());
        if (!e.isValid()) {
            out.error = tr3("%1: %2").arg(text, e.error());
            return out;
        }
        const double k = s.topology().unitScale;
        std::vector<Vec3> where;   // the geometry's unit
        if (node.text(QStringLiteral("where")) == QLatin1String("points")) {
            QString why;
            for (int p : resolveSelection3(s.topology(), s.model(), Level::Point, node.selection(), &why))
                if (p >= 0 && p < int(s.topology().points.size())) where.push_back(s.topology().points[std::size_t(p)].position);
            if (!why.isEmpty()) out.error = why;
        } else {
            for (const QJsonValue& v : node.value(QStringLiteral("coordinates3")).toArray()) {
                const QJsonArray row = v.toArray();
                double c[3] = {0, 0, 0};
                bool ok = true;
                for (int i = 0; i < 3 && ok; ++i) {
                    const QString t = row.at(i).isDouble() ? formatNumber(row.at(i).toDouble(), 15) : row.at(i).toString();
                    Expression::Options options;
                    options.lengthUnit = k;
                    options.numbersAreLengths = true;
                    const Expression ce = Expression::compile(t.trimmed().isEmpty() ? QStringLiteral("0") : t, s.parameters().scope, options);
                    if (!ce.isValid() || !ce.isConstant()) {
                        out.error = tr3("the coordinate %1: %2").arg(t, ce.isValid() ? tr3("not a constant") : ce.error());
                        ok = false;
                        break;
                    }
                    c[i] = ce.constant();
                }
                if (ok) where.push_back(Vec3{c[0], c[1], c[2]});
            }
        }
        for (const Vec3& p : where) {
            const QString name = tr3("%1 at (%2, %3, %4)").arg(text, formatNumber(p.x, 6), formatNumber(p.y, 6), formatNumber(p.z, 6));
            const std::optional<double> v = evaluateAt3(s, e, Vec3{k * p.x, k * p.y, k * p.z});
            if (!v) {
                if (out.error.isEmpty()) out.error = tr3("%1 is in no domain where it is defined").arg(name);
                continue;
            }
            add(name, *v, e.dim(), text);
        }
        return out;
    }
    out.error = tr3("%1: a %2 is not evaluated in 3D").arg(node.name(), node.kind() ? node.kind()->title : node.type);
    return out;
}

} // namespace qucs_s::fem
