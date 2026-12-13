/*
 * rf25_static.cpp - the quasi-static extraction of an RF 2.5D model
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "rf25_static.h"

#include "rf25_dense.h"
#include "rf25_edge.h"
#include "rf25_fast.h"
#include "rf25_layout.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <QHash>
#include <QSet>

#include <functional>

#include "multiphysics/fem_sparse.h"

#include <Eigen/Dense>
#include <Eigen/OrderingMethods>
#include <Eigen/SparseCore>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <vector>

namespace qucs_s::rf25 {

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::rf25", text);
}

/// How many of the cells' longest sides away a pair has to be before the
/// cell's charge may be taken as sitting at its centre. Within it the
/// rectangle's own closed form is used instead.
constexpr double kNearWidths = 4.0;

/// The antiderivative of 1/sqrt(x^2 + y^2 + z^2) in x and y: its mixed
/// second derivative is the kernel, so a rectangle's integral is this at
/// its four corners with alternating signs.
double rectangleTerm(double x, double y, double z)
{
    const double r = std::sqrt(x * x + y * y + z * z);
    double out = 0;
    // x asinh(y / sqrt(x^2 + z^2)), which is zero when x is.
    const double dx = std::sqrt(x * x + z * z), dy = std::sqrt(y * y + z * z);
    if (dx > 0) out += x * std::asinh(y / dx);
    if (dy > 0) out += y * std::asinh(x / dy);
    // The out-of-plane term, which vanishes in the plane.
    if (z != 0 && r > 0 && x != 0 && y != 0) out -= z * std::atan(x * y / (z * r));
    return out;
}

} // namespace

double rectanglePotential(const QRectF& rect, const QPointF& point, double z)
{
    // The rectangle's corners, relative to the point.
    const double x1 = rect.left() - point.x(), x2 = rect.right() - point.x();
    const double y1 = rect.top() - point.y(), y2 = rect.bottom() - point.y();
    const double integral = rectangleTerm(x2, y2, z) - rectangleTerm(x1, y2, z) - rectangleTerm(x2, y1, z)
                            + rectangleTerm(x1, y1, z);
    const double area = rect.width() * rect.height();
    return area > 0 ? integral / area : 0;
}

/// Where a metal of \a stack sits once the metals are collapsed to
/// sheets: the top of the dielectrics below it. Negative when the stack
/// has no such metal.
double heightOf(const Stack& stack, const QString& metal)
{
    double z = 0;
    for (const Layer& l : stack.layers) {
        if (l.name == metal || l.tag == metal) return l.kind == Layer::Metal ? z : -1;
        if (l.kind == Layer::Dielectric || l.kind == Layer::Substrate) z += l.thickness;
    }
    return -1;
}

QList<Net> netsOf(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack)
{
    // Each conductor its own net to begin with, then the vias join them.
    QList<int> parent;
    for (int i = 0; i < conductors.size(); ++i) parent << i;
    const std::function<int(int)> rootOf = [&parent, &rootOf](int i) {
        return parent.at(i) == i ? i : (parent[i] = rootOf(parent.at(i)));
    };
    const auto join = [&](int a, int b) {
        const int ra = rootOf(a), rb = rootOf(b);
        if (ra != rb) parent[rb] = ra;
    };
    // A via joins what it lands on: the conductors of the two metals it
    // names, where it overlaps them in x and y.
    for (int v = 0; v < conductors.size(); ++v) {
        const Layer* via = stack.named(conductors.at(v).layer);
        if (via == nullptr || via->kind != Layer::Via) continue;
        const QRectF where = conductors.at(v).outline.boundingRect();
        for (const QString& end : {via->from, via->to}) {
            for (int c = 0; c < conductors.size(); ++c) {
                if (conductors.at(c).layer != end) continue;
                if (!conductors.at(c).outline.boundingRect().intersects(where)) continue;
                if (unionOf({conductors.at(c).outline, conductors.at(v).outline}).size() > 1) continue;
                join(v, c);
            }
        }
    }
    // Shapes of one metal that touch or overlap are one piece of it, merged
    // or not: left unmerged, a stub touching its line was a second net, and
    // the two "coupled lines".
    for (int a = 0; a < conductors.size(); ++a) {
        const Layer* metal = stack.named(conductors.at(a).layer);
        if (metal == nullptr || metal->kind != Layer::Metal) continue;
        const QRectF ra = conductors.at(a).outline.boundingRect();
        const double tol = 1e-9 * std::max(1.0, std::max(ra.width(), ra.height()));
        for (int b = a + 1; b < conductors.size(); ++b) {
            if (conductors.at(b).layer != conductors.at(a).layer || rootOf(a) == rootOf(b)) continue;
            if (!ra.adjusted(-tol, -tol, tol, tol).intersects(conductors.at(b).outline.boundingRect())) continue;
            if (unionOf({conductors.at(a).outline, conductors.at(b).outline}).size() > 1) continue;
            join(a, b);
        }
    }
    // The nets, in the order their first conductor appears.
    QMap<int, int> indexOf;
    QList<Net> nets;
    for (int i = 0; i < conductors.size(); ++i) {
        const int r = rootOf(i);
        if (!indexOf.contains(r)) {
            indexOf.insert(r, nets.size());
            nets << Net();
        }
        Net& n = nets[indexOf.value(r)];
        const Layer* layer = stack.named(conductors.at(i).layer);
        // A via is a wire between two sheets: it joins them and carries no
        // charge of its own - its walls' where it is as tall as it is wide
        // are viaWalls()' cells, of the charge solve alone.
        if (layer != nullptr && layer->kind == Layer::Via) continue;
        if (!n.layers.contains(conductors.at(i).layer)) n.layers << conductors.at(i).layer;
        n.area += conductors.at(i).area();
    }
    // Their cells: the conductor a cell was cut from decides its net. (Of
    // the shapes on its own layer: a via farm's are hundreds of others.)
    QHash<QString, QList<int>> shapesOn;
    for (int i = 0; i < conductors.size(); ++i) shapesOn[conductors.at(i).layer] << i;
    for (int c = 0; c < mesh.cells.size(); ++c) {
        const MeshCell& cell = mesh.cells.at(c);
        const Layer* layer = stack.named(cell.layer);
        if (layer != nullptr && layer->kind == Layer::Via) continue;
        const QList<int> on = shapesOn.value(cell.layer);
        int best = -1;
        for (int k = 0; k < on.size() && best < 0; ++k)
            if (conductors.at(on.at(k)).outline.containsPoint(cell.centre, Qt::OddEvenFill)) best = on.at(k);
        for (int k = 0; k < on.size() && best < 0; ++k)
            if (conductors.at(on.at(k)).outline.boundingRect().contains(cell.centre)) best = on.at(k);
        if (best >= 0) nets[indexOf.value(rootOf(best))].cells << c;
    }
    // Named for what they are made of, and numbered where a layer has
    // more than one.
    QList<Net> kept;
    QHash<QString, int> seen;
    for (Net& n : nets) {
        if (n.cells.isEmpty() || n.layers.isEmpty()) continue;
        // (A metal's top face, solved as its two, is that metal's.)
        QStringList named;
        for (const QString& l : std::as_const(n.layers)) {
            const Layer* layer = stack.named(l);
            if (layer == nullptr || layer->face != Layer::Top) named << l;
        }
        const QString of = named.join(QLatin1Char('+'));
        const int which = ++seen[of];
        n.name = which == 1 ? of : QStringLiteral("%1 #%2").arg(of).arg(which);
        kept << n;
    }
    return kept;
}

QList<bool> returnNetsOf(const QList<Net>& nets, const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack,
                        const QList<ReturnMark>& marks, QString* said)
{
    QList<bool> out(nets.size(), false);
    QStringList why;
    bool plane = false;
    for (const Layer& l : stack.layers)
        if (l.kind == Layer::Ground && l.variant != QLatin1String("open")) plane = true;
    // Marked: the net of the cell under each mark, on its metal.
    QStringList stray;
    QStringList marked;
    for (const ReturnMark& mark : marks) {
        const Layer* metal = mark.metal.isEmpty() ? nullptr : stack.named(mark.metal);
        int found = -1;
        for (int i = 0; i < nets.size() && found < 0; ++i)
            for (const int c : nets.at(i).cells) {
                const MeshCell& cell = mesh.cells.at(c);
                if (metal != nullptr && cell.layer != metal->name) continue;
                if (cell.outline.containsPoint(mark.at, Qt::OddEvenFill)) {
                    found = i;
                    break;
                }
            }
        if (found < 0) {
            stray << QStringLiteral("%1, %2 µm").arg(mark.at.x(), 0, 'g', 6).arg(mark.at.y(), 0, 'g', 6);
            continue;
        }
        if (!out.at(found)) marked << nets.at(found).name;
        out[found] = true;
    }
    if (!marked.isEmpty()) why << tr("%1, marked as returns").arg(marked.join(QStringLiteral(", ")));
    // Joined to the ground plane by a via: at its potential.
    QStringList joined;
    for (const Conductor& v : conductors) {
        const Layer* via = stack.named(v.layer);
        if (via == nullptr || via->kind != Layer::Via) continue;
        if (!stack.isGround(via->from) && !stack.isGround(via->to)) continue;
        const Layer* metal = stack.named(stack.isGround(via->from) ? via->to : via->from);
        if (metal == nullptr) continue;
        const QRectF foot = v.outline.boundingRect();
        for (int i = 0; i < nets.size(); ++i) {
            if (out.at(i)) continue;
            for (const int c : nets.at(i).cells) {
                const MeshCell& cell = mesh.cells.at(c);
                if (cell.layer == metal->name && cell.outline.boundingRect().intersects(foot)) {
                    out[i] = true;
                    joined << nets.at(i).name;
                    break;
                }
            }
        }
    }
    if (!joined.isEmpty()) why << tr("%1, joined to the ground plane by a via").arg(joined.join(QStringLiteral(", ")));
    // With no ground plane and none of those: a coplanar line's grounds, the
    // two outermost of three or more nets across a straight run of them,
    // each its whole length and wholly outside the rest.
    if (!out.contains(true) && !plane && nets.size() >= 3) {
        QRectF all;
        QList<QRectF> boxes;
        for (const Net& n : nets) {
            QRectF box;
            for (const int c : n.cells) box = box.isNull() ? mesh.cells.at(c).outline.boundingRect()
                                                          : box.united(mesh.cells.at(c).outline.boundingRect());
            boxes << box;
            all = all.isNull() ? box : all.united(box);
        }
        // Along x or along y, whichever the nets lie side by side across -
        // not the longer side of them all: a short GSSG is wider than long.
        const double tol = 1e-6 * std::max(1.0, std::max(all.width(), all.height()));
        int low = 0, high = 0;
        bool outside = false;
        for (const bool alongX : {true, false}) {
            const auto lo = [alongX](const QRectF& b) { return alongX ? b.top() : b.left(); };
            const auto hi = [alongX](const QRectF& b) { return alongX ? b.bottom() : b.right(); };
            const auto run = [alongX](const QRectF& b) { return alongX ? b.width() : b.height(); };
            const double length = alongX ? all.width() : all.height();
            low = high = 0;
            for (int i = 1; i < boxes.size(); ++i) {
                if (lo(boxes.at(i)) < lo(boxes.at(low))) low = i;
                if (hi(boxes.at(i)) > hi(boxes.at(high))) high = i;
            }
            outside = low != high && run(boxes.at(low)) >= 0.9 * length && run(boxes.at(high)) >= 0.9 * length;
            for (int i = 0; i < boxes.size() && outside; ++i) {
                if (i == low || i == high) continue;
                outside = lo(boxes.at(i)) >= hi(boxes.at(low)) - tol && hi(boxes.at(i)) <= lo(boxes.at(high)) + tol;
            }
            if (outside) break;
        }
        if (outside) {
            out[low] = out[high] = true;
            why << tr("%1 and %2, the outermost across the line, as a coplanar line's grounds: there is no ground plane "
                      "and none is marked (a Return Conductor under Ports names others)")
                       .arg(nets.at(low).name, nets.at(high).name);
        }
    }
    if (said != nullptr) {
        QStringList all;
        if (out.contains(true))
            all << tr("The lines return through %1, held at nought with the ground; the rest are their signals.")
                       .arg(why.join(QStringLiteral("; ")));
        if (!stray.isEmpty())
            all << tr("A Return Conductor at %1 is on no conductor, and is left out.").arg(stray.join(QStringLiteral("; ")));
        *said = all.join(QLatin1Char(' '));
    }
    return out;
}

QList<int> Extraction::signalNets() const
{
    QList<int> out;
    for (int i = 0; i < names.size(); ++i)
        if (!returns.value(i, false)) out << i;
    return out;
}

double Extraction::selfCapacitance(int i) const
{
    if (i < 0 || i >= c.size()) return 0;
    double sum = 0;
    for (int j = 0; j < c.at(i).size(); ++j) sum += c.at(i).at(j);
    return sum;
}

namespace {

/// How many of a Green's images are integrated over a cell rather than
/// taken at its centre. A deep stack runs to thousands, and the ones past
/// the strongest few dozen are so far away that their field hardly
/// changes across a cell.
constexpr int kMostNear = 64;
/// And on a cell's own pair and the pairs beside it - their centres within
/// one and a half of their longest side -, every other image nearer than
/// this many of that side, integrated over the cell too: taken at its
/// centre, an image a part of a cell away is a point charge where the
/// charge is spread across the cell. A deep stack over a MIM - 823 images,
/// among them its 40 nm gap's reflections ten and more deep - left beyond
/// the 64 strongest those that set its plates' C, and 5 µm cells read it
/// 13 % high (172.7 fF where finer cells read
/// 152.6). (Every near pair's, out to four sides, took a coplanar line's
/// solve 2.3 times as long.)
constexpr double kNearImages = 4;
constexpr double kBesideWidths = 1.5;

/// The potential coefficients of \a which (indices into \a cells):
/// P(i, j) is the potential at cell i's centre of a unit charge spread
/// over cell j. \a greenOf gives the Green's function for a point on one
/// layer and a charge on another.
// The potential at \a at (m) of a unit charge spread over \a rect (m):
// near, or the cell itself, the terms worth it over the rectangle in
// closed form, the rest - far enough that their field hardly changes over
// a cell - at its centre; far, the charge at the cell's centre, which the
// Green's function answers from its table in one step. \a side is the
// longest side of either cell, so that a pair is near or far whichever way
// round it is asked: the edge refinement leaves cells of two sizes, and
// judging by the charged one alone made the matrix asymmetric where they
// met. And the longest, not the square root of the area: a line's cells
// are four times as long as they are wide, and judged by their area the
// cell two lengths along was a point charge a part in fifty out - which
// left C 0.4 % high on a 50 Ohm line, and the answer depending on how the
// cells were stretched (the full-wave solve's low-frequency check, 1
// November).
/// The average over \a rect of 1/R from \a point, \a z under or over it,
/// by Gauss-Legendre's rule of \a points (2 or 3) a side: where \a z is a
/// cell's side or more, within 1.4e-4 of rectanglePotential() by three a side
/// and 2.4e-4 by two at two sides (the point at its centre, the worst), at a
/// fraction of its four corners' logarithms and arctangents.
double gaussPotential(const QRectF& rect, const QPointF& point, double z, int points)
{
    static const double x2[2] = {-0.57735026918962576, 0.57735026918962576}, w2[2] = {1, 1};
    static const double x3[3] = {-0.77459666924148338, 0, 0.77459666924148338}, w3[3] = {5.0 / 9, 8.0 / 9, 5.0 / 9};
    const double* x = points == 3 ? x3 : x2;
    const double* w = points == 3 ? w3 : w2;
    const double cx = rect.center().x() - point.x(), cy = rect.center().y() - point.y();
    const double hx = rect.width() / 2, hy = rect.height() / 2;
    double sum = 0;
    for (int i = 0; i < points; ++i)
        for (int j = 0; j < points; ++j) {
            const double dx = cx + x[i] * hx, dy = cy + x[j] * hy;
            sum += w[i] * w[j] / std::sqrt(dx * dx + dy * dy + z * z);
        }
    return sum / 4;
}

double cellPotential(const QPointF& at, const QRectF& rect, const Green& g, double side, bool self)
{
    const double distance = std::hypot(at.x() - rect.center().x(), at.y() - rect.center().y());
    if (self || distance < kNearWidths * side) {
        const double within = self || distance < kBesideWidths * side ? kNearImages * side : 0;
        // (An image a cell's side or more away in z over the cell by Gauss's
        //  rule, nearer in closed form: the closed form for every near image
        //  out to four sides had a coplanar line over a ground 2 µm down
        //  take 20 s an extraction of 5500 cells, its logarithms the most of
        //  it - CI's timeouts of 5821c258.)
        const double longest = std::max(rect.width(), rect.height());
        double sum = 0;
        g.forStrongestTerms(kMostNear, within, [&](const Green::Image& t) {
            const double depth = std::abs(t.z);
            sum += t.a * (depth < longest       ? rectanglePotential(rect, at, t.z)
                          : depth < 2 * longest ? gaussPotential(rect, at, t.z, 3)
                                                : gaussPotential(rect, at, t.z, 2));
        });
        return sum / (4 * M_PI * g.epsilon()) + g.beyondStrongest(distance, kMostNear, within);
    }
    return g.potential(distance);
}

/*!
 * What a cell's charge spread over its parts (rf25_edge.h's chargeParts():
 * its walls where they face a narrow gap, its face as its edges have it)
 * changes in a near pair's potential coefficient, the near terms being over
 * the source's face at the point's centre (\a face at \a point, \a dz
 * apart). The direct path's term over every part, the potential taken at
 * each of the point's parts: the charge itself at one height ({1, 0}), and
 * across two the image as far as the heights are apart. An image where the
 * direct path is - the interface the metal lies on puts one at the charge
 * itself - over the parts in the plane, a wall's share left at the face:
 * profiling the direct term alone left a coplanar line's eps_eff 1.9 % low.
 * The other images, and the rest of the stack, stay at the face, as the
 * full wave's remainder does: the quasi-static solve is still the full
 * wave's low frequency.
 */
double partsCorrection(const Green& g, const QList<ChargePart>& at, const QList<ChargePart>& of, const QRectF& face, const QPointF& point,
                       double dz)
{
    double sum = 0;
    bool direct = false;
    g.forStrongestTerms(kMostNear, 0, [&](const Green::Image& t) {
        // (The direct path, and an image where it is - the interface the
        //  metal lies on: what the full wave's singular term holds, the rest
        //  its remainder at the face.)
        const bool coincident = std::abs(std::abs(t.z) - dz) <= 1e-9 * std::max(dz, 1e-9);
        if (!coincident) return;
        const bool isDirect = !direct;
        double v = 0;
        if (isDirect) {
            direct = true;
            v = partsPotential(at, of);
        } else {
            for (const ChargePart& p : at) {
                const QPointF here = p.plane == 0 ? QPointF(p.x, p.y) : point;
                for (const ChargePart& q : of)
                    v += p.weight * q.weight * rectanglePotential(q.plane == 0 ? q.rect : face, here, t.z);
            }
        }
        sum += t.a * (v - rectanglePotential(face, point, t.z));
    });
    return sum / (4 * M_PI * g.epsilon());
}

/// \a greenOf, each pair of \a layers' Green's function looked up once:
/// what it gives a pair of them from a table, any other pair of layers from
/// it. (It made a key of the two layers' names and searched a map of them
/// at every entry of the matrix: a third of a charge solve's time, on every
/// thread.) What it gives must not change while the table is used.
std::function<const Green&(const QString&, const QString&)> tabled(const std::function<const Green&(const QString&, const QString&)>& greenOf,
                                                                   const QStringList& layers)
{
    const qsizetype n = layers.size();
    std::vector<const Green*> table(std::size_t(n * n), nullptr);
    for (qsizetype i = 0; i < n; ++i)
        for (qsizetype j = 0; j < n; ++j) table[std::size_t(i * n + j)] = &greenOf(layers.at(i), layers.at(j));
    return [greenOf, layers, table = std::move(table), n](const QString& a, const QString& b) -> const Green& {
        const qsizetype i = layers.indexOf(a), j = i < 0 ? -1 : layers.indexOf(b);
        return j < 0 ? greenOf(a, b) : *table[std::size_t(i * n + j)];
    };
}

/// The longest side of either cell's box, in the cells' units: what a
/// pair's nearness is judged by.
double longestSide(const MeshCell& a, const MeshCell& b)
{
    const QRectF ba = a.outline.boundingRect(), bb = b.outline.boundingRect();
    return std::max({ba.width(), ba.height(), bb.width(), bb.height()});
}

QRectF scaled(const QRectF& box, double unit)
{
    return QRectF(box.left() * unit, box.top() * unit, box.width() * unit, box.height() * unit);
}

/// Unknown \a i's potential of a unit charge over unknown \a j: what the
/// dense matrix of coefficients() holds at (i, j), and what a compressed
/// solve asks of its blocks one entry at a time.
struct CoefficientOf {
    const QList<MeshCell>& cells;
    const QList<int>& which;
    std::function<const Green&(const QString&, const QString&)> greenOf;
    double unit = 1;
    const QHash<int, QList<ChargePart>>& charges;
    std::function<double(int)> zOf;
    std::function<double(const Green&, int, int, const std::function<double(const Green&)>&)> local;
    QRectF box;
    double boxReach = 0;
    /// What each unknown's entries take of its cell, made once for the
    /// matrix (prepare()), not at every entry: its box's longest side, its
    /// charged rectangle in metres, and its layer's place in \a greens -
    /// each pair of layers' Green's function. (Their boxes made three times
    /// an entry and the Green's function looked up by the layers' names were
    /// a fifth of a dense charge solve's fill.) None: made at each.
    struct Prepared {
        std::vector<double> longest;
        std::vector<QRectF> rects;
        std::vector<int> layer;
        qsizetype layers = 0;
        std::vector<const Green*> greens;
    };
    std::shared_ptr<const Prepared> prepared;

    void prepare()
    {
        auto made = std::make_shared<Prepared>();
        QStringList names;
        for (const int k : which) {
            const MeshCell& c = cells.at(k);
            const QRectF b = c.outline.boundingRect();
            made->longest.push_back(std::max(b.width(), b.height()));
            made->rects.push_back(scaled(c.charged(), unit));
            qsizetype at = names.indexOf(c.layer);
            if (at < 0) {
                at = names.size();
                names << c.layer;
            }
            made->layer.push_back(int(at));
        }
        made->layers = names.size();
        for (const QString& a : std::as_const(names))
            for (const QString& b : std::as_const(names)) made->greens.push_back(&greenOf(a, b));
        prepared = std::move(made);
    }

    double operator()(int i, int j) const
    {
        const MeshCell& ci = cells.at(which.at(i));
        const QPointF at = ci.centre * unit;
        const MeshCell& cj = cells.at(which.at(j));
        const Prepared* pc = prepared.get();
        const double side = pc != nullptr ? std::max(pc->longest[std::size_t(i)], pc->longest[std::size_t(j)]) * unit : longestSide(ci, cj) * unit;
        const QRectF rect = pc != nullptr ? pc->rects[std::size_t(j)] : scaled(cj.charged(), unit);
        const Green& g = pc != nullptr ? *pc->greens[std::size_t(pc->layer[std::size_t(i)] * pc->layers + pc->layer[std::size_t(j)])]
                                       : greenOf(ci.layer, cj.layer);
        // (A strip's cell's rect is of its own frame: the point turned
        //  into it - MeshCell::angle.)
        const QPointF seen = cj.turned() ? MeshCell::turnedAbout(at, rect.center(), -cj.angle) : at;
        double p = cellPotential(seen, rect, g, side, i == j);
        const auto ki = charges.constFind(which.at(i)), kj = charges.constFind(which.at(j));
        if ((ki != charges.constEnd() || kj != charges.constEnd())
            && std::hypot(at.x() - rect.center().x(), at.y() - rect.center().y()) < kNearWidths * side * (1 + 1e-6)) {   // (a margin, as the full wave's)
            const double zi = zOf(which.at(i)), zj = zOf(which.at(j));
            QList<ChargePart> pi = ki != charges.constEnd() ? ki.value() : QList<ChargePart>{wholeCell(scaled(ci.charged(), unit), zi)};
            // (A strip's cell's parts are of its own frame: i's out of
            //  its, into j's where j is one, as the point is.)
            if (ci.turned() || cj.turned())
                for (ChargePart& part : pi) {
                    // (A via's wall's panel, of the layout's axes: into j's.)
                    if (part.plane == 3 && cj.turned()) {
                        const QPointF to = MeshCell::turnedAbout(QPointF(part.x, part.y), rect.center(), -cj.angle);
                        part.x = to.x();
                        part.y = to.y();
                        part.at -= cj.angle;
                    }
                    if (part.plane != 0) continue;
                    QPointF to(part.x, part.y);
                    if (ci.turned()) to = MeshCell::turnedAbout(to, at, ci.angle);
                    if (cj.turned()) to = MeshCell::turnedAbout(to, rect.center(), -cj.angle);
                    part.rect.translate(to.x() - part.x, to.y() - part.y);
                    part.x = to.x();
                    part.y = to.y();
                }
            const QList<ChargePart> pj = kj != charges.constEnd() ? kj.value() : QList<ChargePart>{wholeCell(rect, zj)};
            const auto correction = [&](const Green& h) { return partsCorrection(h, pi, pj, rect, seen, std::abs(zi - zj)); };
            p += local ? local(g, which.at(i), which.at(j), correction) : correction(g);
        }
        // In a box, the charge's images in its walls, each of the sign
        // its mirrors give (boxImagesOf()) - a near one over its cell as
        // a near cell is.
        if (boxReach > 0)
            for (const BoxImage& im : boxImagesOf(box, rect, at, boxReach))
                p += im.sign * cellPotential(at, im.rect, g, side, false);
        return p;
    }
};

Eigen::MatrixXd coefficients(const QList<MeshCell>& cells, const QList<int>& which,
                             const std::function<const Green&(const QString&, const QString&)>& greenOf, double unit,
                             const ExtractControl* control, const QHash<int, QList<ChargePart>>& charges = {},
                             const std::function<double(int)>& zOf = {},
                             const std::function<double(const Green&, int, int, const std::function<double(const Green&)>&)>& local = {},
                             const QRectF& box = {}, double boxReach = 0)
{
    CoefficientOf entry{cells, which, greenOf, unit, charges, zOf, local, box, boxReach, {}};
    entry.prepare();
    const int n = int(which.size());
    // (Its columns on every thread, taken in turn - each entry as one thread
    //  made it, as the compressed solve's blocks are filled: on one thread,
    //  the machine's other cores idle, the fill was most of a dense charge
    //  solve's time. Stopped: the columns not filled are nothing, and the
    //  caller, seeing it stopped, reads none of them.)
    Eigen::MatrixXd p = Eigen::MatrixXd::Zero(n, n);
    std::atomic_int next{0};
    onThreads(std::clamp(QThread::idealThreadCount(), 1, std::max(1, n / 16)), [&](int) {
        for (int j = next++; j < n; j = next++) {
            if (control != nullptr && control->fillStop != nullptr && j >= control->fillStoppedAt) control->fillStop->store(true);
            if (control != nullptr && control->stopped()) return;
            for (int i = 0; i < n; ++i) p(i, j) = entry(i, j);
            if (control != nullptr && control->filled != nullptr) ++*control->filled;
        }
    });
    return p;
}

// The antiderivative in u of ln sqrt(u^2 + d^2): a straight segment's even
// charge, in 2D, integrated along it.
double lnAntiderivative(double u, double d)
{
    const double r2 = u * u + d * d;
    double v = r2 > 0 ? 0.5 * u * std::log(r2) - u : -u;
    if (d != 0) v += d * std::atan(u / d);
    return v;
}

/// A face of a conductor's cross-section in 2D, m: from a to b along it,
/// horizontal at height z = at, or vertical at x = at.
struct Face2D {
    int net = 0;
    bool horizontal = true;
    double a = 0, b = 0, at = 0;
};

/// A conductor's cross-section: a rectangle, its faces' grid across (the
/// mesh's own lines, m) and its bottom and top, m.
struct Box2D {
    int net = 0;
    QList<double> across;
    double z0 = 0, z1 = 0;
    int up = 2;   ///< cells up each wall
};

// The potential at (x, z) of a unit charge per metre spread evenly over a
// face, over a perfect ground at z = 0 - its image at -z - where \a image,
// else in free space (to a constant, which a charge of none in all leaves
// out).
double facePotential(double x, double z, const Face2D& f, bool image = true)
{
    const auto integral = [&f, x, z](bool image) {
        if (f.horizontal) {
            const double d = z - (image ? -f.at : f.at);
            return lnAntiderivative(f.b - x, d) - lnAntiderivative(f.a - x, d);
        }
        const double d = x - f.at;
        const double a = image ? -f.b : f.a, b = image ? -f.a : f.b;
        return lnAntiderivative(b - z, d) - lnAntiderivative(a - z, d);
    };
    return ((image ? integral(true) : 0.0) - integral(false)) / (2 * M_PI * kEps0 * (f.b - f.a));
}

// L per metre of the signals among the conductors \a boxes - the nets
// \a signalNets lists, the rest held at nought with them as their return - in
// vacuum, C0^-1/c^2 of the signals' own block, by a 2D method of moments in
// closed form: every face of each rectangle - its bottom, its top and its
// two walls - in cells, an even charge on each, matched at its middle. Over
// a perfect ground where \a plane, its image below; else in free space,
// where a line's charge per metre to infinity is nothing however long it is,
// so the charge is held to none in all and the potential's constant left
// free. \a recede is a net whose every face moves \a dn into its metal, or
// -2 for the ground moving \a dn away below everything, or -1 for neither.
Eigen::MatrixXd inductance2D(const QList<Box2D>& boxes, const QList<int>& signalNets, bool plane, int recede, double dn)
{
    QList<Face2D> faces;
    for (const Box2D& box : boxes) {
        QList<double> across = box.across;
        double z0 = box.z0, z1 = box.z1;
        if (recede == box.net) {
            const double x0 = across.first(), x1 = across.last();
            for (double& x : across) x = x0 + dn + (x - x0) * (x1 - x0 - 2 * dn) / (x1 - x0);
            z0 += dn;
            z1 -= dn;
        } else if (recede == -2) {
            z0 += dn;
            z1 += dn;
        }
        // The walls' grid as the faces': the outermost half as tall.
        QList<double> zs{z0};
        const double step = (z1 - z0) / box.up;
        zs << z0 + step / 2;
        for (int i = 1; i < box.up; ++i) zs << z0 + i * step;
        zs << z1 - step / 2 << z1;
        for (int i = 0; i + 1 < across.size(); ++i) {
            faces << Face2D{box.net, true, across.at(i), across.at(i + 1), z0};
            faces << Face2D{box.net, true, across.at(i), across.at(i + 1), z1};
        }
        for (int i = 0; i + 1 < zs.size(); ++i) {
            faces << Face2D{box.net, false, zs.at(i), zs.at(i + 1), across.first()};
            faces << Face2D{box.net, false, zs.at(i), zs.at(i + 1), across.last()};
        }
    }
    const int k = int(faces.size()), ns = int(signalNets.size());
    // (A free constant and a row of ones where there is no plane.)
    const int order = plane ? k : k + 1;
    Eigen::MatrixXd p = Eigen::MatrixXd::Zero(order, order);
    for (int i = 0; i < k; ++i) {
        const Face2D& f = faces.at(i);
        const double middle = (f.a + f.b) / 2;
        const double x = f.horizontal ? middle : f.at, z = f.horizontal ? f.at : middle;
        for (int j = 0; j < k; ++j) p(i, j) = facePotential(x, z, faces.at(j), plane);
        if (!plane) p(i, k) = p(k, i) = 1;
    }
    const Eigen::PartialPivLU<Eigen::MatrixXd> lu(p);
    Eigen::MatrixXd c = Eigen::MatrixXd::Zero(ns, ns);
    for (int e = 0; e < ns; ++e) {
        Eigen::VectorXd v = Eigen::VectorXd::Zero(order);
        for (int i = 0; i < k; ++i) v(i) = faces.at(i).net == signalNets.at(e) ? 1.0 : 0.0;
        const Eigen::VectorXd q = lu.solve(v);
        for (int i = 0; i < k; ++i) {
            const int s = int(signalNets.indexOf(faces.at(i).net));
            if (s >= 0) c(s, e) += q(i);
        }
    }
    return c.inverse() / (kLightSpeed * kLightSpeed);
}

// The antiderivative of ln(x^2 + z^2) in x and z: a rectangle's even
// current, in 2D, integrated over it.
double lnSquaredArea(double x, double z)
{
    const double r2 = x * x + z * z;
    double v = -3 * x * z;
    if (r2 > 0) v += x * z * std::log(r2);
    if (x != 0) v += x * x * std::atan(z / x);
    if (z != 0) v += z * z * std::atan(x / z);
    return v;
}

/// A filament of a conductor's cross-section, m: the current in it even.
struct Filament2D {
    int net = 0;
    double x0 = 0, x1 = 0, z0 = 0, z1 = 0;
    double sigma = 0;   ///< S/m (nought: perfect)
};

// The mean of ln(1/r) at (x, z) from the points of \a f - or of its image
// below z = 0 -, in closed form.
double filamentLog(double x, double z, const Filament2D& f, bool image)
{
    const double za = image ? -f.z1 : f.z0, zb = image ? -f.z0 : f.z1;
    const double a0 = f.x0 - x, a1 = f.x1 - x, b0 = za - z, b1 = zb - z;
    const double whole = 0.5 * (lnSquaredArea(a1, b1) - lnSquaredArea(a0, b1) - lnSquaredArea(a1, b0) + lnSquaredArea(a0, b0));
    return -whole / ((f.x1 - f.x0) * (zb - za));
}

} // namespace

CurrentSolve2D currentSolve2D(const QList<CurrentBox2D>& boxes, const QList<int>& signalNets, bool plane,
                              const QList<double>& frequencies, double resolvedAt, int mostFilaments,
                              const std::function<bool()>& stopped)
{
    CurrentSolve2D out;
    constexpr double mu0 = 4e-7 * M_PI;
    const int ns = int(signalNets.size());
    if (ns == 0 || boxes.isEmpty() || frequencies.isEmpty()) return out;
    // The filaments: each rectangle's cells across as they are, and up it
    // in layers finest at its faces - a skin depth at \a resolvedAt over
    // two, or a 64th of it, at least -, twice as thick each further in.
    // (At most \a mostAcross cells across - past that its middle ones
    //  merged in twos, the three at either edge, where the current crowds,
    //  kept - and \a mostSteps layers from either face.)
    const auto filamentsOf = [&](int mostAcross, int mostSteps) {
        QList<Filament2D> filaments;
        for (const CurrentBox2D& b : boxes) {
            const double t = b.z1 - b.z0;
            if (!(t > 0) || b.across.size() < 2) continue;
            QList<double> across = b.across;
            for (int pass = 0; pass < 20 && across.size() > mostAcross + 1; ++pass) {
                QList<double> merged = across.mid(0, 4);
                for (int i = 5; i < across.size() - 4; i += 2) merged << across.at(i);
                if (merged.last() != across.at(across.size() - 4)) merged << across.at(across.size() - 4);
                merged << across.mid(across.size() - 3);
                if (merged.size() >= across.size()) break;
                across = merged;
            }
            const double skin = b.sigma > 0 ? std::sqrt(1.0 / (M_PI * resolvedAt * mu0 * b.sigma)) : 0.0;
            const double first = std::clamp(skin > 0 ? skin / 2 : t / 64, t / 64, t / 2);
            QList<double> zs{0.0};
            for (double step = first; zs.last() + step < t / 2 && zs.size() < mostSteps; step *= 2) zs << zs.last() + step;
            QList<double> up = zs;
            up << t / 2;
            for (int i = int(zs.size()) - 1; i >= 0; --i) up << t - zs.at(i);
            // (A layer of nothing, where the steps met the middle, dropped.)
            QList<double> levels;
            for (const double z : std::as_const(up))
                if (levels.isEmpty() || z - levels.last() > 1e-9 * t) levels << z;
            for (int i = 0; i + 1 < across.size(); ++i)
                for (int k = 0; k + 1 < levels.size(); ++k)
                    filaments << Filament2D{b.net, across.at(i), across.at(i + 1), b.z0 + levels.at(k), b.z0 + levels.at(k + 1), b.sigma};
        }
        return filaments;
    };
    // (Coarser till they fit: across first, 48 cells asked, then 24, 12
    //  and 6 - 7 at the fewest, the three at either edge and one between
    //  them -, then up, 8 to 2 layers from either face.)
    const int most = mostFilaments > 0 ? mostFilaments : kMostCurrentFilaments;
    int mostAcross = 48, mostSteps = 8;
    QList<Filament2D> filaments = filamentsOf(mostAcross, mostSteps);
    while (filaments.size() > most && (mostAcross > 6 || mostSteps > 2)) {
        if (mostAcross > 6) mostAcross = std::max(6, mostAcross / 2);
        else --mostSteps;
        filaments = filamentsOf(mostAcross, mostSteps);
    }
    if (filaments.size() > most) {
        out.refused = tr("its current solve would take %1 filaments at its coarsest, more than the %2 it may").arg(filaments.size()).arg(most);
        return out;
    }
    const int n = int(filaments.size());
    if (n == 0) return out;
    // The partial inductances, per metre: the mean of ln(1/r) over the
    // target (Gauss's points, six by six at itself and its near ones, its
    // middle from afar) of the source's in closed form; less its image's
    // over a plane.
    static const double g6[6] = {-0.9324695142031521, -0.6612093864662645, -0.2386191860831969,
                                 0.2386191860831969, 0.6612093864662645, 0.9324695142031521};
    static const double w6[6] = {0.1713244923791704, 0.3607615730481386, 0.4679139345726910,
                                 0.4679139345726910, 0.3607615730481386, 0.1713244923791704};
    Eigen::MatrixXd lp(n, n);
    for (int i = 0; i < n; ++i) {
        if (stopped && stopped()) return out;
        const Filament2D& a = filaments.at(i);
        const double cx = (a.x0 + a.x1) / 2, cz = (a.z0 + a.z1) / 2, size = std::max(a.x1 - a.x0, a.z1 - a.z0);
        for (int j = 0; j < n; ++j) {
            const Filament2D& b = filaments.at(j);
            const double bx = (b.x0 + b.x1) / 2, bz = (b.z0 + b.z1) / 2, bs = std::max(b.x1 - b.x0, b.z1 - b.z0);
            const bool near = std::hypot(cx - bx, cz - bz) < 2 * (size + bs);
            const auto at = [&](double x, double z) { return filamentLog(x, z, b, false) - (plane ? filamentLog(x, z, b, true) : 0.0); };
            double v = 0;
            if (near) {
                for (int p = 0; p < 6; ++p)
                    for (int q = 0; q < 6; ++q)
                        v += w6[p] * w6[q] / 4 * at(cx + g6[p] * (a.x1 - a.x0) / 2, cz + g6[q] * (a.z1 - a.z0) / 2);
            } else {
                v = at(cx, cz);
            }
            lp(i, j) = mu0 / (2 * M_PI) * v;
        }
    }
    lp = 0.5 * (lp + lp.transpose()).eval();
    // Each filament's own R per metre; a perfect one none.
    Eigen::VectorXd r(n);
    for (int i = 0; i < n; ++i) {
        const Filament2D& f = filaments.at(i);
        r(i) = f.sigma > 0 ? 1.0 / (f.sigma * (f.x1 - f.x0) * (f.z1 - f.z0)) : 0.0;
    }
    // The unknowns: the filaments' currents, each signal's voltage drop per
    // metre, and with no plane a constant (ln's scale) - the currents then
    // none in all. A signal's filaments each at its drop, a return's at
    // nought; each signal's current in all a given one.
    QList<int> netRow;   // (a filament's signal's row, or -1: a return's)
    for (const Filament2D& f : std::as_const(filaments)) netRow << int(signalNets.indexOf(f.net));
    const int order = n + ns + (plane ? 0 : 1);
    out.filaments = n;
    for (const double frequency : frequencies) {
        if (stopped && stopped()) return out;
        const double omega = 2 * M_PI * frequency;
        Eigen::MatrixXcd a = Eigen::MatrixXcd::Zero(order, order);
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) a(i, j) = std::complex<double>(i == j ? r(i) : 0.0, omega * lp(i, j));
            if (netRow.at(i) >= 0) {
                a(i, n + netRow.at(i)) = -1;
                a(n + netRow.at(i), i) = 1;
            }
            if (!plane) {
                a(i, n + ns) = 1;
                a(n + ns, i) = 1;
            }
        }
        const Eigen::PartialPivLU<Eigen::MatrixXcd> lu(a);
        Eigen::MatrixXcd z(ns, ns);
        for (int e = 0; e < ns; ++e) {
            Eigen::VectorXcd rhs = Eigen::VectorXcd::Zero(order);
            rhs(n + e) = 1;
            const Eigen::VectorXcd x = lu.solve(rhs);
            for (int s2 = 0; s2 < ns; ++s2) z(s2, e) = x(n + s2);
        }
        QList<QList<double>> rr, ll;
        for (int i = 0; i < ns; ++i) {
            QList<double> rowR, rowL;
            for (int j = 0; j < ns; ++j) {
                const std::complex<double> v = 0.5 * (z(i, j) + z(j, i));
                rowR << v.real();
                rowL << v.imag() / omega;
            }
            rr << rowR;
            ll << rowL;
        }
        out.frequencies << frequency;
        out.r << rr;
        out.l << ll;
    }
    return out;
}

namespace {

/// The most entries the compressed charge solve's near field's LU may be
/// estimated to hold (ExtractControl::mostNearFill: tests'), past which its
/// reach is halved as past its cap of pairs: some 1.2 GB of factors. A
/// uniform mesh's comes to some 170 to 310 a cell, a ring's or a disc's
/// slivers some 580 - at kMostCompressedCells, 23 million -, and Eigen's
/// int indices run out past 2,147 million.
constexpr qint64 kMostNearFill = 100000000;

/// The relative error the compressed charge solve holds P's far blocks to,
/// and so the most residual a GMRES that stalls short of its own 1e-8 is
/// taken at.
constexpr double kCompressedTolerance = 1e-6;

/*!
 * The entries an LU of the \a n by \a n near field of \a pairs (each
 * (i, j) with i <= j, its (j, i) too) would hold, estimated before it is
 * made: twice its Cholesky factor's under the minimum degree ordering of its
 * pattern, less the diagonal - its pattern symmetric, and P's near field
 * pivoted little. Counted row by row along the elimination tree (Davis,
 * "Direct Methods for Sparse Linear Systems", SIAM 2006, sections 4.1 and
 * 4.4), which takes as long as the factor has entries: stopped past \a most,
 * and then most + 1.
 */
qint64 nearFillOf(int n, const QList<QPair<int, int>>& pairs, qint64 most)
{
    if (n <= 0) return 0;
    std::vector<Eigen::Triplet<double>> entries;
    entries.reserve(std::size_t(2 * pairs.size() + n));
    for (const auto& [a, b] : pairs)
        if (a != b) {
            entries.emplace_back(a, b, 1.0);
            entries.emplace_back(b, a, 1.0);
        }
    for (int i = 0; i < n; ++i) entries.emplace_back(i, i, 1.0);
    Eigen::SparseMatrix<double> pattern(n, n);
    pattern.setFromTriplets(entries.begin(), entries.end());
    entries = {};
    // (Eigen's ordering gives the inverse permutation, as its Cholesky
    //  takes it: a cell's place in the order is its inverse's.)
    Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, int> inverse;
    Eigen::AMDOrdering<int>()(pattern, inverse);
    const Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, int> order = inverse.inverse();
    const Eigen::VectorXi& place = order.indices();
    // Each column's rows above the diagonal, in the order.
    std::vector<std::vector<int>> above(static_cast<std::size_t>(n));
    for (const auto& [a, b] : pairs) {
        if (a == b) continue;
        const int i = place(a), j = place(b);
        above[std::size_t(std::max(i, j))].push_back(std::min(i, j));
    }
    // The elimination tree (with its ancestors' paths compressed).
    std::vector<int> parent(std::size_t(n), -1), ancestor(std::size_t(n), -1);
    for (int k = 0; k < n; ++k)
        for (int i : above[std::size_t(k)])
            while (i != -1 && i < k) {
                const int next = ancestor[std::size_t(i)];
                ancestor[std::size_t(i)] = k;
                if (next == -1) parent[std::size_t(i)] = k;
                i = next;
            }
    // Row k of the factor: the nodes on the tree's paths from each of its
    // entries up to k, each once.
    std::vector<int> mark(std::size_t(n), -1);
    qint64 factor = n;
    for (int k = 0; k < n; ++k) {
        mark[std::size_t(k)] = k;
        for (int i : above[std::size_t(k)])
            for (; i != -1 && mark[std::size_t(i)] != k; i = parent[std::size_t(i)]) {
                mark[std::size_t(i)] = k;
                if (2 * ++factor - n > most) return most + 1;
            }
    }
    return 2 * factor - n;
}

/// The least width of \a outline across, at any angle: of its convex hull,
/// the least over its edges of how far its farthest corner is from each.
double leastWidthOf(const QPolygonF& outline)
{
    QList<QPointF> p(outline.begin(), outline.end());
    std::sort(p.begin(), p.end(), [](const QPointF& a, const QPointF& b) { return a.x() < b.x() || (a.x() == b.x() && a.y() < b.y()); });
    p.erase(std::unique(p.begin(), p.end()), p.end());
    if (p.size() < 3) return 0;
    const auto cross = [](const QPointF& o, const QPointF& a, const QPointF& b) {
        return (a.x() - o.x()) * (b.y() - o.y()) - (a.y() - o.y()) * (b.x() - o.x());
    };
    QList<QPointF> hull;
    for (int pass = 0; pass < 2; ++pass) {
        const qsizetype start = hull.size();
        for (qsizetype i = 0; i < p.size(); ++i) {
            const QPointF& q = p.at(pass == 0 ? i : p.size() - 1 - i);
            while (hull.size() >= start + 2 && cross(hull.at(hull.size() - 2), hull.last(), q) <= 0) hull.removeLast();
            hull << q;
        }
        hull.removeLast();
    }
    if (hull.size() < 3) return 0;
    double least = std::numeric_limits<double>::infinity();
    for (qsizetype i = 0; i < hull.size(); ++i) {
        const QPointF a = hull.at(i), b = hull.at((i + 1) % hull.size());
        const double len = std::hypot(b.x() - a.x(), b.y() - a.y());
        if (!(len > 0)) continue;
        double far = 0;
        for (const QPointF& q : std::as_const(hull)) far = std::max(far, std::abs(cross(a, b, q)) / len);
        least = std::min(least, far);
    }
    return std::isfinite(least) ? least : 0;
}

} // namespace

/// \a why says what bounds \a most where the walls are cut coarser or left
/// out: the build's own bound, or what the dense limit (a layer that ends)
/// or the compressed bound leaves the metals.
ViaWalls viaWalls(const Stack& stack, const QList<Conductor>& conductors, const Mesh& mesh, int first, double micrometre,
                  qsizetype most, const QString& why, int mostSlices, bool slicesByLayer, int halfAxis, double halfAt)
{
    ViaWalls out;
    // (A via to the ground stands on it, at the stack's foot.)
    const auto zOf = [&stack](const QString& name) { return stack.isGround(name) ? 0.0 : heightOf(stack, name); };
    struct Tall {
        int via;
        const Layer* layer;
        double lo, tall;   // m
        QPolygonF outline; // µm, open
        double perimeter;  // µm
        double side;       // µm: its panels' at most
    };
    QList<Tall> tall;
    // Each via, its metals' heights and its least width at any angle (of
    // its box, a square via turned read as wider than it is, and its walls
    // none - turned 30 degrees a cube read 15 % under the cube unturned).
    struct Candidate {
        int via;
        const Layer* layer;
        const Layer *below, *above;   // its metals (null: the ground)
        double z0, z1, wide;          // m
        QPolygonF outline;            // µm, open
        double area;                  // µm²
    };
    const auto areaOf = [](const QPolygonF& p) {
        double a = 0;
        for (int i = 0; i < p.size(); ++i) {
            const QPointF& u = p.at(i);
            const QPointF& w = p.at((i + 1) % p.size());
            a += u.x() * w.y() - w.x() * u.y();
        }
        return std::abs(a) / 2;
    };
    QList<Candidate> candidates;
    for (int v = 0; v < conductors.size(); ++v) {
        const Layer* via = stack.named(conductors.at(v).layer);
        // (A metal's walls, solved as its two faces, are wallCharges()'.)
        if (via == nullptr || via->kind != Layer::Via || via->face == Layer::Walls) continue;
        const double za = zOf(via->from), zb = zOf(via->to);
        if (za < 0 || zb < 0 || za == zb) continue;
        QPolygonF outline = conductors.at(v).outline;
        if (outline.size() > 1 && outline.first() == outline.last()) outline.removeLast();
        if (outline.size() < 3) continue;
        const double wide = leastWidthOf(outline) * micrometre;
        if (!(wide > 0)) continue;
        const Layer* from = stack.isGround(via->from) ? nullptr : stack.named(via->from);
        const Layer* to = stack.isGround(via->to) ? nullptr : stack.named(via->to);
        candidates << Candidate{v, via, za < zb ? from : to, za < zb ? to : from, std::min(za, zb), std::max(za, zb), wide, outline,
                                areaOf(outline)};
    }
    // Vias stacked through pads no larger than themselves are one column,
    // as tall as all of them: a copper pillar under its solder cap, two vias
    // each squat through a disc of their own size, carried no charge on its
    // walls where the pillar is taller than it is wide. (Through a pad more
    // than twice the larger's area - a plane - each is a via of its own: the
    // pad stands between their walls.)
    QList<int> column(candidates.size());
    std::iota(column.begin(), column.end(), 0);
    const std::function<int(int)> root = [&](int i) { return column[i] == i ? i : column[i] = root(column[i]); };
    for (int i = 0; i < candidates.size(); ++i)
        for (int j = 0; j < candidates.size(); ++j) {
            const Candidate &lower = candidates.at(i), &upper = candidates.at(j);
            if (i == j || lower.above == nullptr || lower.above != upper.below) continue;
            if (!lower.outline.boundingRect().intersects(upper.outline.boundingRect())) continue;
            const double overlap = areaOf(lower.outline.intersected(upper.outline));
            if (!(overlap >= 0.5 * std::min(lower.area, upper.area))) continue;
            // (The pad between them: each shape of their metal that meets both.)
            double pad = 0;
            for (const Conductor& c : conductors) {
                if (stack.named(c.layer) != lower.above) continue;
                const QPolygonF& o = c.outline;
                if (!o.boundingRect().intersects(lower.outline.boundingRect())) continue;
                if (areaOf(o.intersected(lower.outline)) > 0 && areaOf(o.intersected(upper.outline)) > 0) pad = std::max(pad, areaOf(o));
            }
            if (!(pad > 0) || pad > 2 * std::max(lower.area, upper.area)) continue;
            column[root(i)] = root(j);
        }
    QHash<int, double> columnLow, columnHigh, columnWide;
    QHash<int, int> columnSize;
    for (int i = 0; i < candidates.size(); ++i) {
        const int r = root(i);
        const Candidate& c = candidates.at(i);
        columnLow[r] = columnLow.contains(r) ? std::min(columnLow.value(r), c.z0) : c.z0;
        columnHigh[r] = columnHigh.contains(r) ? std::max(columnHigh.value(r), c.z1) : c.z1;
        columnWide[r] = std::max(columnWide.value(r, 0.0), c.wide);
        ++columnSize[r];
    }
    int stacked = 0;
    for (int i = 0; i < candidates.size(); ++i) {
        const Candidate& c = candidates.at(i);
        const int r = root(i);
        // (A column as tall as its widest via is wide, or taller.)
        if (columnHigh.value(r) - columnLow.value(r) < columnWide.value(r) * (1 - 1e-9)) continue;
        if (columnSize.value(r) > 1) ++stacked;
        const Layer* via = c.layer;
        const QPolygonF& outline = c.outline;
        const double z0 = c.z0, z1 = c.z1;
        double perimeter = 0;
        for (int k = 0; k < outline.size(); ++k) {
            const QPointF d = outline.at((k + 1) % outline.size()) - outline.at(k);
            perimeter += std::hypot(d.x(), d.y());
        }
        // The mesh's side beside it: the median of the metals' cells it
        // joins over its box (so the walls refine with the mesh - always
        // four up, posts ten times as tall as wide read 2 % low).
        const QRectF box = outline.boundingRect();
        QList<double> sides;
        for (const MeshCell& m : mesh.cells)
            if ((m.layer == via->from || m.layer == via->to) && m.area > 0 && m.outline.boundingRect().intersects(box))
                sides << std::sqrt(m.area);
        double side = std::min((z1 - z0) / micrometre, perimeter) / 4;
        if (!sides.isEmpty()) {
            std::nth_element(sides.begin(), sides.begin() + sides.size() / 2, sides.end());
            side = std::min(side, sides.at(sides.size() / 2));
        }
        tall << Tall{c.via, via, z0, z1 - z0, outline, perimeter, side};
    }
    if (tall.isEmpty()) return out;
    // The panels round a via, its side made \a scale times larger: each
    // side cut into its share where it has no more sides than panels, else
    // as many even lengths of its whole round, each the chord across its
    // length (a circle's many sides).
    const auto chordsOf = [halfAxis, halfAt](const Tall& t, double scale) {
        const int m = std::clamp(int(std::lround(t.perimeter / (t.side * scale))), 4, 32), sides = int(t.outline.size());
        QList<std::pair<QPointF, QPointF>> chords;
        if (sides <= m) {
            for (int i = 0; i < sides; ++i) {
                const QPointF a = t.outline.at(i), b = t.outline.at((i + 1) % sides);
                const double len = std::hypot(b.x() - a.x(), b.y() - a.y());
                if (!(len > 0)) continue;
                const int k = std::max(1, int(std::lround(len / t.perimeter * m)));
                for (int j = 0; j < k; ++j) chords << std::pair(a + (b - a) * (double(j) / k), a + (b - a) * (double(j + 1) / k));
            }
        } else {
            const auto pointAt = [&t, sides](double s) {
                for (int i = 0; i < sides; ++i) {
                    const QPointF a = t.outline.at(i), b = t.outline.at((i + 1) % sides);
                    const double len = std::hypot(b.x() - a.x(), b.y() - a.y());
                    if (s <= len || i == sides - 1) return len > 0 ? a + (b - a) * std::min(1.0, s / len) : a;
                    s -= len;
                }
                return t.outline.first();
            };
            for (int j = 0; j < m; ++j) chords << std::pair(pointAt(t.perimeter * j / m), pointAt(t.perimeter * (j + 1) / m));
        }
        // (The half beyond a plane of symmetry: each chord cut at it.)
        if (halfAxis != 0) {
            const auto along = [halfAxis](const QPointF& p) { return halfAxis == 1 ? p.x() : p.y(); };
            const double hair = 1e-9 * std::max(1.0, t.perimeter);
            QList<std::pair<QPointF, QPointF>> kept;
            for (auto [a, b] : std::as_const(chords)) {
                const double sa = along(a) - halfAt, sb = along(b) - halfAt;
                if (sa < hair && sb < hair) continue;
                if (sa < 0) a = a + (b - a) * (-sa / (sb - sa));
                else if (sb < 0) b = b + (a - b) * (-sb / (sa - sb));
                if (std::hypot(b.x() - a.x(), b.y() - a.y()) > hair) kept << std::pair(a, b);
            }
            chords = kept;
        }
        return chords;
    };
    // And up it, its side made \a scale times larger - or, by layer, the
    // most of its layer's vias.
    const auto ownUp = [micrometre, mostSlices](const Tall& t, double scale) {
        return std::clamp(int(std::lround(t.tall / micrometre / (t.side * scale))), 1, std::max(1, mostSlices));
    };
    const auto upsOf = [&](double scale) {
        QHash<const Layer*, int> ups;
        for (const Tall& t : std::as_const(tall)) ups[t.layer] = std::max(ups.value(t.layer, 1), ownUp(t, scale));
        return ups;
    };
    const auto upOf = [&](const Tall& t, double scale, const QHash<const Layer*, int>& ups) {
        return slicesByLayer ? ups.value(t.layer, 1) : ownUp(t, scale);
    };
    // (Of the chords as cut: a square's sides each a whole share of m,
    //  m = 7 cut it in eight.)
    const auto countOf = [&](double round, double up) {
        qsizetype count = 0;
        const QHash<const Layer*, int> ups = slicesByLayer ? upsOf(up) : QHash<const Layer*, int>();
        for (const Tall& t : std::as_const(tall)) count += chordsOf(t, round).size() * upOf(t, up, ups);
        return count;
    };
    QStringList layersSaid;
    for (const Tall& t : std::as_const(tall))
        if (!layersSaid.contains(t.layer->name)) layersSaid << t.layer->name;
    // (The fewest of the chords as cut, not four a via: a slot 20 by 100
    //  um is cut into its sides' shares, six round at the fewest, and two
    //  with ten cells left took twelve and were refused.)
    const qsizetype fewest = countOf(1e6, 1e6);
    if (fewest > most) {
        out.said << tr("%1 via(s) of %2 are as tall as they are wide or taller, and their walls would take %3 cells at the "
                       "fewest, more than the %4 this solve gives them (%5): their walls carry no charge, their capacitance "
                       "to each other left out.")
                        .arg(tall.size()).arg(layersSaid.join(QStringLiteral(", "))).arg(fewest).arg(std::max<qsizetype>(most, 0)).arg(why);
        return out;
    }
    // (Made coarser alike, not some vias' walls left out: past the bound
    //  every via lost its walls at once, 132 posts' C 16 % lower than 125's.)
    // Both larger alike till they fit, then as many up and round again as
    // still do: a post as tall as its side is wide has four, eight or 16
    // round, and 132 of them, past 2000 at 16 a post, fell to four, where
    // three up four round fit.
    double round = 1, up = 1;
    while (countOf(round, up) > most && round < 1e6) round = up = std::min(1e6, round * 1.25);
    while (up > 1 && countOf(round, std::max(1.0, up / 1.25)) <= most) up = std::max(1.0, up / 1.25);
    while (round > 1 && countOf(std::max(1.0, round / 1.25), up) <= most) round = std::max(1.0, round / 1.25);
    const QHash<const Layer*, int> ups = slicesByLayer ? upsOf(up) : QHash<const Layer*, int>();
    for (const Tall& t : std::as_const(tall)) {
        const QList<std::pair<QPointF, QPointF>> chords = chordsOf(t, round);
        const int slices = upOf(t, up, ups);
        const double h = t.tall / slices;   // m
        for (int slice = 0; slice < slices; ++slice) {
            const QString layer = tr("%1 (walls, %2 of %3)").arg(t.layer->name).arg(slice + 1).arg(slices);
            const double lo = t.lo + slice * h, z = lo + h / 2;
            out.height.insert(layer, z);
            for (const auto& [a, b] : std::as_const(chords)) {
                const QPointF d = b - a, middle = (a + b) / 2;
                const double len = std::hypot(d.x(), d.y());   // µm
                if (!(len > 0)) continue;
                const double side = std::max(len, h / micrometre);
                MeshCell cell;
                cell.layer = layer;
                cell.centre = middle;
                cell.outline = QPolygonF(QRectF(middle.x() - side / 2, middle.y() - side / 2, side, side));
                cell.area = side * side;
                ChargePart panel;
                panel.plane = 3;
                panel.at = std::atan2(d.y(), d.x());
                panel.x = middle.x() * micrometre;
                panel.y = middle.y() * micrometre;
                panel.z = z;
                panel.rect = QRectF(-len * micrometre / 2, lo, len * micrometre, h);
                const int index = first + int(out.cells.size());
                out.parts.insert(index, {panel});
                out.via.insert(index, t.via);
                out.cells << cell;
            }
        }
    }
    QString line = tr("%1 via(s) of %2 are as tall as they are wide or taller: their walls carry charge, %3 panels in all.")
                       .arg(tall.size()).arg(layersSaid.join(QStringLiteral(", "))).arg(out.cells.size());
    if (stacked > 0)
        line += QLatin1Char(' ') + tr("%1 of them are stacked on each other through pads no larger than themselves, each column "
                                      "as tall as it is wide or taller.")
                                       .arg(stacked);
    if (round > 1 || up > 1)
        line += QLatin1Char(' ') + tr("Their panels are coarser than the mesh beside them, to come within the %1 cells this "
                                      "solve gives them (%2).")
                                       .arg(most).arg(why);
    out.said << line;
    return out;
}

ViaWalls facingWalls(const Thickened& thick, double micrometre, const std::function<double(int)>& zOf, int first, qsizetype most, int up,
                     const QString& why)
{
    ViaWalls out;
    // Each bottom face's edge cell that faces a wall, its sides.
    struct Edge {
        int cell;
        int sides;
        double lo, hi;   // m
    };
    QList<Edge> edges;
    QHash<QString, double> narrowest;   // each metal's edge cells' least width across their walls, µm
    const QHash<int, int> facing = facingWallSides(thick, micrometre);
    QList<int> bottoms;
    for (auto it = facing.constBegin(); it != facing.constEnd(); ++it)
        if (thick.topOf.contains(it.key())) bottoms << it.key();
    std::sort(bottoms.begin(), bottoms.end());
    for (const int m : std::as_const(bottoms)) {
        const int top = thick.topOf.value(m);
        const double lo = zOf(m), hi = zOf(top);
        if (!(hi > lo)) continue;
        const int sides = facing.value(m) | facing.value(top);
        edges << Edge{m, sides, lo, hi};
        const QRectF box = thick.mesh.cells.at(m).outline.boundingRect();
        const QString& layer = thick.mesh.cells.at(m).layer;
        const double across = (sides & 3) ? box.height() : box.width();
        narrowest[layer] = std::min(narrowest.value(layer, across), across);
    }
    // And each slanted wall - a curve's, cut along it, or a slanted side's -
    // that faces metal of its layer across a gap no wider than sixteen
    // thicknesses, along its outward normal: its edge cell's own edge.
    // (wallGapsOf() pairs the walls of the layout's axes alone: a disc in a
    //  ring 3.87 µm apart, 3 µm thick, stood no wall up, its C 3 to 6 %
    //  low against a 2D solve of it, where a straight pair of the same
    //  cross-section was within 0.3 %.)
    struct Slanted {
        int cell;
        QPointF a, b;   // µm, the edge, the metal to its left looking from a to b or its right
        double lo, hi;  // m
    };
    QList<Slanted> slanted;
    {
        // (The metal it faces, the mesh's own cells of its layer: the drawn
        //  outline is a curve's tolerance off them, and a ray from a cell's
        //  side crossed its own conductor's outline there - a ring's outer
        //  wall, facing nothing, taken for one facing a gap.)
        QHash<QString, QList<int>> cellsOn;
        for (int c = 0; c < thick.cells; ++c) cellsOn[thick.mesh.cells.at(c).layer] << c;
        QList<int> walls = thick.wallOn.keys();
        std::sort(walls.begin(), walls.end());
        for (const int w : std::as_const(walls)) {
            const int m = thick.wallOn.value(w);
            const MeshCell& wall = thick.mesh.cells.at(w);
            const MeshCell& cell = thick.mesh.cells.at(m);
            // (A strip's cell - turned, MeshCell::angle - is paired here
            //  whichever way its walls run, along the layout's axes too:
            //  facingWallSides() pairs none of its walls. Left out, a pair
            //  of strips 10 µm wide, 3 µm thick and 2 µm apart, turned 45
            //  degrees, read its C12 13 % under the pair's along x, and a
            //  spiral's turns as much under each other.)
            if (wall.outline.size() < 4 || !thick.topOf.contains(m)) continue;
            const QPointF a = wall.outline.at(0), b = wall.outline.at(1), in = wall.outline.at(2) - wall.outline.at(1);
            const QPointF d = b - a;
            const double len = std::hypot(d.x(), d.y()), inward = std::hypot(in.x(), in.y());
            if (!(len > 0) || !(inward > 0)) continue;
            if (!cell.turned() && (std::abs(d.x()) <= 1e-9 * len || std::abs(d.y()) <= 1e-9 * len)) continue;
            const Layer* metal = thick.stack.named(cell.layer);
            if (metal == nullptr || !(metal->thickness > 0)) continue;
            const double t = metal->thickness / micrometre;   // µm
            const QPointF out = -in / inward, from = (a + b) / 2 + out * (1e-6 * len), to = (a + b) / 2 + out * (16 * t);
            const QRectF reach = QRectF(from, to).normalized();
            bool faces = false;
            for (const int s : cellsOn.value(cell.layer)) {
                if (s == m) continue;
                const QPolygonF& shape = thick.mesh.cells.at(s).outline;
                if (!shape.boundingRect().intersects(reach.adjusted(-1e-9, -1e-9, 1e-9, 1e-9))) continue;
                faces = shape.containsPoint(from, Qt::OddEvenFill);
                for (int k = 0; k < shape.size() && !faces; ++k) {
                    const QPointF p = shape.at(k), q = shape.at((k + 1) % shape.size());
                    const QPointF r = to - from, e = q - p;
                    const double den = r.x() * e.y() - r.y() * e.x();
                    if (std::abs(den) <= 1e-12 * std::hypot(r.x(), r.y()) * std::hypot(e.x(), e.y())) continue;
                    const QPointF f = p - from;
                    const double u = (f.x() * e.y() - f.y() * e.x()) / den, v = (f.x() * r.y() - f.y() * r.x()) / den;
                    faces = u >= 0 && u <= 1 && v >= 0 && v <= 1;
                }
                if (faces) break;
            }
            if (!faces) continue;
            const double lo = zOf(m), hi = zOf(thick.topOf.value(m));
            if (!(hi > lo)) continue;
            slanted << Slanted{m, a, b, lo, hi};
            const QRectF box = cell.outline.boundingRect();
            const double across = std::min(box.width(), box.height());
            narrowest[cell.layer] = std::min(narrowest.value(cell.layer, across), across);
        }
    }
    if (edges.isEmpty() && slanted.isEmpty()) return out;
    // How many up each metal's walls: as thick as its narrowest edge cell
    // is wide, each slice.
    const auto sidesOf = [](int sides) { return int((sides & 1) != 0) + int((sides & 2) != 0) + int((sides & 4) != 0) + int((sides & 8) != 0); };
    QHash<QString, int> ups;
    const auto slicesFor = [&](int cell, double lo, double hi) {
        const QString& layer = thick.mesh.cells.at(cell).layer;
        if (ups.contains(layer)) return;
        const double t = (hi - lo) / micrometre;
        ups.insert(layer, up > 0 ? up : std::clamp(int(std::lround(t / std::max(narrowest.value(layer), 1e-12))), 2, kMostFacingSlices));
    };
    for (const Edge& e : std::as_const(edges)) slicesFor(e.cell, e.lo, e.hi);
    for (const Slanted& e : std::as_const(slanted)) slicesFor(e.cell, e.lo, e.hi);
    const auto countOf = [&](const QHash<QString, int>& u) {
        qsizetype count = 0;
        for (const Edge& e : std::as_const(edges)) count += qsizetype(sidesOf(e.sides)) * u.value(thick.mesh.cells.at(e.cell).layer);
        for (const Slanted& e : std::as_const(slanted)) count += u.value(thick.mesh.cells.at(e.cell).layer);
        return count;
    };
    const QString bound = why.isEmpty() ? tr("the most this solve gives them") : why;
    const qsizetype wanted = countOf(ups);
    while (countOf(ups) > most) {
        bool fewer = false;
        for (int& u : ups)
            if (u > 1) {
                --u;
                fewer = true;
            }
        if (!fewer) {
            out.said << tr("The walls facing across the narrow gaps would take %1 cells at one slice up, more than the %2 this "
                           "solve has room for (%3): their charge is spread with their edge cells' over the face and its half of "
                           "the wall, which reads the C across a gap low where the cells are much narrower than the metal is "
                           "thick.")
                            .arg(countOf(ups)).arg(std::max<qsizetype>(most, 0)).arg(bound);
            return out;
        }
    }
    for (const Edge& e : std::as_const(edges)) {
        const MeshCell& cell = thick.mesh.cells.at(e.cell);
        const int slices = ups.value(cell.layer);
        const QRectF box = cell.outline.boundingRect();   // µm
        for (int k = 0; k < slices; ++k) {
            // (Graded toward both faces as the cosine: the corners'.)
            const double lo = e.lo + (e.hi - e.lo) * (1 - std::cos(M_PI * k / slices)) / 2;
            const double hi = e.lo + (e.hi - e.lo) * (1 - std::cos(M_PI * (k + 1) / slices)) / 2;
            const QString layer = tr("%1 (facing walls, %2 of %3)").arg(cell.layer).arg(k + 1).arg(slices);
            out.height.insert(layer, 0.5 * (lo + hi));
            const double h = (hi - lo) / micrometre;   // µm
            for (const int side : {1, 2, 4, 8}) {
                if (!(e.sides & side)) continue;
                const bool alongX = side <= 2;
                const double at = side == 1 ? box.top() : side == 2 ? box.bottom() : side == 4 ? box.left() : box.right();
                const double from = alongX ? box.left() : box.top(), to = alongX ? box.right() : box.bottom();
                MeshCell wall;
                wall.layer = layer;
                wall.centre = alongX ? QPointF(0.5 * (from + to), at) : QPointF(at, 0.5 * (from + to));
                // (Its box the wall's length along it and its height across:
                //  what its nearness is judged by, and a line's copies of it
                //  are as long.)
                wall.outline = alongX ? QPolygonF(QRectF(from, at - h / 2, to - from, h)) : QPolygonF(QRectF(at - h / 2, from, h, to - from));
                wall.area = (to - from) * h;
                ChargePart panel;
                panel.plane = alongX ? 1 : 2;
                panel.at = at * micrometre;
                panel.rect = QRectF(QPointF(from * micrometre, lo), QPointF(to * micrometre, hi));
                panel.x = wall.centre.x() * micrometre;
                panel.y = wall.centre.y() * micrometre;
                panel.z = 0.5 * (lo + hi);
                const int index = first + int(out.cells.size());
                out.parts.insert(index, {panel});
                out.beside.insert(index, e.cell);
                out.cells << wall;
            }
        }
    }
    // A slanted wall's slices: panels along its edge, turned its way (as a
    // via's walls are, viaWalls()), each cell a square as wide as the
    // longer of its length and its height, for its nearness.
    for (const Slanted& e : std::as_const(slanted)) {
        const MeshCell& cell = thick.mesh.cells.at(e.cell);
        const int slices = ups.value(cell.layer);
        const QPointF d = e.b - e.a, middle = (e.a + e.b) / 2;
        const double len = std::hypot(d.x(), d.y());   // µm
        for (int k = 0; k < slices; ++k) {
            const double lo = e.lo + (e.hi - e.lo) * (1 - std::cos(M_PI * k / slices)) / 2;
            const double hi = e.lo + (e.hi - e.lo) * (1 - std::cos(M_PI * (k + 1) / slices)) / 2;
            const QString layer = tr("%1 (facing walls, %2 of %3)").arg(cell.layer).arg(k + 1).arg(slices);
            out.height.insert(layer, 0.5 * (lo + hi));
            const double side = std::max(len, (hi - lo) / micrometre);
            MeshCell wall;
            wall.layer = layer;
            wall.centre = middle;
            wall.outline = QPolygonF(QRectF(middle.x() - side / 2, middle.y() - side / 2, side, side));
            wall.area = len * (hi - lo) / micrometre;
            ChargePart panel;
            panel.plane = 3;
            panel.at = std::atan2(d.y(), d.x());
            panel.x = middle.x() * micrometre;
            panel.y = middle.y() * micrometre;
            panel.z = 0.5 * (lo + hi);
            panel.rect = QRectF(-len * micrometre / 2, lo, len * micrometre, hi - lo);
            const int index = first + int(out.cells.size());
            out.parts.insert(index, {panel});
            out.beside.insert(index, e.cell);
            out.cells << wall;
        }
    }
    QStringList metals = ups.keys();
    std::sort(metals.begin(), metals.end());
    QStringList each;
    for (const QString& m : std::as_const(metals)) each << tr("%1 %2 up").arg(m).arg(ups.value(m));
    QString line = tr("The walls facing across the narrow gaps hold their charge on cells of their own, %1 in all (%2).")
                       .arg(out.cells.size()).arg(each.join(QStringLiteral(", ")));
    if (out.cells.size() < wanted)
        line += QLatin1Char(' ') + tr("Fewer slices up than the mesh beside them asks (%1 cells), to come within the %2 this solve "
                                      "has room for (%3).")
                                       .arg(wanted).arg(most).arg(bound);
    out.said << line;
    return out;
}

int facingWallCount(const Stack& stack, const QList<Conductor>& conductors, const Mesh& mesh, double micrometre)
{
    const Thickened thick = thickened(stack, conductors, mesh);
    if (!thick.any) return 0;
    const auto z = [&thick](int m) { return heightOf(thick.stack, thick.mesh.cells.at(m).layer); };
    return int(facingWalls(thick, micrometre, z, 0, std::numeric_limits<qsizetype>::max()).cells.size());
}

namespace {

/*!
 * The extraction of \a mesh, whose metals are sheets: extract() less the
 * making of a metal solved as its two faces into two sheets and its walls,
 * which it has done. \a bottomOf is each top face's cell's bottom one, so
 * that how the charge crowds is of the metal's cell, both faces together:
 * R from it at direct current is through the whole metal, as a sheet's is.
 * \a walls, given, are the metals' facing walls' cells (facingWalls()) and
 * the vias' walls' (viaWalls()), the last of \a mesh's: unknowns of the
 * charge solve alone.
 */
Extraction extractSheets(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, double micrometre,
                         const QHash<int, int>& bottomOf, const QList<ReturnMark>& marks, const ExtractControl* control,
                         const QHash<int, QList<ChargePart>>& charges = {}, const ViaWalls* walls = nullptr);

} // namespace

QStringList maxwellDoubts(const QList<QList<double>>& maxwell, const QStringList& names)
{
    QStringList out;
    const int n = int(maxwell.size());
    double largest = 0;
    for (int i = 0; i < n; ++i)
        if (i < maxwell.at(i).size()) largest = std::max(largest, std::abs(maxwell.at(i).at(i)));
    const double tol = 1e-6 * largest;
    const auto nameOf = [&names](int i) { return i < names.size() ? names.at(i) : QString::number(i + 1); };
    for (int i = 0; i < n; ++i) {
        if (maxwell.at(i).size() != n) return {QObject::tr("The capacitance matrix is not square.")};
        double sum = 0;
        for (int j = 0; j < n; ++j) sum += maxwell.at(i).at(j);
        if (!(maxwell.at(i).at(i) > tol))
            out << QObject::tr("%1's self capacitance is %2 fF, not above nought").arg(nameOf(i)).arg(maxwell.at(i).at(i) * 1e15, 0, 'g', 4);
        for (int j = i + 1; j < n; ++j)
            if (maxwell.at(i).at(j) > tol)
                out << QObject::tr("the mutual capacitance of %1 and %2 is +%3 fF, where it can only be below nought")
                           .arg(nameOf(i), nameOf(j)).arg(maxwell.at(i).at(j) * 1e15, 0, 'g', 4);
        if (sum < -tol)
            out << QObject::tr("%1's row sums to %2 fF, its capacitance to the ground and to infinity below nought")
                       .arg(nameOf(i)).arg(sum * 1e15, 0, 'g', 4);
    }
    return out;
}

namespace {

/// The most charges the solve takes compressed: the build's
/// kMostCompressedCells, or the Mesh node's Most cells where that is more -
/// or a test's lower bound (ExtractControl::compressedBound).
int compressedMostOf(const ExtractControl* control)
{
    if (control != nullptr && control->compressedBound > 0) return control->compressedBound;
    return std::max(kMostCompressedCells, control != nullptr ? control->mostCompressed : 0);
}

/// min |A x - b| over x >= 0 (Lawson and Hanson, Solving Least Squares
/// Problems, 1974, ch. 23): columns taken in one at a time by the gradient,
/// and dropped where the unconstrained solve on those in would turn one
/// negative.
Eigen::VectorXd nonNegativeLeastSquares(const Eigen::MatrixXd& a, const Eigen::VectorXd& b)
{
    const int n = int(a.cols());
    Eigen::VectorXd x = Eigen::VectorXd::Zero(n);
    std::vector<bool> in(std::size_t(n), false);
    const double small = 1e-12 * std::max(1.0, a.norm() * b.norm());
    for (int round = 0; round < 3 * n; ++round) {
        const Eigen::VectorXd w = a.transpose() * (b - a * x);
        int best = -1;
        double most = small;
        for (int j = 0; j < n; ++j)
            if (!in[std::size_t(j)] && w(j) > most) {
                most = w(j);
                best = j;
            }
        if (best < 0) break;
        in[std::size_t(best)] = true;
        for (int inner = 0; inner < 3 * n; ++inner) {
            QList<int> set;
            for (int j = 0; j < n; ++j)
                if (in[std::size_t(j)]) set << j;
            Eigen::MatrixXd part(a.rows(), set.size());
            for (int k = 0; k < set.size(); ++k) part.col(k) = a.col(set.at(k));
            const Eigen::VectorXd z = part.colPivHouseholderQr().solve(b);
            bool positive = true;
            for (int k = 0; k < set.size(); ++k) positive = positive && z(k) > 0;
            if (positive) {
                x.setZero();
                for (int k = 0; k < set.size(); ++k) x(set.at(k)) = z(k);
                break;
            }
            double step = 1;
            for (int k = 0; k < set.size(); ++k)
                if (z(k) <= 0) step = std::min(step, x(set.at(k)) / (x(set.at(k)) - z(k)));
            for (int k = 0; k < set.size(); ++k) {
                const int j = set.at(k);
                x(j) += step * (z(k) - x(j));
                if (x(j) <= 1e-15 * std::max(1.0, x.cwiseAbs().maxCoeff())) {
                    x(j) = 0;
                    in[std::size_t(j)] = false;
                }
            }
        }
    }
    return x;
}

/// \a values, each at \a samples' permittivity, fitted as q0 + sum w_i
/// eps / (eps + poles_i), q0 and w_i nought or above, each value to its
/// own share of it: [q0, w_0, w_1, ...]. \a misfit, its worst share.
Eigen::VectorXd stieltjesFit(const QList<double>& samples, const QList<double>& values, const QList<double>& poles, double* misfit)
{
    const int m = int(samples.size()), n = int(poles.size());
    Eigen::MatrixXd a(m, n + 1);
    Eigen::VectorXd b(m);
    for (int s = 0; s < m; ++s) {
        const double weight = values.at(s) != 0 ? 1 / std::abs(values.at(s)) : 1;
        a(s, 0) = weight;
        for (int i = 0; i < n; ++i) a(s, i + 1) = weight * samples.at(s) / (samples.at(s) + poles.at(i));
        b(s) = weight * values.at(s);
    }
    const Eigen::VectorXd x = nonNegativeLeastSquares(a, b);
    *misfit = 0;
    for (int s = 0; s < m; ++s) *misfit = std::max(*misfit, std::abs((a.row(s) * x)(0) - b(s)));
    return x;
}

/*!
 * The per metre Maxwell matrices \a solved, each at \a samples'
 * permittivity, fitted together as C(eps) = A + sum B_i eps / (eps +
 * poles_i), A and each B_i a sum of v v' over directions v with weights
 * nought or above - positive semidefinite, and so C's real part and minus
 * its imaginary part (G / w) at a permittivity eps_r - j t, t >= 0, with
 * them: eps / (eps + delta) has its real part above nought there and its
 * imaginary part nought or below. The directions: each net's own and each
 * two nets' together and against each other (a capacitance network's), the
 * eigenvectors of each solved matrix, and of each step from one to the next
 * - where the poles between them put their weight. (A network's alone
 * held a coplanar line's C 0.9 % off its own at the layer's permittivity.)
 * Each entry held to its share of sqrt(C_ii C_jj). \a misfit, its worst.
 */
void capacitanceFit(const QList<double>& samples, const QList<QList<QList<double>>>& solved, const QList<double>& poles,
                    Extraction::PerMetre::Conducting* fit)
{
    const int n = int(solved.first().size()), m = int(samples.size()), groups = int(poles.size()) + 1;
    const auto matrix = [n](const QList<QList<double>>& c) {
        Eigen::MatrixXd out(n, n);
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) out(i, j) = 0.5 * (c.at(i).at(j) + c.at(j).at(i));
        return out;
    };
    QList<Eigen::VectorXd> directions;
    for (int k = 0; k < n; ++k) {
        directions << Eigen::VectorXd::Unit(n, k);
        for (int l = k + 1; l < n; ++l) {
            directions << Eigen::VectorXd::Unit(n, k) + Eigen::VectorXd::Unit(n, l);
            directions << Eigen::VectorXd::Unit(n, k) - Eigen::VectorXd::Unit(n, l);
        }
    }
    if (n > 1)
        for (int s = 0; s < m; ++s) {
            const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> own(matrix(solved.at(s)));
            for (int k = 0; k < n; ++k) directions << own.eigenvectors().col(k);
            if (s + 1 < m) {
                const Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> step(matrix(solved.at(s + 1)) - matrix(solved.at(s)));
                for (int k = 0; k < n; ++k) directions << step.eigenvectors().col(k);
            }
        }
    QList<QPair<int, int>> entries;   // (i <= j)
    for (int i = 0; i < n; ++i)
        for (int j = i; j < n; ++j) entries << qMakePair(i, j);
    const int nd = int(directions.size()), ne = int(entries.size());
    Eigen::MatrixXd a = Eigen::MatrixXd::Zero(m * ne, groups * nd);
    Eigen::VectorXd b(m * ne);
    for (int s = 0; s < m; ++s) {
        const Eigen::MatrixXd c = matrix(solved.at(s));
        for (int e = 0; e < ne; ++e) {
            const auto [i, j] = entries.at(e);
            const double scale = std::sqrt(std::abs(c(i, i) * c(j, j)));
            const double weight = scale > 0 ? 1 / scale : 1;
            const int row = s * ne + e;
            b(row) = weight * c(i, j);
            for (int g = 0; g < groups; ++g) {
                const double factor = g == 0 ? 1 : samples.at(s) / (samples.at(s) + poles.at(g - 1));
                for (int k = 0; k < nd; ++k) a(row, g * nd + k) = weight * factor * directions.at(k)(i) * directions.at(k)(j);
            }
        }
    }
    const Eigen::VectorXd x = nonNegativeLeastSquares(a, b);
    fit->misfit = (a * x - b).cwiseAbs().maxCoeff();
    const auto matrixOf = [&](int g) {
        Eigen::MatrixXd w = Eigen::MatrixXd::Zero(n, n);
        for (int k = 0; k < nd; ++k) w += x(g * nd + k) * directions.at(k) * directions.at(k).transpose();
        QList<QList<double>> out(n, QList<double>(n, 0.0));
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) out[i][j] = w(i, j);
        return out;
    };
    fit->constant = matrixOf(0);
    fit->poles.clear();
    fit->weights.clear();
    for (int g = 1; g < groups; ++g) {
        bool taken = false;
        for (int k = 0; k < nd && !taken; ++k) taken = x(g * nd + k) != 0;
        if (!taken) continue;
        fit->poles << poles.at(g - 1);
        fit->weights << matrixOf(g);
    }
}

} // namespace

QList<QList<std::complex<double>>> Extraction::PerMetre::Conducting::at(double frequency) const
{
    const int n = int(constant.size());
    QList<QList<std::complex<double>>> out(n, QList<std::complex<double>>(n, 0.0));
    // (At direct current the layer is a metal: eps over eps + delta one.)
    const bool metal = !(frequency > 0);
    const std::complex<double> eps = metal ? std::complex<double>(0, 0)
                                           : std::complex<double>(epsr, -epsr * tand - sigma / (2 * M_PI * frequency * kEps0));
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) out[i][j] = constant.at(i).value(j);
    for (int p = 0; p < poles.size() && p < weights.size(); ++p) {
        const std::complex<double> share = metal ? std::complex<double>(1, 0) : eps / (eps + poles.at(p));
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) out[i][j] += weights.at(p).at(i).value(j) * share;
    }
    return out;
}

bool Extraction::PerMetre::byCurrent(double frequency, QList<QList<double>>* r, QList<QList<double>>* l) const
{
    const int m = int(currentAt.size());
    if (m == 0 || int(currentR.size()) != m || int(currentL.size()) != m) return false;
    // (Between the two about it: log R and L linear in log f - R goes as
    //  its root once the skin is thin, which that holds exactly -, or R
    //  linear where either is nought or less, a mutual one.)
    const double f = std::clamp(frequency > 0 ? frequency : currentAt.first(), currentAt.first(), currentAt.last());
    int k = 0;
    while (k + 2 < m && currentAt.at(k + 1) < f) ++k;
    const int k1 = std::min(k + 1, m - 1);
    const double t = k1 == k ? 0.0 : std::log(f / currentAt.at(k)) / std::log(currentAt.at(k1) / currentAt.at(k));
    const int ns = int(currentR.at(k).size());
    if (r != nullptr) *r = QList<QList<double>>(ns, QList<double>(ns, 0.0));
    if (l != nullptr) *l = QList<QList<double>>(ns, QList<double>(ns, 0.0));
    for (int i = 0; i < ns; ++i)
        for (int j = 0; j < ns; ++j) {
            const double r0 = currentR.at(k).at(i).at(j), r1 = currentR.at(k1).at(i).at(j);
            if (r != nullptr) (*r)[i][j] = r0 > 0 && r1 > 0 ? r0 * std::pow(r1 / r0, t) : r0 + t * (r1 - r0);
            if (l != nullptr) (*l)[i][j] = currentL.at(k).at(i).at(j) + t * (currentL.at(k1).at(i).at(j) - currentL.at(k).at(i).at(j));
        }
    return true;
}

void Extraction::PerMetre::at(double frequency, QList<QList<double>>* c, QList<QList<double>>* loss) const
{
    *c = maxwell;
    *loss = dielectricLoss;
    if (!conducting.on() || !(frequency > 0) || conducting.constant.size() != maxwell.size()) return;
    const QList<QList<std::complex<double>>> z = conducting.at(frequency);
    for (int i = 0; i < z.size(); ++i)
        for (int j = 0; j < z.at(i).size(); ++j) {
            (*c)[i][j] = z.at(i).at(j).real();
            if (i < loss->size() && j < loss->at(i).size()) (*loss)[i][j] += -z.at(i).at(j).imag();
        }
}

QString extractStepSaid(int step, int done, int all, int images)
{
    switch (step) {
    case ExtractControl::Greens:
        return images > 0 ? tr("building the stack's Green's functions, %1 of %2 (the last of %3 images)").arg(done + 1).arg(all).arg(images)
                          : tr("building the stack's Green's functions, %1 of %2").arg(done + 1).arg(all);
    case ExtractControl::Charge:
        return tr("solving the charge on the cells");
    case ExtractControl::Vacuum:
        return tr("solving the charge on the cells again in vacuum, for C0");
    case ExtractControl::CrossSection:
        return tr("solving the line's middle cross-section");
    case ExtractControl::Losses:
        return tr("solving again for each lossy dielectric's share of the field, %1 of %2").arg(done + 1).arg(all);
    case ExtractControl::Loop:
        return tr("finding the loop's inductance over its runs of current");
    case ExtractControl::Ended:
        return done < 0 ? tr("solving the correction of the layers that end over its panels")
                        : tr("building the Green's functions of the layers that end, %1 of %2").arg(done).arg(all);
    case ExtractControl::Conducting:
        return tr("solving the line's cross-section again over the permittivity of the layer that conducts, %1 of %2")
            .arg(done + 1)
            .arg(all);
    case ExtractControl::Current:
        return tr("solving where the current runs across the line's metals, for its L and R");
    default:
        return tr("starting");
    }
}

Extraction extract(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, double micrometre,
                   const QList<ReturnMark>& returns, const ExtractControl* control)
{
    // A metal solved as its two faces is two sheets and the walls that join
    // them, which is what the rest solves (thickened()).
    const Thickened thick = thickened(stack, conductors, mesh);
    // (Its rooms beside its walls ended as the layers they are filled with:
    //  roomsEnded().)
    ExtractControl roomed;
    if (control != nullptr && thick.any && !control->extents.isEmpty()) {
        const QList<Extent> extents = roomsEnded(control->extents, thick.filledBy);
        if (extents.size() != control->extents.size()) {
            roomed = *control;
            roomed.extents = extents;
            control = &roomed;
        }
    }
    // (Each cell's charge spread as its edges have it: chargeParts(), a
    //  sheet's too. The walls' charge, which neither face holds, on cells of
    //  their own up the walls facing across a narrow gap - facingWalls(),
    //  below -, else spread with the edge cell's as the full wave has it:
    //  wallCharges().)
    const Stack& sheets = thick.any ? thick.stack : stack;
    const QList<Conductor>& shapes = thick.any ? thick.conductors : conductors;
    const auto faceHeight = [&](int m) { return heightOf(sheets, thick.mesh.cells.at(m).layer); };
    qsizetype metals = 0;
    for (const Net& n : netsOf(thick.any ? thick.mesh : mesh, shapes, sheets)) metals += n.cells.size();
    const bool ending = control != nullptr && !control->extents.isEmpty();
    const int denseMost = control != nullptr && control->mostDense > 0 ? control->mostDense : kMostCharges;
    const int compressedMost = compressedMostOf(control);
    // A tall via's walls: cells of the charge solve after the mesh's own,
    // given their room first - without it they carry no charge at all,
    // where a metal's facing walls still have theirs spread with their edge
    // cells'. (With a layer that ends the solve is dense, and they get what
    // its dense limit leaves the metals' cells: counted against it as they
    // were, two posts that solved with squat vias were refused, and the
    // refusal asked for fewer cells across a conductor, which left the
    // walls as many. With none, what the compressed bound leaves them:
    // given the build's bound on them whatever the metals left, a mesh just
    // under the compressed bound with tall vias built the stack's Green's
    // functions, minutes of them, and was refused after.)
    Mesh withWalls = thick.any ? thick.mesh : mesh;
    qsizetype most = kMostWallCells;
    QString why = tr("the build's bound on them");
    if (ending && denseMost - metals < most) {
        most = denseMost - metals;
        why = tr("what the dense limit of %1 leaves beside the metals' %2, a layer ending").arg(denseMost).arg(metals);
    } else if (!ending && compressedMost - metals < most) {
        most = compressedMost - metals;
        why = tr("what the compressed bound of %1 leaves beside the metals' %2").arg(compressedMost).arg(metals);
    }
    ViaWalls walls = viaWalls(sheets, shapes, withWalls, int(withWalls.cells.size()), micrometre, most, why);
    withWalls.cells += walls.cells;
    // The walls facing across a narrow gap: cells of their own, up each
    // edge cell's side (facingWalls()), in what the metals and the vias'
    // walls leave of the dense limit where a layer ends, else of the
    // compressed bound. Spread with the edge cell's charge over its face and
    // its half of the wall by area, a wall's charge was as dense as its
    // face's edge: the C across a gap fell as the mesh was refined, and did
    // not settle - two strips 0.49 µm thick 0.5 µm apart, their C12 1.2 %
    // under a 2D solve's of their faces and facing walls at four cells
    // across, 3.1 % at sixteen. Where the solve has no room for them, spread
    // so still, said.
    const qsizetype taken = metals + walls.cells.size();
    const QString room = ending ? tr("what the dense limit of %1 leaves beside the metals' %2 and the vias' walls' %3, a layer ending")
                                      .arg(denseMost).arg(metals).arg(walls.cells.size())
                                : tr("what the compressed bound of %1 leaves beside the metals' %2 and the vias' walls' %3")
                                      .arg(compressedMost).arg(metals).arg(walls.cells.size());
    const ViaWalls facing = thick.any ? facingWalls(thick, micrometre, faceHeight, int(withWalls.cells.size()),
                                                    (ending ? denseMost : compressedMost) - taken, 0, room)
                                      : ViaWalls();
    QHash<int, QList<ChargePart>> parts = chargeParts(thick, micrometre, faceHeight, facing.cells.isEmpty());
    withWalls.cells += facing.cells;
    for (auto it = walls.parts.constBegin(); it != walls.parts.constEnd(); ++it) parts.insert(it.key(), it.value());
    // (The vias' walls' cells first, then the facing walls': one set of walls.)
    const QStringList viaSaid = walls.said;
    walls.cells += facing.cells;
    for (auto it = facing.parts.constBegin(); it != facing.parts.constEnd(); ++it) {
        parts.insert(it.key(), it.value());
        walls.parts.insert(it.key(), it.value());
    }
    walls.beside = facing.beside;
    for (auto it = facing.height.constBegin(); it != facing.height.constEnd(); ++it) walls.height.insert(it.key(), it.value());
    Extraction out = extractSheets(withWalls, shapes, sheets, micrometre, thick.any ? thick.bottomOf : QHash<int, int>{}, returns,
                                   control, parts, walls.cells.isEmpty() ? nullptr : &walls);
    out.lines = (thick.any ? thick.said : QStringList()) + viaSaid + facing.said + out.lines;
    return out;
}

namespace {

Extraction extractSheets(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, double micrometre,
                         const QHash<int, int>& bottomOf, const QList<ReturnMark>& marks, const ExtractControl* control,
                         const QHash<int, QList<ChargePart>>& charges, const ViaWalls* walls)
{
    const auto zOf = [&mesh, &stack, walls](int m) {
        if (walls != nullptr)
            if (const auto it = walls->height.constFind(mesh.cells.at(m).layer); it != walls->height.constEnd()) return it.value();
        return heightOf(stack, mesh.cells.at(m).layer);
    };
    Extraction out;
    // Stopped: said, and nothing more done.
    const auto stopped = [&out, control] {
        if (control == nullptr || !control->stopped()) return false;
        out.problems << tr("Stopped.");
        return true;
    };
    if (control != nullptr) control->at(ExtractControl::Starting);
    if (mesh.cells.isEmpty()) {
        out.problems << tr("There are no cells to solve on: mesh the layout first.");
        return out;
    }
    const QList<Net> nets = netsOf(mesh, conductors, stack);
    if (nets.isEmpty()) {
        out.problems << tr("No cell of the mesh belongs to a conductor of the stack.");
        return out;
    }
    // More charges than the dense solve takes: said before the stack's
    // Green's functions are built for it, which took an octagonal spiral of
    // 88,000 cells five minutes before it was refused.
    {
        qsizetype charges = 0;
        for (const Net& n : nets) charges += n.cells.size();
        // (Past the dense limit the charge is solved compressed - its far
        //  blocks of low rank, by iteration -, to the compressed mesh's own
        //  bound, where past 8,000 cells it was refused.)
        const int compressedMost = compressedMostOf(control);
        if (charges > compressedMost) {
            out.unknowns = int(charges);
            out.problems << tr("%1 cells is more than this build will solve the charge on, compressed (%2 at most): ask for "
                               "fewer cells across a conductor, or a larger largest cell.")
                                .arg(charges).arg(compressedMost);
            return out;
        }
    }
    // Every net is free, held at a volt in turn, and the lines are of the
    // signals with the returns at nought: a via to the ground holds what it
    // lands on at the ground's potential, so it is a return (once refused,
    // "solve it full-wave"), as is a net marked one, and with no ground
    // plane a coplanar line's grounds (returnNetsOf()).
    out.returns = returnNetsOf(nets, mesh, conductors, stack, marks, &out.returnsSaid);
    if (!out.returnsSaid.isEmpty()) out.lines << out.returnsSaid;
    // Every metal the cells are on, and where each sits once the metals
    // are collapsed to sheets.
    QStringList layers;
    for (const Net& n : nets)
        for (const QString& l : n.layers)
            if (!layers.contains(l)) layers << l;
    QMap<QString, double> height;
    for (const QString& name : std::as_const(layers)) {
        const Layer* metal = stack.named(name);
        if (metal == nullptr) {
            out.problems << tr("The stack has no layer %1.").arg(name);
            return out;
        }
        if (metal->kind != Layer::Metal) {
            out.problems << tr("%1 is not a metal of the stack: only a metal carries the charge this solves for.")
                                .arg(metal->name);
            return out;
        }
        height.insert(name, heightOf(stack, name));
    }
    // The vias' walls' cells, each of the net of the metal its via lands
    // on - where a cell of it holds the via's centre, else where one's box
    // meets the via's -, and their layers' heights: unknowns of the charge
    // solve after the nets' own cells, which the rest is of.
    QList<int> wallCells, wallNet, wallBeside;   // (beside: a facing wall's edge cell, else -1)
    QStringList wallLayers;
    if (walls != nullptr) {
        QHash<int, int> netOfVia;
        for (auto it = walls->via.constBegin(); it != walls->via.constEnd(); ++it) {
            const int v = it.value();
            if (!netOfVia.contains(v)) {
                const Layer* via = stack.named(conductors.at(v).layer);
                const QRectF foot = conductors.at(v).outline.boundingRect();
                const QPointF centre = foot.center();
                int found = -1, touched = -1;
                for (int i = 0; i < nets.size() && found < 0; ++i)
                    for (const int c : nets.at(i).cells) {
                        const MeshCell& cell = mesh.cells.at(c);
                        if (via == nullptr || (cell.layer != via->from && cell.layer != via->to)) continue;
                        if (!cell.outline.boundingRect().intersects(foot)) continue;
                        if (touched < 0) touched = i;
                        if (cell.outline.containsPoint(centre, Qt::OddEvenFill)) {
                            found = i;
                            break;
                        }
                    }
                netOfVia.insert(v, found >= 0 ? found : touched);
            }
            const int net = netOfVia.value(v);
            if (net < 0) continue;
            wallCells << it.key();
            wallNet << net;
            wallBeside << -1;
        }
        // A metal's facing walls' (facingWalls()): the net of the edge cell
        // each stands on.
        if (!walls->beside.isEmpty()) {
            QHash<int, int> netOfCell;
            for (int i = 0; i < nets.size(); ++i)
                for (const int c : nets.at(i).cells) netOfCell.insert(c, i);
            for (auto it = walls->beside.constBegin(); it != walls->beside.constEnd(); ++it) {
                const int net = netOfCell.value(it.value(), -1);
                if (net < 0) continue;
                wallCells << it.key();
                wallNet << net;
                wallBeside << it.value();
            }
        }
        // (In the mesh's order, as the rest.)
        QList<int> order(wallCells.size());
        std::iota(order.begin(), order.end(), 0);
        std::sort(order.begin(), order.end(), [&wallCells](int a, int b) { return wallCells.at(a) < wallCells.at(b); });
        QList<int> cells, netOf, beside;
        for (const int k : std::as_const(order)) {
            cells << wallCells.at(k);
            netOf << wallNet.at(k);
            beside << wallBeside.at(k);
            const QString& layer = mesh.cells.at(wallCells.at(k)).layer;
            if (!wallLayers.contains(layer)) {
                wallLayers << layer;
                height.insert(layer, walls->height.value(layer));
            }
        }
        wallCells = cells;
        wallNet = netOf;
        wallBeside = beside;
    }
    // (The Green's functions are of the metals' heights and the walls'.)
    const QStringList greenLayers = layers + wallLayers;

    const Layers stackLayers = layersOf(stack);
    if (!stackLayers.ok()) {
        out.problems += stackLayers.problems;
        return out;
    }
    // A box (the lid's side walls): its images out to where, between the
    // ground and the lid, a charge's potential has died as K0(kappa_1 rho) to
    // a part in 1e11 - 25 / kappa_1, kappa_1 the stack's own (staticDecay()):
    // pi/H for one fill, a fifth of that with a dense layer between thin
    // ones, where eight heights left 2 % out (the review of a7684188). Every
    // cell inside it, none touching a wall - shorted to it -; no layer that
    // ends in it (its correction knows no walls), said.
    double boxReach = 0;
    if (stackLayers.walls) {
        boxReach = 25 / staticDecay(stackLayers);
        const double hair = 1e-9 * std::max(stackLayers.box.width(), stackLayers.box.height());
        const QRectF inside = stackLayers.box.adjusted(hair, hair, -hair, -hair);
        for (const MeshCell& c : mesh.cells)
            if (!stackLayers.box.contains(scaled(c.outline.boundingRect(), micrometre))) {
                out.problems << tr("A conductor reaches beyond the box: its side walls stand round %1 to %2 µm in x and %3 to %4 µm "
                                   "in y.")
                                    .arg(stackLayers.box.left() * 1e6, 0, 'g', 6).arg(stackLayers.box.right() * 1e6, 0, 'g', 6)
                                    .arg(stackLayers.box.top() * 1e6, 0, 'g', 6).arg(stackLayers.box.bottom() * 1e6, 0, 'g', 6);
                return out;
            }
        for (const MeshCell& c : mesh.cells)
            if (!inside.contains(scaled(c.outline.boundingRect(), micrometre))) {
                out.problems << tr("A conductor touches the box's wall: it is shorted to it, and has no charge of its own to solve "
                                   "for - keep it off the walls.");
                return out;
            }
        if (control != nullptr && !control->extents.isEmpty()) {
            out.problems << tr("A layer that ends at its shapes is not solved in a box: its correction knows no walls.");
            return out;
        }
        out.lines << tr("A box of %1 by %2 µm: its perfect side walls with the ground and the lid, each charge's images in them "
                        "out to %3 µm.")
                         .arg(stackLayers.box.width() * 1e6, 0, 'g', 4).arg(stackLayers.box.height() * 1e6, 0, 'g', 4)
                         .arg(boxReach * 1e6, 0, 'g', 4);
    }
    // A layer that ends (rf25_dielectric.h): the Green's functions of the
    // background - each such layer as it is beyond its shapes -, and its
    // shapes' polarization added to the potential coefficients below.
    DielectricPlan plan;
    plan.background = stackLayers;
    if (control != nullptr && !control->extents.isEmpty()) {
        QRectF around;
        for (const MeshCell& c : mesh.cells) around = around.united(scaled(c.outline.boundingRect(), micrometre));
        plan = dielectricPlan(stackLayers, control->extents, around);
        if (!plan.ok()) {
            out.problems += plan.problems;
            return out;
        }
        out.lines += plan.lines;
    }
    // (The background whenever a plan was made: a layer with no shape near
    //  the conductors leaves the plan no region, but is still what it is
    //  beyond its shapes there. The stack as drawn, taken for a plan with
    //  no region, put it everywhere - a laminate line far from a die read
    //  the die's underfill, oxide and silicon over it, 39.3 Ohm odd mode
    //  where air gives 50.8 - while the plan's line said eps_r 1.)
    const Layers layers0 = plan.background;
    // (Such a layer's slab is what is beyond its shapes, with none of the
    //  layer's own loss or conduction.)
    const QStringList farFromAll = plan.beyondOnly;
    // The same stack with every dielectric vacuum, for C0 - and, where a
    // layer is magnetic, each its 1/mur by duality (Pucel and Masse, IEEE
    // Trans. MTT 20(5), 1972): the magnetic problem of a quasi-TEM line is
    // the electric one with eps_r replaced by 1/mu_r, so L = 1/(c0^2 C0) of
    // that stack is the magnetic line's L, and eps_eff = C/C0 its
    // eps_eff mu_eff - its phase constant k0 sqrt(eps_eff mu_eff) and its Z0
    // sqrt(L/C) as the formulas have them.
    Layers vacuum = layers0;
    bool magnetic = false, magneticLoss = false;
    for (Layers::Slab& slab : vacuum.slabs) {
        magnetic = magnetic || slab.mur != 1;
        magneticLoss = magneticLoss || slab.mtand > 0;
        slab.epsr = slab.mur > 0 ? 1 / slab.mur : 1;
        slab.epsz = 0;   // (vacuum is isotropic: a uniaxial slab's along z gone with it)
    }
    vacuum.epsrAbove = vacuum.epsrBelow = 1;
    if (magnetic)
        out.lines << tr("A layer is magnetic: C0, and L = 1/(c0^2 C0), are of the stack with 1/mu_r for each layer's "
                        "permittivity (duality), so eps_eff is eps_eff mu_eff here - its phase constant k0 "
                        "sqrt(eps_eff mu_eff) and Z0 sqrt(L/C). Its magnetic loss is the full wave's alone.");
    else if (magneticLoss)
        out.lines << tr("A layer has a magnetic loss tangent: its loss is the full wave's alone, and not in this solve's.");
    // A dielectric that conducts - a silicon substrate's few S/m: this solve
    // is of the real permittivity, its loss a loss tangent's small share
    // of the field (below), and a conductivity is no such share. Its
    // tangent sigma / (omega eps) is some 15 for 10 S/m at 1 GHz, the field
    // itself changed by it - the slow-wave mode of a line over oxide on
    // silicon (Hasegawa et al., IEEE Trans. MTT 19(11), 1971). A uniform
    // line over one such layer takes it, of the frequency
    // (PerMetre::conducting, below); else it is left out, and said so: it
    // was left out without a word, C and G read as without it.
    // (One whose tangent at 1 MHz, the foot of an RF sweep, is under a
    //  thousandth - a glass's 1e-14 S/m, a semi-insulator's - left out with
    //  a line alone: it was warned of as silicon is, and would be solved
    //  over its permittivity eleven times for nothing.)
    QList<const Layer*> conductingLayers, barelyConducting;
    for (const Layer& l : stack.layers)
        if ((l.kind == Layer::Dielectric || l.kind == Layer::Substrate) && l.sigma > 0 && !farFromAll.contains(l.name))
            (l.sigma / (2 * M_PI * 1e6 * kEps0 * std::max(1.0, l.epsr)) >= 1e-3 ? conductingLayers : barelyConducting) << &l;
    for (const Layer* l : std::as_const(barelyConducting))
        out.lines << tr("%1 conducts (%2 S/m), its loss tangent of that under a thousandth at 1 MHz and less above: left out.")
                         .arg(l->name)
                         .arg(l->sigma, 0, 'g', 3);
    if (layers0.groundAbove)
        out.lines << tr("A perfect metal lid closes the stack at %1 µm: the charges' images, and C0's, are of the ground and "
                        "the lid together.")
                         .arg(layers0.height() * 1e6, 0, 'g', 4);
    // A Green's function for each pair of metals - the potential at a
    // point on one of a charge on the other - built once and shared by
    // every pair of cells on them. They are symmetric, so a pair is
    // wanted one way round only.
    // One for each unordered pair: the Green's function is symmetric, and
    // building it once both ways round would give two tables over distance
    // whose interpolation differs a little - which would make the
    // capacitance matrix asymmetric for no physical reason.
    const auto keyOf = [](const QString& a, const QString& b) {
        return a <= b ? a + QLatin1Char('|') + b : b + QLatin1Char('|') + a;
    };
    QMap<QString, Green> greens, bareGreens;
    for (const QString& a : std::as_const(greenLayers))
        for (const QString& b : std::as_const(greenLayers)) {
            const QString key = keyOf(a, b);
            if (greens.contains(key)) continue;
            greens.insert(key, Green(layers0, height.value(a), height.value(b)));
            bareGreens.insert(key, Green(vacuum, height.value(a), height.value(b)));
            if (!greens.value(key).ok()) {
                out.problems += greens.value(key).problems();
                return out;
            }
        }
    // Built here, each in turn, where they were built as the matrix first
    // asked for one: what is being done is then said as it is done, a
    // stop is seen while one is built, and a stack whose images do not
    // settle says so before a cell is solved.
    {
        int built = 0;
        const int all = int(greens.size() + bareGreens.size());
        for (QMap<QString, Green>* some : {&greens, &bareGreens})
            for (Green& g : *some) {
                if (control != nullptr) {
                    control->at(ExtractControl::Greens, built, all);
                    g.stopWith(control->stop);
                    if (control->mostPairs > 0) g.limitPairs(control->mostPairs);
                }
                const int count = int(g.images().size());
                if (stopped()) return out;
                if (!g.ok()) {
                    out.problems += g.problems();
                    return out;
                }
                // (The stack's: the vacuum's, built after, have none.)
                if (control != nullptr && control->images != nullptr && some == &greens) control->images->store(count);
                ++built;
            }
    }
    // (By reference to the maps themselves: a helper that took one as a
    // parameter and captured that would hand out a reference to its own
    // argument, which is gone by the time the matrix is filled.)
    const auto fromStack = [&greens, &keyOf](const QString& a, const QString& b) -> const Green& {
        const auto it = greens.constFind(keyOf(a, b));
        return it != greens.constEnd() ? it.value() : greens.constBegin().value();
    };
    const auto fromVacuum = [&bareGreens, &keyOf](const QString& a, const QString& b) -> const Green& {
        const auto it = bareGreens.constFind(keyOf(a, b));
        return it != bareGreens.constEnd() ? it.value() : bareGreens.constBegin().value();
    };

    QList<int> which;
    for (const Net& n : nets) which += n.cells;
    const int n = int(which.size());
    // The charge solve's unknowns: the cells, then the walls' - the metals'
    // facing walls' and the vias'.
    const QList<int> solved = which + wallCells;
    const int nAll = int(solved.size());
    out.unknowns = nAll;
    if (const int compressedMost = compressedMostOf(control); nAll > compressedMost) {
        out.problems << tr("%1 cells is more than this build will solve the charge on, compressed (%2 at most): ask for fewer "
                           "cells across a conductor, or a larger largest cell.")
                            .arg(nAll).arg(compressedMost);
        return out;
    }
    // Past the dense limit: held compressed, solved by iteration. A layer
    // that ends adds a correction between every two cells, dense, which it
    // cannot hold.
    const int denseMost = control != nullptr && control->mostDense > 0 ? control->mostDense : kMostCharges;
    const bool compressedSolve = nAll > denseMost;
    if (compressedSolve && !plan.isEmpty()) {
        QStringList ended;
        if (control != nullptr)
            for (const Extent& e : control->extents)
                if (!ended.contains(e.layer)) ended << e.layer;
        out.problems << tr("%1 cells is past the dense limit (%2), and %3 ends: the correction of a layer that ends is between "
                           "every two cells, which a compressed solve does not hold yet. Ask for fewer cells across a "
                           "conductor, or a larger largest cell, to come under the dense limit.")
                            .arg(nAll).arg(denseMost).arg(ended.isEmpty() ? tr("a layer of the stack") : ended.join(QStringLiteral(", ")));
        return out;
    }

    // The ended layers' correction to the potential coefficients, between
    // the unknowns in their order.
    DielectricCorrection dielectric;
    QList<ChargedCell> charged;   // (kept for a lossy region's nudge, below)
    if (!plan.isEmpty()) {
        for (const int k : std::as_const(solved)) {
            ChargedCell c;
            c.rect = scaled(mesh.cells.at(k).charged(), micrometre);
            c.z = height.value(mesh.cells.at(k).layer);
            charged << c;
        }
        // (Its Green's functions counted as they are built: ExtractControl::Ended.)
        dielectric = dielectricCorrection(plan, charged, false, control != nullptr ? control->stop : nullptr,
                                          control != nullptr ? control->mostPanels : 0, [control](int done, int all) {
                                              if (control != nullptr) control->at(ExtractControl::Ended, done, all);
                                          });
        if (stopped()) return out;
        if (!dielectric.ok()) {
            out.problems += dielectric.problems;
            return out;
        }
        out.lines += dielectric.lines;
    }
    const bool corrected = dielectric.delta.size() > 0;

    // The edge profile's correction (partsCorrection()) where a layer ends:
    // of the stack as it is where the cell is - each ended layer as inside
    // its shapes where the cell's centre is within them -, not the
    // background's. The correction is the charge's own near field, the
    // images where the charge is; the background's vacuum where the metal
    // lies on its substrate put the whole of it in air, which the
    // polarization's coarse panels, solved for even charge, do not take
    // back: a stub on a substrate ended 30 µm beside it read 4 % more
    // capacitance than on the substrate everywhere. A pair across the
    // shapes' edge takes the mean of its cells' two.
    QHash<int, int> insideOf;   // a cell's: which regions it is within, a bit each
    QMap<QString, Green> localGreens;
    QSet<int> masks;
    // (Of \a regions as given: a lossy region's nudge builds its own.)
    const auto localGreensOf = [&](const QList<DielectricPlan::Region>& regions, QMap<QString, Green>& into) {
        for (const int mask : std::as_const(masks)) {
            Layers local = layers0;
            for (int r = 0; r < regions.size() && r < 30; ++r)
                if (mask & (1 << r)) local.slabs[regions.at(r).slab].epsr += regions.at(r).delta;
            for (const QString& a : std::as_const(greenLayers))
                for (const QString& b : std::as_const(greenLayers)) {
                    const QString key = keyOf(a, b) + QLatin1Char('#') + QString::number(mask);
                    if (into.contains(key)) continue;
                    into.insert(key, Green(local, height.value(a), height.value(b)));
                    Green& g = into[key];
                    if (control != nullptr) {
                        g.stopWith(control->stop);
                        if (control->mostPairs > 0) g.limitPairs(control->mostPairs);
                    }
                    g.images();
                    if (stopped()) return false;
                    if (!g.ok()) {
                        out.problems += g.problems();
                        return false;
                    }
                }
        }
        return true;
    };
    if (corrected && !charges.isEmpty()) {
        for (int i = 0; i < nAll; ++i) {
            // (A cell buried in a region - a via's wall's - is of the
            //  background, its charge as the region has it seen whole:
            //  DielectricCorrection::buried.)
            if (i < dielectric.buried.size() && dielectric.buried.at(i) != 1) continue;
            const int k = solved.at(i);
            const QPointF c = mesh.cells.at(k).centre * micrometre;
            int mask = 0;
            for (int r = 0; r < plan.regions.size() && r < 30; ++r)
                for (const QPolygonF& o : plan.regions.at(r).outline)
                    if (o.containsPoint(c, Qt::OddEvenFill)) mask |= 1 << r;
            if (mask != 0) insideOf.insert(k, mask);
        }
        for (const int mask : std::as_const(insideOf)) masks.insert(mask);
        if (!localGreensOf(plan.regions, localGreens)) return out;
    }
    // (localGreens by the two layers' places in greenLayers and the mask,
    //  looked up once - as tabled() does the others -, made again each time
    //  localGreens is: its key made and searched for at every near pair was
    //  a fifth of a charge solve's time where a layer ends.)
    QHash<quint64, const Green*> localTable;
    const auto tableLocal = [&] {
        localTable.clear();
        const qsizetype nl = greenLayers.size();
        for (const int mask : std::as_const(masks))
            for (qsizetype i = 0; i < nl; ++i)
                for (qsizetype j = 0; j < nl; ++j) {
                    const auto it = localGreens.constFind(keyOf(greenLayers.at(i), greenLayers.at(j)) + QLatin1Char('#') + QString::number(mask));
                    if (it != localGreens.constEnd()) localTable.insert((quint64(i * nl + j) << 32) | quint32(mask), &it.value());
                }
    };
    tableLocal();
    const auto localCorrection = [&](const Green& g, int a, int b, const std::function<double(const Green&)>& correction) {
        const auto of = [&](int k) -> const Green& {
            const int mask = insideOf.value(k, 0);
            if (mask == 0) return g;
            const QString& la = mesh.cells.at(a).layer;
            const QString& lb = mesh.cells.at(b).layer;
            const qsizetype i = greenLayers.indexOf(la), j = i < 0 ? -1 : greenLayers.indexOf(lb);
            if (j < 0) {
                const auto it = localGreens.constFind(keyOf(la, lb) + QLatin1Char('#') + QString::number(mask));
                return it != localGreens.constEnd() ? it.value() : g;
            }
            const auto it = localTable.constFind((quint64(i * greenLayers.size() + j) << 32) | quint32(mask));
            return it != localTable.constEnd() ? *it.value() : g;
        };
        const Green& ga = of(a);
        const Green& gb = of(b);
        if (&ga == &gb) return correction(ga);
        return 0.5 * (correction(ga) + correction(gb));
    };

    // Which net each unknown belongs to, in the order they were gathered.
    QList<int> netOf;
    netOf.reserve(n);
    for (int i = 0; i < nets.size(); ++i)
        for (int k = 0; k < nets.at(i).cells.size(); ++k) netOf << i;

    // The line's per-metre values are of its middle cross-section, as if
    // the line ran on for ever: each cell there a strip the line's whole
    // length, tiled by copies of itself end to end, and the charge per
    // metre on those strips solved for. Its two open ends' fringing is then
    // not in it at all. Dividing the whole charge by the length put both
    // ends' fringing into every value "per metre" - a 50 Ohm line came out
    // 7 % low, a coupled pair's even mode 9 %. Nor is the middle of the line enough, nor the difference of
    // the line and its half: in vacuum what the ends do falls off as a power
    // of the distance, not at once, and both left the C0 of a 1000 µm line
    // over 100 µm a per cent high.
    QRectF all;
    for (const int k : std::as_const(which)) all = all.united(mesh.cells.at(k).outline.boundingRect());
    // Along x or along y: the longer side - or the way every net runs the
    // whole length of, where that is the shorter, the nets side by side
    // across it no further apart than it is long: a short GSSG is wider
    // than it is long, and two pads far apart are no line.
    QList<QRectF> netBoxes(nets.size());
    for (int k = 0; k < n; ++k) netBoxes[netOf.at(k)] = netBoxes.at(netOf.at(k)).united(mesh.cells.at(which.at(k)).outline.boundingRect());
    bool spansX = true, spansY = true;
    for (const QRectF& b : std::as_const(netBoxes)) {
        spansX = spansX && b.width() >= 0.999 * all.width();
        spansY = spansY && b.height() >= 0.999 * all.height();
    }
    bool alongX = all.width() >= all.height();
    if (spansX != spansY && spansX != alongX) {
        QList<std::pair<double, double>> across;
        for (const QRectF& b : std::as_const(netBoxes)) across << (spansX ? std::pair(b.top(), b.bottom()) : std::pair(b.left(), b.right()));
        std::sort(across.begin(), across.end());
        double widest = 0, reach = across.isEmpty() ? 0 : across.first().second;
        for (const auto& [from, to] : std::as_const(across)) {
            widest = std::max(widest, from - reach);
            reach = std::max(reach, to);
        }
        if (widest <= (spansX ? all.width() : all.height())) alongX = spansX;
    }
    const double lineFrom = alongX ? all.left() : all.top();
    const double lineLength = alongX ? all.width() : all.height();   // (the layout's units)
    const double middle = lineFrom + lineLength / 2;
    const double eps = 1e-6 * std::max(1.0, lineLength);
    const auto alongOf = [alongX](const QRectF& b) { return alongX ? std::pair(b.left(), b.right()) : std::pair(b.top(), b.bottom()); };
    const auto acrossOf = [alongX](const QRectF& b) { return alongX ? std::pair(b.top(), b.bottom()) : std::pair(b.left(), b.right()); };
    // Each net's cells at a place along the line, across it: which layer
    // and from where to where.
    const auto sectionAt = [&](double at) {
        QList<QList<std::tuple<QString, double, double>>> section(nets.size());
        for (int k = 0; k < n; ++k) {
            const QRectF b = mesh.cells.at(which.at(k)).outline.boundingRect();
            const auto [s0, s1] = alongOf(b);
            if (!(s0 <= at && at < s1)) continue;
            const auto [t0, t1] = acrossOf(b);
            section[netOf.at(k)] << std::make_tuple(mesh.cells.at(which.at(k)).layer, t0, t1);
        }
        for (auto& cells : section) std::sort(cells.begin(), cells.end());
        return section;
    };
    // A uniform line: every net there and the same across a quarter, half
    // and three quarters of the way along, of rectangles, nowhere wider
    // than its middle - an L's other arm is at none of the three - and on no
    // layer its middle is not on. A pad, a stub, a taper or a bend is no
    // line, and its per-metre values are the whole over its length, said as
    // such. (Its ends may differ - a heater shorter than the line under it
    // is a pair. But a trace ending in a bump and a die pad over it, a flip
    // chip's transition in the last seventh of its length, was a line where
    // its metals were solved as their faces, its per-metre values said, and
    // as sheets was not, for want of the dielectric's ends.)
    QList<int> column;   // (into `which')
    // (In a box, no line is the same along its length as a cross-section
    //  without end: the walls across it are its ends.)
    bool uniform = lineLength > 0 && !nets.isEmpty() && !stackLayers.walls;
    // (A net of metals far apart whose current solve was refused, and said so.)
    bool currentRefused = false;
    if (uniform) {
        const auto middleSection = sectionAt(middle);
        for (const double at : {lineFrom + lineLength / 4, lineFrom + 3 * lineLength / 4}) {
            const auto there = sectionAt(at);
            for (int net = 0; net < nets.size() && uniform; ++net) {
                const auto& a = middleSection.at(net);
                const auto& b = there.at(net);
                if (a.isEmpty() || a.size() != b.size()) uniform = false;
                for (int i = 0; i < a.size() && uniform; ++i)
                    if (std::get<0>(a.at(i)) != std::get<0>(b.at(i)) || std::abs(std::get<1>(a.at(i)) - std::get<1>(b.at(i))) > eps
                        || std::abs(std::get<2>(a.at(i)) - std::get<2>(b.at(i))) > eps)
                        uniform = false;
            }
        }
        // (Each net's own breadth, of all its cells, against its middle's.)
        for (int net = 0; net < nets.size() && uniform; ++net) {
            double lo = 0, hi = 0, midLo = 0, midHi = 0;
            bool first = true;
            for (int k = 0; k < n; ++k) {
                if (netOf.at(k) != net) continue;
                const auto [t0, t1] = acrossOf(mesh.cells.at(which.at(k)).outline.boundingRect());
                lo = first ? t0 : std::min(lo, t0);
                hi = first ? t1 : std::max(hi, t1);
                first = false;
            }
            const auto& mid = middleSection.at(net);
            QSet<QString> midLayers;
            for (int i = 0; i < mid.size(); ++i) {
                midLo = i == 0 ? std::get<1>(mid.at(i)) : std::min(midLo, std::get<1>(mid.at(i)));
                midHi = i == 0 ? std::get<2>(mid.at(i)) : std::max(midHi, std::get<2>(mid.at(i)));
                midLayers << std::get<0>(mid.at(i));
            }
            for (int k = 0; k < n && uniform; ++k)
                if (netOf.at(k) == net && !midLayers.contains(mesh.cells.at(which.at(k)).layer)) uniform = false;
            if (first || mid.isEmpty() || std::abs(lo - midLo) > eps || std::abs(hi - midHi) > eps) uniform = false;
        }
        for (int k = 0; k < n && uniform; ++k) {
            const MeshCell& cell = mesh.cells.at(which.at(k));
            const QRectF b = cell.outline.boundingRect();
            const auto [s0, s1] = alongOf(b);
            if (!(s0 <= middle && middle < s1)) continue;
            if (std::abs(b.width() * b.height() - cell.area) > 1e-6 * std::max(1e-30, cell.area)) uniform = false;
            column << k;
        }
    }
    // The cross-section's strips: the column's, and the facing walls' there
    // (facingWalls()) - into `solved'.
    QList<int> section = column;
    if (uniform)
        for (int i = n; i < nAll; ++i) {
            if (wallBeside.at(i - n) < 0) continue;
            const auto [s0, s1] = alongOf(mesh.cells.at(solved.at(i)).outline.boundingRect());
            if (s0 <= middle && middle < s1) section << i;
        }
    const auto netAt = [&](int i) { return i < n ? netOf.at(i) : wallNet.at(i - n); };
    // (Where its charge crowds: a top face's cell with its bottom's, the
    //  metal's column; a facing wall's cell over its own area, its length by
    //  its slice's height - its charge on the wall, not on the column it
    //  stands by, which narrows as the mesh is refined while the wall's
    //  charge does not: lumped with the edge cell, two strips' crowding over
    //  a sheet's rose 1.8, 2.9 and 3.8 times at 4, 10 and 16 across. A via's
    //  wall's none.)
    const auto metalCellAt = [&](int i) {
        if (i < n) return bottomOf.value(which.at(i), which.at(i));
        return wallBeside.at(i - n) < 0 ? -1 : solved.at(i);
    };
    // How far along the copies are summed: a hundred times the larger of
    // the stack's height and the cross-section's span. Over a ground what a
    // strip does falls as the cube of the distance, so what is left beyond
    // is a part in ten thousand; with no ground it falls as the distance
    // itself, and a line's capacitance per metre to infinity has no value -
    // it falls as the log of the length - so its values are of that much
    // line, which is said.
    double reach = 0;   // m
    if (uniform) {
        double lo = 0, hi = 0, top = 0;
        for (int i = 0; i < column.size(); ++i) {
            const MeshCell& cell = mesh.cells.at(which.at(column.at(i)));
            const auto [t0, t1] = acrossOf(cell.outline.boundingRect());
            lo = i == 0 ? t0 : std::min(lo, t0);
            hi = i == 0 ? t1 : std::max(hi, t1);
            top = std::max(top, height.value(cell.layer));
        }
        reach = 100 * std::max((hi - lo) * micrometre, top);
    }
    // The cross-section's own Maxwell matrix per metre, and how each net's
    // charge crowds across it: R per metre is the surface resistance times
    // the sum of each strip's charge squared over its width, over the
    // whole charge squared - the current running where the charge sits.
    // An ended layer's correction per metre of the line: the cross-section
    // of the stack as it is - the layer everywhere -, and of a strip the
    // difference the layer's end makes, its cells' along it each the charge
    // per metre times its length, from the whole structure's corrections
    // with the layer as drawn and with it drawn everywhere, read at the
    // middle's cells. (The correction alone, with the background's
    // cross-section, was the substrate's whole effect summed over the
    // piece solved and not the endless line: a strip's per metre 8 % low
    // under a substrate drawn far wider than it.) That difference is the
    // end's, near it, and fades along the line.
    QList<QList<QPair<int, double>>> stripOf;
    Eigen::MatrixXd endOnly;
    QMap<QString, Green> fullGreens;
    DielectricCorrection whole;
    QString refusedPerMetre;   // (why a uniform line has no per metre: the correction drawn everywhere)
    if (corrected && uniform) {
        QList<Extent> everywhere = control->extents;
        for (Extent& e : everywhere) e.shapes = {QPolygonF(QRectF(-1e7, -1e7, 2e7, 2e7))};
        QRectF around;
        for (const MeshCell& c : mesh.cells) around = around.united(scaled(c.outline.boundingRect(), micrometre));
        const DielectricPlan all = dielectricPlan(stackLayers, everywhere, around);
        QList<ChargedCell> charged;
        for (const int k : std::as_const(solved)) {
            ChargedCell c;
            c.rect = scaled(mesh.cells.at(k).charged(), micrometre);
            c.z = height.value(mesh.cells.at(k).layer);
            charged << c;
        }
        whole = dielectricCorrection(all, charged, false, control->stop, control->mostPanels, [control](int done, int count) {
            control->at(ExtractControl::Ended, done, count);
        });
        if (stopped()) return out;
        // (Without it no per metre at all: the layer everywhere's
        //  cross-section with the whole of the correction as drawn added
        //  counted the layer twice - a 28 µm ridge of thin film under a
        //  coplanar line read 201 pF/m where the film everywhere is 134.)
        if (!whole.ok() || whole.delta.size() == 0) {
            out.lines << tr("No per metre of the line: with a layer that ends it is the cross-section with the layer everywhere "
                            "and the end's own difference, which wants the correction with the layer drawn everywhere too, and "
                            "that did not solve - %1 A shorter piece of the line gives its per metre.")
                             .arg(whole.problems.join(QLatin1Char(' ')));
            // (Kept for the line's own refusal: it said the line was "not
            //  the same along its whole length", a uniform one.)
            refusedPerMetre = tr("with a layer that ends, its per metre wants the correction with the layer drawn everywhere "
                                 "too, and that did not solve - %1 A shorter piece of the line gives its per metre.")
                                  .arg(whole.problems.join(QLatin1Char(' ')));
            uniform = false;
        }
    }
    if (corrected && uniform) {
        endOnly = dielectric.delta - whole.delta;
        for (const QString& a : std::as_const(greenLayers))
            for (const QString& b : std::as_const(greenLayers)) {
                const QString key = keyOf(a, b);
                if (fullGreens.contains(key)) continue;
                fullGreens.insert(key, Green(stackLayers, height.value(a), height.value(b)));
                Green& g = fullGreens[key];
                if (control != nullptr) g.stopWith(control->stop);
                g.images();
                if (stopped()) return out;
            }
        for (int b = 0; b < section.size(); ++b) {
            const MeshCell& cb = mesh.cells.at(solved.at(section.at(b)));
            const auto [t0, t1] = acrossOf(cb.outline.boundingRect());
            QList<QPair<int, double>> strip;
            for (int k = 0; k < nAll; ++k) {
                const MeshCell& ck = mesh.cells.at(solved.at(k));
                if (ck.layer != cb.layer) continue;
                const auto [u0, u1] = acrossOf(ck.outline.boundingRect());
                if (std::abs(u0 - t0) > eps || std::abs(u1 - t1) > eps) continue;
                const auto [s0, s1] = alongOf(ck.outline.boundingRect());
                strip << qMakePair(k, (s1 - s0) * micrometre);
            }
            stripOf << strip;
        }
    }
    const auto crossSection = [&](const std::function<const Green&(const QString&, const QString&)>& given,
                                  QList<QList<double>>* matrix, QList<double>* crowd, bool withDielectric = false) {
        const auto greenOf = tabled(given, greenLayers);
        const int m = int(section.size());
        Eigen::MatrixXd p = Eigen::MatrixXd::Zero(m, m);
        if (withDielectric && !stripOf.isEmpty())
            for (int a = 0; a < m; ++a)
                for (int b = 0; b < m; ++b)
                    for (const auto& [k, length] : stripOf.at(b)) p(a, b) += endOnly(section.at(a), k) * length;
        for (int a = 0; a < m; ++a) {
            if (control != nullptr && control->stopped()) return;
            const MeshCell& ca = mesh.cells.at(solved.at(section.at(a)));
            const QPointF at = ca.centre * micrometre;
            for (int b = 0; b < m; ++b) {
                const MeshCell& cb = mesh.cells.at(solved.at(section.at(b)));
                const Green& g = greenOf(ca.layer, cb.layer);
                const QRectF rect = scaled(cb.outline.boundingRect(), micrometre);
                const double delta = alongX ? rect.width() : rect.height();
                const double side = longestSide(ca, cb) * micrometre;
                const int copies = int(std::ceil(reach / delta));
                const int ma = solved.at(section.at(a)), mb = solved.at(section.at(b));
                const auto ka = charges.constFind(ma), kb = charges.constFind(mb);
                const bool walled = ka != charges.constEnd() || kb != charges.constEnd();
                const double za = walled ? zOf(ma) : 0, zb = walled ? zOf(mb) : 0;
                const QList<ChargePart> pa = !walled ? QList<ChargePart>{}
                                             : ka != charges.constEnd() ? ka.value()
                                                                        : QList<ChargePart>{wholeCell(scaled(ca.outline.boundingRect(), micrometre), za)};
                const QList<ChargePart> pb = !walled ? QList<ChargePart>{}
                                             : kb != charges.constEnd() ? kb.value() : QList<ChargePart>{wholeCell(rect, zb)};
                double sum = 0;
                // Each copy within 300 sides (or cells' lengths) whole; past
                // that, in groups no wider than 3 % of their distance, each
                // the integral of the copies' potential over its span by
                // Simpson's rule - smooth there, a group's error some 10^-8 of
                // its own. One by one, a 10 nm square took 36 s for its 36
                // cells, copies out to 100 times the stack's height a cell's
                // length apart.
                const double whole = 300 * std::max(side, delta);
                const auto potentialAt = [&](double k, bool own) {
                    const QRectF copy = rect.translated(alongX ? k * delta : 0.0, alongX ? 0.0 : k * delta);
                    return cellPotential(at, copy, g, side, own);
                };
                for (int k = -copies; k <= copies;) {
                    const double far = std::min(std::abs(k), std::abs(k + 1)) * delta;
                    const int step = far > whole ? std::min(std::max(1, int(0.03 * far / delta)), copies + 1 - k) : 1;
                    if (step > 1) {
                        const double lo = k - 0.5, hi = k + step - 0.5;
                        sum += step / 6.0 * (potentialAt(lo, false) + 4 * potentialAt(0.5 * (lo + hi), false) + potentialAt(hi, false));
                        k += step;
                        continue;
                    }
                    const double dx = alongX ? k * delta : 0.0, dy = alongX ? 0.0 : k * delta;
                    const QRectF copy = rect.translated(dx, dy);
                    sum += cellPotential(at, copy, g, side, a == b && k == 0);
                    // (Each copy's charge over its parts, near: partsCorrection().)
                    if (walled && std::hypot(at.x() - copy.center().x(), at.y() - copy.center().y()) < kNearWidths * side * (1 + 1e-6))
                        sum += partsCorrection(g, pa, movedBy(pb, dx, dy), copy, at, std::abs(za - zb));
                    ++k;
                }
                // (A charge per metre on the strip puts delta of it on each copy.)
                p(a, b) += sum * delta;
            }
        }
        const Eigen::PartialPivLU<Eigen::MatrixXd> lu(p);
        matrix->clear();
        if (crowd != nullptr) crowd->clear();
        for (int net = 0; net < nets.size(); ++net) {
            Eigen::VectorXd v = Eigen::VectorXd::Zero(m);
            for (int a = 0; a < m; ++a) v(a) = netAt(section.at(a)) == net ? 1.0 : 0.0;
            const Eigen::VectorXd q = lu.solve(v);   // C/m on each strip
            QList<double> row(nets.size(), 0.0);
            for (int a = 0; a < m; ++a) row[netAt(section.at(a))] += q(a);
            matrix->append(row);
            if (crowd != nullptr) {
                // (A top face's strip with its bottom's: the metal's, both
                //  faces together. A facing wall's strip alone, over its
                //  slice's height - its cell's outline the wall's length by
                //  that height: metalCellAt.)
                double square = 0, total = 0;
                QMap<int, double> ofCell;
                for (int a = 0; a < m; ++a) {
                    if (netAt(section.at(a)) != net) continue;
                    ofCell[metalCellAt(section.at(a))] += q(a);
                    total += q(a);
                }
                for (auto it = ofCell.cbegin(); it != ofCell.cend(); ++it) {
                    const auto [t0, t1] = acrossOf(mesh.cells.at(it.key()).outline.boundingRect());
                    const double width = (t1 - t0) * micrometre;
                    if (width > 0) square += it.value() * it.value() / width;
                }
                crowd->append(total != 0 ? square / (total * total) : 0.0);
            }
        }
    };

    QList<double> crowding;
    const QHash<int, QList<ChargePart>>& charges_ = charges;   // (the cells' parts: the solve's own "charges" are its answer)
    // The most iterations GMRES takes for each net: the build's, else as
    // the control asks - the vacuum's solve its own where it asks that.
    int mostIterations = control != nullptr && control->mostIterations > 0 ? control->mostIterations : 3000;
    // Past the dense limit: P held compressed - its far blocks of low rank by
    // adaptive cross approximation (rf25_fast.h), its near ones dense -, and
    // each net's charge found by GMRES, preconditioned by the near field's
    // sparse LU. False where stopped or where it did not converge, said.
    const auto compressedCharges = [&](const CoefficientOf& entry, const Eigen::MatrixXd& heldAt, Eigen::MatrixXd* q, double* hint) {
        QElapsedTimer clock;
        clock.start();
        // Its unknowns: the cells and the vias' walls' panels, every one
        // (entry.which). Sized by the cells alone (n), the walls' pairs were
        // written past the near field's matrix, and GMRES's vectors were the
        // cells' against a right side of all of them - a crash every time
        // (the review of e5e55fee).
        const int size = int(entry.which.size());
        QList<Box> boxes;
        for (const int k : std::as_const(entry.which)) {
            const QRectF r = scaled(mesh.cells.at(k).outline.boundingRect(), micrometre);
            const double z = height.value(mesh.cells.at(k).layer);
            boxes << Box::of(r.left(), r.top(), z, r.right(), r.bottom(), z);
        }
        const ClusterTree tree(boxes, 32);
        // (Real, as P is: held as complex it took twice the memory and the
        //  time.)
        HMatrixReal h(&tree, &tree, false, 1.0);
        const int threads = std::max(1, QThread::idealThreadCount());
        const std::atomic_bool* stop = control != nullptr ? control->stop : nullptr;
        if (!h.fill([&entry](int r, int c) { return entry(r, c); }, kCompressedTolerance, threads, stop)) {
            out.problems << tr("Stopped.");
            return false;
        }
        // The near field: each pair whose cells are within two of their
        // longer side, and each cell with itself, as the dense matrix has
        // them. Past its cap of pairs (nearPairs() then gives none) the
        // reach halved, to half a side, and past that the diagonal alone - a
        // weaker preconditioner, the operator whole either way, said.
        // (A hundred to a cell at most, past which the reach is halved: a
        //  uniform mesh has some twelve to twenty-five. A mesh of slivers
        //  beside large cells had 408 to a cell, 13.4 million pairs under the
        //  cap of 20 million, and their LU crashed the app on a disc of 50 µm
        //  alone.)
        const qint64 mostPairs = control != nullptr && control->mostNearPairs > 0 ? control->mostNearPairs
                                                                                  : std::min<qint64>(20000000, 100 * qint64(size));
        // And past the entries its LU would hold, estimated before it is
        // made (nearFillOf()), the same: the pairs bound what the LU is
        // given, not what it fills to - Eigen's indices are int, and a fill
        // past memory crashes where it should be said.
        const qint64 mostFill = control != nullptr && control->mostNearFill > 0 ? control->mostNearFill : kMostNearFill;
        double reach = 2.0;
        bool over = false, full = false;
        qint64 fill = 0;
        QList<QPair<int, int>> pairs;
        const auto gather = [&] {
            pairs = nearPairs(boxes, nullptr, reach, mostPairs, &over);
            fill = over ? 0 : nearFillOf(size, pairs, mostFill);
            full = fill > mostFill;
        };
        gather();
        const bool pairsFirst = over;
        while ((over || full) && reach > 0.5) {
            reach /= 2;
            gather();
        }
        if (over || full) {
            reach = 0;
            pairs.clear();
        }
        std::vector<Eigen::Triplet<double>> near;
        near.reserve(std::size_t(2 * pairs.size() + size));
        QSet<qint64> seen;
        for (const auto& [a, b] : pairs) {
            near.emplace_back(a, b, entry(a, b));
            if (a != b) near.emplace_back(b, a, entry(b, a));
            if (a == b) seen.insert(a);
        }
        for (int i = 0; i < size; ++i)
            if (!seen.contains(i)) near.emplace_back(i, i, entry(i, i));
        Eigen::SparseMatrix<double> m(size, size);
        m.setFromTriplets(near.begin(), near.end());
        // (fem::SparseLu: Accelerate's or MUMPS's LU, their column starts
        //  long, where the build has them and from their sizes up; Eigen's
        //  below. Memory that runs out on the way said as not factored.)
        fem::SparseLu<double> lu;
        bool factored = false;
        if (reach > 0) {
            try {
                lu.compute(m);
                factored = lu.info() == Eigen::Success;
            } catch (const std::bad_alloc&) {
                factored = false;
            }
        }
        const Eigen::VectorXd diagonal = m.diagonal();
        *hint = diagonal.maxCoeff() / std::max(1e-300, diagonal.minCoeff());
        // (GMRES's vectors stay real, the right side, P and the
        //  preconditioner all real: an imaginary part multiplied only where
        //  there is one.)
        const Operator apply = [&h](const VectorC& x, VectorC& y) {
            Eigen::VectorXd re = Eigen::VectorXd::Zero(x.size());
            h.multiply(x.real(), re);
            y = re.cast<Complex>();
            if (x.imag().squaredNorm() > 0) {
                Eigen::VectorXd im = Eigen::VectorXd::Zero(x.size());
                h.multiply(x.imag(), im);
                y += Complex(0, 1) * im.cast<Complex>();
            }
        };
        const Operator precondition = [&](const VectorC& x, VectorC& y) {
            if (factored) {
                const Eigen::VectorXd re = lu.solve(x.real().eval()), im = lu.solve(x.imag().eval());
                y = re.cast<Complex>() + Complex(0, 1) * im.cast<Complex>();
            } else {
                y = x.cwiseQuotient(diagonal.cast<Complex>());
            }
        };
        q->resize(size, heldAt.cols());
        int most = 0, stalled = 0;
        double worst = 0;
        for (int c = 0; c < heldAt.cols(); ++c) {
            const VectorC b = heldAt.col(c).cast<Complex>();
            VectorC x = VectorC::Zero(size);
            const Gmres g = gmres(apply, precondition, b, x, 1e-8, 80,
                                  mostIterations, stop);
            if (g.stopped) {
                out.problems << tr("Stopped.");
                return false;
            }
            // (Short of its 1e-8 but within the compression's own error, the
            //  answer is as good as P is held: taken, and said. A coplanar
            //  line of faces over no ground stalled at 1.4e-7 after 3,000
            //  iterations and was refused.)
            if (!g.converged && !(g.residual <= kCompressedTolerance)) {
                out.problems << tr("The charge on %1 cells, solved compressed, did not converge: GMRES left a residual of %2 "
                                   "after %3 iterations. Ask for fewer cells across a conductor, or a larger largest cell.")
                                    .arg(size).arg(g.residual, 0, 'g', 2).arg(g.iterations);
                return false;
            }
            if (!g.converged) ++stalled;
            most = std::max(most, g.iterations);
            worst = std::max(worst, g.residual);
            q->col(c) = x.real();
        }
        out.lines << tr("Past the dense limit (%1 cells): %2 cells solved compressed, P held in %3 MB where dense it would take "
                        "%4 MB, the near field's LU of %5 pairs%6; GMRES at most %7 iteration(s) to a residual of %8, for each of "
                        "%9 net(s), in %10 s.")
                         .arg(denseMost)
                         .arg(size)
                         .arg(h.bytes() / (1024 * 1024), 0, 'f', 1)
                         .arg(h.denseBytes() / (1024 * 1024), 0, 'f', 1)
                         .arg(pairs.size())
                         .arg(factored ? tr(", some %1 entries estimated, %2").arg(fill).arg(lu.name())
                                       : tr(" (not factored: its diagonal instead)"))
                         .arg(most)
                         .arg(worst, 0, 'g', 2)
                         .arg(heldAt.cols())
                         .arg(clock.elapsed() / 1000.0, 0, 'f', 1);
        if (stalled > 0)
            out.lines << tr("GMRES stopped short of its residual of 1e-8 for %1 net(s), within the %2 P is compressed to: "
                            "their charge as close as P is held.")
                             .arg(stalled)
                             .arg(kCompressedTolerance, 0, 'g', 2);
        if (reach < 2.0) {
            // (Which bound it met within two sides: the pairs', or its LU's.)
            const QString past = pairsFirst ? tr("The near field past its cap of %1 pairs within two sides of each cell").arg(mostPairs)
                                            : tr("The near field's LU past its bound of %1 entries within two sides of each cell (its "
                                                 "fill estimated before it is made)")
                                                  .arg(mostFill);
            out.lines << (reach > 0 ? tr("%1: held within %2 of a side instead, a weaker preconditioner (the solve itself whole).")
                                          .arg(past)
                                          .arg(reach)
                                    : tr("%1, and even within half a side: P's diagonal alone the preconditioner, GMRES slower "
                                         "(the solve itself whole).")
                                          .arg(past));
        }
        return true;
    };
    const auto solve = [&](const std::function<const Green&(const QString&, const QString&)>& given,
                           QList<QList<double>>* matrix, QList<double>* crowd = nullptr, bool withDielectric = false) {
        const auto greenOf = tabled(given, greenLayers);
        // (The stack's own, with its layers that end: their local images.)
        const auto local = withDielectric && !insideOf.isEmpty()
                               ? localCorrection
                               : std::function<double(const Green&, int, int, const std::function<double(const Green&)>&)>{};
        // Each net held at a volt and the others at nought, every net at
        // once.
        // (The vias' walls each at their nets'.)
        Eigen::MatrixXd held = Eigen::MatrixXd::Zero(nAll, nets.size());
        for (int i = 0; i < nAll; ++i) held(i, i < n ? netOf.at(i) : wallNet.at(i - n)) = 1.0;
        Eigen::MatrixXd charges;
        double hint = 1;
        if (compressedSolve) {
            CoefficientOf entry{mesh.cells, solved, greenOf, micrometre, charges_, zOf, local,
                                stackLayers.walls ? stackLayers.box : QRectF(), boxReach, {}};
            entry.prepare();
            if (!compressedCharges(entry, held, &charges, &hint))
                return 1.0;
            ++out.solves;
        } else {
            Eigen::MatrixXd p = coefficients(mesh.cells, solved, greenOf, micrometre, control, charges_, zOf, local,
                                             stackLayers.walls ? stackLayers.box : QRectF(), boxReach);
            if (control != nullptr && control->stopped()) return 1.0;
            if (withDielectric && corrected) {
                // (A cell buried in a region: its charge as the region has it,
                //  its own field and its images too, the whole made symmetric.)
                if (!dielectric.buried.isEmpty()) {
                    for (int k = 0; k < nAll; ++k) p.col(k) *= dielectric.buried.at(k);
                    p = (0.5 * (p + p.transpose())).eval();
                }
                p += dielectric.delta;
            }
            ++out.solves;
            hint = p.diagonal().maxCoeff() / std::max(1e-300, p.diagonal().minCoeff());
            // p factorized where it is.
            const DenseFactors<double> lu(std::move(p));
            charges = lu.solve(held);
        }
        matrix->clear();
        if (crowd != nullptr) crowd->clear();
        for (int net = 0; net < nets.size(); ++net) {
            const Eigen::VectorXd q = charges.col(net);
            QList<double> column;
            for (int other = 0; other < nets.size(); ++other) {
                double sum = 0;
                for (int i = 0; i < nAll; ++i)
                    if ((i < n ? netOf.at(i) : wallNet.at(i - n)) == other) sum += q(i);
                column << sum;
            }
            matrix->append(column);
            if (crowd != nullptr) {
                // How the charge crowds on the net held at a volt: what
                // its resistance per metre needs beyond Rs - a top face's
                // cell with its bottom's, the metal's, both faces together.
                double square = 0, total = 0;
                QMap<int, double> ofCell;
                for (int i = 0; i < nAll; ++i) {
                    if (netAt(i) != net) continue;
                    const int cell = metalCellAt(i);
                    if (cell < 0) continue;   // (a via's wall's)
                    ofCell[cell] += q(i);
                    total += q(i);
                }
                for (auto it = ofCell.cbegin(); it != ofCell.cend(); ++it) {
                    const double area = mesh.cells.at(it.key()).area * micrometre * micrometre;
                    if (area > 0) square += it.value() * it.value() / area;
                }
                crowd->append(total != 0 ? square / (total * total) : 0.0);
            }
        }
        return hint;
    };

    if (control != nullptr) control->at(ExtractControl::Charge);
    // (A solve that came to nothing - the compressed one not converging -
    //  leaves its matrix empty and says why: the answer ends there. Read on,
    //  every net's row of the empty matrix was taken, and a coplanar line
    //  of faces over no ground crashed the program.)
    const auto unsolved = [&](const QList<QList<double>>& matrix) {
        if (matrix.size() == nets.size()) return false;
        if (out.problems.isEmpty()) out.problems << tr("The charge solve came to no answer.");
        return true;
    };
    out.conditionHint = solve(fromStack, &out.maxwell, &crowding, true);
    if (stopped() || unsolved(out.maxwell)) return out;
    if (control != nullptr) control->at(ExtractControl::Vacuum);
    if (control != nullptr && control->mostVacuumIterations > 0) mostIterations = control->mostVacuumIterations;
    solve(fromVacuum, &out.maxwell0);
    if (stopped() || unsolved(out.maxwell0)) return out;
    out.crowding = crowding;
    out.grounded = layers0.groundBelow;
    if (uniform) {
        if (control != nullptr) control->at(ExtractControl::CrossSection);
        // (With a layer that ends, of the stack as it is: the end's own
        //  difference added, above.)
        const auto fromFull = [&fullGreens, &keyOf, &fromStack](const QString& a, const QString& b) -> const Green& {
            const auto it = fullGreens.constFind(keyOf(a, b));
            return it != fullGreens.constEnd() ? it.value() : fromStack(a, b);
        };
        crossSection(fullGreens.isEmpty() ? std::function<const Green&(const QString&, const QString&)>(fromStack)
                                          : std::function<const Green&(const QString&, const QString&)>(fromFull),
                     &out.perMetre.maxwell, &out.perMetre.crowding, true);
        crossSection(fromVacuum, &out.perMetre.maxwell0, nullptr);
        if (stopped()) return out;
    }
    // The ground's kind, for its share of the loss.
    out.groundKind = QStringLiteral("open");
    for (const Layer& l : stack.layers)
        if (l.kind == Layer::Ground) {
            out.groundKind = l.variant.isEmpty() ? QStringLiteral("perfect") : l.variant;
            out.groundValue = l.sigma;   // (the impedance's ohms, or the metal's conductivity)
        }

    // R by Wheeler's incremental-inductance rule, R = (Rs/mu0) dL/dn, on
    // the cross-section's own rectangles: every face of a conductor - its
    // bottom, its top, its walls - receding into it, and the ground
    // receding below them all. The crowding of a zero-thickness sheet's
    // charge diverges at its edges, so R from it grew without end as the
    // mesh was refined (the phase B check's F4: +10.5 % from 5 µm cells to
    // 2.5); the thickness is what stops that, and L - which is all the rule
    // asks of a geometry - is the vacuum's whatever the dielectrics, so a
    // 2D solve of the rectangles in closed form over the ground's image is
    // the whole of it. (Measured in a separate solve of the whole
    // perimeter, Wheeler's rule on Hammerstad and Jensen's thick air line
    // is within 0.4 to 1.2 % of it; two sheets without their walls were 4
    // to 7 % low.)
    QList<int> signalNets;   // (the nets' own order: the names come last)
    for (int i = 0; i < nets.size(); ++i)
        if (!out.returns.value(i, false)) signalNets << i;
    if (uniform && (out.grounded || out.hasReturns())) {
        QMap<QPair<int, QString>, QList<std::pair<double, double>>> spans;
        for (const int a : std::as_const(column)) {
            const MeshCell& cell = mesh.cells.at(which.at(a));
            spans[{netOf.at(a), cell.layer}] << acrossOf(cell.outline.boundingRect());
        }
        QList<Box2D> boxes;
        QList<double> boxSigma;   // (each box's metal's conductivity, S/m)
        QList<double> conductance(nets.size(), 0.0);   // S of a metre of each net at direct current
        QStringList thin;
        double finest = 0, thinnest = 0;
        for (auto it = spans.begin(); it != spans.end(); ++it) {
            const Layer* metal = stack.named(it.key().second);
            // (A metal solved as its two faces is its bottom's rectangles,
            //  its whole thickness up from there: its top is in them.)
            if (metal != nullptr && metal->face == Layer::Top) continue;
            const double t = metal != nullptr ? metal->thickness : 0.0;
            if (!(t > 0)) {
                if (!thin.contains(it.key().second)) thin << it.key().second;
                continue;
            }
            QList<std::pair<double, double>> cells = it.value();
            std::sort(cells.begin(), cells.end());
            const auto close = [&](Box2D box) {
                if (box.across.size() < 2) return;
                // The corners are where the field crowds: the outermost
                // cells halved until they are no wider than half the
                // metal's thickness, which the 2D solve can afford and the
                // mesh's own cells across need not be. (Sixty halvings at
                // most: a metal 1e-300 m thick halved till its midpoint was
                // its end, the same width inserted for ever - 9 GB in
                // seconds, a fuzzed model's.)
                for (int k = 0; k < 60 && box.across.at(1) - box.across.at(0) > t / 2; ++k)
                    box.across.insert(1, (box.across.at(0) + box.across.at(1)) / 2);
                for (int k = 0; k < 60 && box.across.at(box.across.size() - 1) - box.across.at(box.across.size() - 2) > t / 2; ++k)
                    box.across.insert(box.across.size() - 1,
                                      (box.across.at(box.across.size() - 2) + box.across.last()) / 2);
                box.net = it.key().first;
                box.z0 = height.value(it.key().second);
                box.z1 = box.z0 + t;
                for (int i = 0; i + 1 < box.across.size(); ++i) {
                    const double w = box.across.at(i + 1) - box.across.at(i);
                    if (finest <= 0 || w < finest) finest = w;
                }
                conductance[box.net] += metal->sigma * (box.across.last() - box.across.first()) * t;
                boxes << box;
                boxSigma << metal->sigma;
            };
            Box2D box;
            for (const auto& [t0, t1] : cells) {
                // (Across in the layout's units, the box's lines in metres.)
                if (!box.across.isEmpty() && std::abs(t0 - box.across.last() / micrometre) > eps) {
                    close(box);
                    box = Box2D();
                }
                if (box.across.isEmpty()) box.across << t0 * micrometre;
                box.across << t1 * micrometre;
            }
            close(box);
            if (thinnest <= 0 || t < thinnest) thinnest = t;
        }
        // Up each wall as finely as the finest cell across: the walls' grid
        // as the faces'.
        for (Box2D& box : boxes) box.up = boundedCount(std::ceil((box.z1 - box.z0) / std::max(1e-30, finest)), 2, 16);
        if (thin.isEmpty() && !boxes.isEmpty() && !signalNets.isEmpty()) {
            const int count = int(nets.size()), ns = int(signalNets.size());
            const double dn = 1e-4 * std::min(thinnest, finest);
            constexpr double mu0 = 4e-7 * M_PI;
            const bool plane = out.grounded;
            const auto factor = [&boxes, &signalNets, plane, dn, ns](int recede) {
                const Eigen::MatrixXd d =
                    (inductance2D(boxes, signalNets, plane, recede, dn) - inductance2D(boxes, signalNets, plane, recede, -dn))
                    / (2 * dn * mu0);
                QList<QList<double>> m;
                for (int i = 0; i < ns; ++i) {
                    QList<double> row;
                    for (int j = 0; j < ns; ++j) row << 0.5 * (d(i, j) + d(j, i));
                    m << row;
                }
                return m;
            };
            // Every conductor's faces receding, the returns' too - the
            // current comes back through them - and the ground's.
            for (int k = 0; k < count; ++k) out.perMetre.wheeler << factor(k);
            out.perMetre.wheelerGround = plane ? factor(-2) : QList<QList<double>>(ns, QList<double>(ns, 0.0));
            double back = 0;
            for (int i = 0; i < count; ++i) {
                if (out.returns.value(i, false)) back += conductance.at(i);
                else out.perMetre.dcResistance << (conductance.at(i) > 0 ? 1.0 / conductance.at(i) : 0.0);
            }
            out.perMetre.dcReturn = back > 0 ? 1.0 / back : 0.0;
            // A net that joins metals more than a hundred times apart in
            // conductivity - a doped semiconductor's rail on an aluminium
            // electrode - holds its charge on both and carries its current
            // in the better one: L and R by the current in them, a 2D solve
            // of filaments over the frequencies, and not of where the
            // charge sits.
            QStringList mixed;
            double lowest = 0, highest = 0;
            for (int k = 0; k < count; ++k) {
                double lo = 0, hi = 0;
                for (int b = 0; b < boxes.size(); ++b) {
                    if (boxes.at(b).net != k || !(boxSigma.at(b) > 0)) continue;
                    lo = lo > 0 ? std::min(lo, boxSigma.at(b)) : boxSigma.at(b);
                    hi = std::max(hi, boxSigma.at(b));
                }
                if (lo > 0 && hi > 100 * lo) {
                    mixed << nets.at(k).name;
                    lowest = lowest > 0 ? std::min(lowest, lo) : lo;
                    highest = std::max(highest, hi);
                }
            }
            if (!mixed.isEmpty()) {
                QList<CurrentBox2D> current;
                for (int b = 0; b < boxes.size(); ++b)
                    current << CurrentBox2D{boxes.at(b).net, boxes.at(b).across, boxes.at(b).z0, boxes.at(b).z1, boxSigma.at(b)};
                // Four a decade from 1 MHz to 1 THz, the skin resolved at
                // the top.
                if (control != nullptr) control->at(ExtractControl::Current);
                QList<double> at;
                for (int k = 0; k <= 24; ++k) at << 1e6 * std::pow(10.0, k / 4.0);
                const CurrentSolve2D solved =
                    currentSolve2D(current, signalNets, plane, at, at.last(), control != nullptr ? control->mostCurrentFilaments : 0,
                                   [control] { return control != nullptr && control->stopped(); });
                if (!solved.refused.isEmpty()) {
                    currentRefused = true;
                    out.warnings << tr("%1 joins metals of %2 to %3 S/m: its charge sits on both and its current runs in the "
                                       "better, but %4 - a cross-section of many conductors -, so its L and R per metre are of "
                                       "where the charge sits: L as 1/(c^2 C0) too little, R too much.")
                                        .arg(mixed.join(QStringLiteral(", ")))
                                        .arg(lowest, 0, 'g', 3)
                                        .arg(highest, 0, 'g', 3)
                                        .arg(solved.refused);
                }
                if (solved.frequencies.size() == at.size()) {
                    out.perMetre.currentAt = solved.frequencies;
                    out.perMetre.currentR = solved.r;
                    out.perMetre.currentL = solved.l;
                    out.lines << tr("%1 joins metals of %2 to %3 S/m: its charge sits on both and its current runs in "
                                    "the better, so its R and L per metre are of the current - a 2D solve of %4 "
                                    "filaments of the cross-section at %5 frequencies, 1 MHz to 1 THz -, not 1/(c^2 C0) "
                                    "and Wheeler's rule, which put the current where the charge is.")
                                     .arg(mixed.join(QStringLiteral(", ")))
                                     .arg(lowest, 0, 'g', 3)
                                     .arg(highest, 0, 'g', 3)
                                     .arg(solved.filaments)
                                     .arg(at.size());
                }
                // (Stopped in it: as each step, said and nothing more done -
                //  not its L and R said to be of where its charge sits.)
                if (stopped()) return out;
            }
            QStringList each;
            for (int p = 0; p < ns; ++p)
                each << tr("%1's faces %2/m").arg(nets.at(signalNets.at(p)).name)
                            .arg(out.perMetre.wheeler.at(signalNets.at(p)).at(p).at(p), 0, 'g', 4);
            if (!out.hasReturns())
                out.lines << tr("R per metre by Wheeler's rule on the cross-section's own rectangles, the metal's thickness "
                                "and walls in them: every face of a conductor receding into it, and the ground below them "
                                "all, in a 2D solve of their L. Per ohm of surface resistance, %1, and the ground %2/m.")
                                 .arg(each.join(QStringLiteral(", ")))
                                 .arg(out.perMetre.wheelerGround.at(0).at(0), 0, 'g', 4);
            else
                out.lines << tr("R per metre of the signals by Wheeler's rule on the cross-section's own rectangles, the "
                                "metal's thickness and walls in them: every face of a conductor receding into it, the "
                                "returns' too, %1 in a 2D solve of their L with the returns at nought. Per ohm of surface "
                                "resistance, %2.")
                                 .arg(plane ? tr("and the ground below them all,") : tr("with no ground plane - no charge in all -"),
                                      each.join(QStringLiteral(", ")));
        } else if (!thin.isEmpty()) {
            out.lines << tr("%1 has no thickness: R is from how the charge crowds on a sheet of none, which grows without "
                            "end as the mesh is refined. Give the metal its thickness, and R is Wheeler's.")
                             .arg(thin.join(QStringLiteral(", ")));
        }
    } else if (uniform) {
        out.lines << tr("With no ground and no return conductor, R is from how the charge crowds on a sheet, which grows as "
                        "the mesh is refined: Wheeler's rule wants what the current returns through - a ground plane, or "
                        "a coplanar line's grounds (a Return Conductor under Ports).");
    }
    // A net that joins metals more than a hundred times apart in
    // conductivity and was not solved for its current - a metal without
    // its thickness, no return - has L and R of where its charge sits: said.
    if (uniform && out.perMetre.currentAt.isEmpty() && !currentRefused)
        for (int k = 0; k < nets.size(); ++k) {
            double lo = 0, hi = 0;
            for (const QString& name : nets.at(k).layers) {
                const Layer* metal = stack.named(name);
                if (metal == nullptr || metal->kind != Layer::Metal || !(metal->sigma > 0)) continue;
                lo = lo > 0 ? std::min(lo, metal->sigma) : metal->sigma;
                hi = std::max(hi, metal->sigma);
            }
            if (lo > 0 && hi > 100 * lo)
                out.warnings << tr("%1 joins metals of %2 to %3 S/m: its charge sits on both and its current runs in the "
                                   "better, but its L and R per metre are of where the charge sits - L as 1/(c^2 C0) too "
                                   "little, R too much. Give its metals their thickness, and a ground or a return, and "
                                   "they are of its current.")
                                    .arg(nets.at(k).name)
                                    .arg(lo, 0, 'g', 3)
                                    .arg(hi, 0, 'g', 3);
        }

    // Each dielectric's share of the field, for the loss it adds. The
    // energy a layer holds is eps dC/deps, so G = w sum(tand_k eps_k
    // dC/deps_k) - and dC/deps is taken by solving again with that layer
    // a little different, which is a solve per lossy layer and none at
    // all for a stack that says no loss.
    // (The one layer that conducts, a uniform line's: its slab.)
    int conductingSlab = -1;
    if (uniform && conductingLayers.size() == 1)
        for (int k = 0; k < layers0.slabs.size(); ++k)
            if (layers0.slabs.at(k).name == conductingLayers.first()->name) conductingSlab = k;
    QList<QList<double>> ownLoss(nets.size(), QList<double>(nets.size(), 0.0));
    out.dielectricLoss.clear();
    for (int i = 0; i < nets.size(); ++i) out.dielectricLoss << QList<double>(nets.size(), 0.0);
    out.perMetre.dielectricLoss.clear();
    if (uniform)
        for (int i = 0; i < nets.size(); ++i) out.perMetre.dielectricLoss << QList<double>(nets.size(), 0.0);
    bool lossy = false;
    for (const Layer& l : stack.layers)
        if ((l.kind == Layer::Dielectric || l.kind == Layer::Substrate) && l.tand > 0) lossy = true;
    if (lossy) {
        // (Counted for the bar: the slabs whose tan delta is above nought.)
        const auto tandOf = [&stack, &layers0, &farFromAll](int k) {
            double tand = 0;
            if (farFromAll.contains(layers0.slabs.at(k).name)) return tand;
            for (const Layer& l : stack.layers)
                if ((l.kind == Layer::Dielectric || l.kind == Layer::Substrate) && l.name == layers0.slabs.at(k).name)
                    tand = l.tand;
            return tand;
        };
        int lossyDone = 0, lossyAll = 0;
        for (int k = 0; k < layers0.slabs.size(); ++k)
            if (tandOf(k) > 0) ++lossyAll;
        for (int k = 0; k < layers0.slabs.size(); ++k) {
            // The model's own layer behind this slab, for its tan delta.
            const double tand = tandOf(k);
            if (!(tand > 0)) continue;
            if (control != nullptr) control->at(ExtractControl::Losses, lossyDone++, lossyAll);
            // A layer that ends, of a structure solved whole: its loss is
            // inside its shapes, its regions' - the background's slab is
            // what is beyond them, lossless -, so its regions' permittivity
            // is what moves, their correction and local images solved again
            // with it. (The background's slab moved counted what is beyond
            // the shapes as lossy and the shapes' own share not at all: two
            // posts through a layer ended round each read G 0.89 of eps
            // dC/deps, ended over everything 0.54.)
            QList<int> ownRegions;
            if (corrected && !uniform)
                for (int r = 0; r < plan.regions.size(); ++r)
                    if (plan.regions.at(r).slab == k) ownRegions << r;
            if (!ownRegions.isEmpty()) {
                const double was = layers0.slabs.at(k).epsr + plan.regions.at(ownRegions.first()).delta;
                const double step = was * 1e-3;
                DielectricPlan moved = plan;
                for (const int r : std::as_const(ownRegions)) moved.regions[r].delta += step;
                DielectricCorrection movedCorrection =
                    dielectricCorrection(moved, charged, false, control != nullptr ? control->stop : nullptr,
                                         control != nullptr ? control->mostPanels : 0, {});
                if (stopped()) return out;
                if (!movedCorrection.ok()) {
                    out.problems += movedCorrection.problems;
                    return out;
                }
                QMap<QString, Green> movedLocal;
                if (!masks.isEmpty() && !localGreensOf(moved.regions, movedLocal)) return out;
                std::swap(dielectric, movedCorrection);
                std::swap(localGreens, movedLocal);
                tableLocal();
                QList<QList<double>> movedMaxwell;
                solve(fromStack, &movedMaxwell, nullptr, true);
                std::swap(dielectric, movedCorrection);
                std::swap(localGreens, movedLocal);
                tableLocal();
                if (stopped()) return out;
                for (int i = 0; i < nets.size() && i < movedMaxwell.size(); ++i)
                    for (int j = 0; j < nets.size() && j < movedMaxwell.at(i).size(); ++j)
                        out.dielectricLoss[i][j] += tand * was * (movedMaxwell.at(i).at(j) - out.maxwell.at(i).at(j)) / step;
                continue;
            }
            // (A uniform line's per metre with a layer that ends: of the
            //  stack as it is, as its cross-section above.)
            Layers nudged = corrected && uniform ? stackLayers : layers0;
            const double was = nudged.slabs[k].epsr;
            const double step = was * 1e-3;
            nudged.slabs[k].epsr = was + step;
            // A uniaxial slab's along z by the same part in a thousand: its
            // loss tangent is the plane's both ways (Slab::permittivityZAt()),
            // so its loss is of the field it holds along z as well. The plane's
            // alone counted only that share, under a microstrip an eighth of
            // it, its G 88 % low - and one with eps_z given equal to eps_r
            // was taken as uniaxial once nudged (the review's P60).
            if (nudged.slabs[k].epsz > 0) nudged.slabs[k].epsz *= (was + step) / was;
            QMap<QString, Green> some;
            for (const QString& a : std::as_const(greenLayers))
                for (const QString& b : std::as_const(greenLayers)) {
                    const QString key = keyOf(a, b);
                    if (some.contains(key)) continue;
                    some.insert(key, Green(nudged, height.value(a), height.value(b)));
                    Green& g = some[key];
                    if (control != nullptr) {
                        g.stopWith(control->stop);
                        if (control->mostPairs > 0) g.limitPairs(control->mostPairs);
                    }
                    g.images();
                    if (stopped()) return out;
                    // (A part in a thousand from a stack that built: one
                    //  that does not is said, not passed over as lossless.)
                    if (!g.ok()) {
                        out.problems += g.problems();
                        return out;
                    }
                }
            const auto fromNudged = [&some, &keyOf](const QString& a, const QString& b) -> const Green& {
                const auto it = some.constFind(keyOf(a, b));
                return it != some.constEnd() ? it.value() : some.constBegin().value();
            };
            QList<QList<double>> nudgedMaxwell, nudgedPerMetre;
            // A uniform line's G is of its cross-section, per metre, solved
            // again here in a moment; the whole structure solved again for
            // each lossy layer was read by nothing, and was two thirds of the
            // time once the stack's Green's functions took milliseconds (a
            // coplanar line on that lithium niobate, four lossy layers: its
            // matrix filled and factored six times where twice is enough).
            if (!uniform) solve(fromNudged, &nudgedMaxwell, nullptr, true);
            if (uniform) crossSection(fromNudged, &nudgedPerMetre, nullptr, true);
            if (stopped()) return out;
            // The whole matrix's derivative, not one number of it: a
            // layer's loss couples two conductors as well as loading one,
            // and coupled lines need that term.
            for (int i = 0; i < nets.size(); ++i)
                for (int j = 0; j < nets.size(); ++j) {
                    if (i < nudgedMaxwell.size() && j < nudgedMaxwell.at(i).size())
                        out.dielectricLoss[i][j] += tand * was * (nudgedMaxwell.at(i).at(j) - out.maxwell.at(i).at(j)) / step;
                    // (And per metre, of the cross-section; a layer that
                    //  conducts, its own apart: the fit below takes its loss
                    //  tangent with its conductivity.)
                    if (uniform && i < nudgedPerMetre.size() && j < nudgedPerMetre.at(i).size())
                        (k == conductingSlab ? ownLoss : out.perMetre.dielectricLoss)[i][j] +=
                            tand * was * (nudgedPerMetre.at(i).at(j) - out.perMetre.maxwell.at(i).at(j)) / step;
                }
        }
        // (The whole line's, for what reads it - nothing yet: its cross-
        //  section's over its length, its two ends' fringing left out.)
        if (uniform)
            for (int i = 0; i < nets.size() && i < out.perMetre.dielectricLoss.size(); ++i)
                for (int j = 0; j < nets.size() && j < out.perMetre.dielectricLoss.at(i).size(); ++j)
                    out.dielectricLoss[i][j] = out.perMetre.dielectricLoss.at(i).at(j) * lineLength * micrometre;
    }
    // A uniform line over one layer that conducts: its cross-section solved
    // again with that layer's permittivity at real values from 1 to ten
    // million times its own, and its own, and each quadratic form of the
    // Maxwell matrix - each net's, and each two nets' together - fitted as
    // a Stieltjes function of it over poles ten to a decade
    // (PerMetre::Conducting): its C and G of the frequency then read at the
    // layer's complex permittivity. A strip 20 µm wide on 2 µm of oxide over
    // 300 µm of silicon of 10 S/m: so fitted to a 2D finite-difference solve
    // at real permittivities, within 0.1 % of the same solve at the complex
    // one from 0.1 MHz to 100 GHz, its C falling through the slow-wave
    // transition from 404 pF/m to 74 (five poles to a decade, 1.1 % off; its
    // values' noise of 1e-4 made 0.08 % at most); and here, its alpha within
    // 1.8 % of the full wave's, its beta within 1.3 %, from 0.3 to 10 GHz.
    Extraction::PerMetre::Conducting& fit = out.perMetre.conducting;
    fit = {};
    QString fitFailed;   // (why no fit could be had)
    if (conductingSlab >= 0 && !stopped()) {
        const Layers base = corrected && uniform ? stackLayers : layers0;
        const double own = base.slabs.at(conductingSlab).epsr;
        QList<double> samples;
        const double top = std::log10(1e7 * std::max(1.0, own));
        for (int i = 0; i < 10; ++i) samples << std::pow(10.0, top * i / 9);
        samples << own;
        std::sort(samples.begin(), samples.end());
        QList<QList<QList<double>>> solved;   // (each value's per metre Maxwell matrix)
        for (int s = 0; s < samples.size() && fitFailed.isEmpty(); ++s) {
            if (control != nullptr) control->at(ExtractControl::Conducting, s, int(samples.size()));
            Layers nudged = base;
            nudged.slabs[conductingSlab].epsr = samples.at(s);
            if (nudged.slabs[conductingSlab].epsz > 0) nudged.slabs[conductingSlab].epsz *= samples.at(s) / own;
            QMap<QString, Green> some;
            for (const QString& a : std::as_const(greenLayers))
                for (const QString& b : std::as_const(greenLayers)) {
                    const QString key = keyOf(a, b);
                    if (some.contains(key)) continue;
                    some.insert(key, Green(nudged, height.value(a), height.value(b)));
                    Green& g = some[key];
                    if (control != nullptr) {
                        g.stopWith(control->stop);
                        if (control->mostPairs > 0) g.limitPairs(control->mostPairs);
                    }
                    g.images();
                    if (stopped()) return out;
                    // (A stack whose images do not settle at that permittivity
                    //  - silicon of a million with no ground under it, both
                    //  its faces reflecting all -: no fit, the conductivity
                    //  left out and said, the solve as it was.)
                    if (!g.ok() && fitFailed.isEmpty()) fitFailed = g.problems().join(QLatin1Char(' '));
                }
            if (!fitFailed.isEmpty()) break;
            const auto fromSome = [&some, &keyOf](const QString& a, const QString& b) -> const Green& {
                const auto it = some.constFind(keyOf(a, b));
                return it != some.constEnd() ? it.value() : some.constBegin().value();
            };
            QList<QList<double>> m;
            crossSection(fromSome, &m, nullptr, true);
            if (stopped()) return out;
            solved << m;
        }
        // Poles from a ten-thousandth of its permittivity to a billion times
        // it, ten to a decade.
        QList<double> poles;
        for (int i = 0; i <= 130; ++i) poles << std::max(1.0, own) * std::pow(10.0, -4 + i / 10.0);
        const int n = int(nets.size());
        const auto form = [&solved, n](int s, int i, int j) {   // (q of e_i + e_j; of e_i where j < 0)
            const QList<QList<double>>& m = solved.at(s);
            return j < 0 ? m.at(i).at(i) : m.at(i).at(i) + m.at(j).at(j) + m.at(i).at(j) + m.at(j).at(i);
        };
        QList<Eigen::VectorXd> single(n);
        QMap<QPair<int, int>, Eigen::VectorXd> pairs;
        double worst = 0;
        bool sized = true;
        sized = fitFailed.isEmpty() && solved.size() == samples.size();
        for (const QList<QList<double>>& m : std::as_const(solved)) sized = sized && m.size() == n;
        for (int i = 0; i < n && sized; ++i) {
            QList<double> values;
            for (int s = 0; s < samples.size(); ++s) values << form(s, i, -1);
            double misfit = 0;
            single[i] = stieltjesFit(samples, values, poles, &misfit);
            worst = std::max(worst, misfit);
            for (int j = i + 1; j < n; ++j) {
                QList<double> both;
                for (int s = 0; s < samples.size(); ++s) both << form(s, i, j);
                pairs.insert({i, j}, stieltjesFit(samples, both, poles, &misfit));
                worst = std::max(worst, misfit);
            }
        }
        if (sized && n > 0) {
            // The whole matrix fitted together, each term a capacitance's
            // own (capacitanceFit()), over the poles any form's own fit took
            // and those beside them: polarized from the forms fitted apart,
            // a pole's weights were no capacitance's - a coplanar line's
            // worst pole's least eigenvalue minus its largest, its constant
            // indefinite -, its G right by chance alone.
            QSet<int> near;
            for (int p = 0; p < poles.size(); ++p) {
                bool taken = false;
                for (int i = 0; i < n && !taken; ++i) {
                    taken = single.at(i)(p + 1) != 0;
                    for (int j = i + 1; j < n && !taken; ++j) taken = pairs.value({i, j})(p + 1) != 0;
                }
                if (taken)
                    for (int q = std::max(0, p - 2); q <= std::min(int(poles.size()) - 1, p + 2); ++q) near.insert(q);
            }
            QList<int> chosen(near.cbegin(), near.cend());
            std::sort(chosen.begin(), chosen.end());
            QList<double> candidates;
            for (const int p : std::as_const(chosen)) candidates << poles.at(p);
            capacitanceFit(samples, solved, candidates, &fit);
            fit.layer = conductingLayers.first()->name;
            fit.epsr = own;
            fit.tand = base.slabs.at(conductingSlab).tand;
            fit.sigma = base.slabs.at(conductingSlab).sigma;
            fit.solves = int(samples.size());
            (void)worst;
        }
    }
    // (The layer's own loss tangent's share: the fit's where it was made, the
    //  whole line's too as ever.)
    if (uniform && !out.perMetre.dielectricLoss.isEmpty())
        for (int i = 0; i < nets.size(); ++i)
            for (int j = 0; j < nets.size(); ++j) {
                if (!fit.on()) out.perMetre.dielectricLoss[i][j] += ownLoss.at(i).at(j);
                out.dielectricLoss[i][j] += ownLoss.at(i).at(j) * lineLength * micrometre;
            }
    // What was done for the per-metre values, said.
    {
        Extraction::PerMetre& pm = out.perMetre;
        pm.fromMiddle = uniform && pm.maxwell.size() == nets.size() && pm.maxwell0.size() == nets.size();
        pm.refused = refusedPerMetre;
        pm.length = lineLength * micrometre;
        pm.reach = pm.fromMiddle ? reach : 0;
        if (pm.fromMiddle) {
            pm.said = tr("Per metre of the line's middle cross-section, as if it ran on for ever: its two open ends' "
                         "fringing is not in it.");
            if (!out.grounded && nets.size() == 1)
                pm.said = tr("One conductor and no ground: no line, so no values per metre.");
            else if (!out.grounded)
                pm.said += tr(" With no ground, a line's capacitance to infinity has no value per metre - it falls as "
                              "the log of the length - so these are of %1 mm of it; between its conductors they hold.")
                               .arg(2 * reach * 1e3, 0, 'g', 3);
        } else {
            pm.maxwell.clear();
            pm.maxwell0.clear();
            pm.dielectricLoss.clear();
            pm.crowding.clear();
            pm.conducting = {};
            // (A straight line drawn at an angle, every conductor a rectangle
            //  along one way that is no axis, is uniform but not taken so -
            //  its cross-section is cut along x or y -: said so, where it was
            //  "not the same along all of it", its length the x projection's.
            //  Each within the grid the corners
            //  are on, a GDS file's and the booleans' - kBooleanGrid -: to
            //  1e-6 of its sides' lengths, a rectangle of 2000 by 100 µm at
            //  30 degrees, its corners on a nanometre, was no rectangle, the
            //  review of e63dc3e4.)
            double angle = std::nan("");
            bool slanted = !conductors.isEmpty();
            for (const Conductor& c : conductors) {
                QPolygonF o = c.outline;
                if (o.size() > 1 && o.first() == o.last()) o.removeLast();
                if (o.size() != 4) {
                    slanted = false;
                    break;
                }
                const QPointF u = o.at(1) - o.at(0), v = o.at(2) - o.at(1);
                const double lu = std::hypot(u.x(), u.y()), lv = std::hypot(v.x(), v.y());
                // (A corner up to half the grid off on each axis: a side's
                //  direction off by up to the grid over its length.)
                const double turn = 2 * kBooleanGrid / std::max(1e-300, std::min(lu, lv));
                if (!(lu > 0) || !(lv > 0) || std::abs(QPointF::dotProduct(u, v)) > turn * lu * lv) {
                    slanted = false;
                    break;
                }
                const QPointF longer = lu >= lv ? u : v;
                double a = std::fmod(std::atan2(longer.y(), longer.x()) + 2 * M_PI, M_PI);
                if (std::isnan(angle)) angle = a;
                const double offAxis = std::abs(std::remainder(a, M_PI / 2));
                if (offAxis < turn || std::abs(std::remainder(a - angle, M_PI)) > turn) {
                    slanted = false;
                    break;
                }
            }
            pm.said = slanted ? tr("A straight line drawn at %1 degrees: its values per metre are of a line along x or y, whose "
                                   "middle cross-section is cut across it - turn it onto an axis for them. Its capacitance "
                                   "stands whole, and its ports' S are the full-wave solve's.")
                                    .arg(angle * 180 / M_PI, 0, 'g', 4)
                              : tr("Not a uniform line - a net does not run its whole length, or is not the same along all of "
                                   "it - so there are no values per metre: its capacitance stands whole, and its ports' S are "
                                   "the full-wave solve's.");
        }
        out.lines << pm.said;
    }
    // The layers that conduct, said: one a uniform line's C and G take, of
    // the frequency; else each left out.
    for (const Layer* l : std::as_const(conductingLayers)) {
        const Extraction::PerMetre::Conducting& c = out.perMetre.conducting;
        if (c.on() && c.layer == l->name) {
            QString line = tr("%1 conducts (%2 S/m): the line's C and G per metre are of the frequency, its cross-section solved "
                              "%3 times over %1's permittivity and fitted (within %4 % of them) - its slow-wave mode in "
                              "them, and its loss. L is the vacuum's, %1's own currents left out")
                               .arg(l->name)
                               .arg(l->sigma, 0, 'g', 4)
                               .arg(c.solves)
                               .arg(100 * c.misfit, 0, 'g', 2);
            // (Its skin depth under its thickness above this frequency: the
            //  skin-effect mode, whose L falls.)
            if (l->thickness > 0) {
                constexpr double mu0 = 4e-7 * M_PI;
                const double skin = 1 / (M_PI * mu0 * l->sigma * l->thickness * l->thickness);
                line += tr(", which lowers it above %1 GHz, where its skin depth falls under its %2 µm")
                            .arg(skin / 1e9, 0, 'g', 3)
                            .arg(l->thickness * 1e6, 0, 'g', 4);
            }
            out.lines << line + tr(". The capacitance standing whole leaves its conductivity out.");
            continue;
        }
        const QString why = conductingLayers.size() > 1 && out.perMetre.fromMiddle
                                ? tr(" (with more than one layer that conducts, as yet)")
                            : !fitFailed.isEmpty() && out.perMetre.fromMiddle
                                ? tr(" (the line's cross-section could not be solved over its permittivity: %1)").arg(fitFailed)
                                : QString();
        const QString w = tr("%1 conducts (%2 S/m): its conductivity is left out of the quasi-static solve%3, which takes a "
                             "dielectric's loss tangent alone. The full-wave solve takes it.")
                              .arg(l->name)
                              .arg(l->sigma, 0, 'g', 4)
                              .arg(why);
        out.warnings << w;
        out.lines << w;
    }
    // One net's own loss tangent, for a single line: its row of the loss
    // matrix over its row of the capacitance - of the line's middle where
    // that was taken, which is what its C per metre is of too.
    {
        // (Over a fitted layer, its own loss tangent's share with the rest's:
        //  the line's loss per metre leaves it to the fit, and its tangent
        //  read the oxide's alone. Its conductivity's, of the frequency, is
        //  the line's G there - lineParameters() - and no tangent of one.)
        const bool middle = out.perMetre.fromMiddle;
        const QList<QList<double>>& cap = middle ? out.perMetre.maxwell : out.maxwell;
        const QList<QList<double>>& loss = middle ? out.perMetre.dielectricLoss : out.dielectricLoss;
        const bool own = middle && out.perMetre.conducting.on();
        for (int i = 0; i < nets.size(); ++i) {
            double here = 0, lost = 0;
            for (int j = 0; j < nets.size(); ++j) {
                here += cap.at(i).at(j);
                lost += loss.at(i).at(j) + (own ? ownLoss.at(i).at(j) : 0.0);
            }
            out.lossTangent << (here != 0 ? lost / here : 0.0);
        }
    }
    // The metal each net is on: its conductivity and thickness, for the
    // surface resistance at a frequency.
    for (const Net& net : nets) {
        const Layer* metal = net.layers.isEmpty() ? nullptr : stack.named(net.layers.first());
        out.sigma << (metal != nullptr ? metal->sigma : 0.0);
        out.thickness << (metal != nullptr ? metal->thickness : 0.0);
        out.roughness << (metal != nullptr ? metal->roughness : 0.0);
        out.nodule << (metal != nullptr && metal->huray ? metal->nodule : 0.0);
        out.surfaceRatio << (metal != nullptr && metal->huray ? metal->surfaceRatio : 0.0);
    }

    // The short-circuit (Maxwell) matrix as the mutual one a circuit uses:
    // the diagonal is what a conductor has to everything else, and an
    // off-diagonal term is the capacitance between two of them, which is
    // the negative of the Maxwell term.
    const auto mutualOf = [&nets](const QList<QList<double>>& m) {
        QList<QList<double>> out;
        for (int i = 0; i < nets.size(); ++i) {
            QList<double> row;
            for (int j = 0; j < nets.size(); ++j) {
                double sum = 0;
                for (int k = 0; k < nets.size(); ++k) sum += m.at(i).at(k);
                row << (i == j ? sum : -m.at(i).at(j));
            }
            out << row;
        }
        return out;
    };
    out.c = mutualOf(out.maxwell);
    out.c0 = mutualOf(out.maxwell0);
    for (const Net& net : nets) out.names << net.name;
    // Finite, or no answer: a matrix of NaN came back said to be solved, a
    // warning its whole word (the same shape
    // given twice, the matrix singular).
    for (const QList<QList<double>>* m : {&out.maxwell, &out.maxwell0})
        for (const QList<double>& row : *m)
            for (const double v : row)
                if (!std::isfinite(v)) {
                    out.problems << tr("The solve came to nothing finite: its matrix is singular - two cells over each other, "
                                       "or a cell of no size.");
                    return out;
                }
    // Physical, or said: a matrix no Maxwell matrix is not to be trusted.
    if (const QStringList doubts = maxwellDoubts(out.maxwell, out.names); !doubts.isEmpty()) {
        const QString w = tr("The capacitance matrix is no Maxwell matrix - %1: it is not physical, and its values are not "
                             "to be trusted. A finer mesh across the narrowest gaps, or the metals as sheets, may solve it "
                             "cleanly.")
                              .arg(doubts.join(QStringLiteral("; ")));
        out.warnings << w;
        out.lines << w;
    }

    // (The charge's own count, as the mesh's line gives it - "unknowns"
    // there are a full-wave solve's edges, a second number the phase B
    // check found beside this one under the same word.)
    // (Held compressed, it said so in its own line, and this one still gave
    //  the dense matrix it would have taken as the one solved - 692 MB
    //  beside "held in 129.0 MB".)
    const double megabytes = 8.0 * double(nAll) * double(nAll) / (1024 * 1024);
    if (compressedSolve)
        out.lines << tr("%1 cell(s) on %2 net(s) over %3: a charge on each, held compressed.")
                         .arg(nAll).arg(nets.size()).arg(layers.join(QStringLiteral(", ")));
    else
        out.lines << tr("%1 cell(s) on %2 net(s) over %3: a charge on each, a dense matrix of %4 to solve.")
                         .arg(nAll).arg(nets.size()).arg(layers.join(QStringLiteral(", ")))
                         .arg(megabytes >= 1024 ? tr("%1 GB").arg(megabytes / 1024, 0, 'f', 1) : tr("%1 MB").arg(megabytes, 0, 'f', 1));
    out.lines << (lossy && out.perMetre.fromMiddle
                      ? tr("Solved %1 time(s): with the stack and in vacuum; each lossy layer's share on the line's middle "
                           "cross-section alone.").arg(out.solves)
                  : lossy ? tr("Solved %1 time(s): with the stack, in vacuum, and again for each lossy layer.").arg(out.solves)
                          : tr("Solved %1 time(s): with the stack and in vacuum.").arg(out.solves));
    for (const QString& name : std::as_const(layers))
        out.lines << tr("%1 sits %2 µm up the stack.").arg(name).arg(height.value(name) * 1e6, 0, 'g', 4);
    const Green& first = greens[keyOf(layers.first(), layers.first())];
    out.lines << tr("%1 image(s) of the stack; %2 of the reflection coarsened into one of them, %3 of it left out.")
                     .arg(first.images().size()).arg(first.coarsened(), 0, 'g', 2).arg(first.truncated(), 0, 'g', 2);
    for (int i = 0; i < out.names.size(); ++i)
        out.lines << tr("%1: %2 F to everything else.").arg(out.names.at(i)).arg(out.selfCapacitance(i), 0, 'g', 4);
    return out;
}

} // namespace

std::complex<double> surfaceImpedance(double sigma, double t, double frequency)
{
    if (!(sigma > 0) || !(t > 0) || !(frequency > 0)) return {0, 0};
    constexpr double mu0 = 4e-7 * M_PI;
    const double omega = 2 * M_PI * frequency;
    const double depth = std::sqrt(2.0 / (omega * mu0 * sigma));
    const std::complex<double> k{1.0 / depth, 1.0 / depth};   // (1 + j)/delta
    const std::complex<double> kt = k * t;
    // coth, written so that a thick metal (where cosh and sinh both run
    // away) comes out as the 1 it tends to rather than as a ratio of two
    // infinities.
    std::complex<double> coth;
    if (std::abs(kt.real()) > 30) coth = 1.0;
    else coth = std::cosh(kt) / std::sinh(kt);
    return k / sigma * coth;
}

double roughnessFactor(double rms, double sigma, double frequency)
{
    if (!(rms > 0) || !(sigma > 0) || !(frequency > 0)) return 1;
    constexpr double mu0 = 4e-7 * M_PI;
    const double depth = std::sqrt(2.0 / (2 * M_PI * frequency * mu0 * sigma));
    const double ratio = rms / depth;
    return 1 + 2 / M_PI * std::atan(1.4 * ratio * ratio);
}

double hurayFactor(double radius, double ratio, double sigma, double frequency)
{
    if (!(radius > 0) || !(ratio > 0) || !(sigma > 0) || !(frequency > 0)) return 1;
    constexpr double mu0 = 4e-7 * M_PI;
    const double depth = std::sqrt(2.0 / (2 * M_PI * frequency * mu0 * sigma));
    const double d = depth / radius;
    return 1 + 1.5 * ratio / (1 + d + 0.5 * d * d);
}

double Extraction::roughnessAt(int k, double frequency) const
{
    const double radius = nodule.value(k), ratio = surfaceRatio.value(k);
    return radius > 0 ? hurayFactor(radius, ratio, sigma.value(k), frequency)
                      : roughnessFactor(roughness.value(k), sigma.value(k), frequency);
}

double groundSurfaceResistance(const Extraction& extraction, double frequency)
{
    if (extraction.groundKind == QLatin1String("impedance")) return std::max(0.0, extraction.groundValue);
    if (extraction.groundKind == QLatin1String("metal") && extraction.groundValue > 0 && frequency > 0) {
        constexpr double mu0 = 4e-7 * M_PI;
        return std::sqrt(M_PI * frequency * mu0 / extraction.groundValue);
    }
    return 0;   // (a perfect plane, or none)
}

QList<QList<double>> resistancePerMetre(const Extraction& extraction, double frequency, QList<QList<double>>* ground)
{
    const Extraction::PerMetre& pm = extraction.perMetre;
    const int n = int(extraction.names.size()), ns = int(extraction.signalNets().size());
    if (ground != nullptr) ground->clear();
    if (!pm.fromMiddle || int(pm.wheeler.size()) != n || int(pm.wheelerGround.size()) != ns
        || int(pm.dcResistance.size()) != ns || !(frequency > 0))
        return {};
    QList<QList<double>> r(ns, QList<double>(ns, 0.0)), g(ns, QList<double>(ns, 0.0));
    // Where a net mixes metals, by the current in them (PerMetre::currentR),
    // the metals' own conductivities in it, their roughness each signal's
    // own metal's.
    QList<QList<double>> byCurrent;
    if (pm.byCurrent(frequency, &byCurrent, nullptr) && int(byCurrent.size()) == ns) {
        const QList<int> signal = extraction.signalNets();
        for (int i = 0; i < ns; ++i)
            for (int j = 0; j < ns; ++j)
                r[i][j] = byCurrent.at(i).at(j)
                          * std::sqrt(extraction.roughnessAt(signal.at(i), frequency) * extraction.roughnessAt(signal.at(j), frequency));
    } else
    // Each metal's slab surface resistance times its own factor: a slab's
    // and not a half space's, so that a metal thin beside its skin depth
    // loses as the slab it is. Every conductor's, a return's too: the
    // signals' current comes back through it.
        for (int k = 0; k < n; ++k) {
            const double rs = surfaceImpedance(extraction.sigma.value(k), extraction.thickness.value(k), frequency).real()
                              * extraction.roughnessAt(k, frequency);
            for (int i = 0; i < ns; ++i)
                for (int j = 0; j < ns; ++j) r[i][j] += rs * pm.wheeler.at(k).at(i).at(j);
        }
    const double rsg = groundSurfaceResistance(extraction, frequency);
    for (int i = 0; i < ns; ++i)
        for (int j = 0; j < ns; ++j) {
            g[i][j] = rsg * pm.wheelerGround.at(i).at(j);
            r[i][j] += g[i][j];
        }
    // Wheeler's rule is of a current on the faces, a skin depth deep; at
    // direct current it runs through the whole metal, and a signal's own
    // resistance - with the returns' its current comes back through - is
    // never less than that. (A mutual one is: each signal's return crowds
    // to its own side of the returns as the frequency rises.)
    for (int i = 0; i < ns; ++i) r[i][i] = std::max(r[i][i], pm.dcResistance.at(i) + pm.dcReturn + g[i][i]);
    if (ground != nullptr) *ground = g;
    return r;
}

SignalLines signalsOf(const Extraction& extraction, double length, double frequency)
{
    SignalLines out;
    const int n = int(extraction.names.size());
    out.nets = extraction.signalNets();
    if (out.nets.isEmpty()) {
        out.problem = tr("every conductor is a return, and there is no signal to be a line");
        return out;
    }
    const Extraction::PerMetre& pm = extraction.perMetre;
    const bool middle = pm.fromMiddle && int(pm.maxwell.size()) == n && int(pm.maxwell0.size()) == n;
    if (!middle && !(length > 0)) {
        out.problem = tr("lines' parameters are per metre: say how long the piece that was solved is");
        return out;
    }
    // Per metre and symmetric: the solve's own asymmetry is numerical.
    const auto perMetre = [n, middle, length](const QList<QList<double>>& m, const QList<QList<double>>& whole) {
        const QList<QList<double>>& from = middle ? m : whole;
        Eigen::MatrixXd r = Eigen::MatrixXd::Zero(n, n);
        if (int(from.size()) != n) return r;
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n && int(from.at(i).size()) == n && int(from.at(j).size()) == n; ++j)
                r(i, j) = 0.5 * (from.at(i).at(j) + from.at(j).at(i)) / (middle ? 1.0 : length);
        return r;
    };
    // (Over a layer that conducts, of the frequency: PerMetre::at().)
    const bool conducts = middle && pm.conducting.on() && frequency > 0;
    QList<QList<double>> atC = pm.maxwell, atLoss = pm.dielectricLoss;
    if (conducts) pm.at(frequency, &atC, &atLoss);
    Eigen::MatrixXd c = perMetre(atC, extraction.maxwell), c0 = perMetre(pm.maxwell0, extraction.maxwell0);
    Eigen::MatrixXd loss = perMetre(atLoss, extraction.dielectricLoss);
    // With returns and no ground plane, a line's charge to infinity per
    // metre is nothing - it falls as the log of its length - so infinity
    // floats: the charge is held to none in all, C - (C1)(C1)'/(1'C1). Its
    // loss matrix is that one's derivative in the permittivities - or, over
    // a layer that conducts, whose loss is no small share, the same held to
    // none of the complex C - j loss.
    if (extraction.hasReturns() && !extraction.grounded && conducts) {
        const Eigen::MatrixXcd z = c.cast<std::complex<double>>() - std::complex<double>(0, 1) * loss.cast<std::complex<double>>();
        const Eigen::VectorXcd one = Eigen::VectorXcd::Ones(n);
        const Eigen::VectorXcd a = z * one;
        const std::complex<double> sum = one.dot(a);
        const Eigen::VectorXd a0 = c0 * Eigen::VectorXd::Ones(n);
        const double sum0 = a0.sum();
        if (!(sum.real() > 0) || !(sum0 > 0)) {
            out.problem = tr("the conductors' charge to infinity came out as none");
            return out;
        }
        const Eigen::MatrixXcd held = z - a * a.transpose() / sum;
        c = held.real();
        loss = -held.imag();
        c0 = c0 - a0 * a0.transpose() / sum0;
    } else if (extraction.hasReturns() && !extraction.grounded) {
        const Eigen::VectorXd one = Eigen::VectorXd::Ones(n);
        const Eigen::VectorXd a = c * one, a0 = c0 * one, d = loss * one;
        const double sum = one.dot(a), sum0 = one.dot(a0), dsum = one.dot(d);
        if (!(sum > 0) || !(sum0 > 0)) {
            out.problem = tr("the conductors' charge to infinity came out as none");
            return out;
        }
        loss = loss - (d * a.transpose() + a * d.transpose()) / sum + a * a.transpose() * (dsum / (sum * sum));
        c = c - a * a.transpose() / sum;
        c0 = c0 - a0 * a0.transpose() / sum0;
    }
    const int ns = int(out.nets.size());
    for (int i = 0; i < ns; ++i) {
        QList<double> rc, rc0, rl;
        for (int j = 0; j < ns; ++j) {
            rc << c(out.nets.at(i), out.nets.at(j));
            rc0 << c0(out.nets.at(i), out.nets.at(j));
            rl << loss(out.nets.at(i), out.nets.at(j));
        }
        out.c << rc;
        out.c0 << rc0;
        out.loss << rl;
    }
    return out;
}

double slowestVelocity(const Extraction& extraction, int index, double length)
{
    double v = lineParameters(extraction, index, length).velocity;
    // (At 1 Hz the layer is a metal to some parts in ten thousand at the
    //  least: its tangent there a thousand times its floor's at 1 MHz.)
    if (extraction.perMetre.conducting.on())
        if (const double slow = lineParameters(extraction, index, length, 1.0).velocity; slow > 0 && (v <= 0 || slow < v)) v = slow;
    return v;
}

LineParameters lineParameters(const Extraction& extraction, int index, double length, double frequency)
{
    LineParameters out;
    out.length = length;
    if (!extraction.ok()) {
        out.problems = extraction.problems.isEmpty() ? QStringList{tr("Nothing was extracted.")} : extraction.problems;
        return out;
    }
    if (index < 0 || index >= extraction.c.size()) {
        out.problems << tr("There is no conductor %1 in the extraction.").arg(index);
        return out;
    }
    if (!(length > 0)) {
        out.problems << tr("A line's parameters are per metre: say how long the piece that was solved is.");
        return out;
    }
    // A lone conductor with no ground is no line: its charge has nothing
    // to return through, so it has a capacitance - to infinity - and no
    // Z0, eps_eff or S parameters.
    if (!extraction.grounded && extraction.c.size() == 1) {
        out.problems << tr("One conductor and no ground is no line: its current has nothing to return through. It has "
                           "a capacitance, to infinity, but no Z0, eps_eff or S parameters - put a ground plane under "
                           "the stack, or draw the conductor it returns through.");
        return out;
    }
    // A layout that is no uniform line - a tee, a bend, a step, a pad - has
    // no values per metre: what it holds over its length is no line's, and
    // a two-port of a line that long is no circuit it makes. It was given
    // one anyway, the whole over its length (a tee's "Z0 31 Ohm"). Its
    // capacitance stands whole, and its
    // ports' S are the full-wave solve's.
    const Extraction::PerMetre& pm = extraction.perMetre;
    if (!pm.fromMiddle && !pm.refused.isEmpty()) {
        out.problems << tr("%1 has no values per metre and no S parameters as a line: %2 Its capacitance stands whole, and "
                           "the full-wave solve gives its ports' S.")
                            .arg(extraction.names.value(index), pm.refused);
        return out;
    }
    if (!pm.fromMiddle || index >= pm.maxwell.size() || index >= pm.maxwell0.size()) {
        out.problems << tr("%1 is no uniform line - it is not the same along its whole length, as a tee, a bend, a step "
                           "or a pad is not - so it has no values per metre and no S parameters as a line: its "
                           "capacitance stands whole, and the full-wave solve gives its ports' S.")
                            .arg(extraction.names.value(index));
        return out;
    }
    // From the line's cross-section: its own per metre, the ends' fringing
    // left out, whatever length is asked for - which is then the length of
    // the two-port alone. Against its returns, where it has them: the one
    // signal held at a volt, they at nought.
    double held = 0, bare = 0, lost = -1;
    if (extraction.hasReturns()) {
        if (extraction.returns.value(index, false)) {
            out.problems << tr("%1 is a return conductor: the lines are of the signals, against it.").arg(extraction.names.value(index));
            return out;
        }
        const SignalLines sl = signalsOf(extraction, length, frequency);
        if (!sl.ok() || sl.nets.size() != 1) {
            out.problems << (sl.ok() ? tr("%1 is one of %2 signals, which are coupled lines with modes rather than a line "
                                          "each: see the coupled lines.")
                                           .arg(extraction.names.value(index))
                                           .arg(sl.nets.size())
                                     : sl.problem);
            return out;
        }
        held = sl.c.at(0).at(0);
        bare = sl.c0.at(0).at(0);
        lost = sl.loss.at(0).at(0);
    } else if (pm.conducting.on() && frequency > 0) {
        // (Over a layer that conducts, of the frequency, its loss with it.)
        QList<QList<double>> atC, atLoss;
        pm.at(frequency, &atC, &atLoss);
        lost = 0;
        for (int j = 0; j < atC.value(index).size(); ++j) held += atC.at(index).at(j);
        for (int j = 0; j < atLoss.value(index).size(); ++j) lost += atLoss.at(index).at(j);
        for (int j = 0; j < pm.maxwell0.at(index).size(); ++j) bare += pm.maxwell0.at(index).at(j);
    } else {
        for (int j = 0; j < pm.maxwell.at(index).size(); ++j) held += pm.maxwell.at(index).at(j);
        for (int j = 0; j < pm.maxwell0.at(index).size(); ++j) bare += pm.maxwell0.at(index).at(j);
    }
    out.c = held;
    out.c0 = bare;
    if (!(out.c > 0) || !(out.c0 > 0)) {
        out.problems << tr("Its capacitance came out as %1 F/m and %2 F/m in vacuum: neither can be nothing or less.")
                            .arg(out.c, 0, 'g', 3).arg(out.c0, 0, 'g', 3);
        return out;
    }
    // The relations the multiphysics engine's lineparams uses, so that a
    // structure solved both ways gives the same numbers.
    out.epsilonEff = out.c / out.c0;
    out.z0 = 1.0 / (kLightSpeed * std::sqrt(out.c * out.c0));
    out.l = 1.0 / (kLightSpeed * kLightSpeed * out.c0);
    out.nEff = std::sqrt(out.epsilonEff);
    out.velocity = kLightSpeed / out.nEff;
    // Where its net mixes metals, L is of the current in them at that
    // frequency (PerMetre::currentL), not of the charge's C0; the line's
    // impedance and speed of that L and C. (epsilonEff stays C/C0, the
    // dielectrics' share.)
    QList<QList<double>> byCurrent;
    const int row = int(extraction.signalNets().indexOf(index));
    if (row >= 0 && pm.byCurrent(frequency, nullptr, &byCurrent) && row < byCurrent.size() && byCurrent.at(row).at(row) > 0) {
        out.l = byCurrent.at(row).at(row);
        out.z0 = std::sqrt(out.l / out.c);
        out.velocity = 1.0 / std::sqrt(out.l * out.c);
        out.nEff = kLightSpeed / out.velocity;
    }
    if (!(frequency > 0)) return out;

    // The rest of RLGC, which needs a frequency: the metal's loss and the
    // dielectrics'.
    out.frequency = frequency;
    const double omega = 2 * M_PI * frequency;
    const double sigma = extraction.sigma.value(index), t = extraction.thickness.value(index);
    const std::complex<double> zs = surfaceImpedance(sigma, t, frequency);
    // (Its roughness's share in it: the node said it raised the loss, and
    // until the phase B check's round nothing read it.)
    out.roughnessFactor = extraction.roughnessAt(index, frequency);
    out.surfaceResistance = zs.real() * out.roughnessFactor;
    if (sigma > 0) {
        constexpr double mu0 = 4e-7 * M_PI;
        out.skinDepth = std::sqrt(2.0 / (omega * mu0 * sigma));
    }
    // Rs times the length times how the charge crowds: for a line of
    // width W whose current runs evenly that is Rs/W, and where it
    // crowds at the edges it is more.
    out.r = index < pm.crowding.size() ? out.surfaceResistance * pm.crowding.at(index)
                                       : out.surfaceResistance * length * extraction.crowding.value(index);
    // By Wheeler's rule where it was taken: the metal's faces and the
    // ground's, of the thick cross-section, which converges as the mesh is
    // refined where the crowding of a sheet does not.
    QList<QList<double>> groundPart;
    const QList<QList<double>> wheeler = resistancePerMetre(extraction, frequency, &groundPart);
    const int at = int(extraction.signalNets().indexOf(index));   // (its row among the signals)
    if (at >= 0 && at < wheeler.size()) {
        out.r = wheeler.at(at).at(at);
        out.rGround = groundPart.at(at).at(at);
        out.rDc = pm.dcResistance.value(at) + pm.dcReturn;
    }
    // And the dielectrics', by the share of the field each holds.
    out.g = lost >= 0 ? omega * lost : omega * out.c * extraction.lossTangent.value(index);
    if (!(out.r >= 0) || !(out.g >= 0)) {
        out.problems << tr("Its resistance came out as %1 Ohm/m and its conductance as %2 S/m: neither can be less than "
                           "nothing.").arg(out.r, 0, 'g', 3).arg(out.g, 0, 'g', 3);
        return out;
    }
    // What a line of that R, L, G and C does: its characteristic
    // impedance, its propagation and the loss along it.
    const std::complex<double> series{out.r, omega * out.l};
    const std::complex<double> shunt{out.g, omega * out.c};
    if (std::abs(shunt) > 0) out.zc = std::sqrt(series / shunt);
    out.gamma = std::sqrt(series * shunt);
    // Nepers to decibels, and the root taken on the side that loses
    // rather than gains.
    if (out.gamma.real() < 0) out.gamma = -out.gamma;
    out.alphaDb = out.gamma.real() * 20.0 / std::log(10.0);
    return out;
}

} // namespace qucs_s::rf25
