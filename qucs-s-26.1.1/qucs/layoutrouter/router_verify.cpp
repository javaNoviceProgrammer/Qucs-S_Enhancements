/*
 * router_verify.cpp - the routes checked on the shapes drawn
 *                     (router_verify.h); booleans by Clipper, which
 *                     gdstk carries
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "router_verify.h"

#include <clipper/clipper.hpp>

#include <QElapsedTimer>
#include <QHash>
#include <QPointF>
#include <QRegularExpression>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numbers>
#include <numeric>
#include <set>

namespace qucs_s::router {

namespace {

using ClipperLib::Path;
using ClipperLib::Paths;

Path pathOf(const Poly& p)
{
    Path out;
    out.reserve(p.size());
    for (const Pt& q : p) out.push_back(ClipperLib::IntPoint(q.x, q.y));
    return out;
}

Poly polyOfPath(const Path& p)
{
    Poly out;
    out.reserve(p.size());
    for (const ClipperLib::IntPoint& q : p) out.push_back({Coord(q.X), Coord(q.Y)});
    return out;
}

Paths unionOf(const std::vector<Poly>& polys)
{
    ClipperLib::Clipper c;
    for (const Poly& q : polys) c.AddPath(pathOf(q), ClipperLib::ptSubject, true);
    Paths out;
    c.Execute(ClipperLib::ctUnion, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    return out;
}

// A sliver along a 45° edge: the rounding of an offset there (Clipper's
// integer points), no shape of its own - a slanted edge, and thinner than
// two units (twice its area over its perimeter). With \a anyEdge, slanted
// or not: an offset of a shape with 45° edges rounds its other vertices too.
bool roundingSliver(const Poly& q, bool anyEdge = false)
{
    bool slanted = false;
    double perimeter = 0;
    for (std::size_t i = 0; i < q.size(); ++i) {
        const Pt& u = q[i];
        const Pt& w = q[(i + 1) % q.size()];
        slanted = slanted || (u.x != w.x && u.y != w.y);
        perimeter += std::hypot(double(w.x - u.x), double(w.y - u.y));
    }
    return (slanted || anyEdge) && perimeter > 0 && 2 * std::abs(area2(q)) / 2 / perimeter < 2;
}

// The least width of a convex polygon: over its edges, how far its farthest
// vertex is from the edge's line.
double convexWidth(const Poly& q)
{
    double least = std::numeric_limits<double>::max();
    for (std::size_t i = 0; i < q.size(); ++i) {
        const Pt& a = q[i];
        const Pt& b = q[(i + 1) % q.size()];
        const double ex = double(b.x - a.x), ey = double(b.y - a.y), len = std::hypot(ex, ey);
        if (len <= 0) continue;
        double far = 0;
        for (const Pt& v : q) far = std::max(far, std::abs(ex * double(v.y - a.y) - ey * double(v.x - a.x)) / len);
        least = std::min(least, far);
    }
    return least;
}

// Whether \a q is an axis-parallel rectangle (as a box's polygon is).
bool isRectangle(const Poly& q)
{
    if (q.size() != 4) return false;
    for (std::size_t i = 0; i < 4; ++i) {
        const Pt& a = q[i];
        const Pt& b = q[(i + 1) % 4];
        if (a.x != b.x && a.y != b.y) return false;
    }
    return true;
}

Paths difference(const Paths& a, const std::vector<const Poly*>& b)
{
    if (b.empty()) return a;
    ClipperLib::Clipper c;
    c.AddPaths(a, ClipperLib::ptSubject, true);
    for (const Poly* q : b) c.AddPath(pathOf(*q), ClipperLib::ptClip, true);
    Paths out;
    c.Execute(ClipperLib::ctDifference, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    return out;
}

double overlapArea(const Poly& a, const Poly& b)
{
    ClipperLib::Clipper c;
    c.AddPath(pathOf(a), ClipperLib::ptSubject, true);
    c.AddPath(pathOf(b), ClipperLib::ptClip, true);
    Paths out;
    c.Execute(ClipperLib::ctIntersection, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    double area = 0;
    for (const Path& q : out) area += ClipperLib::Area(q);
    return std::abs(area);
}

Paths shrunkPaths(const std::vector<Poly>& polys, Coord by)
{
    ClipperLib::Clipper c;
    for (const Poly& q : polys) c.AddPath(pathOf(q), ClipperLib::ptSubject, true);
    Paths joined;
    c.Execute(ClipperLib::ctUnion, joined, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    if (by <= 0 || joined.empty()) return joined;
    ClipperLib::ClipperOffset o;
    o.AddPaths(joined, ClipperLib::jtMiter, ClipperLib::etClosedPolygon);
    Paths out;
    o.Execute(out, -double(by));
    return out;
}

std::vector<Poly> polysOf(const Paths& paths)
{
    std::vector<Poly> out;
    out.reserve(paths.size());
    for (const Path& q : paths) out.push_back(polyOfPath(q));
    return out;
}

QString micro(double um)
{
    return QString::number(um, 'f', 3).remove(QRegularExpression(QStringLiteral("\\.?0+$")));
}

struct MetalMap {
    std::vector<std::vector<int>> onPlane;     // shape indices
    std::vector<BoxIndex> index;               // their bounds, by plane
    std::vector<Box> bounds;
    std::vector<int> root;                     // piece
    std::vector<int> owner;                    // by piece: the net, or -1
    std::vector<int> padOf;                    // by shape: the net whose terminal is on it, or -1
    std::vector<int> joinedOf;                 // by shape: its shapes joined on its metal, in joined
    std::vector<std::vector<int>> joined;
};

MetalMap readMetal(const Problem& p)
{
    MetalMap m;
    const int planes = int(p.tech.metals.size());
    const int ns = int(p.metal.size());
    m.onPlane.assign(std::size_t(planes), {});
    m.index.assign(std::size_t(planes), BoxIndex());
    m.bounds.resize(std::size_t(ns));
    m.root.resize(std::size_t(ns));
    std::iota(m.root.begin(), m.root.end(), 0);
    const std::function<int(int)> find = [&](int a) {
        while (m.root[std::size_t(a)] != a) a = m.root[std::size_t(a)] = m.root[std::size_t(m.root[std::size_t(a)])];
        return a;
    };
    const auto unite = [&](int a, int b) {
        a = find(a);
        b = find(b);
        if (a != b) m.root[std::size_t(std::max(a, b))] = std::min(a, b);
    };
    for (int s = 0; s < ns; ++s) {
        m.bounds[std::size_t(s)] = boundsOf(p.metal.at(s).outline);
        if (p.metal.at(s).layer >= 0 && p.metal.at(s).layer < planes) m.onPlane[std::size_t(p.metal.at(s).layer)].push_back(s);
    }
    for (int l = 0; l < planes; ++l) {
        std::vector<Box> boxes;
        for (int s : m.onPlane[std::size_t(l)]) boxes.push_back(m.bounds[std::size_t(s)]);
        m.index[std::size_t(l)].build(boxes);
        for (std::size_t i = 0; i < boxes.size(); ++i)
            m.index[std::size_t(l)].query(boxes[i], [&](int j) {
                if (std::size_t(j) <= i) return true;
                const int a = m.onPlane[std::size_t(l)][i], b = m.onPlane[std::size_t(l)][std::size_t(j)];
                if (find(a) != find(b) && polyDistance(p.metal.at(a).outline, p.metal.at(b).outline) == 0) unite(a, b);
                return true;
            });
    }
    for (const Shape& cut : p.cuts) {
        if (cut.layer < 0 || cut.layer >= p.tech.vias.size()) continue;
        const int lo = p.tech.vias.at(cut.layer).lower;
        const Box cb = boundsOf(cut.outline);
        int below = -1, above = -1;
        for (int side = 0; side < 2; ++side) {
            const int l = lo + side;
            m.index[std::size_t(l)].query(cb, [&](int j) {
                const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                if (polyDistance(cut.outline, p.metal.at(s).outline) == 0) (side ? above : below) = s;
                return (side ? above : below) < 0;
            });
        }
        if (below >= 0 && above >= 0) unite(below, above);
    }
    for (int s = 0; s < ns; ++s) m.root[std::size_t(s)] = find(s);
    m.owner.assign(std::size_t(ns), -1);
    m.padOf.assign(std::size_t(ns), -1);
    // As the router has it: every piece under a terminal's point is its
    // net's; the shapes of the piece the terminal is (its metal's, else the
    // lowest metal's) are its pad.
    for (int n = 0; n < p.nets.size(); ++n)
        for (const Terminal& t : p.nets.at(n).terminals) {
            std::vector<int> under;
            for (int l = 0; l < planes; ++l) {
                if (t.metal >= 0 && t.metal != l) continue;
                m.index[std::size_t(l)].query(Box{t.at.x, t.at.y, t.at.x, t.at.y}, [&](int j) {
                    const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                    if (inside(p.metal.at(s).outline, t.at)) under.push_back(s);
                    return true;
                });
            }
            for (int s : under) {
                if (m.owner[std::size_t(m.root[std::size_t(s)])] < 0) m.owner[std::size_t(m.root[std::size_t(s)])] = n;
                if (m.root[std::size_t(s)] == m.root[std::size_t(under.front())]) m.padOf[std::size_t(s)] = n;
            }
        }
    std::map<std::pair<int, int>, int> group;   // (piece, metal)
    m.joinedOf.assign(std::size_t(ns), -1);
    for (int s = 0; s < ns; ++s) {
        const int l = p.metal.at(s).layer;
        if (l < 0 || l >= planes) continue;
        const auto [it, added] = group.emplace(std::pair{m.root[std::size_t(s)], l}, int(m.joined.size()));
        if (added) m.joined.emplace_back();
        m.joined[std::size_t(it->second)].push_back(s);
        m.joinedOf[std::size_t(s)] = it->second;
    }
    return m;
}

int ownerOf(const MetalMap& m, int shape)
{
    return m.owner[std::size_t(m.root[std::size_t(shape)])];
}


// The design rule of \a type a value comes from, by name: the one on \a layer
// (a metal's or a via's name, or a via's layer) whose minimum it is; empty
// when none is (the value is the technology's own).
QString ruleOf(const Technology& t, const QString& type, const QStringList& layers, double value)
{
    for (const DesignRule& r : t.rules)
        if (r.type == type && r.other.isEmpty() == (type != QLatin1String("enclosure") && type != QLatin1String("inclusion")) && std::abs(r.min - value) <= 1e-9
            && layers.contains(r.layer, Qt::CaseInsensitive))
            return r.name;
    return {};
}

// The parts of \a metal, joined, that are \a from units wide or more, of
// \a keep less \a less: what a wide_spacing rule from that width is measured
// from, not the narrow lines that run on from them. The metal is opened: its
// edges offset in by half the width (a unit less, for rounding) and the core
// left offset out again, both with Clipper's miter join. So metal at 45° is
// as wide as it is across its edges, and the core's corners grown back are
// cut where the miter would reach past twice the offset - not quite as
// KLayout's sizing cuts them, which can differ where a 45° line meets
// metal along x or y.
std::vector<Poly> wideParts(const Paths& metal, Coord from, const Paths& keep, const Paths& less = {})
{
    const Coord by = std::max<Coord>(0, from / 2 - 1);
    Paths core;
    {
        ClipperLib::Clipper c;
        c.AddPaths(metal, ClipperLib::ptSubject, true);
        Paths joined;
        c.Execute(ClipperLib::ctUnion, joined, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
        if (by <= 0) core = joined;
        else {
            ClipperLib::ClipperOffset o;
            o.AddPaths(joined, ClipperLib::jtMiter, ClipperLib::etClosedPolygon);
            o.Execute(core, -double(by));
        }
    }
    if (core.empty()) return {};
    ClipperLib::ClipperOffset o;
    o.AddPaths(core, ClipperLib::jtMiter, ClipperLib::etClosedPolygon);
    Paths grown;
    o.Execute(grown, double(by + 1));
    ClipperLib::Clipper c;
    c.AddPaths(grown, ClipperLib::ptSubject, true);
    c.AddPaths(keep, ClipperLib::ptClip, true);
    Paths out;
    c.Execute(ClipperLib::ctIntersection, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    if (!less.empty() && !out.empty()) {
        ClipperLib::Clipper d;
        d.AddPaths(out, ClipperLib::ptSubject, true);
        d.AddPaths(less, ClipperLib::ptClip, true);
        Paths rest;
        d.Execute(ClipperLib::ctDifference, rest, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
        out = rest;
    }
    return polysOf(out);
}

// The parts of fixed shape \a s wide by \a from (as wideParts opens metal),
// its shape joined with those it touches on its metal and with its net's new
// metal \a with that touches them (a line along a narrow arm of its pad), as
// a DRC merges them.
std::vector<Poly> shapeWideParts(const Problem& p, const MetalMap& m, int s, Coord from, const std::vector<Poly>& with = {})
{
    Paths all;
    Box joined = m.bounds[std::size_t(s)];
    for (int o : m.joined[std::size_t(m.joinedOf[std::size_t(s)])]) {
        all.push_back(pathOf(p.metal.at(o).outline));
        joined = joined.united(m.bounds[std::size_t(o)]);
    }
    for (const Poly& q : with)
        if (boundsOf(q).meets(joined.grown(1))) all.push_back(pathOf(q));
    return wideParts(all, from, Paths{pathOf(p.metal.at(s).outline)});
}

// Plane \a l's wide_spacing rules that ask more than \a base, as (width,
// spacing) in units, the largest spacing first.
std::vector<std::pair<Coord, Coord>> wideRules(const Problem& p, int l, Coord base)
{
    std::vector<std::pair<Coord, Coord>> out;
    if (l < p.tech.wideSpacing.size())
        for (const auto& [from, spacing] : p.tech.wideSpacing.at(l))
            if (p.units(spacing) > base) out.push_back({p.units(from), p.units(spacing)});
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    return out;
}

// How far the outlines of \a parts come to \a b's (metal of two nets does not
// overlap: where it does, the spacing check says so).
double edgeDistance(const std::vector<Poly>& parts, const Poly& b, Pt* at)
{
    double best2 = std::numeric_limits<double>::max();
    for (const Poly& a : parts)
        for (std::size_t i = 0; i < a.size(); ++i)
            for (std::size_t j = 0; j < b.size(); ++j) {
                Pt where;
                const double d2 = segmentDistance2(a[i], a[(i + 1) % a.size()], b[j], b[(j + 1) % b.size()], &where);
                if (d2 < best2) {
                    best2 = d2;
                    if (at) *at = where;
                }
            }
    return std::sqrt(best2);
}

// The largest of \a rules metal \a a and \a b keep short of, measured from the
// wide part of either to the other (\a partsOf(which, width): a's or b's parts
// that wide; a's within the width of it when \a aJoins, as a fill's), with
// the distance and where; 0: none.
Coord wideShort(const std::vector<std::pair<Coord, Coord>>& rules, const Poly& a, const Poly& b, double tol,
                const std::function<std::vector<Poly>(int, Coord)>& partsOf, double* d, Pt* at, bool aJoins = false)
{
    const Box ab = boundsOf(a), bb = boundsOf(b);
    for (const auto& [from, spacing] : rules) {
        const double gap2 = boxDistance2(aJoins ? ab.grown(from) : ab, bb);
        if (gap2 >= double(spacing) * double(spacing)) continue;
        Pt w1, w2;
        const double d1 = edgeDistance(partsOf(0, from), b, &w1), d2 = edgeDistance(partsOf(1, from), a, &w2);
        // (a unit more: the opened parts reach a unit past the square)
        if (std::min(d1, d2) < double(spacing) - tol - 1) {
            *d = std::min(d1, d2);
            *at = d1 <= d2 ? w1 : w2;
            return spacing;
        }
    }
    return 0;
}

// The largest wide_spacing on plane \a l, units.
Coord widestNeed(const Problem& p, int l)
{
    Coord most = 0;
    if (l < p.tech.wideSpacing.size())
        for (const auto& [from, spacing] : p.tech.wideSpacing.at(l)) most = std::max(most, p.units(spacing));
    return most;
}

// What a rule may call a via: its cut layer, as "3/0" or by the name of any
// via on it.
QStringList namesOf(const Technology& t, const Via& v)
{
    QStringList out{v.layer.text()};
    for (const Via& o : t.vias)
        if (o.layer == v.layer) out << o.name;
    return out;
}

// A metal's spacing to other metal there: the rule's, else the technology's \a base.
Coord spacingOn(const Problem& p, int l, Coord base)
{
    return l < p.tech.metalSpacing.size() ? std::max(base, p.units(p.tech.metalSpacing.at(l))) : base;
}

// Each inclusion rule's region, shrunk by its minimum, as Clipper paths.
std::vector<Paths> regionsOf(const Problem& p)
{
    std::vector<Paths> out;
    for (int r = 0; r < p.tech.inclusions.size(); ++r) {
        std::vector<Poly> in;
        for (const Shape& sh : p.regions)
            if (sh.layer == r) in.push_back(sh.outline);
        out.push_back(shrunkPaths(in, p.units(p.tech.inclusions.at(r).min)));
    }
    return out;
}

// What of \a q lies outside \a region (each piece with some area).
Paths outsidePart(const Poly& q, const Paths& region)
{
    ClipperLib::Clipper c;
    c.AddPath(pathOf(q), ClipperLib::ptSubject, true);
    c.AddPaths(region, ClipperLib::ptClip, true);
    Paths out;
    c.Execute(ClipperLib::ctDifference, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    out.erase(std::remove_if(out.begin(), out.end(), [](const Path& x) { return std::abs(ClipperLib::Area(x)) <= 1; }), out.end());
    return out;
}

// A net's drawn metal: its runs, and each via's landings, by plane; its cuts.
void drawn(const Problem& p, const NetResult& r, int net, std::vector<std::vector<Poly>>* byPlane, std::vector<std::pair<int, Box>>* cuts,
           std::vector<std::pair<int, Box>>* landings)
{
    const int planes = int(p.tech.metals.size());
    byPlane->assign(std::size_t(planes), {});
    const int cls = p.nets.at(net).netClass;
    for (const Run& run : r.runs)
        if (run.metal >= 0 && run.metal < planes)
            for (const Poly& q : run.outlines()) (*byPlane)[std::size_t(run.metal)].push_back(q);
    for (const ViaPlaced& v : r.vias) {
        if (v.via < 0 || v.via >= p.tech.vias.size()) continue;
        const Via& via = p.tech.vias.at(v.via);
        const Coord lo = p.units(p.tech.landing(v.via, via.lower, p.tech.lineOn(cls, via.lower)));
        const Coord up = p.units(p.tech.landing(v.via, via.lower + 1, p.tech.lineOn(cls, via.lower + 1)));
        // The cut, or an array's outline: what vias keep 'spacing' between.
        const Coord cw = p.units(via.outlineWidth()), ch = p.units(via.outlineHeight());
        const Box bl{v.at.x - lo / 2, v.at.y - lo / 2, v.at.x - lo / 2 + lo, v.at.y - lo / 2 + lo};
        const Box bu{v.at.x - up / 2, v.at.y - up / 2, v.at.x - up / 2 + up, v.at.y - up / 2 + up};
        (*byPlane)[std::size_t(via.lower)].push_back(polyOf(bl));
        (*byPlane)[std::size_t(via.lower + 1)].push_back(polyOf(bu));
        if (landings) {
            landings->push_back({via.lower, bl});
            landings->push_back({via.lower + 1, bu});
        }
        if (cuts) cuts->push_back({v.via, Box{v.at.x - cw / 2, v.at.y - ch / 2, v.at.x - cw / 2 + cw, v.at.y - ch / 2 + ch}});
    }
}

QVector<QVector<Poly>> newMetalWith(const Problem& p, const MetalMap& m, const NetResult& r, int net, const std::vector<std::vector<Poly>>& byPlane)
{
    const int planes = int(p.tech.metals.size());
    QVector<QVector<Poly>> out(planes);
    for (int l = 0; l < planes; ++l) {
        const auto& boxes = byPlane[std::size_t(l)];
        if (boxes.empty()) continue;
        Box all;
        for (const Poly& b : boxes) all = all.united(boundsOf(b));
        Paths drawnHere = unionOf(boxes);
        bool filled = false;
        for (const auto& [metal, poly] : r.fills)
            if (metal == l) {
                drawnHere.push_back(pathOf(poly));
                all = all.united(boundsOf(poly));
                filled = true;
            }
        if (filled) {
            ClipperLib::Clipper c;
            c.AddPaths(drawnHere, ClipperLib::ptSubject, true);
            drawnHere.clear();
            c.Execute(ClipperLib::ctUnion, drawnHere, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
        }
        std::vector<const Poly*> own;
        m.index[std::size_t(l)].query(all, [&](int j) {
            const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
            if (ownerOf(m, s) == net) own.push_back(&p.metal.at(s).outline);
            return true;
        });
        for (const Path& q : difference(drawnHere, own)) {
            if (std::abs(ClipperLib::Area(q)) <= 0) continue;
            out[l].append(polyOfPath(q));
        }
    }
    return out;
}

// An edge under this many units is rounding's.
constexpr Coord FewUnits = 10;

// ---- slots: a net's metal nearer to itself, across free space, than the
// notch rule. Measured edge to edge, as a design-rule check does; the fills
// and the check of what is left both go by it, on the metal as it then is.

// A net's metal on a plane: its outlines (a union), and the lines of the 45°
// edges of the shapes it is the union of - x + y, or x - y - : where two of
// them cross on half a unit the union's corner is rounded to a whole one, and
// its edge from there is a unit off its line.
struct NetMetal {
    Paths outlines;
    std::set<std::pair<bool, Coord>> slants;   // whether x + y, and what it is

    void addSlants(const Poly& q)
    {
        for (std::size_t i = 0; i < q.size(); ++i) {
            const Pt &a = q[i], &b = q[(i + 1) % q.size()];
            const Coord dx = b.x - a.x, dy = b.y - a.y;
            if (dx != 0 && std::abs(dx) == std::abs(dy)) slants.insert({dx != dy, dx != dy ? a.x + a.y : a.x - a.y});
        }
    }
    // Whether each edge of \a q is along x or y, or on one of the lines.
    bool onLines(const Poly& q) const
    {
        for (std::size_t i = 0; i < q.size(); ++i) {
            const Pt &a = q[i], &b = q[(i + 1) % q.size()];
            const Coord dx = b.x - a.x, dy = b.y - a.y;
            if (dx == 0 || dy == 0) continue;
            if (std::abs(dx) != std::abs(dy) || !slants.count({dx != dy, dx != dy ? a.x + a.y : a.x - a.y})) return false;
        }
        return true;
    }

    // An edge of the outlines, put back on its line.
    std::pair<Pt, Pt> edge(const ClipperLib::IntPoint& from, const ClipperLib::IntPoint& to) const
    {
        Pt a{Coord(from.X), Coord(from.Y)}, b{Coord(to.X), Coord(to.Y)};
        const Coord dx = b.x - a.x, dy = b.y - a.y;
        if (std::abs(dx) == std::abs(dy) || std::abs(std::abs(dx) - std::abs(dy)) > 2 || std::abs(dx) < FewUnits) return {a, b};
        const bool sum = (dx > 0) != (dy > 0);
        const auto lineOf = [&](Pt p) { return sum ? p.x + p.y : p.x - p.y; };
        for (Coord c : {lineOf(a), lineOf(b), (lineOf(a) + lineOf(b)) / 2})
            if (slants.count({sum, c})) {
                a.x += c - lineOf(a);
                b.x += c - lineOf(b);
                break;
            }
        return {a, b};
    }
};

// An edge of a net's metal on a plane, the metal on its left; whether the
// metal turns away at each end (a convex corner, not a wall), and whether
// the edge there crosses the next on half a unit.
struct Side {
    Pt a, b;
    bool openA = false, openB = false;
    bool halfA = false, halfB = false;
};

struct Slot {
    Side e, f;
    double distance = 0;   // the least between the two (units)
    Poly between;          // round the parts of both that are under the rule
};

QPointF pointOf(Pt p) { return {double(p.x), double(p.y)}; }
double crossOf(QPointF u, QPointF v) { return u.x() * v.y() - u.y() * v.x(); }
double lengthOf(QPointF u) { return std::hypot(u.x(), u.y()); }

std::vector<Side> sidesOf(const NetMetal& metal)
{
    std::vector<Side> out;
    for (const Path& q : metal.outlines) {
        std::vector<Side> ring;
        for (std::size_t i = 0; i < q.size(); ++i) {
            const auto [a, b] = metal.edge(q[i], q[(i + 1) % q.size()]);
            ring.push_back({a, b});
        }
        for (std::size_t i = 0; i < ring.size(); ++i) {
            Side &s = ring[i], &next = ring[(i + 1) % ring.size()];
            s.openB = next.openA = crossOf(pointOf(s.b) - pointOf(s.a), pointOf(next.b) - pointOf(next.a)) > 0;
            s.halfB = next.halfA = s.b != next.a && std::max(std::abs(s.b.x - next.a.x), std::abs(s.b.y - next.a.y)) == 1;
        }
        out.insert(out.end(), ring.begin(), ring.end());
    }
    // (A fill that fits a side at an odd angle exactly may stay an outline of
    // its own: a side there and back is a seam in the metal, no edge of it.)
    std::set<std::array<Coord, 4>> there;
    for (const Side& s : out) there.insert({s.a.x, s.a.y, s.b.x, s.b.y});
    out.erase(std::remove_if(out.begin(), out.end(), [&](const Side& s) { return there.count({s.b.x, s.b.y, s.a.x, s.a.y}) > 0; }), out.end());
    return out;
}

// The point of the segment nearest to \a p.
QPointF nearestOn(QPointF p, QPointF a, QPointF b)
{
    const QPointF d = b - a;
    const double len2 = QPointF::dotProduct(d, d);
    return len2 <= 0 ? a : a + d * std::clamp(QPointF::dotProduct(p - a, d) / len2, 0.0, 1.0);
}

// The part of a-b on the right of the line of \a s, or nothing.
bool clipOutside(const Side& s, QPointF* a, QPointF* b)
{
    const QPointF o = pointOf(s.a), d = pointOf(s.b) - o;
    const double len = lengthOf(d), u = -crossOf(d, *a - o) / len, w = -crossOf(d, *b - o) / len;   // how far outside
    if (std::max(u, w) < 1) return false;   // (nearer is rounding's)
    if (u < 0) *a = *a + (*b - *a) * (u / (u - w));
    if (w < 0) *b = *b + (*a - *b) * (w / (w - u));
    return true;
}

// The part of a-b nearer than \a limit to c-d: the distance to a segment is
// convex along a line. \a at: a point of it that is.
std::pair<QPointF, QPointF> nearPart(QPointF a, QPointF b, QPointF c, QPointF d, QPointF at, double limit)
{
    const auto reach = [&](QPointF end) {
        if (lengthOf(end - nearestOn(end, c, d)) < limit) return end;
        QPointF in = at, out = end;
        for (int i = 0; i < 40 && lengthOf(out - in) > 0.01; ++i) {
            const QPointF mid = (in + out) / 2;
            (lengthOf(mid - nearestOn(mid, c, d)) < limit ? in : out) = mid;
        }
        return in;
    };
    return {reach(a), reach(b)};
}

Poly convexRound(std::vector<Pt> pts)
{
    std::sort(pts.begin(), pts.end(), [](const Pt& a, const Pt& b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    if (pts.size() < 3) return pts;
    Poly hull;
    for (int half = 0; half < 2; ++half) {
        const std::size_t base = hull.size();
        for (const Pt& p : pts) {
            while (hull.size() >= base + 2 && crossOf(pointOf(hull.back()) - pointOf(hull[hull.size() - 2]), pointOf(p) - pointOf(hull.back())) <= 0) hull.pop_back();
            hull.push_back(p);
        }
        hull.pop_back();
        std::reverse(pts.begin(), pts.end());
    }
    return hull;
}

// The slots narrower than \a notch in a net's \a metal: two edges facing each
// other across free space - an opening under 90° between them, as a
// design-rule check takes it - with less than the rule between them at some
// place.
std::vector<Slot> slotsIn(const NetMetal& metal, Coord notch)
{
    std::vector<Slot> out;
    const std::vector<Side> sides = sidesOf(metal);
    std::vector<Box> bounds;
    for (const Side& s : sides) bounds.push_back(boundsOf({s.a, s.b}));
    BoxIndex index;
    index.build(bounds);
    // (45° edges meet on half units, rounded: that much short is the rule)
    const double limit = double(notch) - 0.9;
    // Whether metal stands in the way from p to q: an edge across it, or its
    // middle in metal (from one inner corner of a jog to the other, say, it
    // crosses none).
    const auto inMetal = [&](QPointF p) {
        const ClipperLib::IntPoint at(std::llround(p.x()), std::llround(p.y()));
        bool in = false;
        for (const Path& q : metal.outlines) {
            const int where = ClipperLib::PointInPolygon(at, q);
            if (where < 0) return false;
            if (where > 0) in = !in;
        }
        if (!in) return false;
        bool edge = false;   // (on one, but for rounding)
        index.query(Box{Coord(at.X), Coord(at.Y), Coord(at.X), Coord(at.Y)}.grown(2), [&](int k) {
            edge = lengthOf(p - nearestOn(p, pointOf(sides[std::size_t(k)].a), pointOf(sides[std::size_t(k)].b))) < 1.5;
            return !edge;
        });
        return !edge;
    };
    const auto blocked = [&](QPointF p, QPointF q, std::size_t i, std::size_t j) {
        const QPointF d = q - p;
        const double len = lengthOf(d);
        if (len <= 2) return false;
        bool across = inMetal((p + q) / 2);
        if (across) return true;
        const Box way{Coord(std::floor(std::min(p.x(), q.x()))), Coord(std::floor(std::min(p.y(), q.y()))), Coord(std::ceil(std::max(p.x(), q.x()))), Coord(std::ceil(std::max(p.y(), q.y())))};
        index.query(way, [&](int k) {
            if (std::size_t(k) == i || std::size_t(k) == j) return true;
            const QPointF a = pointOf(sides[std::size_t(k)].a), b = pointOf(sides[std::size_t(k)].b), s = b - a;
            const double sl = lengthOf(s), ua = crossOf(d, a - p) / len, ub = crossOf(d, b - p) / len, up = crossOf(s, p - a) / sl, uq = crossOf(s, q - a) / sl;
            across = std::min(ua, ub) < -1 && std::max(ua, ub) > 1 && std::min(up, uq) < -1 && std::max(up, uq) > 1;
            return !across;
        });
        return across;
    };
    // The shortest way from a-b across to c-d that no metal blocks: looked for
    // between the places where metal begins and ends to stand between the two,
    // a few units aside from those and from the ends of both. Right at them a
    // way along a fill's own edge is open, as long as the rule but for
    // rounding. Untold where a-b is too short to step aside on, as an edge
    // nearly square to the other is: a way off it runs beside it.
    constexpr double Aside = 5, Untold = -1;
    const auto leastOpen = [&](QPointF a, QPointF b, QPointF c, QPointF d, std::size_t i, std::size_t j) {
        const QPointF ab = b - a, cd = d - c;
        const double len = lengthOf(ab), along = QPointF::dotProduct(ab, cd);
        const double step = Aside * len * lengthOf(cd) / std::abs(along);   // (so far along a-b is Aside to the side of a way)
        if (len < 2 * step) return Untold;
        const QPointF inset = cd * std::min(step / lengthOf(cd), 0.5), c1 = c + inset, d1 = d - inset;
        double best = std::numeric_limits<double>::max();
        std::vector<double> at{0, len};
        const auto whole = [](QPointF p) { return Pt{Coord(std::llround(p.x())), Coord(std::llround(p.y()))}; };
        index.query(boundsOf({whole(a), whole(b), whole(c), whole(d)}).grown(2), [&](int k) {
            if (std::size_t(k) == i || std::size_t(k) == j) return true;
            for (const Pt& end : {sides[std::size_t(k)].a, sides[std::size_t(k)].b}) {
                const double s = QPointF::dotProduct(pointOf(end) - a, cd) / along * len;
                if (s > 0 && s < len) at.push_back(s);
            }
            return true;
        });
        std::sort(at.begin(), at.end());
        // (a way of a few units is too short to tell)
        const auto look = [&](double s) {
            const QPointF p = a + ab * (s / len), q = nearestOn(p, c1, d1);
            const double way = lengthOf(q - p);
            if (way > 2 * Aside && way < best && !blocked(p, q, i, j)) best = way;
        };
        for (std::size_t k = 0; k + 1 < at.size(); ++k) {
            const double from = at[k], to = at[k + 1], mid = (from + to) / 2;
            // (too short to step aside on: its middle, if not a rounding's)
            if (to - from < 2 * step) {
                if (to - from > 2) look(mid);
                continue;
            }
            for (double s : {from + step, mid, to - step}) look(s);
        }
        return best;
    };
    for (std::size_t i = 0; i < sides.size(); ++i)
        index.query(bounds[i].grown(notch), [&](int other) {
            const std::size_t j = std::size_t(other);
            if (j <= i) return true;
            const Side &e = sides[i], &f = sides[j];
            if (boxDistance2(bounds[i], bounds[j]) >= limit * limit) return true;
            QPointF e0 = pointOf(e.a), e1 = pointOf(e.b), f0 = pointOf(f.a), f1 = pointOf(f.b);
            const QPointF u = e1 - e0, w = f1 - f0;
            // (square, but for the rounding of the shorter one's ends)
            if (-QPointF::dotProduct(u, w) < 0.4 * std::max(lengthOf(u), lengthOf(w))) return true;
            if (!clipOutside(e, &f0, &f1) || !clipOutside(f, &e0, &e1)) return true;
            // The nearest two points: an end of one, and the other's there.
            double least = std::numeric_limits<double>::max();
            QPointF onE, onF;
            for (int k = 0; k < 4; ++k) {
                const QPointF end = k == 0 ? e0 : k == 1 ? e1 : k == 2 ? f0 : f1, there = k < 2 ? nearestOn(end, f0, f1) : nearestOn(end, e0, e1);
                const double d = lengthOf(end - there);
                if (d >= least) continue;
                least = d;
                onE = k < 2 ? end : there;
                onF = k < 2 ? there : end;
            }
            if (least >= limit) return true;
            const auto [ea, eb] = nearPart(e0, e1, f0, f1, onE, limit);
            const auto [fa, fb] = nearPart(f0, f1, e0, e1, onF, limit);
            // A fill may stand in the nearest way, or that may run along the
            // fill's edge: a slot is what has a way open beside it too, and
            // that is then its distance.
            const bool nearest = least <= 2 || !blocked(onE, onF, i, j);
            const bool tell = std::min(lengthOf(eb - ea), lengthOf(fb - fa)) > 4 * Aside;
            const double there = tell ? leastOpen(ea, eb, fa, fb, i, j) : Untold, back = tell ? leastOpen(fa, fb, ea, eb, i, j) : Untold;
            if (there == Untold && back == Untold) {
                if (!nearest) return true;
            } else {
                const double open = there == Untold ? back : back == Untold ? there : std::min(there, back);
                if (open >= limit + (nearest && least > 2 ? Aside : -Aside)) return true;
                if (!nearest) least = open;
            }
            std::vector<Pt> round;
            for (const QPointF& p : {ea, eb, fa, fb}) round.push_back({Coord(std::llround(p.x())), Coord(std::llround(p.y()))});
            out.push_back({e, f, least, convexRound(round)});
            return true;
        });
    return out;
}

// The room between two facing edges to fill: to where the rest of them is
// the rule apart, measured along y (with \a swapped, along x). Its own edges
// are the two edges' lines and others along x or y, across the slot where
// it has opened to the rule - so that no corner under 90° is left against
// either, as an edge square to a 45° line leaves. Where one ends as the
// other begins and the metal turns away at both (\a corners), it overlaps
// each by \a width: not joined at a corner.
Poly roomBetween(const Side& e, const Side& f, double notch, Coord width, bool swapped, bool* corners)
{
    struct Line {
        double x0, y0, x1, y1;
        bool open0, open1;
        double more0, more1;   // how far a cut at its end goes on, into the metal there
        double slope() const { return (y1 - y0) / (x1 - x0); }
        double at(double x) const { return y0 + (x - x0) * slope(); }
    };
    const auto lineOf = [&](const Side& s) {
        Line l{double(s.a.x), double(s.a.y), double(s.b.x), double(s.b.y), s.openA, s.openB, s.halfA ? 1.0 : 0.0, s.halfB ? 1.0 : 0.0};
        if (swapped) {
            std::swap(l.x0, l.y0);
            std::swap(l.x1, l.y1);
        }
        return l;
    };
    const auto turned = [](const Line& l) { return Line{l.x1, l.y1, l.x0, l.y0, l.open1, l.open0, l.more1, l.more0}; };
    Line low = lineOf(e), top = lineOf(f);
    if (low.x0 == low.x1 || top.x0 == top.x1) return {};
    // (the metal on the left of an edge: under one that runs towards -x)
    if ((low.x1 > low.x0) != swapped) std::swap(low, top);
    if (low.x0 > low.x1) low = turned(low);
    if (top.x0 > top.x1) top = turned(top);
    bool mirroredX = false, mirroredY = false;
    const auto mirror = [](const Line& l) { return Line{-l.x1, l.y1, -l.x0, l.y0, l.open1, l.open0, l.more1, l.more0}; };
    const double w = double(width);
    std::vector<QPointF> at;
    if (std::abs(top.slope() - low.slope()) < 0.02) {
        double x0 = std::max(low.x0 - low.more0, top.x0 - top.more0), x1 = std::min(low.x1 + low.more1, top.x1 + top.more1);
        // One ends where the other begins, or soon after: a box over both
        // corners, so far over each (and as far past it) that the metal is
        // as wide as the line from any inner corner to the next.
        const bool lowFirst = low.x0 < top.x0 && low.x1 < top.x1 && low.open1 && top.open0, topFirst = top.x0 < low.x0 && top.x1 < low.x1 && top.open1 && low.open0;
        if ((x1 <= x0 || (x1 - x0 < w && (lowFirst || topFirst))) && low.y0 == low.y1 && top.y0 == top.y1) {
            const double over = std::ceil(w / std::numbers::sqrt2), left = std::min(x0, x1) - over, right = std::max(x0, x1) + over;
            *corners = true;
            at = {{left, low.y0 - over}, {right, low.y0 - over}, {right, top.y0 + over}, {left, top.y0 + over}};
        } else {
            if (x1 <= x0) return {};
            at = {{x0, low.at(x0)}, {x1, low.at(x1)}, {x1, top.at(x1)}, {x0, top.at(x0)}};
        }
    } else {
        // Turned so that the slot opens towards +x and the flatter is below.
        if (top.slope() < low.slope()) {
            mirroredX = true;
            low = mirror(low);
            top = mirror(top);
        }
        if (std::abs(top.slope()) < std::abs(low.slope())) {
            mirroredY = true;
            std::swap(low, top);
            for (Line* l : {&low, &top}) l->y0 = -l->y0, l->y1 = -l->y1;
        }
        const double a = low.slope(), b = top.slope();
        const double tip = low.x0 + (low.at(low.x0) - top.at(low.x0)) / (b - a);
        const bool lowOpens = low.open0 && low.x0 > tip, topOpens = top.open0 && top.x0 > tip;
        double x0 = std::max(tip, top.x0 - top.more0), x1 = tip + notch / (b - a);
        // (a round pad's side is not carried on past its end: the next one is
        // a slot of its own with the other edge)
        if (std::min(std::abs(a), std::abs(std::abs(a) - 1)) > 0.001) x0 = std::max(x0, low.x0);
        if (lowOpens) x1 = std::max(x1, low.x0 + w);
        if (topOpens) x1 = std::max(x1, top.x0 + w);
        x1 = std::min(x1, top.x1 + top.more1);
        if (low.x1 + low.more1 < x1) {
            x1 = low.x1 + low.more1;
            if (topOpens && low.open1 && x1 < top.x0 + w) {
                *corners = true;
                x0 = std::min(x0, x1 - w);
                x1 = std::max(x1, top.x0 + w);
            }
        }
        if (x1 <= x0) return {};
        x0 = std::floor(x0 + 1e-6), x1 = std::ceil(x1 - 1e-6);
        at = {{x0, low.at(x0)}, {x1, low.at(x1)}, {x1, top.at(x1)}};
        if (top.x0 > x0 && top.x0 > tip) at.push_back({top.x0, top.y0}), at.push_back({x0, top.y0});
        else at.push_back({x0, std::max(top.at(x0), low.at(x0))});
    }
    Poly out;
    for (std::size_t i = 0; i < at.size(); ++i) {
        // (rounded into the metal: the 45° ones are on whole units)
        Pt p{Coord(std::llround(at[i].x())), Coord(i < 2 ? std::floor(at[i].y() + 1e-6) : std::ceil(at[i].y() - 1e-6))};
        if (mirroredY) p.y = -p.y;
        if (mirroredX) p.x = -p.x;
        if (swapped) std::swap(p.x, p.y);
        if (out.empty() || out.back() != p) out.push_back(p);
    }
    while (out.size() > 1 && out.front() == out.back()) out.pop_back();
    if (out.size() < 3 || area2(out) == 0) return {};
    orient(&out);
    return out;
}

// What to fill of a slot: measured along y between edges nearer to x, along x
// between ones nearer to y.
Poly roomOf(const Slot& s, Coord notch, Coord width, bool* corners)
{
    const QPointF u = pointOf(s.e.b) - pointOf(s.e.a), v = pointOf(s.f.b) - pointOf(s.f.a);
    const double ul = lengthOf(u), vl = lengthOf(v);
    const bool swapped = std::abs(u.y()) / ul + std::abs(v.y()) / vl > std::abs(u.x()) / ul + std::abs(v.x()) / vl;
    return roomBetween(s.e, s.f, double(notch), width, swapped, corners);
}

// The room \a room of a slot, \a between round its near parts, less what of it
// lies across the net's \a metal from the slot and would be under the line's
// \a width there: a room carries an edge along x or y on past its end, as far
// as the other edge goes, and where the metal turns there, through it, into
// open field, a sliver beside the metal. Such parts go - cut a little into
// the metal, so that the cut, rounded along a 45° edge, is not a unit outside
// it. (A part off the slot that is as wide as the line with the rest of the
// room and the metal round it - a corner a fill before cut off - stays.)
// Left whole, its part outside the metal is \a outside; cut, that is empty.
std::vector<Poly> roomFacing(const Poly& room, const Paths& metal, const Poly& between, Coord width, Paths* outside)
{
    if (room.empty()) return {};
    {
        ClipperLib::Clipper c;
        c.AddPath(pathOf(room), ClipperLib::ptSubject, true);
        c.AddPaths(metal, ClipperLib::ptClip, true);
        c.Execute(ClipperLib::ctDifference, *outside, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    }
    Paths across;
    for (const Path& q : *outside) {
        if (ClipperLib::Area(q) <= 1) continue;   // (as outsidePart leaves them)
        const Poly piece = polyOfPath(q);
        if (boundsOf(piece).meets(boundsOf(between).grown(1)) && polyDistance(piece, between) <= 1) continue;
        // (narrow as the room would be laid, with the metal near it: not all
        // within the opening of the two - none of it when it is so alone)
        const auto uncovered = [&](const Paths& with) {
            double covered = 0;
            for (const Poly& part : wideParts(with, width, Paths{q})) covered += std::abs(double(area2(part))) / 2;
            return std::abs(ClipperLib::Area(q)) - covered > double(width);
        };
        if (!uncovered(Paths{q})) continue;
        Paths near;
        ClipperLib::Clipper c;
        c.AddPaths(metal, ClipperLib::ptSubject, true);
        c.AddPath(pathOf(room), ClipperLib::ptSubject, true);
        c.AddPath(pathOf(polyOf(boundsOf(piece).grown(2 * width + 4))), ClipperLib::ptClip, true);
        c.Execute(ClipperLib::ctIntersection, near, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
        if (uncovered(near)) across.push_back(q);
    }
    if (across.empty()) return {room};
    outside->clear();
    Paths grown;
    ClipperLib::ClipperOffset o;
    o.AddPaths(across, ClipperLib::jtMiter, ClipperLib::etClosedPolygon);
    o.Execute(grown, 2);
    Paths rest;
    ClipperLib::Clipper c;
    c.AddPath(pathOf(room), ClipperLib::ptSubject, true);
    c.AddPaths(grown, ClipperLib::ptClip, true);
    c.Execute(ClipperLib::ctDifference, rest, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    std::vector<Poly> out;
    for (const Path& q : rest)
        if (ClipperLib::Area(q) > 0) {
            Poly piece = polyOfPath(q);
            orient(&piece);
            out.push_back(std::move(piece));
        }
    return out;
}

// What ends the slots in a net's \a metal where the fills along x and y do
// not: the holes nothing half as wide again as the \a notch fits in; and
// between two 45° edges, closed by one edge along x and one along y, the
// corner of those two cut off at 45°, square to the two.
std::vector<Poly> endsOf(const NetMetal& metal, Coord notch)
{
    std::vector<Poly> out;
    for (const Path& q : metal.outlines) {
        if (ClipperLib::Area(q) < 0) {
            Poly hole = polyOfPath(q);
            orient(&hole);
            if (shrunkPaths({hole}, notch * 3 / 4).empty()) {
                out.push_back(hole);
                continue;
            }
        }
        const auto pt = [&](std::size_t i) { return Pt{Coord(q[i % q.size()].X), Coord(q[i % q.size()].Y)}; };
        for (std::size_t i = 0; i < q.size(); ++i) {
            const Pt before = pt(i), a = pt(i + 1), at = pt(i + 2), b = pt(i + 3), after = pt(i + 4);
            const Pt u{a.x - at.x, a.y - at.y}, w{b.x - at.x, b.y - at.y}, in{a.x - before.x, a.y - before.y}, back{after.x - b.x, after.y - b.y};
            // (a unit off 45° at most, as a corner on half a unit leaves them)
            const auto slanted = [](Pt d) { return std::min(std::abs(d.x), std::abs(d.y)) >= FewUnits && std::abs(std::abs(d.x) - std::abs(d.y)) <= 1; };
            if (!slanted(in) || !slanted(back) || (in.x > 0) == (back.x > 0) || (in.y > 0) == (back.y > 0)) continue;
            // (the metal on the left: the free side within a turn to the right)
            if ((u.x != 0 && u.y != 0) || u.x * w.x + u.y * w.y != 0 || crossOf(pointOf(u), pointOf(w)) <= 0) continue;
            const Coord ul = std::abs(u.x) + std::abs(u.y), wl = std::abs(w.x) + std::abs(w.y), far = std::max(ul, wl);
            Poly corner{at, {at.x + u.x / ul * far, at.y + u.y / ul * far}, {at.x + w.x / wl * far, at.y + w.y / wl * far}};
            orient(&corner);
            out.push_back(corner);
        }
    }
    return out;
}

// What squares off the inner corners of a net's \a metal between two 45° edges
// that cross on half a unit: rounded to a whole one the corner is a little
// under 90°, and an outside check has it as a slot of no width. A box over
// each, two of its corners on the two edges' lines a few units out.
std::vector<Poly> halfUnitCorners(const NetMetal& metal)
{
    std::vector<Poly> out;
    const auto sign = [](Coord v) { return Coord(v > 0) - Coord(v < 0); };
    for (const Path& q : metal.outlines)
        for (std::size_t i = 0; i < q.size(); ++i) {
            const ClipperLib::IntPoint &before = q[(i + q.size() - 1) % q.size()], &at = q[i], &after = q[(i + 1) % q.size()];
            const auto [u0, u1] = metal.edge(before, at);
            const auto [w0, w1] = metal.edge(at, after);
            if (u1 == w0) continue;   // (on both lines)
            // Both as they leave the corner, at 45° and square, the free side between them.
            const Pt u{u0.x - u1.x, u0.y - u1.y}, w{w1.x - w0.x, w1.y - w0.y}, a{sign(u.x), sign(u.y)}, b{sign(w.x), sign(w.y)};
            if (std::abs(u.x) != std::abs(u.y) || std::abs(w.x) != std::abs(w.y) || std::min(std::abs(u.x), std::abs(w.x)) < FewUnits) continue;
            if (a.x * b.x + a.y * b.y != 0 || a.x * b.y - a.y * b.x < 0) continue;
            // It opens along y, or along x.
            const bool alongX = a.x == b.x;
            const auto flip = [&](Pt p) { return alongX ? Pt{p.y, p.x} : p; };
            const Pt pu = flip(u1), pw = flip(w0), du = flip(a), dw = flip(b);
            const Coord level = pu.y + du.y * FewUnits, deep = level - du.y * 2 * FewUnits;
            const Coord xu = pu.x + du.x * du.y * (level - pu.y), xw = pw.x + dw.x * dw.y * (level - pw.y);
            const Pt c0 = flip({std::min(xu, xw), std::min(level, deep)}), c1 = flip({std::max(xu, xw), std::max(level, deep)});
            out.push_back(polyOf(Box{c0.x, c0.y, c1.x, c1.y}));
        }
    return out;
}

// A net's metal on a plane as it is drawn: its new shapes \a boxes, its
// \a fills, and its own metal within \a reach of them.
NetMetal metalOf(const Problem& p, const MetalMap& m, int net, int l, const std::vector<Poly>& boxes, const QVector<QPair<int, Poly>>& fills, Coord reach)
{
    NetMetal out;
    ClipperLib::Clipper u;
    const auto add = [&](const Poly& q) {
        u.AddPath(pathOf(q), ClipperLib::ptSubject, true);
        out.addSlants(q);
    };
    Box all;
    for (const Poly& b : boxes) {
        all = all.united(boundsOf(b));
        add(b);
    }
    // (Its own metal near its fills too: a fill along a slot of its own shapes
    //  may end further from the lines than the rule.)
    for (const auto& [metal, poly] : fills)
        if (metal == l) {
            all = all.united(boundsOf(poly));
            add(poly);
        }
    m.index[std::size_t(l)].query(all.grown(reach), [&](int j) {
        const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
        if (ownerOf(m, s) == net) add(p.metal.at(s).outline);
        return true;
    });
    u.Execute(ClipperLib::ctUnion, out.outlines, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    return out;
}

// The slots a net's lines (and their fills) leave on a plane, of its metal
// there \a metal: those its new metal bounds, not its own metal's alone.
std::vector<Slot> slotsOf(const Problem& p, int l, const NetMetal& metal, const std::vector<Poly>& boxes, const QVector<QPair<int, Poly>>& fills)
{
    const Coord notch = p.units(p.tech.notchOn(l));
    if (boxes.empty() || notch <= 0) return {};
    std::vector<Slot> out = slotsIn(metal, notch);
    std::vector<Box> bounds;
    std::vector<const Poly*> added;
    for (const Poly& b : boxes) added.push_back(&b);
    for (const auto& [on, poly] : fills)
        if (on == l) added.push_back(&poly);
    for (const Poly* q : added) bounds.push_back(boundsOf(*q).grown(1));
    out.erase(std::remove_if(out.begin(), out.end(), [&](const Slot& s) {
        const Box b = boundsOf(s.between);
        for (std::size_t i = 0; i < added.size(); ++i)
            if (bounds[i].meets(b) && polyDistance(*added[i], s.between) <= 1) return false;
        return true;
    }), out.end());
    return out;
}

// The slots still open on a plane, for verify() and the router: those over
// each other as one, and none with metal of another net in it (the spacing
// checks have that).
std::vector<Slot> openSlots(const Problem& p, const MetalMap& m, int net, int l, const std::vector<Poly>& boxes, const QVector<QPair<int, Poly>>& fills)
{
    const Coord notch = p.units(p.tech.notchOn(l));
    if (boxes.empty() || notch <= 0) return {};
    std::vector<Slot> out;
    for (Slot& s : slotsOf(p, l, metalOf(p, m, net, l, boxes, fills, notch), boxes, fills)) {
        bool foreign = false;
        m.index[std::size_t(l)].query(boundsOf(s.between), [&](int j) {
            const int k = m.onPlane[std::size_t(l)][std::size_t(j)];
            foreign = foreign || (ownerOf(m, k) != net && overlapArea(s.between, p.metal.at(k).outline) > 0);
            return !foreign;
        });
        if (foreign) continue;
        const auto same = std::find_if(out.begin(), out.end(), [&](const Slot& o) { return overlapArea(o.between, s.between) > 0; });
        if (same == out.end()) out.push_back(std::move(s));
        else {
            std::vector<Pt> both = same->between;
            both.insert(both.end(), s.between.begin(), s.between.end());
            same->between = convexRound(both);
            same->distance = std::min(same->distance, s.distance);
        }
    }
    return out;
}

// Whether \a net may go into the keep-out \a k: named in it, or with a
// terminal inside, where it lets any in.
bool letsIn(const KeepOut& k, const Net& net)
{
    if (k.letThrough == KeepOut::LetThrough::None) return false;
    if (k.except.contains(net.name)) return true;
    return std::any_of(net.terminals.begin(), net.terminals.end(), [&](const Terminal& t) { return inside(k.outline, t.at); });
}

// Whether metal \a q of \a net on plane \a l keeps clear of everything not
// its own: other metal, other nets' \a lines, obstacles and the keep-outs
// that do not let it in.
bool clearOfOthers(const Problem& p, const MetalMap& m, int net, int l, const Poly& q,
                   const std::vector<std::vector<std::pair<int, Poly>>>& lines, const std::vector<Paths>& regions, const Paths& own)
{
    const Box qb = boundsOf(q);
    for (int r = 0; r < p.tech.inclusions.size(); ++r)
        if (p.tech.inclusions.at(r).metal == l && !outsidePart(q, regions[std::size_t(r)]).empty()) return false;
    const Coord toMetal = spacingOn(p, l, p.units(p.tech.toMetal)), toTerminal = spacingOn(p, l, p.units(p.tech.toTerminal));
    const Coord wideMost = widestNeed(p, l);
    // (how far from it what it makes wide reaches: the widest rule's width)
    Coord wideFrom = 0;
    if (l < p.tech.wideSpacing.size())
        for (const auto& [from, spacing] : p.tech.wideSpacing.at(l)) wideFrom = std::max(wideFrom, p.units(from));
    // (what is wide with it: it and the net's metal it joins, within the
    // rule's width of it - metal wide farther off was as wide before it -
    // but its fixed metal, which the router kept clear as wide)
    std::map<Coord, std::vector<Poly>> qParts;
    const auto partsOfQ = [&](Coord from) -> const std::vector<Poly>& {
        auto it = qParts.find(from);
        if (it == qParts.end()) {
            const Path window = pathOf(polyOf(qb.grown(from + 2)));
            Paths near;
            ClipperLib::Clipper c;
            c.AddPaths(own, ClipperLib::ptSubject, true);
            c.AddPath(pathOf(q), ClipperLib::ptSubject, true);
            c.AddPath(window, ClipperLib::ptClip, true);
            c.Execute(ClipperLib::ctIntersection, near, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
            Paths fixed;
            m.index[std::size_t(l)].query(qb.grown(from + 2), [&](int j) {
                const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                if (ownerOf(m, s) == net) fixed.push_back(pathOf(p.metal.at(s).outline));
                return true;
            });
            it = qParts.emplace(from, wideParts(near, from, Paths{pathOf(polyOf(qb.grown(from)))}, fixed)).first;
        }
        return it->second;
    };
    bool ok = true;
    m.index[std::size_t(l)].query(qb.grown(std::max({toMetal, toTerminal, wideMost + wideFrom}) + 1), [&](int j) {
        const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
        if (ownerOf(m, s) == net) return true;
        const Coord need = m.padOf[std::size_t(s)] >= 0 ? toTerminal : toMetal;
        const Poly& o = p.metal.at(s).outline;
        if (boxDistance2(qb, boundsOf(o)) < double(std::max<Coord>(need, 1)) * double(std::max<Coord>(need, 1)) && polyDistance(q, o) < double(std::max<Coord>(need, 1))) ok = false;
        double d;
        Pt at;
        if (ok && wideMost > need) {
            // (the shape with its net's lines and fills so far)
            std::vector<Poly> with;
            const int whose = ownerOf(m, s);
            if (whose >= 0)
                for (const auto& [other, poly] : lines[std::size_t(l)])
                    if (other == whose) with.push_back(poly);
            ok = !wideShort(wideRules(p, l, need), q, o, 0, [&](int which, Coord from) { return which == 0 ? partsOfQ(from) : shapeWideParts(p, m, s, from, with); }, &d, &at, true);
        }
        return ok;
    });
    if (!ok) return false;
    const int mine = p.nets.at(net).netClass;
    for (const auto& [other, poly] : lines[std::size_t(l)]) {
        if (other == net) continue;
        const int theirs = p.nets.at(other).netClass;
        const Coord need = spacingOn(p, l, p.units(std::max({p.tech.classSpacingOn(mine, l), p.tech.classSpacingOn(theirs, l), p.tech.sameLayer})));
        const Coord reach = std::max(need, wideMost > need ? wideMost + wideFrom : 0);
        if (boxDistance2(qb, boundsOf(poly)) >= double(reach) * double(reach)) continue;
        if (polyDistance(q, poly) < double(need)) return false;
        // (their drawn shapes are convex, a line or a landing: wide all over
        // or not at all)
        double d;
        Pt at;
        const double across = convexWidth(poly);
        if (wideMost > need
            && wideShort(wideRules(p, l, need), q, poly, 0,
                         [&](int which, Coord from) { return which == 0 ? partsOfQ(from) : (across >= double(from) ? std::vector<Poly>{poly} : std::vector<Poly>{}); }, &d, &at, true))
            return false;
    }
    for (const Shape& o : p.obstacles) {
        if (o.layer < 0 || o.layer >= p.tech.obstacles.size() || !p.tech.obstacles.at(o.layer).metals.contains(l)) continue;
        const Coord c = p.units(p.tech.obstacles.at(o.layer).clearance);
        if (c > 0 ? polyDistance(q, o.outline) < double(c) : overlapArea(q, o.outline) > 0) return false;
    }
    for (const KeepOut& k : p.keepOuts) {
        if ((!k.metals.isEmpty() && !k.metals.contains(l)) || letsIn(k, p.nets.at(net))) continue;
        if (overlapArea(q, k.outline) > 0) return false;
    }
    return true;
}

} // namespace

void fillNotches(const Problem& p, Result* result)
{
    for (NetResult& r : result->nets) r.fills.clear();
    const int planes = int(p.tech.metals.size());
    bool any = false;
    for (int l = 0; l < planes; ++l) any = any || p.tech.notchOn(l) > 0;
    if (!any) return;
    const MetalMap m = readMetal(p);
    const std::vector<Paths> regions = regionsOf(p);
    // Every net's lines, by plane, as the fills are added.
    std::vector<std::vector<std::pair<int, Poly>>> lines(static_cast<std::size_t>(planes));
    std::vector<std::vector<std::vector<Poly>>> drawnOf(static_cast<std::size_t>(result->nets.size()));
    for (int n = 0; n < result->nets.size() && n < p.nets.size(); ++n) {
        const NetResult& r = result->nets.at(n);
        if (r.status != NetResult::Status::Routed && r.status != NetResult::Status::Kept) continue;
        drawn(p, r, n, &drawnOf[std::size_t(n)], nullptr, nullptr);
        for (int l = 0; l < planes; ++l)
            for (const Poly& b : drawnOf[std::size_t(n)][std::size_t(l)]) lines[std::size_t(l)].push_back({n, b});
    }
    for (int n = 0; n < result->nets.size() && n < p.nets.size(); ++n) {
        if (drawnOf[std::size_t(n)].empty()) continue;
        NetResult& r = result->nets[n];
        for (int l = 0; l < planes; ++l) {
            const Coord width = p.units(p.tech.lineOn(p.nets.at(n).netClass, l));
            const std::vector<Poly>& own = drawnOf[std::size_t(n)][std::size_t(l)];
            const Coord notch = p.units(p.tech.notchOn(l));
            if (own.empty() || notch <= 0) continue;
            // (Again after each: a fill may leave a slot of its own, against
            // a line that soon turns, say.)
            std::vector<Poly> tried;
            for (int round = 0; round < 8; ++round) {
                const NetMetal metal = metalOf(p, m, n, l, own, r.fills, notch);
                std::vector<Poly> fills;
                std::vector<Poly> rooms;
                const auto fits = [&](const Poly& room, const Paths* outside = nullptr) {
                    if (std::find(tried.begin(), tried.end(), room) != tried.end()) return false;
                    tried.push_back(room);
                    // (what of it is new, if any, clear of the others)
                    Paths pieces;
                    if (outside && !outside->empty())
                        pieces = *outside;
                    else {
                        ClipperLib::Clipper c;
                        c.AddPath(pathOf(room), ClipperLib::ptSubject, true);
                        c.AddPaths(metal.outlines, ClipperLib::ptClip, true);
                        c.Execute(ClipperLib::ctDifference, pieces, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
                    }
                    // (wide or not with the whole of it, and what this round
                    // fills already)
                    Paths with = metal.outlines;
                    with.push_back(pathOf(room));
                    for (const Poly& q : rooms) with.push_back(pathOf(q));
                    for (const Poly& q : fills) with.push_back(pathOf(q));
                    const bool clear = std::all_of(pieces.begin(), pieces.end(), [&](const Path& q) {
                        return ClipperLib::Area(q) <= 0 || clearOfOthers(p, m, n, l, polyOfPath(q), lines, regions, with);
                    });
                    return !pieces.empty() && clear;
                };
                // (corner to corner only once the rest is filled: that may
                // be all it takes)
                const std::vector<Slot> found = slotsOf(p, l, metal, own, r.fills);
                for (bool cornersToo : {false, true}) {
                    if (!rooms.empty()) break;
                    for (const Slot& s : found) {
                        bool corners = false;
                        const Poly room = roomOf(s, notch, width, &corners);
                        if (room.empty() || corners != cornersToo) continue;
                        // (the room's part outside the metal, found once)
                        Paths outside;
                        const std::vector<Poly> pieces = roomFacing(room, metal.outlines, s.between, width, &outside);
                        for (const Poly& piece : pieces)
                            if (fits(piece, &outside)) rooms.push_back(piece);
                    }
                }
                // Not ended by now: each fill makes the next slot, a strip at
                // a time, where the metal is a little wider apart than the
                // rule. Its end square across instead, or a hole filled whole.
                if (round >= 3 && !rooms.empty())
                    for (const Poly& whole : endsOf(metal, notch)) {
                        if (std::any_of(rooms.begin(), rooms.end(), [&](const Poly& room) { return overlapArea(room, whole) > 0; }) && fits(whole)) rooms.push_back(whole);
                    }
                if (rooms.empty())
                    for (const Poly& corner : halfUnitCorners(metal))
                        if (std::any_of(own.begin(), own.end(), [&](const Poly& b) { return boundsOf(b).meets(boundsOf(corner)) && polyDistance(b, corner) == 0; }) && fits(corner)) fills.push_back(corner);
                if (rooms.empty() && fills.empty()) break;
                // One fill for those that meet, less the metal they fill to;
                // left over it where that comes out a unit off its line (45°
                // lines cross on half units).
                for (const Path& whole : unionOf(rooms)) {
                    if (ClipperLib::Area(whole) <= 0) continue;
                    const auto tidy = [&](const Path& q) { return ClipperLib::Area(q) > 0 && metal.onLines(polyOfPath(q)); };
                    const Paths pieces = outsidePart(polyOfPath(whole), metal.outlines);
                    if (!pieces.empty() && std::all_of(pieces.begin(), pieces.end(), tidy)) {
                        for (const Path& q : pieces) fills.push_back(polyOfPath(q));
                        continue;
                    }
                    for (const Poly& room : rooms)
                        if (overlapArea(room, polyOfPath(whole)) > 0) fills.push_back(room);
                }
                for (const Poly& fill : fills) {
                    r.fills.append({l, fill});
                    lines[std::size_t(l)].push_back({n, fill});
                }
            }
        }
    }
}

std::vector<Poly> widePartsOf(const std::vector<Poly>& metal, Coord from, const std::vector<Poly>& keep, const std::vector<Poly>& less, const Box& within)
{
    Paths m, k, l;
    for (const Poly& q : metal) m.push_back(pathOf(q));
    if (within.x1 >= within.x0) {
        ClipperLib::Clipper c;
        c.AddPaths(m, ClipperLib::ptSubject, true);
        c.AddPath(pathOf(polyOf(within)), ClipperLib::ptClip, true);
        Paths in;
        c.Execute(ClipperLib::ctIntersection, in, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
        m = in;
    }
    for (const Poly& q : keep) k.push_back(pathOf(q));
    for (const Poly& q : less) l.push_back(pathOf(q));
    return wideParts(m, from, k, l);
}

std::vector<Coord> wideOver(const std::vector<Poly>& metal, const std::vector<Box>& boxes, const std::vector<Coord>& widths)
{
    std::vector<Coord> out(boxes.size(), 0);
    Paths all;
    for (const Poly& q : metal) all.push_back(pathOf(q));
    for (const Coord from : widths) {
        const std::vector<Poly> parts = wideParts(all, from, all);
        if (parts.empty()) continue;
        for (std::size_t i = 0; i < boxes.size(); ++i) {
            if (out[i] >= from) continue;
            // (over it by more than the unit the opening reaches past)
            const Box b = boxes[i];
            if (b.x1 - b.x0 <= 2 || b.y1 - b.y0 <= 2) continue;
            const Poly inner = polyOf(Box{b.x0 + 1, b.y0 + 1, b.x1 - 1, b.y1 - 1});
            for (const Poly& q : parts)
                if (boundsOf(q).meets(boundsOf(inner)) && overlapArea(q, inner) > 0) {
                    out[i] = from;
                    break;
                }
        }
    }
    return out;
}

std::vector<Poly> shrunkUnion(const std::vector<Poly>& polys, Coord by)
{
    return polysOf(shrunkPaths(polys, by));
}

std::vector<Poly> outsideOf(const Box& area, const std::vector<Poly>& in, Coord by)
{
    ClipperLib::Clipper c;
    c.AddPath(pathOf(polyOf(area)), ClipperLib::ptSubject, true);
    c.AddPaths(shrunkPaths(in, by), ClipperLib::ptClip, true);
    Paths out;
    c.Execute(ClipperLib::ctDifference, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
    return polysOf(out);
}

QVector<QVector<Poly>> newMetal(const Problem& problem, const NetResult& route, int net)
{
    if (!problem.oriented()) {
        Problem turned = problem;
        turned.orient();
        return newMetal(turned, route, net);
    }
    const MetalMap m = readMetal(problem);
    std::vector<std::vector<Poly>> byPlane;
    drawn(problem, route, net, &byPlane, nullptr, nullptr);
    return newMetalWith(problem, m, route, net, byPlane);
}

QVector<OpenNotch> openNotches(const Problem& p, const Result& result)
{
    QVector<OpenNotch> out;
    const int planes = int(p.tech.metals.size());
    bool any = false;
    for (int l = 0; l < planes; ++l) any = any || p.tech.notchOn(l) > 0;
    if (!any) return out;
    const MetalMap m = readMetal(p);
    for (int n = 0; n < result.nets.size() && n < p.nets.size(); ++n) {
        const NetResult& r = result.nets.at(n);
        if (r.status != NetResult::Status::Routed && r.status != NetResult::Status::Kept) continue;
        std::vector<std::vector<Poly>> byPlane;
        drawn(p, r, n, &byPlane, nullptr, nullptr);
        for (int l = 0; l < planes; ++l)
            for (const Slot& s : openSlots(p, m, n, l, byPlane[std::size_t(l)], r.fills)) out.append({n, l, s.between});
    }
    return out;
}

Verification verify(const Problem& problem, const Result& result)
{
    QElapsedTimer timer;
    timer.start();
    // (shapes clockwise turned: Clipper's nonzero unions would cancel them
    // against the counterclockwise boxes drawn over them)
    Problem turned;
    const bool asIs = problem.oriented();
    if (!asIs) {
        turned = problem;
        turned.orient();
    }
    const Problem& p = asIs ? problem : turned;
    Verification v;
    const MetalMap m = readMetal(p);
    const int planes = int(p.tech.metals.size());
    const double tol = 0.5;   // units: a distance this short of the rule is the rule
    const auto um = [&](double u) { return u * p.unit; };
    const auto add = [&](Finding f) {
        if (v.findings.size() < 5000) v.findings.append(f);
    };
    const auto metalName = [&](int l) { return l >= 0 && l < planes ? p.tech.metals.at(l).name : QString(); };
    const auto at = [&](Pt q) { return QStringLiteral("(%1, %2)").arg(micro(um(double(q.x))), micro(um(double(q.y)))); };

    struct Piece {
        int net;
        int plane;
        Poly poly;
        Box bounds;
    };
    const std::vector<Paths> regions = regionsOf(p);
    std::vector<Piece> pieces;                  // every net's new metal
    std::vector<std::pair<int, std::pair<int, Box>>> cuts;   // net, via, cut
    for (int n = 0; n < result.nets.size() && n < p.nets.size(); ++n) {
        const NetResult& r = result.nets.at(n);
        const Net& net = p.nets.at(n);
        if (r.status == NetResult::Status::Failed) {
            Finding f;
            f.kind = QStringLiteral("unroutable");
            f.net = net.name;
            f.at = r.hasWhere ? r.where : net.terminals.first().at;
            f.box = Box{f.at.x, f.at.y, f.at.x, f.at.y}.grown(p.units(p.tech.grid) * 10);
            f.text = QStringLiteral("%1 is not routed: %2").arg(net.name, r.reason);
            add(f);
            continue;
        }
        if (r.status != NetResult::Status::Routed && r.status != NetResult::Status::Kept) continue;
        ++v.netsChecked;
        std::vector<std::vector<Poly>> byPlane;
        std::vector<std::pair<int, Box>> netCuts, landings;
        drawn(p, r, n, &byPlane, &netCuts, &landings);
        for (const auto& c : netCuts) cuts.push_back({n, c});

        // Opens: the net's drawn boxes, its own pieces of metal and its
        // terminals, joined where they touch.
        // (each with its bounds; a diagonal's polygon is no box)
        std::vector<std::pair<int, Poly>> shapes;
        std::vector<std::pair<int, Box>> boxes;
        for (int l = 0; l < planes; ++l)
            for (const Poly& b : byPlane[std::size_t(l)]) {
                shapes.push_back({l, b});
                boxes.push_back({l, boundsOf(b)});
            }
        std::map<int, int> pieceNode;           // piece root -> node
        const int nb = int(boxes.size());
        std::vector<int> parent(static_cast<std::size_t>(nb));
        std::iota(parent.begin(), parent.end(), 0);
        const auto node = [&](int root) {
            const auto it = pieceNode.find(root);
            if (it != pieceNode.end()) return it->second;
            const int id = int(parent.size());
            parent.push_back(id);
            pieceNode[root] = id;
            return id;
        };
        const std::function<int(int)> find = [&](int a) {
            while (parent[std::size_t(a)] != a) a = parent[std::size_t(a)] = parent[std::size_t(parent[std::size_t(a)])];
            return a;
        };
        const auto unite = [&](int a, int b) {
            a = find(a);
            b = find(b);
            if (a != b) parent[std::size_t(std::max(a, b))] = std::min(a, b);
        };
        for (int i = 0; i < nb; ++i)
            for (int j = i + 1; j < nb; ++j)
                if (boxes[std::size_t(i)].first == boxes[std::size_t(j)].first && boxes[std::size_t(i)].second.joins(boxes[std::size_t(j)].second)
                    && ((isRectangle(shapes[std::size_t(i)].second) && isRectangle(shapes[std::size_t(j)].second))
                        || overlapArea(shapes[std::size_t(i)].second, shapes[std::size_t(j)].second) > 0))
                    unite(i, j);
        // A via's two landings are one.
        for (const ViaPlaced& vp : r.vias) {
            int lo = -1, up = -1;
            if (vp.via < 0 || vp.via >= p.tech.vias.size()) continue;
            for (int i = 0; i < nb; ++i) {
                if (!boxes[std::size_t(i)].second.contains(vp.at) || !inside(shapes[std::size_t(i)].second, vp.at)) continue;
                if (boxes[std::size_t(i)].first == p.tech.vias.at(vp.via).lower) lo = i;
                if (boxes[std::size_t(i)].first == p.tech.vias.at(vp.via).lower + 1) up = i;
            }
            if (lo >= 0 && up >= 0) unite(lo, up);
        }
        for (int i = 0; i < nb; ++i) {
            const int l = boxes[std::size_t(i)].first;
            const Poly& bp = shapes[std::size_t(i)].second;
            m.index[std::size_t(l)].query(boxes[std::size_t(i)].second, [&](int j) {
                const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                if (ownerOf(m, s) == n && polyDistance(bp, p.metal.at(s).outline) == 0) unite(i, node(m.root[std::size_t(s)]));
                return true;
            });
        }
        std::vector<int> terminalNode;
        for (const Terminal& t : net.terminals) {
            // The piece of metal under its point on its metal, else on the
            // lowest metal there - as the router reads it. Metal over it with
            // no cut is not joined to it, so a line ending there is an open.
            int found = -1;
            for (int l = 0; l < planes && found < 0; ++l) {
                if (t.metal >= 0 && t.metal != l) continue;
                m.index[std::size_t(l)].query(Box{t.at.x, t.at.y, t.at.x, t.at.y}, [&](int j) {
                    const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                    if (inside(p.metal.at(s).outline, t.at) && ownerOf(m, s) == n) found = node(m.root[std::size_t(s)]);
                    return found < 0;
                });
            }
            if (found < 0)
                for (int i = 0; i < nb && found < 0; ++i)
                    if ((t.metal < 0 || t.metal == boxes[std::size_t(i)].first) && boxes[std::size_t(i)].second.contains(t.at) && inside(shapes[std::size_t(i)].second, t.at)) found = i;
            terminalNode.push_back(found);
        }
        for (int t = 1; t < int(terminalNode.size()); ++t) {
            if (terminalNode[std::size_t(t)] >= 0 && terminalNode[0] >= 0 && find(terminalNode[std::size_t(t)]) == find(terminalNode[0])) continue;
            Finding f;
            f.kind = QStringLiteral("open");
            f.net = net.name;
            const bool startLost = terminalNode[0] < 0;
            f.at = startLost ? net.terminals.first().at : net.terminals.at(t).at;
            f.box = Box{f.at.x, f.at.y, f.at.x, f.at.y}.grown(p.units(p.tech.grid) * 10);
            f.text = startLost ? QStringLiteral("%1: its lines do not reach its start at %2").arg(net.name, at(f.at))
                               : QStringLiteral("%1: pad %2 at %3 is not joined to its start").arg(net.name).arg(t).arg(at(f.at));
            add(f);
            if (startLost) break;
        }

        // Its new metal, for the spacing checks.
        const QVector<QVector<Poly>> fresh = newMetalWith(p, m, r, n, byPlane);
        for (int l = 0; l < planes; ++l)
            for (const Poly& q : fresh.at(l)) pieces.push_back({n, l, q, boundsOf(q)});

        // Obstacles (a landing on its own contact excused where the rule allows).
        for (int o = 0; o < p.obstacles.size(); ++o) {
            const Shape& sh = p.obstacles.at(o);
            if (sh.layer < 0 || sh.layer >= p.tech.obstacles.size()) continue;
            const ObstacleRule& rule = p.tech.obstacles.at(sh.layer);
            const Coord clearance = p.units(rule.clearance);
            const Box ob = boundsOf(sh.outline);
            for (int l : rule.metals) {
                for (const Poly& q : fresh.at(l)) {
                    if (boxDistance2(boundsOf(q), ob) >= double(clearance) * double(clearance) && clearance > 0) continue;
                    if (clearance <= 0 && !boundsOf(q).overlaps(ob)) continue;
                    Poly piece = q;
                    if (rule.landings) {
                        // the part of it in a landing on its own contact is excused
                        std::vector<Box> mine;
                        for (const auto& [ll, b] : landings) {
                            if (ll != l) continue;
                            bool onOwn = false;
                            m.index[std::size_t(l)].query(Box{b.centre().x, b.centre().y, b.centre().x, b.centre().y}, [&](int j) {
                                const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                                onOwn = onOwn || (ownerOf(m, s) == n && inside(p.metal.at(s).outline, b.centre()));
                                return !onOwn;
                            });
                            if (onOwn) mine.push_back(b);
                        }
                        if (!mine.empty()) {
                            std::vector<Poly> polys;
                            for (const Box& b : mine) polys.push_back(polyOf(b));
                            std::vector<const Poly*> refs;
                            for (const Poly& pp : polys) refs.push_back(&pp);
                            const Paths left = difference(Paths{pathOf(q)}, refs);
                            if (left.empty()) continue;
                            piece = polyOfPath(left.front());
                        }
                    }
                    Pt where;
                    const double d = polyDistance(piece, sh.outline, &where);
                    const bool bad = clearance > 0 ? d < double(clearance) - tol : overlapArea(piece, sh.outline) > 0;
                    if (!bad) continue;
                    Finding f;
                    f.kind = QStringLiteral("obstacle");
                    f.net = net.name;
                    f.other = rule.name;
                    for (const DesignRule& d : p.tech.rules)
                        if (d.name == rule.name && (d.type == QLatin1String("exclusion") || d.type == QLatin1String("spacing"))) f.rule = d.name;
                    f.metal = l;
                    f.at = where;
                    f.box = boundsOf(piece).united(ob).intersected(Box{where.x, where.y, where.x, where.y}.grown(std::max<Coord>(clearance * 4, p.units(20))));
                    f.measured = um(d);
                    f.required = rule.clearance;
                    f.text = clearance > 0 ? QStringLiteral("%1 on %2 is %3 µm from the obstacle %4 at %5 (%6 µm needed)")
                                                 .arg(net.name, metalName(l), micro(f.measured), rule.name, at(where), micro(f.required))
                                           : QStringLiteral("%1 on %2 runs over the obstacle %3 at %4").arg(net.name, metalName(l), rule.name, at(where));
                    add(f);
                }
            }
        }

        // Notches: slots under the rule between its lines and its own metal
        // that are still open (no fill fitted), by the distance between edges
        // of the metal as drawn, the fills with it.
        for (int l = 0; l < planes; ++l)
            for (const Slot& s : openSlots(p, m, n, l, byPlane[std::size_t(l)], r.fills)) {
                const Box b = boundsOf(s.between);
                Finding f;
                f.kind = QStringLiteral("notch");
                f.net = net.name;
                f.metal = l;
                f.box = b;
                f.at = b.centre();
                f.measured = um(s.distance);
                f.required = p.tech.notchOn(l);
                f.rule = ruleOf(p.tech, QStringLiteral("notch"), {metalName(l)}, f.required);
                if (f.rule.isEmpty()) f.rule = ruleOf(p.tech, QStringLiteral("spacing"), {metalName(l)}, f.required);
                f.text = QStringLiteral("%1 on %2 leaves a slot %3 µm wide against its own metal at %4 (the notch rule%5 %6 µm), and no fill fits there")
                             .arg(net.name, metalName(l), micro(f.measured), at(f.at), f.rule.isEmpty() ? QString() : QLatin1Char(' ') + f.rule,
                                  micro(f.required));
                add(f);
            }

        // The rest of the design rules, on the net's metal as drawn: its
        // lines and landings with its own metal they touch, by metal.
        for (int l = 0; l < planes; ++l) {
            if (byPlane[std::size_t(l)].empty() && fresh.at(l).isEmpty()) continue;
            // (a class given a width by metal: its lines there as wide as it)
            const double ruleWidth = l < p.tech.minWidth.size() ? p.tech.minWidth.at(l) : 0;
            const bool runsHere = std::any_of(r.runs.begin(), r.runs.end(), [&](const Run& run) { return run.metal == l; });
            const double classWidth = !p.tech.classes.at(net.netClass).widths.isEmpty() && runsHere ? p.tech.widthOn(net.netClass, l) : 0;
            const double minWidth = std::max(ruleWidth, classWidth);
            const double minArea = l < p.tech.minArea.size() ? p.tech.minArea.at(l) : 0;
            Paths merged;
            if (minWidth > 0 || minArea > 0) {
                Box all;
                ClipperLib::Clipper u;
                for (const Poly& b : byPlane[std::size_t(l)]) {
                    u.AddPath(pathOf(b), ClipperLib::ptSubject, true);
                    all = all.united(boundsOf(b));
                }
                for (const auto& [metal, poly] : r.fills)
                    if (metal == l) u.AddPath(pathOf(poly), ClipperLib::ptSubject, true);
                m.index[std::size_t(l)].query(all, [&](int j) {
                    const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                    if (ownerOf(m, s) == n) u.AddPath(pathOf(p.metal.at(s).outline), ClipperLib::ptSubject, true);
                    return true;
                });
                u.Execute(ClipperLib::ctUnion, merged, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
            }
            // Width: what an opening by the rule (a square of its side rolled
            // inside) leaves out, where it is new metal.
            if (minWidth > 0) {
                // (in quarter units, eroded by a quarter unit less than half the
                // rule: a width of the rule, or a quarter unit short of it,
                // passes; half a unit short is found)
                Paths fine = merged;
                for (Path& x : fine)
                    for (ClipperLib::IntPoint& q : x) q = ClipperLib::IntPoint(q.X * 4, q.Y * 4);
                const double h = double(2 * p.units(minWidth) - 1);
                ClipperLib::ClipperOffset in(2.0), out(2.0);
                in.AddPaths(fine, ClipperLib::jtMiter, ClipperLib::etClosedPolygon);
                Paths eroded, opened;
                in.Execute(eroded, -h);
                out.AddPaths(eroded, ClipperLib::jtMiter, ClipperLib::etClosedPolygon);
                out.Execute(opened, h);
                // New metal no square of the rule's side inside the net's
                // metal covers (its own metal narrow already is not its doing).
                ClipperLib::Clipper d;
                for (const Poly& q : fresh.at(l)) {
                    Path x = pathOf(q);
                    for (ClipperLib::IntPoint& pt : x) pt = ClipperLib::IntPoint(pt.X * 4, pt.Y * 4);
                    d.AddPath(x, ClipperLib::ptSubject, true);
                }
                d.AddPaths(opened, ClipperLib::ptClip, true);
                Paths narrow;
                d.Execute(ClipperLib::ctDifference, narrow, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
                // Where the net's metal here has 45° edges, a square of the
                // rule's side measures it wrongly (none fits in a diagonal as
                // wide as the rule): each shape drawn - a run's sweep, the
                // square at its end, a via's landing - is convex, and what lies
                // inside one as wide as the rule across is no narrowness (a
                // union is never narrower than its parts). What is left - a
                // fill, the net's own metal - is checked as ever. (Taken away
                // in quarter units, before they are rounded.)
                bool slanted = false;
                for (const Run& run : r.runs) slanted = slanted || (run.metal == l && run.chamfer > 0);
                if (slanted) {
                    std::vector<Poly> outlines;
                    for (const Poly& q : byPlane[std::size_t(l)])
                        if (convexWidth(q) >= double(p.units(minWidth)) - 0.5) {
                            Poly x = q;
                            for (Pt& v : x) v = Pt{v.x * 4, v.y * 4};
                            outlines.push_back(x);
                        }
                    std::vector<const Poly*> wide;
                    for (const Poly& q : outlines) wide.push_back(&q);
                    if (!wide.empty()) narrow = difference(narrow, wide);
                    // The opening above erodes a 45° edge by the rule across,
                    // not by a square's reach along it, so a square corner
                    // beside a chamfer is not given back (a fill squaring a
                    // pad's corner by a 45° run's end, inside metal wider than
                    // the rule both ways). A piece some square of the rule's
                    // side inside the net's metal covers is no narrowness: the
                    // squares tried hold the piece's bounds, from one side of
                    // them to the other in fifths, each way.
                    const ClipperLib::cInt side = 4 * ClipperLib::cInt(p.units(minWidth)) - 2;
                    const auto bounds = [](const Path& x) {
                        ClipperLib::IntRect b{x.front().X, x.front().Y, x.front().X, x.front().Y};
                        for (const ClipperLib::IntPoint& q : x) {
                            b.left = std::min(b.left, q.X);
                            b.right = std::max(b.right, q.X);
                            b.top = std::min(b.top, q.Y);
                            b.bottom = std::max(b.bottom, q.Y);
                        }
                        return b;
                    };
                    const auto inside = [&](ClipperLib::cInt x0, ClipperLib::cInt y0) {
                        ClipperLib::Clipper c;
                        c.AddPath(Path{{x0, y0}, {x0 + side, y0}, {x0 + side, y0 + side}, {x0, y0 + side}}, ClipperLib::ptSubject, true);
                        c.AddPaths(fine, ClipperLib::ptClip, true);
                        Paths out;
                        c.Execute(ClipperLib::ctDifference, out, ClipperLib::pftNonZero, ClipperLib::pftNonZero);
                        for (const Path& o : out) {
                            const ClipperLib::IntRect b = bounds(o);
                            if (ClipperLib::Area(o) != 0 && std::min(b.right - b.left, b.bottom - b.top) > 2) return false;   // (rounding)
                        }
                        return true;
                    };
                    Paths left;
                    for (const Path& x : narrow) {
                        if (x.empty()) continue;
                        const ClipperLib::IntRect b = bounds(x);
                        const ClipperLib::cInt w = b.right - b.left, h = b.bottom - b.top;
                        bool covered = false;
                        if (ClipperLib::Area(x) > 0 && w <= side && h <= side)
                            for (int a = 0; a <= 5 && !covered; ++a)
                                for (int c = 0; c <= 5 && !covered; ++c)
                                    covered = inside(b.right - side + (side - w) * a / 5, b.bottom - side + (side - h) * c / 5);
                        if (!covered) left.push_back(x);
                    }
                    narrow = left;
                }
                for (Path& x : narrow)
                    for (ClipperLib::IntPoint& q : x) q = ClipperLib::IntPoint(q.X / 4, q.Y / 4);
                bool told = false;
                for (const Path& x : narrow) {
                    if (told || ClipperLib::Area(x) <= 0) continue;
                    const Poly xp = polyOfPath(x);
                    const Box xb = boundsOf(xp);
                    if (std::min(xb.width(), xb.height()) <= 2 || roundingSliver(xp, slanted)) continue;   // (rounding)
                    told = true;
                    Finding f;
                    f.kind = QStringLiteral("width");
                    f.net = net.name;
                    f.metal = l;
                    f.box = xb.grown(p.units(minWidth));
                    f.at = xb.centre();
                    f.measured = um(double(std::min(xb.width(), xb.height())));
                    f.required = minWidth;
                    if (classWidth > ruleWidth) {
                        f.text = QStringLiteral("%1 on %2 is narrower than its class %3's %4 µm there at %5")
                                     .arg(net.name, metalName(l), p.tech.classes.at(net.netClass).name, micro(minWidth), at(f.at));
                    } else {
                        f.rule = ruleOf(p.tech, QStringLiteral("width"), {metalName(l)}, minWidth);
                        f.text = QStringLiteral("%1 on %2 is narrower than %3 µm at %4 (the width rule %5)")
                                     .arg(net.name, metalName(l), micro(minWidth), at(f.at), f.rule);
                    }
                    add(f);
                }
            }
            // Area: each piece of the net's metal there that has new metal in it.
            if (minArea > 0) {
                const double need = minArea / (p.unit * p.unit);
                double area = 0;
                Box pieceBox;
                std::vector<std::pair<double, Box>> outers;
                for (const Path& x : merged) {
                    const double a = ClipperLib::Area(x);
                    if (a > 0) outers.push_back({a, boundsOf(polyOfPath(x))});
                }
                for (const Path& x : merged) {
                    const double a = ClipperLib::Area(x);
                    if (a >= 0) continue;   // a hole: its piece's area less it
                    const Box hb = boundsOf(polyOfPath(x));
                    for (auto& [oa, ob] : outers)
                        if (ob.contains(hb)) {
                            oa += a;
                            break;
                        }
                }
                for (const auto& [oa, ob] : outers) {
                    if (oa >= need * (1 - 1e-6)) continue;
                    bool isNew = false;
                    for (const Poly& q : fresh.at(l)) isNew = isNew || ob.contains(boundsOf(q));
                    if (!isNew) continue;
                    area = oa;
                    pieceBox = ob;
                    Finding f;
                    f.kind = QStringLiteral("area");
                    f.net = net.name;
                    f.metal = l;
                    f.box = pieceBox.grown(p.units(std::sqrt(minArea)));
                    f.at = pieceBox.centre();
                    f.measured = area * p.unit * p.unit;
                    f.required = minArea;
                    f.rule = ruleOf(p.tech, QStringLiteral("area"), {metalName(l)}, minArea);
                    f.text = QStringLiteral("%1's metal on %2 at %3 is %4 µm², less than the area rule %5's %6 µm²")
                                 .arg(net.name, metalName(l), at(f.at), micro(f.measured), f.rule, micro(minArea));
                    add(f);
                }
            }
            // Inclusion: its new metal inside each region the rules keep it in.
            for (int ri = 0; ri < p.tech.inclusions.size(); ++ri) {
                const InclusionRule& rule = p.tech.inclusions.at(ri);
                if (rule.metal != l) continue;
                for (const Poly& q : fresh.at(l)) {
                    const Paths outside = outsidePart(q, regions[std::size_t(ri)]);
                    if (outside.empty()) continue;
                    Box ob;
                    double area = 0;
                    for (const Path& x : outside) {
                        ob = ob.united(boundsOf(polyOfPath(x)));
                        area += std::abs(ClipperLib::Area(x));
                    }
                    Finding f;
                    f.kind = QStringLiteral("inclusion");
                    f.rule = rule.name;
                    f.net = net.name;
                    f.other = rule.of.text();
                    f.metal = l;
                    f.box = ob.grown(p.units(std::max(rule.min, p.tech.grid)) * 2);
                    f.at = ob.centre();
                    f.measured = area * p.unit * p.unit;
                    f.required = rule.min;
                    f.text = QStringLiteral("%1 on %2 leaves the region the rule %3 keeps it in (inside %4 by %5 µm) near %6, %7 µm² of it")
                                 .arg(net.name, metalName(l), rule.name, f.other, micro(rule.min), at(f.at), micro(f.measured));
                    add(f);
                    break;
                }
            }
        }
        // Enclosure: each cut the rules name inside the net's metal on that
        // side (its landing, line and own metal) by the minimum.
        for (const DesignRule& rule : p.tech.rules) {
            if (rule.type != QLatin1String("enclosure")) continue;
            const int l = p.tech.metalIndex(rule.other);
            if (l < 0) continue;
            for (int ci = 0; ci < int(netCuts.size()); ++ci) {
                const Via& via = p.tech.vias.at(netCuts[std::size_t(ci)].first);
                if (!namesOf(p.tech, via).contains(rule.layer, Qt::CaseInsensitive)) continue;
                const Box need = netCuts[std::size_t(ci)].second.grown(p.units(rule.min));
                std::vector<const Poly*> covers;
                for (const Poly& b : byPlane[std::size_t(l)])
                    if (boundsOf(b).overlaps(need)) covers.push_back(&b);
                m.index[std::size_t(l)].query(need, [&](int j) {
                    const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                    if (ownerOf(m, s) == n) covers.push_back(&p.metal.at(s).outline);
                    return true;
                });
                const Paths left = difference(Paths{pathOf(polyOf(need))}, covers);
                double area = 0;
                for (const Path& x : left) area += std::abs(ClipperLib::Area(x));
                if (area <= double(p.units(0.001)) * double(need.width())) continue;
                Finding f;
                f.kind = QStringLiteral("enclosure");
                f.rule = rule.name;
                f.net = net.name;
                f.other = via.name;
                f.metal = l;
                f.box = need.grown(p.units(rule.min) * 2);
                f.at = need.centre();
                f.required = rule.min;
                f.text = QStringLiteral("%1's %2 at %3 is not enclosed by %4 µm of %5 (the enclosure rule %6)")
                             .arg(net.name, via.name, at(f.at), micro(rule.min), rule.other, rule.name);
                add(f);
            }
        }

        // A 45° run shorter than min_diagonal (a staircase of x and y steps
        // would not clear where it runs).
        if (p.tech.minDiagonal > 0)
            for (const Run& run : r.runs) {
                if (!run.diagonal()) continue;
                const double length = std::numbers::sqrt2 * um(double(std::abs(run.b.x - run.a.x)));
                if (length >= p.tech.minDiagonal - 1e-9) continue;
                Finding f;
                f.kind = QStringLiteral("diagonal");
                f.net = net.name;
                f.metal = run.metal;
                f.at = Pt{(run.a.x + run.b.x) / 2, (run.a.y + run.b.y) / 2};
                f.box = Box{std::min(run.a.x, run.b.x), std::min(run.a.y, run.b.y), std::max(run.a.x, run.b.x), std::max(run.a.y, run.b.y)}.grown(p.units(p.tech.grid) * 4);
                f.measured = length;
                f.required = p.tech.minDiagonal;
                f.text = QStringLiteral("%1 on %2 runs %3 µm at 45° near %4, less than min_diagonal's %5 µm")
                             .arg(net.name, metalName(run.metal), micro(length), at(f.at), micro(p.tech.minDiagonal));
                add(f);
            }

        // Keep-outs.
        for (const KeepOut& k : p.keepOuts) {
            const bool letIn = letsIn(k, net);
            const Box kb = boundsOf(k.outline);
            for (int l = 0; l < planes; ++l) {
                if (!k.metals.isEmpty() && !k.metals.contains(l)) continue;
                for (const Poly& q : fresh.at(l)) {
                    if (!boundsOf(q).overlaps(kb)) continue;
                    const double area = overlapArea(q, k.outline);
                    if (area <= 0) continue;
                    if (letIn) {
                        v.notes << QStringLiteral("%1 goes into the keep-out %2 on %3 (%4 µm²), as it may")
                                       .arg(net.name, k.name, metalName(l), micro(area * p.unit * p.unit));
                        continue;
                    }
                    Finding f;
                    f.kind = QStringLiteral("keep_out");
                    f.net = net.name;
                    f.other = k.name;
                    f.metal = l;
                    f.box = boundsOf(q).intersected(kb);
                    f.at = f.box.centre();
                    f.measured = area * p.unit * p.unit;
                    f.text = QStringLiteral("%1 on %2 goes into the keep-out %3 near %4 (%5 µm²)").arg(net.name, metalName(l), k.name, at(f.at), micro(f.measured));
                    add(f);
                }
            }
        }
    }

    // New metal against other nets' new metal, and against metal not its own.
    for (int l = 0; l < planes; ++l) {
        std::vector<int> ids;
        std::vector<Box> bounds;
        for (int i = 0; i < int(pieces.size()); ++i)
            if (pieces[std::size_t(i)].plane == l) {
                ids.push_back(i);
                bounds.push_back(pieces[std::size_t(i)].bounds);
            }
        BoxIndex index;
        index.build(bounds);
        Coord most = widestNeed(p, l);
        for (int c = 0; c < p.tech.classes.size(); ++c) most = std::max(most, spacingOn(p, l, p.units(std::max(p.tech.classSpacingOn(c, l), p.tech.sameLayer))));
        // (each piece's wide parts for the wide_spacing rules, when asked)
        std::map<std::pair<int, Coord>, std::vector<Poly>> wideOfPiece;
        // (with the net's fixed metal it touches, joined as a DRC merges it:
        // a line along its own pad's edge makes the pad wider there)
        const auto pieceParts = [&](int i, Coord from) {
            auto it = wideOfPiece.find({i, from});
            if (it == wideOfPiece.end()) {
                const Piece& pc = pieces[std::size_t(i)];
                Paths metal{pathOf(pc.poly)};
                std::set<int> groups;
                m.index[std::size_t(l)].query(pc.bounds.grown(1), [&](int j) {
                    const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                    if (ownerOf(m, s) == pc.net && !groups.count(m.joinedOf[std::size_t(s)]) && polyDistance(pc.poly, p.metal.at(s).outline, nullptr, 1) <= 1)
                        groups.insert(m.joinedOf[std::size_t(s)]);
                    return true;
                });
                for (int g : groups)
                    for (int s : m.joined[std::size_t(g)]) metal.push_back(pathOf(p.metal.at(s).outline));
                it = wideOfPiece.emplace(std::pair{i, from}, wideParts(metal, from, Paths{pathOf(pc.poly)})).first;
            }
            return it->second;
        };
        std::map<std::pair<int, int>, Finding> worst;   // a pair of nets: the nearest place
        for (std::size_t a = 0; a < ids.size(); ++a) {
            const Piece& pa = pieces[std::size_t(ids[a])];
            index.query(pa.bounds.grown(most), [&](int bi) {
                const Piece& pb = pieces[std::size_t(ids[std::size_t(bi)])];
                if (std::size_t(bi) <= a || pb.net == pa.net) return true;
                const int ca = p.nets.at(pa.net).netClass, cb = p.nets.at(pb.net).netClass;
                const Coord classes = p.units(std::max({p.tech.classSpacingOn(ca, l), p.tech.classSpacingOn(cb, l), p.tech.sameLayer}));
                const Coord base = spacingOn(p, l, classes), reach = std::max(base, widestNeed(p, l));
                if (boxDistance2(pa.bounds, pb.bounds) >= double(reach) * double(reach)) return true;
                Pt where;
                double d = polyDistance(pa.poly, pb.poly, &where);
                Coord need = base, wide = 0;
                if (d >= double(base) - tol) {
                    // (a wide_spacing rule: from the wide part of either)
                    if (reach == base || d >= double(reach) - tol) return true;
                    wide = wideShort(wideRules(p, l, base), pa.poly, pb.poly, tol,
                                     [&](int which, Coord from) { return pieceParts(which == 0 ? ids[a] : ids[std::size_t(bi)], from); }, &d, &where);
                    if (!wide) return true;
                    need = wide;
                }
                const std::pair<int, int> key{std::min(pa.net, pb.net), std::max(pa.net, pb.net)};
                auto it = worst.find(key);
                if (it != worst.end() && it->second.measured <= um(d)) return true;
                Finding f;
                f.kind = d <= 0 ? QStringLiteral("short") : QStringLiteral("spacing");
                f.net = p.nets.at(key.first).name;
                f.other = p.nets.at(key.second).name;
                f.metal = l;
                f.at = where;
                f.box = Box{where.x, where.y, where.x, where.y}.grown(std::max<Coord>(need * 3, p.units(10)));
                f.measured = um(d);
                f.required = um(double(need));
                if (wide > 0) f.rule = ruleOf(p.tech, QStringLiteral("wide_spacing"), {metalName(l)}, p.um(double(wide)));
                else if (need > classes) f.rule = ruleOf(p.tech, QStringLiteral("spacing"), {metalName(l)}, p.tech.metalSpacing.at(l));
                f.text = d <= 0 ? QStringLiteral("%1 and %2 touch on %3 at %4").arg(f.net, f.other, metalName(l), at(where))
                                : QStringLiteral("%1 and %2 are %3 µm apart on %4 at %5 (%6 µm needed%7)")
                                      .arg(f.net, f.other, micro(f.measured), metalName(l), at(where), micro(f.required),
                                           f.rule.isEmpty() ? QString() : QStringLiteral(", the rule ") + f.rule);
                worst[key] = f;
                return true;
            });
        }
        for (const auto& [key, f] : worst) add(f);

        // Metal already there that is not the net's own.
        const Coord toMetal = spacingOn(p, l, p.units(p.tech.toMetal)), toTerminal = spacingOn(p, l, p.units(p.tech.toTerminal));
        const Coord reach = std::max({toMetal, toTerminal, widestNeed(p, l), Coord(1)});
        std::map<std::pair<int, Coord>, std::vector<Poly>> wideOfShape;
        const auto shapeParts = [&](int s, Coord from) {
            auto it = wideOfShape.find({s, from});
            if (it == wideOfShape.end()) {
                // (with its net's new metal here)
                std::vector<Poly> with;
                const int whose = ownerOf(m, s);
                if (whose >= 0)
                    for (int i : ids)
                        if (pieces[std::size_t(i)].net == whose) with.push_back(pieces[std::size_t(i)].poly);
                it = wideOfShape.emplace(std::pair{s, from}, shapeWideParts(p, m, s, from, with)).first;
            }
            return it->second;
        };
        const QString spacingRule = l < p.tech.metalSpacing.size() && p.tech.metalSpacing.at(l) > 0
                                        ? ruleOf(p.tech, QStringLiteral("spacing"), {metalName(l)}, p.tech.metalSpacing.at(l))
                                        : QString();
        std::map<std::pair<int, int>, Finding> near;    // net, shape
        for (int id : ids) {
            const Piece& pc = pieces[std::size_t(id)];
            m.index[std::size_t(l)].query(pc.bounds.grown(reach), [&](int j) {
                const int s = m.onPlane[std::size_t(l)][std::size_t(j)];
                const int own = ownerOf(m, s);
                if (own == pc.net) return true;
                const bool pad = m.padOf[std::size_t(s)] >= 0;
                const Coord base = pad ? toTerminal : toMetal;
                Pt where;
                double d = polyDistance(pc.poly, p.metal.at(s).outline, &where, 0);
                Coord need = base, wide = 0;
                if (d > 0 && d >= double(base) - tol) {
                    // (a wide_spacing rule: from the wide part of either)
                    if (widestNeed(p, l) <= base || d >= double(widestNeed(p, l)) - tol) return true;
                    wide = wideShort(wideRules(p, l, base), pc.poly, p.metal.at(s).outline, tol,
                                     [&](int which, Coord from) { return which == 0 ? pieceParts(id, from) : shapeParts(s, from); }, &d, &where);
                    if (!wide) return true;
                    need = wide;
                }
                const std::pair<int, int> key{pc.net, s};
                auto it = near.find(key);
                if (it != near.end() && it->second.measured <= um(d)) return true;
                Finding f;
                f.net = p.nets.at(pc.net).name;
                f.metal = l;
                f.at = where;
                f.box = Box{where.x, where.y, where.x, where.y}.grown(std::max<Coord>(need * 3, p.units(10)));
                f.measured = um(d);
                f.required = um(double(need));
                if (wide > 0) f.rule = ruleOf(p.tech, QStringLiteral("wide_spacing"), {metalName(l)}, p.um(double(wide)));
                else if (need == p.units(p.tech.metalSpacing.value(l)) && need > p.units(pad ? p.tech.toTerminal : p.tech.toMetal)) f.rule = spacingRule;
                if (own >= 0) f.other = p.nets.at(own).name;
                if (d <= 0) {
                    f.kind = own >= 0 ? QStringLiteral("short") : QStringLiteral("metal");
                    f.text = own >= 0 ? QStringLiteral("%1 touches %2 of net %3 on %4 at %5")
                                            .arg(f.net, pad ? QStringLiteral("the pad") : QStringLiteral("metal"), f.other, metalName(l), at(where))
                                      : QStringLiteral("%1 touches metal of no net on %2 at %3").arg(f.net, metalName(l), at(where));
                } else {
                    f.kind = pad ? QStringLiteral("pad") : QStringLiteral("metal");
                    f.text = QStringLiteral("%1 is %2 µm from %3 on %4 at %5 (%6 µm needed%7)")
                                 .arg(f.net, micro(f.measured),
                                      pad ? QStringLiteral("net %1's pad").arg(f.other)
                                          : (own >= 0 ? QStringLiteral("metal of net %1").arg(f.other) : QStringLiteral("metal of no net")),
                                      metalName(l), at(where), micro(f.required), f.rule.isEmpty() ? QString() : QStringLiteral(", the rule ") + f.rule);
                }
                near[key] = f;
                return true;
            });
        }
        for (const auto& [key, f] : near) add(f);
    }

    // Via cuts apart, the routes' against all, by cut layer (two vias of
    // one layer keep the larger of their spacings).
    std::vector<LayerId> cutLayers;
    for (const Via& via : p.tech.vias)
        if (std::find(cutLayers.begin(), cutLayers.end(), via.layer) == cutLayers.end()) cutLayers.push_back(via.layer);
    for (const LayerId& layer : cutLayers) {
        Coord most = 0;
        for (const Via& via : p.tech.vias)
            if (via.layer == layer) most = std::max(most, p.units(via.spacing));
        if (most <= 0) continue;
        std::vector<Box> all;
        std::vector<int> netOf, defOf;
        for (const auto& [n, c] : cuts)
            if (p.tech.vias.at(c.first).layer == layer) {
                all.push_back(c.second);
                netOf.push_back(n);
                defOf.push_back(c.first);
            }
        const std::size_t ours = all.size();
        for (const Shape& c : p.cuts)
            if (c.layer >= 0 && c.layer < p.tech.vias.size() && p.tech.vias.at(c.layer).layer == layer) {
                all.push_back(boundsOf(c.outline));
                netOf.push_back(-1);
                defOf.push_back(c.layer);
            }
        BoxIndex index;
        index.build(all);
        for (std::size_t a = 0; a < ours; ++a)
            index.query(all[a].grown(most), [&](int b) {
                if (std::size_t(b) == a || (std::size_t(b) < ours && std::size_t(b) < a)) return true;
                if (all[std::size_t(b)] == all[a]) return true;
                const Via& via = p.tech.vias.at(defOf[a]);
                const Via& theirs = p.tech.vias.at(defOf[std::size_t(b)]);
                const Coord need = std::max(p.units(via.spacing), p.units(theirs.spacing));
                if (need <= 0) return true;
                const double d = std::sqrt(boxDistance2(all[a], all[std::size_t(b)]));
                if (d >= double(need) - tol) return true;
                Finding f;
                f.kind = QStringLiteral("via_spacing");
                f.net = p.nets.at(netOf[a]).name;
                f.other = netOf[std::size_t(b)] >= 0 ? p.nets.at(netOf[std::size_t(b)]).name : QStringLiteral("a via already there");
                f.at = all[a].centre();
                f.box = all[a].united(all[std::size_t(b)]).grown(need);
                f.measured = um(d);
                f.required = std::max(via.spacing, theirs.spacing);
                f.rule = ruleOf(p.tech, QStringLiteral("spacing"), namesOf(p.tech, via.spacing >= theirs.spacing ? via : theirs), f.required);
                f.text = QStringLiteral("%1's %2 at %3 is %4 µm from %5's (%6 µm needed%7)")
                             .arg(f.net, via.name, at(f.at), micro(f.measured), f.other, micro(f.required),
                                  f.rule.isEmpty() ? QString() : QStringLiteral(", the rule ") + f.rule);
                add(f);
                return true;
            });
    }
    v.notes.removeDuplicates();
    v.seconds = timer.elapsed() / 1000.0;
    return v;
}

} // namespace qucs_s::router
