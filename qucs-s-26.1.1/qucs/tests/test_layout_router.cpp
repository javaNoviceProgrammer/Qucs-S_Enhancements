/*
 * test_layout_router.cpp - the layout viewer's metal router alone
 *                          (layoutrouter/): synthetic layouts with known
 *                          answers, the checks on the shapes drawn, the
 *                          cell written to a GDS and read back, the
 *                          technology, job and CSV readers fuzzed.
 *                          No time is asserted (CI's runners vary).
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "router.h"
#include "router_gds.h"
#include "router_job.h"
#include "router_verify.h"

#include <gdstk/gdstk.hpp>

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QTemporaryDir>
#include <QtTest>

#include <numbers>
#include <optional>
#include <numeric>
#include <set>

#ifndef _WIN32
#include <sys/resource.h>   // (the process's peak memory, for the benchmark's line)
#endif

using namespace qucs_s::router;

namespace {

// Two metals, M1 lines along x and M2 along y, a via of 2 µm in 4 µm
// landings; lines 2 µm wide, 2 µm apart; a grid of 1 µm.
QJsonObject techJson(double width = 2, double spacing = 2, double grid = 1)
{
    return QJsonObject{
        {"name", "test"},
        {"grid", grid},
        {"metals", QJsonArray{QJsonObject{{"name", "M1"}, {"layer", "1/0"}, {"direction", "h"}},
                              QJsonObject{{"name", "M2"}, {"layer", "2/0"}, {"direction", "v"}}}},
        {"vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 2}}}},
        {"classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", width}}, QJsonObject{{"name", "wide"}, {"width", 6}}}},
        {"spacing", QJsonObject{{"same_layer", spacing}, {"to_metal", spacing}, {"to_terminal", spacing}}},
        {"costs", QJsonObject{{"bend", 2}, {"via", 10}, {"wrong_way", 3}}},
        {"area", QJsonObject{{"margin", 40}}}};
}

// techJson with lines at 45° on the metals named (and the costs given).
QJsonObject diagonalJson(const QStringList& metals, double width = 2, double spacing = 2, double grid = 1, const QJsonObject& costs = {})
{
    QJsonObject o = techJson(width, spacing, grid);
    QJsonArray ms = o.value("metals").toArray();
    for (int i = 0; i < ms.size(); ++i) {
        QJsonObject m = ms.at(i).toObject();
        if (metals.contains(m.value("name").toString())) m.insert("diagonals", true);
        ms[i] = m;
    }
    o.insert("metals", ms);
    QJsonObject c = o.value("costs").toObject();
    for (auto it = costs.begin(); it != costs.end(); ++it) c.insert(it.key(), it.value());
    o.insert("costs", c);
    return o;
}

// Every edge of the run's outline at 0°, 45° or 90°.
bool edgesAt45(const Poly& q)
{
    for (std::size_t i = 0; i < q.size(); ++i) {
        const Pt& a = q[i];
        const Pt& b = q[(i + 1) % q.size()];
        const Coord dx = std::abs(b.x - a.x), dy = std::abs(b.y - a.y);
        if (dx != 0 && dy != 0 && dx != dy) return false;
    }
    return true;
}

// Where a routed net's metal (its own shapes, lines, landings and fills) is
// nearer to itself than the notch rule, or a fill of it thinner than a
// quarter of its line: looked for from points along every side, straight out
// (and, on a fill's, straight in) until metal begins (or ends) - by
// none of the router's own geometry. Empty when nowhere.
QString nearItself(const Problem& p, const Result& r, const QVector<int>& ownerOfMetal)
{
    struct Ring {
        Poly q;
        bool isFill;
        Box b;
    };
    for (int n = 0; n < r.nets.size(); ++n) {
        const NetResult& x = r.nets.at(n);
        if (x.status != NetResult::Status::Routed) continue;
        const double lineWidth = double(p.units(p.tech.classes.at(p.nets.at(n).netClass).width));
        for (int l = 0; l < p.tech.metals.size(); ++l) {
            std::vector<Ring> rings;
            const auto add = [&](const Poly& q, bool isFill) {
                rings.push_back({q, isFill, boundsOf(q)});
                orient(&rings.back().q);
            };
            for (const Run& run : x.runs)
                if (run.metal == l)
                    for (const Poly& q : run.outlines()) add(q, false);
            for (const ViaPlaced& v : x.vias)
                for (int up = 0; up < 2; ++up)
                    if (p.tech.vias.at(v.via).lower + up == l) {
                        const Coord side = p.units(p.tech.landing(v.via, l, p.tech.classes.at(p.nets.at(n).netClass).width));
                        add(polyOf(Box{v.at.x - side / 2, v.at.y - side / 2, v.at.x - side / 2 + side, v.at.y - side / 2 + side}), false);
                    }
            for (const auto& [metal, q] : x.fills)
                if (metal == l) add(q, true);
            if (rings.empty()) continue;
            for (int s = 0; s < p.metal.size(); ++s)
                if (p.metal.at(s).layer == l && ownerOfMetal.at(s) == n) add(p.metal.at(s).outline, false);
            const auto metalAt = [&](double px, double py) {
                for (const Ring& g : rings) {
                    if (px < double(g.b.x0) || px > double(g.b.x1) || py < double(g.b.y0) || py > double(g.b.y1)) continue;
                    bool in = false;
                    for (std::size_t i = 0; i < g.q.size(); ++i) {
                        const Pt &u = g.q[i], &w = g.q[(i + 1) % g.q.size()];
                        if ((double(u.y) > py) != (double(w.y) > py) && px < double(u.x) + (py - double(u.y)) / double(w.y - u.y) * double(w.x - u.x)) in = !in;
                    }
                    if (in) return true;
                }
                return false;
            };
            const double rule = double(p.units(p.tech.notchOn(l)));
            for (const Ring& g : rings)
                for (std::size_t i = 0; i < g.q.size(); ++i) {
                    const Pt &u = g.q[i], &w = g.q[(i + 1) % g.q.size()];
                    const double dx = double(w.x - u.x), dy = double(w.y - u.y), len = std::hypot(dx, dy);
                    if (len < 50) continue;
                    for (double along : {0.003, 0.02, 0.1, 0.25, 0.5, 0.75, 0.9, 0.98, 0.997}) {
                        const double fx = double(u.x) + dx * along, fy = double(u.y) + dy * along, ox = dy / len, oy = -dx / len;
                        if (std::min(along, 1 - along) * len < 25 || metalAt(fx + 2.5 * ox, fy + 2.5 * oy)) continue;   // (joined there)
                        for (int way = 1; way >= (g.isFill ? -1 : 1); way -= 2) {
                            const double until = way > 0 ? rule - 3 : lineWidth / 4;
                            for (double d = 2.5; d < until; d += std::max(1.5, until / 60))
                                // (two places running: not the seam of two shapes)
                                if (metalAt(fx + way * d * ox, fy + way * d * oy) == (way > 0) && metalAt(fx + way * (d + 2.2) * ox, fy + way * (d + 2.2) * oy) == (way > 0))
                                    return QStringLiteral("%1 on M%2: %3 %4 of %5 at (%6, %7)")
                                        .arg(p.nets.at(n).name).arg(l + 1).arg(way > 0 ? "a slot of" : "a fill as thin as").arg(d).arg(until).arg(fx).arg(fy);
                        }
                    }
                }
        }
    }
    return {};
}

// Where the outline of a routed net's metal, its shapes made one by gdstk,
// turns by more than 90°: an inner corner (a slot of no width, were it a
// nanometre long) or an outer one (a fill's point); of edges as long as
// \a least units. Empty when nowhere.
QString turnsTooFar(const Problem& p, const Result& r, const QVector<int>& ownerOfMetal, double least = 0)
{
    QString found;
    for (int n = 0; n < r.nets.size() && found.isEmpty(); ++n) {
        const NetResult& x = r.nets.at(n);
        if (x.status != NetResult::Status::Routed) continue;
        const double w = p.tech.classes.at(p.nets.at(n).netClass).width;
        for (int l = 0; l < p.tech.metals.size() && found.isEmpty(); ++l) {
            gdstk::Array<gdstk::Polygon*> all{}, none{}, one{};
            const auto add = [&](Poly q) {
                orient(&q);
                auto* g = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
                for (const Pt& v : q) g->point_array.append(gdstk::Vec2{double(v.x), double(v.y)});
                all.append(g);
            };
            for (const Run& run : x.runs)
                if (run.metal == l)
                    for (const Poly& q : run.outlines()) add(q);
            for (const ViaPlaced& v : x.vias)
                for (int up = 0; up < 2; ++up)
                    if (p.tech.vias.at(v.via).lower + up == l) {
                        const Coord side = p.units(p.tech.landing(v.via, l, w));
                        add(polyOf(Box{v.at.x - side / 2, v.at.y - side / 2, v.at.x - side / 2 + side, v.at.y - side / 2 + side}));
                    }
            for (const auto& [metal, q] : x.fills)
                if (metal == l) add(q);
            if (all.count > 0) {
                for (int s = 0; s < p.metal.size(); ++s)
                    if (p.metal.at(s).layer == l && ownerOfMetal.at(s) == n) add(p.metal.at(s).outline);
                gdstk::boolean(all, none, gdstk::Operation::Or, 1, one);
            }
            for (std::uint64_t i = 0; i < one.count; ++i) {
                const auto& at = one[i]->point_array;
                const double way = one[i]->signed_area() > 0 ? 1 : -1;
                for (std::uint64_t k = 0; k < at.count; ++k) {
                    const gdstk::Vec2 a = at[k], b = at[(k + 1) % at.count], c = at[(k + 2) % at.count], u = b - a, v = c - b;
                    const double turn = way * std::atan2(u.x * v.y - u.y * v.x, u.x * v.x + u.y * v.y) * 180 / std::numbers::pi;
                    if (std::min(std::hypot(u.x, u.y), std::hypot(v.x, v.y)) >= least && std::abs(turn) > 90.01 && std::abs(turn) < 179.999)   // (180: gdstk's cut to a hole)
                        found = QStringLiteral("%1 on M%2 turns by %3° at (%4, %5)").arg(p.nets.at(n).name).arg(l + 1).arg(turn).arg(b.x).arg(b.y);
                }
            }
            for (gdstk::Array<gdstk::Polygon*>* a : {&all, &one}) {
                for (std::uint64_t i = 0; i < a->count; ++i) {
                    (*a)[i]->clear();
                    gdstk::free_allocation((*a)[i]);
                }
                a->clear();
            }
        }
    }
    return found;
}

int diagonalRuns(const NetResult& r)
{
    int n = 0;
    for (const Run& run : r.runs) n += run.diagonal();
    return n;
}

Technology tech(const QJsonObject& o = techJson())
{
    QString error;
    Technology t = readTechnology(o, &error);
    if (!error.isEmpty()) qWarning() << error;
    return t;
}

Problem problemOf(const Technology& t)
{
    Problem p;
    p.tech = t;
    p.unit = 0.001;
    p.options.threads = 2;
    return p;
}

Poly rect(const Problem& p, double x0, double y0, double x1, double y1)
{
    return polyOf(Box{p.units(x0), p.units(y0), p.units(x1), p.units(y1)});
}

// A square pad of side \a side at (x, y) on \a metal.
void pad(Problem& p, int metal, double x, double y, double side = 6)
{
    p.metal.append({rect(p, x - side / 2, y - side / 2, x + side / 2, y + side / 2), metal});
}

Terminal at(const Problem& p, double x, double y, int metal = -1, Terminal::Mode mode = Terminal::Mode::Centre)
{
    Terminal t;
    t.at = {p.units(x), p.units(y)};
    t.metal = metal;
    t.mode = mode;
    return t;
}

Net net(const QString& name, const Terminal& a, const Terminal& b, int cls = 0)
{
    Net n;
    n.name = name;
    n.netClass = cls;
    n.terminals = {a, b};
    return n;
}

int viaCount(const Result& r)
{
    int n = 0;
    for (const NetResult& x : r.nets) n += x.vias.size();
    return n;
}

bool usesMetal(const NetResult& r, int metal)
{
    for (const Run& run : r.runs)
        if (run.metal == metal && run.a != run.b) return true;
    return false;
}

QString describe(const Verification& v)
{
    QStringList s;
    for (const Finding& f : v.findings) s << f.kind + QStringLiteral(": ") + f.text;
    return s.join(QStringLiteral("\n"));
}

Result routeAndCheck(Problem p, Verification* v = nullptr, const QStringList& which = {})
{
    Router router(std::move(p));
    if (!router.prepare()) {
        qWarning() << router.error();
        return {};
    }
    Result r = router.run(which);
    if (v) *v = verify(router.problem(), r);
    return r;
}

// The rectangles of \a area not covered by any of \a free.
QVector<Box> wallsAround(const Box& area, const QVector<Box>& free)
{
    std::set<Coord> xs{area.x0, area.x1}, ys{area.y0, area.y1};
    for (const Box& f : free) {
        xs.insert(f.x0);
        xs.insert(f.x1);
        ys.insert(f.y0);
        ys.insert(f.y1);
    }
    const std::vector<Coord> X(xs.begin(), xs.end()), Y(ys.begin(), ys.end());
    QVector<Box> walls;
    for (std::size_t i = 0; i + 1 < X.size(); ++i)
        for (std::size_t j = 0; j + 1 < Y.size(); ++j) {
            const Box c{X[i], Y[j], X[i + 1], Y[j + 1]};
            if (c.x0 < area.x0 || c.x1 > area.x1 || c.y0 < area.y0 || c.y1 > area.y1) continue;
            bool covered = false;
            for (const Box& f : free) covered = covered || f.contains(c);
            if (!covered) walls.append(c);
        }
    return walls;
}

} // namespace

class TestLayoutRouter : public QObject
{
    Q_OBJECT

private slots:
    void aStraightNetEndsInTheMiddleOfItsPads()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0.5);   // its middle off the grid: the tail takes the line there
        p.nets = {net("a", at(p, 1, 1), at(p, 99, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.nets.size(), 1);
        QCOMPARE(r.nets[0].status, NetResult::Status::Routed);
        QCOMPARE(viaCount(r), 0);
        QVERIFY(usesMetal(r.nets[0], 0));
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // Its ends: the pads' middles, (0, 0) and (100, 0.5), each a run's end.
        bool start = false, end = false;
        for (const Run& run : r.nets[0].runs) {
            for (const Pt& q : {run.a, run.b}) {
                start = start || q == Pt{0, 0};
                end = end || q == Pt{100000, 500};
            }
        }
        QVERIFY(start);
        QVERIFY(end);
        QVERIFY(std::abs(double(r.nets[0].length) / 1000 - 100.5) < 2.5);
    }

    void aCrossingTakesTheSecondMetal()
    {
        Problem p = problemOf(tech());
        // Pads on M1 only: one net along x, one along y, through each other.
        pad(p, 0, 0, 50);
        pad(p, 0, 100, 50);
        pad(p, 0, 50, 0);
        pad(p, 0, 50, 100);
        p.nets = {net("h", at(p, 0, 50), at(p, 100, 50)), net("v", at(p, 50, 0), at(p, 50, 100))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(viaCount(r) >= 2);
        QVERIFY(usesMetal(r.nets[0], 1) || usesMetal(r.nets[1], 1));
    }

    void aKeepOutIsGoneRound()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        KeepOut k;
        k.name = "box";
        k.outline = rect(p, 40, -20, 60, 20);
        p.keepOuts = {k};
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // Round it: at least 2 x 21 µm more than straight.
        QVERIFY(double(r.nets[0].length) / 1000 > 140);
    }

    void aKeepOutKeepsOutANetNotNamedInIt()
    {
        // A wall 4 µm thick and 400 µm long across the way: through it is
        // far shorter than round it, but the net is neither named in it nor
        // has a terminal inside, so it goes round.
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        KeepOut k;
        k.name = "wall";
        k.outline = rect(p, 48, -120, 52, 120);
        p.keepOuts = {k};
        p.tech.margin = 160;   // room to go round
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(v.notes.isEmpty());
        QVERIFY(double(r.nets[0].length) / 1000 > 300);
    }

    void aKeepOutOnOneMetalIsCrossedOnTheOther()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        KeepOut k;
        k.name = "m1 only";
        k.outline = rect(p, 40, -60, 60, 60);
        k.metals = {0};
        p.keepOuts = {k};
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(viaCount(r), 2);
        QVERIFY(usesMetal(r.nets[0], 1));
    }

    void aContactUnderALowerMetalKeepOutLeavesThroughAVia()
    {
        // The contact sits on M1 inside an area where M1 may not run (an
        // obstacle on 30/0 for M1): the line must land a via on it and go up.
        QJsonObject o = techJson();
        o.insert("obstacles", QJsonArray{QJsonObject{{"name", "optical"}, {"layer", "30/0"}, {"clearance", 0}, {"metals", QJsonArray{"M1"}}, {"landings", true}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 8);         // the contact, 8 µm, on M1
        pad(p, 0, 120, 0);          // the pad, on M1
        p.obstacles.append({rect(p, -30, -30, 30, 30), 0});
        p.nets = {net("c", at(p, 0, 0), at(p, 120, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(viaCount(r) >= 2);
        // The first via is on the contact.
        bool onContact = false;
        for (const ViaPlaced& via : r.nets[0].vias) onContact = onContact || (std::abs(via.at.x) <= 4000 && std::abs(via.at.y) <= 4000);
        QVERIFY(onContact);
        // No M1 of the route inside the obstacle beyond the contact.
        for (const Run& run : r.nets[0].runs)
            if (run.metal == 0) {
                const Box b = run.box();
                QVERIFY(!(b.overlaps(Box{-30000, -30000, 30000, 30000}) && !Box{-4000, -4000, 4000, 4000}.contains(b)));
            }
    }

    void aLandingLargerThanItsContactNeedsTheRuleToAllowIt()
    {
        // A 3 µm contact under the 4 µm landing: with landings allowed it
        // routes; without, the M1 the landing adds is in the obstacle.
        for (const bool allowed : {true, false}) {
            QJsonObject o = techJson();
            o.insert("obstacles",
                     QJsonArray{QJsonObject{{"name", "optical"}, {"layer", "30/0"}, {"clearance", 0}, {"metals", QJsonArray{"M1"}}, {"landings", allowed}}});
            Problem p = problemOf(tech(o));
            pad(p, 0, 0, 0, 3);
            pad(p, 0, 120, 0);
            p.obstacles.append({rect(p, -30, -30, 30, 30), 0});
            p.nets = {net("c", at(p, 0, 0), at(p, 120, 0))};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            if (allowed) {
                QCOMPARE(r.routed(), 1);
                QVERIFY2(v.clean(), qPrintable(describe(v)));
            } else {
                QCOMPARE(r.routed(), 0);
                QVERIFY2(r.nets[0].reason.contains("optical"), qPrintable(r.nets[0].reason));
            }
        }
    }

    void anImpossibleNetSaysWhyAndWhere()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        // A ring round the pad on both metals, nothing let through.
        KeepOut ring;
        ring.name = "fence";
        ring.letThrough = KeepOut::LetThrough::None;
        ring.outline = {{p.units(80), p.units(-20)}, {p.units(120), p.units(-20)}, {p.units(120), p.units(20)}, {p.units(80), p.units(20)},
                        {p.units(80), p.units(-16)}, {p.units(84), p.units(-16)}, {p.units(84), p.units(16)}, {p.units(116), p.units(16)},
                        {p.units(116), p.units(-16)}, {p.units(80), p.units(-16)}};
        p.keepOuts = {ring};
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.nets[0].status, NetResult::Status::Failed);
        QVERIFY2(r.nets[0].reason.contains("no way"), qPrintable(r.nets[0].reason));
        QVERIFY2(r.nets[0].reason.contains("fence"), qPrintable(r.nets[0].reason));
        QVERIFY(r.nets[0].hasWhere);
        // The place named is where it was stopped: by the fence's west side.
        QVERIFY(std::abs(double(r.nets[0].where.x) / 1000 - 76) < 6);
        // And the check lists it, so a clean run means every net is routed.
        QVERIFY(!v.clean());
        QCOMPARE(v.findings[0].kind, QStringLiteral("unroutable"));
    }

    void aTerminalThatCannotBeLeftIsSaidAtOnce()
    {
        // A 10 µm line from a 4 µm wide stub boxed in by foreign metal on all
        // metals: prepare() says so before any run.
        Problem p = problemOf(tech(techJson(10, 4)));
        p.metal.append({rect(p, -2, -20, 2, 20), 0});     // the stub
        for (int m = 0; m < 2; ++m) {
            p.metal.append({rect(p, -10, -40, -6, 40), m});
            p.metal.append({rect(p, 6, -40, 10, 40), m});
        }
        pad(p, 0, 200, 0, 20);
        p.nets = {net("s", at(p, 0, 0), at(p, 200, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        QVERIFY(!router.terminals().isEmpty());
        QVERIFY2(router.terminals()[0].note.contains("can leave"), qPrintable(router.terminals()[0].note));
        const Result r = router.run();
        QCOMPARE(r.nets[0].status, NetResult::Status::Failed);
        QVERIFY2(r.nets[0].reason.contains("cannot be left"), qPrintable(r.nets[0].reason));
    }

    void stackedMetalWithNoCutIsNotTheTerminal()
    {
        // The black-box test's finding 1: a contact on M1 with M2 drawn over
        // it and no cut between them. The terminal is the M1 square; the M2
        // over it is said, and a line that ends only on the M2 is an open.
        Problem p = problemOf(tech());
        p.metal.append({rect(p, -4, -4, 4, 4), 0});   // the contact, M1
        p.metal.append({rect(p, -4, -4, 4, 4), 1});   // M2 over it, no cut
        pad(p, 1, 100, 0);                            // the pad, on M2
        p.nets = {net("n", at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        QVERIFY2(router.terminals()[0].note.contains("not joined"), qPrintable(router.terminals()[0].note));
        QCOMPARE(router.terminals()[0].metals, (QVector<int>{0}));
        const Result r = router.run();
        QCOMPARE(r.routed(), 1);
        const Verification v = verify(router.problem(), r);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(viaCount(r) >= 1);   // down to the contact
        // Ending on the M2 square alone: the check says open.
        Result bad = r;
        bad.nets[0].runs = {Run{1, {0, 0}, {p.units(100), 0}, p.units(2)}};
        bad.nets[0].vias.clear();
        bool open = false;
        for (const Finding& f : verify(router.problem(), bad).findings) open = open || f.kind == QLatin1String("open");
        QVERIFY(open);
    }

    void aNotchIsFilledWhereItFits()
    {
        // A line back along its own bar 4 µm above it: a slot under the 5 µm
        // notch rule. Found by the check; filled with the net's metal; then
        // clean. A fill never takes metal of another net's into the slot.
        QJsonObject o = techJson();
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 5}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.notch, 5.0);
        p.metal.append({rect(p, 0, 0, 100, 4), 0});   // its own bar
        p.nets = {net("n", at(p, 95, 2, -1, Terminal::Mode::Exact), at(p, 10, 9, 0, Terminal::Mode::Exact))};
        Router router(p);
        QVERIFY(router.prepare());
        Result r;
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {p.units(95), p.units(2)}, {p.units(95), p.units(9)}, p.units(2)}, Run{0, {p.units(95), p.units(9)}, {p.units(10), p.units(9)}, p.units(2)}};
        r.nets = {x};
        const auto kinds = [&](const Result& res) {
            QStringList k;
            for (const Finding& f : verify(router.problem(), res).findings) k << f.kind;
            return k;
        };
        QVERIFY2(kinds(r).contains("notch"), qPrintable(kinds(r).join(',')));
        fillNotches(router.problem(), &r);
        QCOMPARE(r.nets[0].fills.size(), 1);
        QVERIFY2(kinds(r).isEmpty(), qPrintable(kinds(r).join(',')));
        // The fill is written with the route.
        bool written = false;
        for (const DrawnShape& d : drawnShapes(router.problem(), r.nets[0], 0)) written = written || d.points.size() > 4 || d.points.size() == 4;
        QVERIFY(written);
        QCOMPARE(int(drawnShapes(router.problem(), r.nets[0], 0).size()), 3);
        // Metal of no net in the slot: no fill, and no notch either (the
        // spacing check has it).
        Problem q = p;
        q.metal.append({rect(q, 40, 5.5, 50, 6.5), 0});
        Router second(q);
        QVERIFY(second.prepare());
        Result r2;
        r2.nets = {x};
        fillNotches(second.problem(), &r2);
        QVERIFY(r2.nets[0].fills.isEmpty());
        QStringList k2;
        for (const Finding& f : verify(second.problem(), r2).findings) k2 << f.kind;
        QVERIFY2(!k2.contains("notch") && k2.contains("metal"), qPrintable(k2.join(',')));
    }

    void aFillsFarEndIsCheckedToo()
    {
        // Two bars of the net's own, 2 µm apart, under the 5 µm rule, the slot
        // between them filled from the line at one end to the other; past
        // that end a third of its own, 3 µm off. The fill's end and that bar
        // are a slot too, though further from the line than the rule: its
        // own metal was looked for near its lines alone.
        QJsonObject o = techJson();
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 5}});
        Problem p = problemOf(tech(o));
        p.metal.append({rect(p, -7, 0, 100, 4), 0});
        p.metal.append({rect(p, 0, 6, 100, 10), 0});
        p.metal.append({rect(p, -7, 0, -3, 10), 0});
        // (Each of them the net's: a terminal in each.)
        Net n = net("n", at(p, 98, 2, -1, Terminal::Mode::Exact), at(p, 98, 30, 0, Terminal::Mode::Exact));
        n.terminals.append(at(p, 50, 8, 0, Terminal::Mode::Exact));
        n.terminals.append(at(p, -5, 8, 0, Terminal::Mode::Exact));
        p.nets = {n};
        Router router(p);
        QVERIFY(router.prepare());
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {p.units(98), p.units(2)}, {p.units(98), p.units(30)}, p.units(2)}};
        Result r;
        r.nets = {x};
        fillNotches(router.problem(), &r);
        QVERIFY(openNotches(router.problem(), r).isEmpty());
        // (Between the fill's end and the third bar, under the rule: filled.)
        bool closed = false;
        for (const auto& [l, fill] : r.nets[0].fills) closed = closed || (l == 0 && inside(fill, Pt{p.units(-1.5), p.units(5)}));
        QVERIFY2(closed, qPrintable(QStringLiteral("%1 fills").arg(r.nets[0].fills.size())));
    }

    // The test technology with one class, 'signal', of \a width and
    // \a spacing: numbers, or objects by metal.
    static QJsonObject widthsJson(const QJsonValue& width, const QJsonValue& spacing = QJsonValue(), QJsonObject o = techJson())
    {
        QJsonObject c{{"name", "signal"}, {"width", width}};
        if (!spacing.isNull() && !spacing.isUndefined()) c.insert("spacing", spacing);
        o.insert("classes", QJsonArray{c});
        return o;
    }

    void widthsByMetalAreReadOrRefusedByName()
    {
        QString e;
        Technology t = readTechnology(widthsJson(QJsonObject{{"M1", 4}, {"M2", 8}}, QJsonObject{{"M2", 5}}), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(t.widthOn(0, 0), 4.0);
        QCOMPARE(t.widthOn(0, 1), 8.0);
        QCOMPARE(t.classes.at(0).width, 4.0);   // (the narrowest)
        QCOMPARE(t.classSpacingOn(0, 0), 2.0);  // (left out: same_layer)
        QCOMPARE(t.classSpacingOn(0, 1), 5.0);
        QVERIFY(t.classOn(0, 0) && t.classOn(0, 1));
        // Written as read.
        const Technology again = readTechnology(technologyJson(t), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(QJsonDocument(technologyJson(again)).toJson(), QJsonDocument(technologyJson(t)).toJson());
        QCOMPARE(again.widthOn(0, 1), 8.0);
        QCOMPARE(again.classSpacingOn(0, 1), 5.0);
        // A metal left out: landings only, as wide as its narrowest line.
        t = readTechnology(widthsJson(QJsonObject{{"M1", 4}}), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QVERIFY(t.classOn(0, 0) && !t.classOn(0, 1));
        QCOMPARE(t.lineOn(0, 1), 4.0);
        // Refused, by name: a metal the technology has not, in either.
        e.clear();
        readTechnology(widthsJson(QJsonObject{{"M1", 4}, {"M9", 8}}), &e);
        QVERIFY2(e.contains("M9") && e.contains("signal"), qPrintable(e));
        e.clear();
        readTechnology(widthsJson(4, QJsonObject{{"M7", 3}}), &e);
        QVERIFY2(e.contains("M7"), qPrintable(e));
        e.clear();
        readTechnology(widthsJson(QJsonObject{}), &e);
        QVERIFY2(e.contains("names a metal"), qPrintable(e));
        // A width given under the metal's width rule: a mistake, said so.
        QJsonObject o = widthsJson(QJsonObject{{"M1", 4}, {"M2", 8}});
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M2.W.1"}, {"type", "width"}, {"layer", "M2"}, {"min", 10}}});
        e.clear();
        readTechnology(o, &e);
        QVERIFY2(e.contains("M2.W.1") && e.contains("under"), qPrintable(e));
        // One width for all under the rule keeps the class off that metal, as ever.
        o = widthsJson(4);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M2.W.1"}, {"type", "width"}, {"layer", "M2"}, {"min", 10}}});
        e.clear();
        t = readTechnology(o, &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QVERIFY(t.classOn(0, 0) && !t.classOn(0, 1));
        // wide_spacing needs its width, and no other rule takes one.
        o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"min", 5}}});
        e.clear();
        readTechnology(o, &e);
        QVERIFY2(e.contains("M1.WS") && e.contains("'width'"), qPrintable(e));
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.S"}, {"type", "spacing"}, {"layer", "M1"}, {"min", 5}, {"width", 3}}});
        e.clear();
        readTechnology(o, &e);
        QVERIFY2(e.contains("M1.S") && e.contains("no 'width'"), qPrintable(e));
        // Two make a table: the larger where both apply.
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS1"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 10}, {"min", 4}},
                                     QJsonObject{{"name", "M1.WS2"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 20}, {"min", 6}}});
        e.clear();
        t = readTechnology(o, &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(t.wideSpacingOn(0, 9.9), 0.0);
        QCOMPARE(t.wideSpacingOn(0, 10), 4.0);
        QCOMPARE(t.wideSpacingOn(0, 25), 6.0);
        QCOMPARE(t.wideSpacingOn(1, 25), 0.0);
        QCOMPARE(readTechnology(technologyJson(t), &e).wideSpacingOn(0, 25), 6.0);
    }

    void aClassHasAWidthOnEachMetal()
    {
        // From a pad on M1 to one on M2, off both axes: through a via, a
        // 4 µm line on M1 and an 8 µm one on M2, each landing as wide.
        Problem p = problemOf(tech(widthsJson(QJsonObject{{"M1", 4}, {"M2", 8}})));
        pad(p, 0, 0, 0, 10);
        pad(p, 1, 100, 100, 10);
        p.nets = {net("a", at(p, 0, 0, 0), at(p, 100, 100, 1))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(!r.nets[0].vias.isEmpty());
        bool on[2] = {false, false};
        for (const Run& run : r.nets[0].runs) {
            QCOMPARE(run.width, p.units(run.metal == 0 ? 4 : 8));
            on[run.metal] = true;
        }
        QVERIFY(on[0] && on[1]);
        // The landings drawn: an 8 µm square on M2 round the via, 4 µm on M1.
        const QVector<QVector<Poly>> fresh = newMetal(p, r.nets[0], 0);
        const Pt c = r.nets[0].vias[0].at;
        for (const auto& [metal, half] : {std::pair{0, 2.0}, std::pair{1, 4.0}}) {
            const Coord h = p.units(half) - 1;
            for (const Pt& corner : {Pt{c.x - h, c.y - h}, Pt{c.x + h, c.y - h}, Pt{c.x + h, c.y + h}, Pt{c.x - h, c.y + h}})
                QVERIFY(std::any_of(fresh[metal].begin(), fresh[metal].end(), [&](const Poly& q) { return inside(q, corner); }));
        }
    }

    void aViaAtATerminalLandsAsWideAsItsMetalsLine()
    {
        // From an M1 pad straight along to a terminal on a small M2 pad: the
        // via sits on the terminal, nothing runs on M2, and its landing there
        // (a via of 6 µm landings) is the M2 line's width at least.
        const auto problem = [&](double m1, double m2) {
            QJsonObject o = widthsJson(QJsonObject{{"M1", m1}, {"M2", m2}});
            o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 2}, {"spacing", 2}}});
            Problem p = problemOf(tech(o));
            pad(p, 0, 0, 0, 10);
            pad(p, 1, 100, 0, 2);
            p.nets = {net("a", at(p, 0, 0, 0), at(p, 100, 0, 1, Terminal::Mode::Exact))};
            return p;
        };
        const auto spaced = [](const Verification& v) {
            return std::none_of(v.findings.begin(), v.findings.end(), [](const Finding& f) { return f.kind == QLatin1String("metal") || f.kind == QLatin1String("spacing"); });
        };
        // 4 µm on M1, 8 on M2: an 8 µm square there.
        Problem p = problemOf(Technology());
        p = problem(4, 8);
        Verification v;
        Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(std::none_of(r.nets[0].runs.begin(), r.nets[0].runs.end(), [](const Run& run) { return run.metal == 1 && run.a != run.b; }));
        const QVector<QVector<Poly>> fresh = newMetal(p, r.nets[0], 0);
        const Coord h = p.units(4) - 1, cx = p.units(100);
        for (const Pt& corner : {Pt{cx - h, -h}, Pt{cx + h, -h}, Pt{cx + h, h}, Pt{cx - h, h}})
            QVERIFY(std::any_of(fresh[1].begin(), fresh[1].end(), [&](const Poly& q) { return inside(q, corner); }));
        // Metal of no net 5.5 µm off the terminal on M2: the 8 µm landing
        // does not fit, and is not put.
        p = problem(4, 8);
        p.metal.append({rect(p, 105.5, -20, 120, 20), 1});
        routeAndCheck(p, &v);
        QVERIFY2(spaced(v), qPrintable(describe(v)));
        // Nor does another net's 8 µm line pass a µm from it: it keeps 2.
        p = problem(4, 8);
        pad(p, 1, 109, -60, 2);
        pad(p, 1, 109, 60, 2);
        p.nets.append(net("b", at(p, 109, -60, 1), at(p, 109, 60, 1)));
        r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // 8 µm on M1, 4 on M2: the M2 landing is the via's 6, and fits on
        // the terminal.
        p = problem(8, 4);
        p.metal.append({rect(p, 105.5, -20, 120, 20), 1});
        r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(r.nets[0].vias.size(), 1);
        QCOMPARE(r.nets[0].vias[0].at, (Pt{p.units(100), 0}));
    }

    void aMetalLeftOutOfAClassIsOnlyLandedOn()
    {
        // The same way across both axes: on M1 and M2 when both are given,
        // on M1 alone (against its direction) when M2 is left out.
        for (const bool both : {true, false}) {
            Problem p = problemOf(tech(widthsJson(both ? QJsonObject{{"M1", 4}, {"M2", 4}} : QJsonObject{{"M1", 4}})));
            pad(p, 0, 0, 0, 10);
            pad(p, 0, 100, 100, 10);
            p.nets = {net("a", at(p, 0, 0, 0), at(p, 100, 100, 0))};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 1);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            const bool onM2 = std::any_of(r.nets[0].runs.begin(), r.nets[0].runs.end(), [](const Run& run) { return run.metal == 1; });
            QCOMPARE(onM2, both);
        }
    }

    void aNetForcedAcrossMetalsHasEachOnesWidth()
    {
        // Three metals at 4, 16 and 4 µm; a keep-out on M1 and M3 across the
        // way: over it on M2, 16 µm wide.
        QJsonObject o = techJson();
        QJsonArray metals = o.value("metals").toArray();
        metals.append(QJsonObject{{"name", "M3"}, {"layer", "4/0"}, {"direction", "h"}});
        o.insert("metals", metals);
        QJsonArray vias = o.value("vias").toArray();
        vias.append(QJsonObject{{"name", "V2"}, {"layer", "5/0"}, {"between", QJsonArray{"M2", "M3"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 2}});
        o.insert("vias", vias);
        Problem p = problemOf(tech(widthsJson(QJsonObject{{"M1", 4}, {"M2", 16}, {"M3", 4}}, QJsonValue(), o)));
        pad(p, 0, 0, 0, 10);
        pad(p, 0, 200, 0, 10);
        KeepOut k;
        k.name = "wall";
        k.outline = rect(p, 80, -100, 120, 100);
        k.metals = {0, 2};
        p.keepOuts = {k};
        p.nets = {net("a", at(p, 0, 0, 0), at(p, 200, 0, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        bool onM2 = false;
        for (const Run& run : r.nets[0].runs) {
            QCOMPARE(run.width, p.units(run.metal == 1 ? 16 : 4));
            onM2 = onM2 || run.metal == 1;
        }
        QVERIFY(onM2);
    }

    void aSpacingByMetalIsKept()
    {
        // Two nets side by side on M2, their pads 14 µm apart centre to
        // centre: 4 µm lines straight down are 10 µm apart, fine for a
        // spacing of 2 but not of 12 on M2 - one goes round.
        for (const double spacing : {2.0, 12.0}) {
            Problem p = problemOf(tech(widthsJson(4, QJsonObject{{"M2", spacing}})));
            for (const double x : {0.0, 14.0}) {
                pad(p, 1, x, 0, 4);
                pad(p, 1, x, 100, 4);
            }
            p.nets = {net("a", at(p, 0, 0, 1), at(p, 0, 100, 1)), net("b", at(p, 14, 0, 1), at(p, 14, 100, 1))};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 2);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            // (straight: every run in its pads' column, tails and all)
            bool straight = true;
            for (int n = 0; n < 2; ++n)
                for (const Run& run : r.nets[n].runs) straight = straight && run.a.x == p.units(14 * n) && run.b.x == run.a.x;
            QCOMPARE(straight, spacing == 2.0);
        }
        // And the check: the two laid straight with 12 asked on M2.
        Problem p = problemOf(tech(widthsJson(4, QJsonObject{{"M2", 12}})));
        for (const double x : {0.0, 14.0}) {
            pad(p, 1, x, 0, 4);
            pad(p, 1, x, 100, 4);
        }
        p.nets = {net("a", at(p, 0, 0, 1), at(p, 0, 100, 1)), net("b", at(p, 14, 0, 1), at(p, 14, 100, 1))};
        Router router(p);
        QVERIFY(router.prepare());
        Result r;
        for (const double x : {0.0, 14.0}) {
            NetResult n;
            n.status = NetResult::Status::Routed;
            n.runs = {Run{1, {p.units(x), 0}, {p.units(x), p.units(100)}, p.units(4)}};
            r.nets.append(n);
        }
        bool found = false;
        for (const Finding& f : verify(router.problem(), r).findings) found = found || (f.kind == QLatin1String("spacing") && f.required == 12);
        QVERIFY(found);
    }

    void linesAt45HaveTheirMetalsWidth()
    {
        // Both metals at 45°, vias dear: a line 4 µm wide on M1 and 8 µm on
        // M2, each with its own octagon pen, every edge at 0°, 45° or 90°.
        const QJsonObject costs{{"bend", 2}, {"via", 1000}, {"wrong_way", 3}};
        Problem p = problemOf(tech(widthsJson(QJsonObject{{"M1", 4}, {"M2", 8}}, QJsonValue(), diagonalJson({"M1", "M2"}, 2, 2, 1, costs))));
        pad(p, 0, 0, 0, 10);
        pad(p, 0, 80, 60, 10);
        pad(p, 1, 0, 200, 12);
        pad(p, 1, 60, 280, 12);
        p.nets = {net("a", at(p, 0, 0, 0), at(p, 80, 60, 0)), net("b", at(p, 0, 200, 1), at(p, 60, 280, 1))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        int slanted = 0;
        for (const NetResult& x : r.nets)
            for (const Run& run : x.runs) {
                const Coord w = p.units(run.metal == 0 ? 4 : 8);
                QCOMPARE(run.width, w);
                QCOMPARE(run.chamfer, Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2))));
                slanted += run.diagonal();
                for (const Poly& q : run.outlines()) QVERIFY(edgesAt45(q));
            }
        QVERIFY(slanted >= 2);
        // Two at 45° side by side on M2, their pads 14 µm apart along x:
        // straight, 8 µm lines would be 1.9 µm apart, under the spacing - the
        // way is searched with the 8 µm pen, not the narrowest.
        Problem q = problemOf(p.tech);
        for (const double x : {0.0, 14.0}) {
            pad(q, 1, x, 0, 8);
            pad(q, 1, x + 60, 60, 8);
        }
        q.nets = {net("c", at(q, 0, 0, 1), at(q, 60, 60, 1)), net("d", at(q, 14, 0, 1), at(q, 74, 60, 1))};
        const Result two = routeAndCheck(q, &v);
        QCOMPARE(two.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aLineNarrowerThanItsClassOnAMetalIsFound()
    {
        // A class of 8 µm on M2: a 6 µm line there is a width finding, though
        // no rule asks it; at 8 µm none.
        Problem p = problemOf(tech(widthsJson(QJsonObject{{"M1", 4}, {"M2", 8}})));
        pad(p, 1, 0, 0, 10);
        pad(p, 1, 0, 100, 10);
        p.nets = {net("a", at(p, 0, 0, 1), at(p, 0, 100, 1))};
        Router router(p);
        QVERIFY(router.prepare());
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{1, {0, 0}, {0, p.units(100)}, p.units(6)}};
        Result r;
        r.nets = {x};
        const auto widthFound = [&] {
            for (const Finding& f : verify(router.problem(), r).findings)
                if (f.kind == QLatin1String("width") && f.text.contains("narrower than its class signal's 8 µm")) return true;
            return false;
        };
        QVERIFY(widthFound());
        r.nets[0].runs[0].width = p.units(8);
        QVERIFY(!widthFound());
    }

    void wideMetalKeepsItsWideSpacing()
    {
        // Metal of no net 4 µm above a straight way, 3 µm from its 2 µm
        // line; a wide_spacing of 8 µm next to metal 20 µm wide or more.
        // Beside a strip 30 µm wide the line keeps 8 µm, beside one 10 µm
        // wide 2 as ever; and the wide class (6 µm), with the rule from 6
        // µm on, keeps 8 even from the narrow strip.
        for (const auto& [wide, from, cls, keeps] : {std::tuple{30.0, 20.0, 0, 8.0}, {10.0, 20.0, 0, 2.0}, {10.0, 6.0, 1, 8.0}}) {
            QJsonObject o = techJson();
            o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", from}, {"min", 8}}});
            Problem p = problemOf(tech(o));
            pad(p, 0, 0, 0, 8);
            pad(p, 0, 140, 0, 8);
            const double half = cls == 0 ? 1 : 3;
            p.metal.append({rect(p, 50, half + 3, 90, half + 3 + wide), 0});
            p.nets = {net("a", at(p, 0, 0, 0), at(p, 140, 0, 0), cls)};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 1);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            double nearest = 1e9;
            for (const QVector<Poly>& plane : newMetal(p, r.nets[0], 0))
                for (const Poly& q : plane) nearest = std::min(nearest, p.um(polyDistance(q, p.metal.last().outline)));
            QVERIFY2(nearest >= keeps - 1e-6 && nearest < keeps + 4, qPrintable(QString::number(nearest)));
        }
        // And the check finds a line laid too near: the rule named.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 20}, {"min", 8}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 8);
        pad(p, 0, 140, 0, 8);
        p.metal.append({rect(p, 50, 4, 90, 34), 0});
        p.nets = {net("a", at(p, 0, 0, 0), at(p, 140, 0, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {0, 0}, {p.units(140), 0}, p.units(2)}};
        Result r;
        r.nets = {x};
        bool found = false;
        for (const Finding& f : verify(router.problem(), r).findings) found = found || (f.kind == QLatin1String("metal") && f.rule == QLatin1String("M1.WS"));
        QVERIFY(found);
    }

    void wideSpacingIsFromTheWidePart()
    {
        // Net a's 2 µm line with a square 8 µm across on it at x = 100 (the
        // rule from 6 µm on asks 8): b's line 3 µm from the line, 30 µm from
        // the square, is clear - the narrow line is no wider for the square
        // on it. Run on past the square, 4 µm from it, b is too near; 8 µm
        // from it (13 µm up), it is clear.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 6}, {"min", 8}}});
        for (const auto& [to, y] : {std::pair{60.0, 9.0}, {140.0, 9.0}, {140.0, 13.0}}) {
            Problem p = problemOf(tech(o));
            for (const double x : {0.0, 140.0}) pad(p, 0, x, 0, 2);
            pad(p, 0, 0, y, 2);
            pad(p, 0, to, y, 2);
            p.nets = {net("a", at(p, 0, 0, 0), at(p, 140, 0, 0)), net("b", at(p, 0, y, 0), at(p, to, y, 0))};
            Router router(p);
            QVERIFY(router.prepare());
            Result r;
            NetResult a, b;
            a.status = b.status = NetResult::Status::Routed;
            a.runs = {Run{0, {0, 0}, {p.units(140), 0}, p.units(2)}, Run{0, {p.units(98), 0}, {p.units(102), 0}, p.units(8)}};
            b.runs = {Run{0, {0, p.units(y)}, {p.units(to), p.units(y)}, p.units(2)}};
            r.nets = {a, b};
            const Verification v = verify(router.problem(), r);
            if (to < 100 || y > 10) {
                QVERIFY2(v.clean(), qPrintable(describe(v)));
                continue;
            }
            QCOMPARE(v.findings.size(), 1);
            QCOMPARE(v.findings[0].kind, QStringLiteral("spacing"));
            QCOMPARE(v.findings[0].rule, QStringLiteral("M1.WS"));
            QCOMPARE(v.findings[0].measured, 4.0);
            QCOMPARE(v.findings[0].required, 8.0);
        }
        // So with metal there before: an L of no net, a square 8 µm across
        // and an arm 2 µm wide from it. A line 3 µm from the arm, 21 from the
        // square, is clear; a few µm from the square it is not.
        for (const double from : {30.0, 12.0}) {
            Problem p = problemOf(tech(o));
            Poly el;
            for (const auto& [x, y] : {std::pair{0.0, 0.0}, {100.0, 0.0}, {100.0, 2.0}, {8.0, 2.0}, {8.0, 8.0}, {0.0, 8.0}}) el.push_back({p.units(x), p.units(y)});
            p.metal.append({el, 0});
            pad(p, 0, from, 6, 2);
            pad(p, 0, 100, 6, 2);
            p.nets = {net("c", at(p, from, 6, 0), at(p, 100, 6, 0))};
            Router router(p);
            QVERIFY(router.prepare());
            Result r;
            NetResult c;
            c.status = NetResult::Status::Routed;
            c.runs = {Run{0, {p.units(from), p.units(6)}, {p.units(100), p.units(6)}, p.units(2)}};
            r.nets = {c};
            const Verification v = verify(router.problem(), r);
            bool near = false;
            for (const Finding& f : v.findings) near = near || f.rule == QLatin1String("M1.WS");
            QCOMPARE(near, from < 20);
            for (const Finding& f : v.findings) QVERIFY2(f.rule == QLatin1String("M1.WS") && f.measured < 8, qPrintable(f.text));
        }
    }

    void fillsMakeNoWideMetalTooNearOthers()
    {
        // Net a, a comb of three 1 µm lines 3 µm apart, under the 6 µm notch:
        // each slot filled alone leaves its two lines 5 µm wide, both filled
        // they are 9 - wide by the rule from 6 µm on, which asks 8. Net b's
        // line 3 µm above or below, its pads well past the comb's ends, or
        // metal of no net there: the fills do not make the comb wide that
        // near it (whichever slot is tried last, the one nearer or the one
        // farther). Far above, both are filled. And with slots 5 µm wide
        // under a rule from 8 µm on that asks 6: the slot farther off is 10
        // µm from metal 3 µm from the comb, past the 6 asked plus a unit, but
        // filled it makes the comb wide up to the metal.
        for (const auto& [gap, from, asks] : {std::tuple{3.0, 6.0, 8.0}, {5.0, 8.0, 6.0}}) {
            const double top = 2 * (gap + 1);
            QJsonObject o = techJson(1, 1, 0.5);
            o.insert("spacing", QJsonObject{{"same_layer", 1}, {"to_metal", 1}, {"to_terminal", 1}, {"notch", 6}});
            o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", from}, {"min", asks}}});
            for (const auto& [above, line] : {std::pair{top + 4, true}, {-4.0, true}, {top + 4, false}, {-4.0, false}, {top + 26, true}}) {
                Problem p = problemOf(tech(o));
                pad(p, 0, 0, 0, 1);
                pad(p, 0, 100, top, 1);
                p.nets = {net("a", at(p, 0, 0, 0), at(p, 100, top, 0))};
                if (line) {
                    pad(p, 0, -40, above, 1);
                    pad(p, 0, 140, above, 1);
                    p.nets.append(net("b", at(p, -40, above, 0), at(p, 140, above, 0)));
                } else
                    p.metal.append({rect(p, -40, above - 0.5, 140, above + 0.5), 0});
                Router router(p);
                QVERIFY(router.prepare());
                Result r;
                NetResult a, b;
                a.status = b.status = NetResult::Status::Routed;
                for (const double y : {0.0, gap + 1, top}) a.runs.append(Run{0, {0, p.units(y)}, {p.units(100), p.units(y)}, p.units(1)});
                a.runs.append(Run{0, {0, 0}, {0, p.units(top)}, p.units(1)});
                b.runs = {Run{0, {p.units(-40), p.units(above)}, {p.units(140), p.units(above)}, p.units(1)}};
                r.nets = {a};
                if (line) r.nets.append(b);
                fillNotches(router.problem(), &r);
                int filled = 0;
                for (const auto& [l, q] : r.nets[0].fills)
                    if (boundsOf(q).x1 - boundsOf(q).x0 > p.units(50)) ++filled;
                const Verification v = verify(router.problem(), r);
                for (const Finding& f : v.findings) QVERIFY2(f.rule != QLatin1String("M1.WS"), qPrintable(f.text));
                if (above > top + 20) {
                    QCOMPARE(filled, 2);
                    QVERIFY2(v.clean(), qPrintable(describe(v)));
                } else
                    QVERIFY(filled < 2);
            }
        }
    }

    void aWideLineKeepsOtherNetsAtItsWideSpacing()
    {
        // Net w of the wide class (6 µm) from x = 20 to 120, net s's 2 µm
        // line from x = 0 to 140, their pads 10 µm apart: straight, s would
        // pass 6 µm from w's line. With the rule from 6 µm on asking 8, s
        // keeps 8 from it; without, it may go straight.
        for (const bool rule : {true, false}) {
            QJsonObject o = techJson();
            if (rule) o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 6}, {"min", 8}}});
            Problem p = problemOf(tech(o));
            p.tech.metals.resize(1);
            p.tech.vias.clear();
            for (const double x : {20.0, 120.0}) pad(p, 0, x, 0, 4);
            for (const double x : {0.0, 140.0}) pad(p, 0, x, 10, 4);
            p.nets = {net("w", at(p, 20, 0, 0), at(p, 120, 0, 0), 1), net("s", at(p, 0, 10, 0), at(p, 140, 10, 0))};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 2);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            double nearest = 1e9;
            const QVector<QVector<Poly>> w = newMetal(p, r.nets[0], 0), s = newMetal(p, r.nets[1], 1);
            for (const Poly& a : w[0])
                for (const Poly& b : s[0]) nearest = std::min(nearest, p.um(polyDistance(a, b)));
            if (rule) QVERIFY2(nearest >= 8 - 1e-6, qPrintable(QString::number(nearest)));
            else QVERIFY2(nearest < 8, qPrintable(QString::number(nearest)));
        }
    }

    void metalIsWideAsItIsJoined()
    {
        // The rule from 8 µm on asks 6. Metal of no net, two shapes: a square
        // 28 µm across and a tab 5.6 µm wide on its side - narrow alone,
        // wide joined, an 8 µm square across the join. Net a's way passes
        // the tab: straight, 5.4 µm from it; it keeps 6.
        QJsonObject o = techJson(2, 2, 0.5);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 8}, {"min", 6}}});
        {
            Problem p = problemOf(tech(o));
            p.tech.metals.resize(1);
            p.tech.vias.clear();
            p.metal.append({rect(p, 0, 0, 28, 28), 0});
            p.metal.append({rect(p, 28, 5, 33.6, 23), 0});
            pad(p, 0, 40, -30, 2);
            pad(p, 0, 40, 60, 2);
            p.nets = {net("a", at(p, 40, -30, 0), at(p, 40, 60, 0))};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 1);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            double nearest = 1e9;
            const QVector<QVector<Poly>> fresh = newMetal(p, r.nets[0], 0);
            for (const Poly& q : fresh[0]) nearest = std::min(nearest, p.um(polyDistance(q, p.metal[1].outline)));
            QVERIFY2(nearest >= 6 - 1e-6, qPrintable(QString::number(nearest)));
            // Laid straight, the check finds it, by the rule.
            Router router(p);
            QVERIFY(router.prepare());
            Result straight;
            NetResult a;
            a.status = NetResult::Status::Routed;
            a.runs = {Run{0, {p.units(40), p.units(-30)}, {p.units(40), p.units(60)}, p.units(2)}};
            straight.nets = {a};
            bool found = false;
            for (const Finding& f : verify(router.problem(), straight).findings) found = found || (f.rule == QLatin1String("M1.WS") && std::abs(f.measured - 5.4) < 1e-6);
            QVERIFY(found);
        }
        // A net's line over its own pad's edge by half a µm, the pad 21 µm
        // high, two shapes (the line on the upper, 6 µm high, alone no wider
        // with the line than 6.5): joined, the pad is wide up to the line's
        // edge. Net b's line 6 µm over the pad keeps 6 from that edge too.
        Problem p = problemOf(tech(o));
        p.tech.metals.resize(1);
        p.tech.vias.clear();
        p.metal.append({rect(p, 0, 0, 20, 15), 0});
        p.metal.append({rect(p, 0, 15, 20, 21), 0});
        pad(p, 0, 60, 20.5, 2);
        pad(p, 0, -20, 28, 2);
        pad(p, 0, 80, 28, 2);
        p.nets = {net("a", at(p, 10, 20.5, 0), at(p, 60, 20.5, 0)), net("b", at(p, -20, 28, 0), at(p, 80, 28, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // Laid straight, the check finds it, by the rule.
        Router router(p);
        QVERIFY(router.prepare());
        Result straight;
        NetResult a, b;
        a.status = b.status = NetResult::Status::Routed;
        a.runs = {Run{0, {p.units(10), p.units(20.5)}, {p.units(60), p.units(20.5)}, p.units(2)}};
        b.runs = {Run{0, {p.units(-20), p.units(28)}, {p.units(80), p.units(28)}, p.units(2)}};
        straight.nets = {a, b};
        bool found = false;
        for (const Finding& f : verify(router.problem(), straight).findings) found = found || (f.rule == QLatin1String("M1.WS") && std::abs(f.measured - 5.5) < 1e-6);
        QVERIFY(found);
    }

    void aLineMakesItsPadsArmWide()
    {
        // The rule from 8 µm on asks 6. Net a's pad: a square 28 µm across
        // and an arm on its side, narrow alone; a's line along the arm's top
        // makes it wide joined: an arm 5 µm high and a 6 µm line over it by
        // 1 µm, 10 µm high; and an arm 7 µm high and a 2 µm line on its edge,
        // 9 µm high, the arm's far edge 3 µm past half the rule's width.
        QJsonObject o = techJson(2, 2, 0.5);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 8}, {"min", 6}}});
        struct Arm {
            double y0, y, width;
            int widthClass;
        };
        for (const Arm arm : {Arm{10, 17, 6, 1}, Arm{8, 16, 2, 0}}) {
            const auto board = [&]() {
                Problem p = problemOf(tech(o));
                p.tech.metals.resize(1);
                p.tech.vias.clear();
                p.metal.append({rect(p, 0, 0, 28, 28), 0});
                p.metal.append({rect(p, 28, arm.y0, 60, 15), 0});
                pad(p, 0, 100, arm.y, arm.width);
                p.nets = {net("a", at(p, 20, arm.y, 0), at(p, 100, arm.y, 0), arm.widthClass)};
                return p;
            };
            // The check: b's line 3 µm under the arm is too near it, with a's
            // line there; without, it is clear.
            const double under = arm.y0 - 4;
            for (const bool line : {true, false}) {
                Problem p = board();
                pad(p, 0, 40, under, 2);
                pad(p, 0, 58, under, 2);
                p.nets.append(net("b", at(p, 40, under, 0), at(p, 58, under, 0)));
                Router router(p);
                QVERIFY(router.prepare());
                Result r;
                NetResult a, b;
                a.status = b.status = NetResult::Status::Routed;
                if (line) a.runs = {Run{0, {p.units(20), p.units(arm.y)}, {p.units(100), p.units(arm.y)}, p.units(arm.width)}};
                b.runs = {Run{0, {p.units(40), p.units(under)}, {p.units(58), p.units(under)}, p.units(2)}};
                r.nets = {a, b};
                bool found = false;
                for (const Finding& f : verify(router.problem(), r).findings) found = found || (f.net == QLatin1String("b") && f.rule == QLatin1String("M1.WS") && f.measured == 3.0);
                QCOMPARE(found, line);
            }
            // The router: b from below the square's corner to the arm's end,
            // a keep-out under the arm. Up then along, 3 µm under the arm, is
            // the way of one bend; b goes lower, 6 µm under it.
            Problem p = board();
            pad(p, 0, 36, -20, 2);
            pad(p, 0, 70, under, 2);
            p.nets.append(net("b", at(p, 36, -20, 0), at(p, 70, under, 0)));
            KeepOut k;
            k.name = "below";
            k.outline = rect(p, 38, -30, 80, -2);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 2);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            double nearest = 1e9;
            const QVector<QVector<Poly>> fresh = newMetal(p, r.nets[1], 1);
            for (const Poly& q : fresh[0]) nearest = std::min(nearest, p.um(polyDistance(q, p.metal[1].outline)));
            QVERIFY2(nearest >= 6 - 1e-6, qPrintable(QString::number(nearest)));
        }
    }

    void aLineMakesItsPadsArmWideByTheWiderRule()
    {
        // Two rules on M1: from 8 µm on it asks 6, from 16 µm on 10. Net a's
        // pad a square and an arm 12 µm high, wide alone by the first only;
        // a's 6 µm line along the arm's top, over it by 1 µm, makes it 17 µm
        // high: wide by the second. Net b's way of one bend, under the arm to
        // a pad past its end, is 7 µm from it, as near as the first lets it;
        // b goes lower, the second's 10 µm from it.
        QJsonObject o = techJson(2, 2, 0.5);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS1"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 8}, {"min", 6}},
                                     QJsonObject{{"name", "M1.WS2"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 16}, {"min", 10}}});
        Problem p = problemOf(tech(o));
        p.tech.metals.resize(1);
        p.tech.vias.clear();
        p.metal.append({rect(p, 0, 0, 28, 28), 0});
        p.metal.append({rect(p, 28, 10, 60, 22), 0});
        pad(p, 0, 100, 24, 6);
        p.nets = {net("a", at(p, 20, 24, 0), at(p, 100, 24, 0), 1)};
        pad(p, 0, 40, -30, 2);
        pad(p, 0, 75, 2, 2);
        p.nets.append(net("b", at(p, 40, -30, 0), at(p, 75, 2, 0)));
        KeepOut k;
        k.name = "below";
        k.outline = rect(p, 42, -40, 80, -8);
        k.letThrough = KeepOut::LetThrough::None;
        p.keepOuts.append(k);
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        double nearest = 1e9;
        const QVector<QVector<Poly>> fresh = newMetal(p, r.nets[1], 1);
        for (const Poly& q : fresh[0]) nearest = std::min(nearest, p.um(polyDistance(q, p.metal[1].outline)));
        QVERIFY2(nearest >= 10 - 1e-6, qPrintable(QString::number(nearest)));
    }

    void anArmIsWideWithALineOnTheShapeOverIt()
    {
        // The rule from 8 µm on asks 6. Net a's pad two shapes: a square with
        // a flange 1.5 µm high along its side, and under the flange an arm
        // 5 µm high. a's 6 µm line on the flange, clear of the arm, makes the
        // three 12 µm high: the arm is wide, and b's line 3 µm under it too
        // near. Without the line, it is clear.
        QJsonObject o = techJson(2, 2, 0.5);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 8}, {"min", 6}}});
        for (const bool line : {true, false}) {
            Problem p = problemOf(tech(o));
            p.tech.metals.resize(1);
            p.tech.vias.clear();
            Poly flanged{{0, 0}, {p.units(30), 0}, {p.units(30), p.units(15)}, {p.units(60), p.units(15)}, {p.units(60), p.units(16.5)}, {p.units(30), p.units(16.5)},
                         {p.units(30), p.units(28)}, {0, p.units(28)}};
            orient(&flanged);
            p.metal.append({flanged, 0});
            p.metal.append({rect(p, 30, 10, 60, 15), 0});
            pad(p, 0, 100, 19.5, 6);
            p.nets = {net("a", at(p, 20, 19.5, 0), at(p, 100, 19.5, 0), 1)};
            pad(p, 0, 40, 6, 2);
            pad(p, 0, 58, 6, 2);
            p.nets.append(net("b", at(p, 40, 6, 0), at(p, 58, 6, 0)));
            Router router(p);
            QVERIFY(router.prepare());
            Result r;
            NetResult a, b;
            a.status = b.status = NetResult::Status::Routed;
            if (line) a.runs = {Run{0, {p.units(20), p.units(19.5)}, {p.units(100), p.units(19.5)}, p.units(6)}};
            b.runs = {Run{0, {p.units(40), p.units(6)}, {p.units(58), p.units(6)}, p.units(2)}};
            r.nets = {a, b};
            bool found = false;
            for (const Finding& f : verify(router.problem(), r).findings) found = found || (f.net == QLatin1String("b") && f.rule == QLatin1String("M1.WS") && f.measured == 3.0);
            QCOMPARE(found, line);
        }
    }

    void aNarrowArmOfWideMetalIsNotWide()
    {
        // The rule from 8 µm on asks 6. Metal of no net: a square 28 µm
        // across and an arm 2 µm wide joined to its side, 72 µm long - wide
        // only within a unit of the square. A line 3 µm over the arm, 31
        // from the square, goes straight.
        QJsonObject o = techJson(2, 2, 0.5);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 8}, {"min", 6}}});
        Problem p = problemOf(tech(o));
        p.tech.metals.resize(1);
        p.tech.vias.clear();
        p.metal.append({rect(p, 0, 0, 28, 28), 0});
        p.metal.append({rect(p, 28, 10, 100, 12), 0});
        pad(p, 0, 60, 16, 2);
        pad(p, 0, 100, 16, 2);
        p.nets = {net("c", at(p, 60, 16, 0), at(p, 100, 16, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        double nearest = 1e9;
        const QVector<QVector<Poly>> fresh = newMetal(p, r.nets[0], 0);
        for (const Poly& q : fresh[0]) nearest = std::min(nearest, p.um(polyDistance(q, p.metal[1].outline)));
        QVERIFY2(std::abs(nearest - 3) < 1e-6, qPrintable(QString::number(nearest)));
    }

    void aFillKeepsFromMetalWideJoined()
    {
        // A comb of two 1 µm lines 3 µm apart, under the 6 µm notch, its slot
        // open 2.5 µm from a tab 5.6 µm wide - with the square it is joined
        // to, wide by the rule from 6 µm on, which asks 8. The fill would be
        // too near it, and is not laid. The tab alone, it is; and as net b's
        // pad, b's 4 µm line along its far side, wide again, it is not.
        QJsonObject o = techJson(1, 1, 0.5);
        o.insert("spacing", QJsonObject{{"same_layer", 1}, {"to_metal", 1}, {"to_terminal", 1}, {"notch", 6}});
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 6}, {"min", 8}}});
        for (const int joined : {1, 0, 2}) {
            Problem p = problemOf(tech(o));
            p.metal.append({rect(p, 103, -10, 108.6, 14), 0});
            if (joined == 1) p.metal.append({rect(p, 108.6, -10, 140, 14), 0});
            pad(p, 0, 0, 0, 1);
            pad(p, 0, 50, 4, 1);
            p.nets = {net("a", at(p, 0, 0, 0), at(p, 50, 4, 0))};
            if (joined == 2) {
                pad(p, 0, 110, 40, 1);
                p.nets.append(net("b", at(p, 106, 0, 0), at(p, 110, 40, 0)));
            }
            Router router(p);
            QVERIFY(router.prepare());
            Result r;
            NetResult a;
            a.status = NetResult::Status::Routed;
            for (const double y : {0.0, 4.0}) a.runs.append(Run{0, {0, p.units(y)}, {p.units(100), p.units(y)}, p.units(1)});
            a.runs.append(Run{0, {0, 0}, {0, p.units(4)}, p.units(1)});
            r.nets = {a};
            if (joined == 2) {
                NetResult b;
                b.status = NetResult::Status::Routed;
                b.runs = {Run{0, {p.units(110), p.units(-10)}, {p.units(110), p.units(40)}, p.units(4)}};
                r.nets.append(b);
            }
            fillNotches(router.problem(), &r);
            int filled = 0;
            for (const auto& [l, q] : r.nets[0].fills)
                if (boundsOf(q).x1 - boundsOf(q).x0 > p.units(50)) ++filled;
            QCOMPARE(filled, joined ? 0 : 1);
        }
    }

    void anLPadKeepsOthersFromItsMetalNotItsCorner()
    {
        // Net a's pad an L of legs 10 µm wide and 60 long, wide by the rule
        // from 8 µm on (asking 6), a's line leaving it; net b's line in the
        // L's inner corner, 9 µm from one leg and 19 from the other: clear of
        // the pad's metal, though within its bounds.
        QJsonObject o = techJson(2, 2, 0.5);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.WS"}, {"type", "wide_spacing"}, {"layer", "M1"}, {"width", 8}, {"min", 6}}});
        Problem p = problemOf(tech(o));
        p.tech.metals.resize(1);
        p.tech.vias.clear();
        p.metal.append({rect(p, 0, 0, 10, 60), 0});
        p.metal.append({rect(p, 10, 0, 60, 10), 0});
        pad(p, 0, 5, -30, 2);
        pad(p, 0, 20, 30, 2);
        pad(p, 0, 50, 30, 2);
        p.nets = {net("a", at(p, 5, 5, 0), at(p, 5, -30, 0)), net("b", at(p, 20, 30, 0), at(p, 50, 30, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aSlotsRoomStopsAtTheMetalItTurnsTo()
    {
        // An octagonal pad, 24.6 µm across, and a 4.1 µm line leaving it down,
        // then at 45° and straight on along x, the notch 12.3 µm. The straight
        // part's top and the pad's lower right side are a slot, 11.85 µm
        // apart; its room, carried along the straight part's top past its
        // end, reached through the 45° part, and the fill left a triangle of
        // 1.08 µm on its far side, under the line's width. Only the slot's
        // side is filled. Every way round; and with metal of no net 4.03 µm
        // from where the triangle was, under the spacing, which the room so
        // cut keeps clear of.
        QJsonObject o = diagonalJson({"M1"}, 4.1, 4.1, 0.5);
        o.insert("spacing", QJsonObject{{"same_layer", 4.1}, {"to_metal", 4.1}, {"to_terminal", 4.1}, {"notch", 12.3}});
        for (int turned = 0; turned < 16; ++turned) {
            Problem p = problemOf(tech(o));
            p.tech.vias.clear();
            p.tech.metals.resize(1);
            const auto pt = [&](double x, double y) {
                if (turned & 1) x = -x;
                if (turned & 2) y = -y;
                if (turned & 4) std::swap(x, y);
                return Pt{p.units(x), p.units(y)};
            };
            Poly octagon;
            for (const auto& [x, y] : {std::pair{-8.61, -12.3}, {8.61, -12.3}, {12.3, -8.61}, {12.3, 8.61}, {8.61, 12.3}, {-8.61, 12.3}, {-12.3, 8.61}, {-12.3, -8.61}})
                octagon.push_back(pt(x, y));
            orient(&octagon);
            p.metal.append({octagon, 0});
            if (turned & 8) {
                Poly other{pt(3.11, -25.95), pt(5.11, -25.95), pt(5.11, -23.95), pt(3.11, -23.95)};
                orient(&other);
                p.metal.append({other, 0});
            }
            Terminal a = at(p, 0, 0), b = at(p, 0, 0);
            a.at = pt(0, 0);
            b.at = pt(173.64, -24);
            pad(p, 0, p.um(double(b.at.x)), p.um(double(b.at.y)), 4.1);
            p.nets = {net("n", a, b)};
            const Coord w = p.units(4.1), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(0, 0), pt(0, -12), w}, Run{0, pt(0, -12), pt(2.64, -12), w}, Run{0, pt(2.64, -12), pt(14.64, -24), w, pen},
                      Run{0, pt(14.64, -24), pt(173.64, -24), w}};
            Result r;
            r.nets = {x};
            fillNotches(p, &r);
            const QByteArray which = "turned " + QByteArray::number(turned);
            QVERIFY2(!r.nets[0].fills.isEmpty(), which.constData());
            for (const auto& [metal, q] : r.nets[0].fills)
                for (Pt v : q) {
                    // (back as it was: the 45° part's side to the slot is x + y = -9.36 + 2.9)
                    if (turned & 4) std::swap(v.x, v.y);
                    if (turned & 2) v.y = -v.y;
                    if (turned & 1) v.x = -v.x;
                    QVERIFY2(p.um(double(v.x + v.y)) > -9.36 + 2.9 - 0.01, qPrintable(which + " " + QByteArray::number(p.um(double(v.x))) + ", " + QByteArray::number(p.um(double(v.y)))));
                }
            const Verification v = verify(p, r);
            QVERIFY2(v.clean(), qPrintable(which + " " + describe(v)));
        }
    }

    void aFillKeepsTheCornerAFillBeforeCutOff()
    {
        // A pad a triangle at an odd angle, a 20 µm line beside it and one
        // over it, the notch 12 µm. The first fill is between the pad's side
        // and the line's; the next room, under it, reaches past it to the
        // line over the pad, and the part of it there - off the slot, cut off
        // by the first fill - stays: with the rest of the room the metal is
        // as wide as the line there, without it a neck of 17.6 µm.
        QJsonObject o = techJson(20, 8, 0.5);
        o.insert("spacing", QJsonObject{{"same_layer", 8}, {"to_metal", 8}, {"to_terminal", 8}, {"notch", 12}});
        Problem p = problemOf(tech(o));
        p.tech.vias.clear();
        p.tech.metals.resize(1);
        Poly triangle{{p.units(-4.243), p.units(149.816)}, {p.units(38.184), p.units(192.243)}, {p.units(-25.456), p.units(213.456)}};
        orient(&triangle);
        p.metal.append({triangle, 0});
        pad(p, 0, 60, 452, 20);
        p.nets = {net("n", at(p, 2.8, 185, 0), at(p, 60, 452, 0))};
        const Coord w = p.units(20);
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {0, p.units(188)}, {0, p.units(194)}, w}, Run{0, {p.units(60), p.units(194)}, {p.units(60), p.units(452)}, w}};
        Result r;
        r.nets = {x};
        fillNotches(p, &r);
        const Pt corner{p.units(44), p.units(203)};
        QVERIFY(std::any_of(r.nets[0].fills.begin(), r.nets[0].fills.end(), [&](const auto& f) { return inside(f.second, corner); }));
        const Pt under{p.units(44), p.units(185)};
        QVERIFY(std::any_of(r.nets[0].fills.begin(), r.nets[0].fills.end(), [&](const auto& f) { return inside(f.second, under); }));
    }

    void aRoomCutAlongA45EdgeLeavesNoStep()
    {
        // A 4.983 µm line from an octagonal pad, down at 45° and back, past
        // two more pads; the notch 14.24 µm. The first slot's room reaches
        // past a 45° part of the line into open field, a sliver cut off it;
        // cut along that 45° edge it rounded a unit outside it, and the next
        // fill, along it, left a step of a unit in the metal - a notch of no
        // width. No step under 10 units is new where the fills join.
        QJsonObject o = diagonalJson({"M1"}, 10, 10, 0.5);
        o.insert("classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", 4.983}}});
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 14.24}});
        Problem p = problemOf(tech(o));
        p.unit = 0.001;
        for (const std::vector<Coord>& c : {std::vector<Coord>{-3324, -5585, 1808, -5585, 5083, -2310, 5083, 2822, 1808, 6097, -3324, 6097, -6599, 2822, -6599, -2310},
                                            std::vector<Coord>{6500, -38983, 8894, -38983, 11938, -35939, 11938, -33545, 8894, -30501, 6500, -30501, 3456, -33545, 3456, -35939},
                                            std::vector<Coord>{-5126, -7236, -1486, -7236, 568, -5182, 568, -1542, -1486, 512, -5126, 512, -7180, -1542, -7180, -5182}}) {
            Poly q;
            for (std::size_t i = 0; i < c.size(); i += 2) q.push_back({c[i], c[i + 1]});
            orient(&q);
            p.metal.append({q, 0});
        }
        Net n;
        n.name = QStringLiteral("n");
        for (const Pt& at : {Pt{-758, 256}, Pt{7697, -34742}, Pt{-3306, -3362}, Pt{7207, -35387}}) {
            Terminal t;
            t.at = at;
            t.mode = Terminal::Mode::Exact;
            n.terminals.append(t);
        }
        p.nets = {n};
        p.orient();
        NetResult x;
        x.status = NetResult::Status::Routed;
        const std::vector<Pt> path{{0, 0}, {0, -4692}, {18542, -23234}, {-1979, -43755}, {-8344, -37390}, {-6341, -35387}, {7207, -35387}};
        for (std::size_t i = 0; i + 1 < path.size(); ++i) {
            Run r{0, path[i], path[i + 1], 4983, 1459};
            r.capA = i == 0, r.capB = i + 2 == path.size();
            x.runs.append(r);
        }
        Result r;
        r.nets = {x};
        std::vector<Poly> before;
        for (const Shape& s : p.metal) before.push_back(s.outline);
        for (const Run& run : x.runs)
            for (const Poly& q : run.outlines()) before.push_back(q);
        const auto steps = [](const std::vector<Poly>& metal) {
            std::set<std::array<Coord, 4>> out;
            for (const Poly& q : shrunkUnion(metal, 0))
                for (std::size_t i = 0; i < q.size(); ++i) {
                    const Pt &a = q[i], &b = q[(i + 1) % q.size()];
                    if (std::max(std::abs(a.x - b.x), std::abs(a.y - b.y)) < 10) out.insert({std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)});
                }
            return out;
        };
        const auto had = steps(before);
        fillNotches(p, &r);
        QVERIFY(!r.nets[0].fills.isEmpty());
        std::vector<Poly> after = before;
        for (const auto& [l, q] : r.nets[0].fills) after.push_back(q);
        for (const auto& s : steps(after)) QVERIFY2(had.count(s), qPrintable(QStringLiteral("a step at (%1, %2)-(%3, %4)").arg(s[0]).arg(s[1]).arg(s[2]).arg(s[3])));
    }

    void aWedgesFillIsItsTip()
    {
        // A line 10 µm wide leaving a pad's top at 45°, then straight on: the
        // wedge under it, against the pad, is a slot until it is as wide as
        // the rule: a triangle with legs of 10 µm (an outside check found
        // mouths of 6.7 µm where less was filled, and here nothing). The
        // closing's rounding, a nanometre thick along the whole 45° edge,
        // was one polygon with it, and its box - 65 µm by 65, past the pad's
        // corner - was filled. Every way round the pad.
        QJsonObject o = diagonalJson({"M1"}, 10, 10, 2.5);
        for (int turned = 0; turned < 8; ++turned) {
            Problem p = problemOf(tech(o));
            QCOMPARE(p.tech.notchOn(0), 10.0);   // (the spacing's)
            const auto pt = [&](double x, double y) {
                if (turned & 1) x = -x;
                if (turned & 2) y = -y;
                if (turned & 4) std::swap(x, y);
                return Pt{p.units(x), p.units(y)};
            };
            const auto um = [&](double x, double y, int net = -1) {
                const Pt q = pt(x, y);
                Terminal t = at(p, 0, 0);
                t.at = q;
                if (net < 0) pad(p, 0, p.um(double(q.x)), p.um(double(q.y)), 80);
                return t;
            };
            p.nets = {net("n", um(0, 0), um(300, 110, 0))};
            const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(0, 0), pt(0, 32.5), w}, Run{0, pt(0, 32.5), pt(77.5, 110), w, pen}, Run{0, pt(77.5, 110), pt(300, 110), w}};
            Result r;
            r.nets = {x};
            QCOMPARE(openNotches(p, r).size(), 1);
            fillNotches(p, &r);
            const QByteArray which = "turned " + QByteArray::number(turned);
            QVERIFY2(openNotches(p, r).isEmpty(), which.constData());
            QVERIFY2(!r.nets[0].fills.isEmpty(), which.constData());
            double area = 0;
            for (const auto& [metal, q] : r.nets[0].fills) {
                QVERIFY2(edgesAt45(q), which.constData());
                area += std::abs(area2(q)) / 2 * p.unit * p.unit;
                for (std::size_t i = 0; i < q.size(); ++i) {
                    const Pt &u = q[i], &v = q[(i + 1) % q.size()];
                    QVERIFY2(std::max(std::abs(u.x - v.x), std::abs(u.y - v.y)) >= 10, which.constData());   // (no edge of a nanometre)
                    QVERIFY2(std::abs(p.um(double(u.x))) <= 50.01 && std::abs(p.um(double(u.y))) <= 50.01, which.constData());
                }
                // (10 µm along from the tip, against the pad and the line)
                QVERIFY2(inside(q, pt(14.572 + 9.9, 40.05)) && inside(q, pt(14.572 + 9.9, 49.8)), which.constData());
            }
            QVERIFY2(area > 49 && area < 51, qPrintable(QStringLiteral("turned %1: %2 µm²").arg(turned).arg(area)));   // (2113 before)
        }
    }

    void aSlotPastAShortWallIsFilledToTheRule()
    {
        // As above, the line straight up for 5 µm past the pad before it
        // turns: its 45° edge and the pad's top do not meet in a corner, a
        // short wall is between them. Filled until the two are 10 µm apart
        // (6.7 was left where the corner was asked for), square to the pad.
        // On the other side the line turns away from the pad: no slot, and
        // no fill. Every way round the pad.
        for (int turned = 0; turned < 8; ++turned) {
            const QByteArray which = "turned " + QByteArray::number(turned);
            Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 2.5)));
            const auto pt = [&](double x, double y) {
                if (turned & 1) x = -x;
                if (turned & 2) y = -y;
                if (turned & 4) std::swap(x, y);
                return Pt{p.units(x), p.units(y)};
            };
            pad(p, 0, 0, 0, 80);
            Terminal far = at(p, 0, 0);
            far.at = pt(300, 110);
            p.nets = {net("n", at(p, 0, 0), far)};
            const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(0, 0), pt(0, 47), w}, Run{0, pt(0, 47), pt(63, 110), w, pen}, Run{0, pt(63, 110), pt(300, 110), w}};
            Result r;
            r.nets = {x};
            // The check says how far apart they are, not how large the slot is.
            const double wall = 47 - 5 * (std::numbers::sqrt2 - 1) - 40;
            const auto notches = [&] {
                QVector<Finding> out;
                for (const Finding& f : verify(p, r).findings)
                    if (f.kind == QLatin1String("notch")) out << f;
                return out;
            };
            QCOMPARE(notches().size(), 1);
            QVERIFY2(std::abs(notches().first().measured - wall) < 0.15, qPrintable(QStringLiteral("%1 of %2").arg(notches().first().measured).arg(wall)));
            fillNotches(p, &r);
            QVERIFY2(notches().isEmpty(), which.constData());
            double area = 0;
            for (const auto& [metal, q] : r.nets[0].fills) {
                QVERIFY2(edgesAt45(q), which.constData());
                area += std::abs(area2(q)) / 2 * p.unit * p.unit;
            }
            const double wide = 10 - wall;   // (from the wall to where the line is 10 µm over the pad)
            QVERIFY2(std::abs(area - wide * (wall + 10) / 2) < 1, qPrintable(QStringLiteral("turned %1: %2 µm²").arg(turned).arg(area)));
            // One that stops 3 µm from the wall: what it leaves is found, and
            // how far apart the two edges are there.
            // (two nanometres into the line: no slit between)
            Poly part{pt(5, 40), pt(8, 40), pt(8, 43.002 + wall), pt(5, 40.002 + wall)};
            orient(&part);
            r.nets[0].fills = {{0, part}};
            QCOMPARE(notches().size(), 1);
            QVERIFY2(std::abs(notches().first().measured - (wall + 3)) < 0.15, qPrintable(QString::number(notches().first().measured)));
        }
    }

    void cornersFacingEachOtherAreJoinedByTheLinesWidth()
    {
        // A line's end diagonally off its own pad's corner, 5 µm by 2, under
        // the rule of 10: one fill over both corners, so that the metal is no
        // thinner there than the line.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        pad(p, 0, 0, 0, 40);
        p.nets = {net("n", at(p, 0, 0), at(p, 30, 27, 0, Terminal::Mode::Exact))};
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        const Coord w = p.units(10);
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, pt(0, 0), pt(-60, 0), w}, Run{0, pt(-60, 0), pt(-60, 60), w}, Run{0, pt(-60, 60), pt(30, 60), w}, Run{0, pt(30, 60), pt(30, 27), w}};
        Result r;
        r.nets = {x};
        QCOMPARE(openNotches(p, r).size(), 1);
        fillNotches(p, &r);
        QVERIFY(openNotches(p, r).isEmpty());
        QCOMPARE(r.nets[0].fills.size(), 1);
        const Poly& q = r.nets[0].fills[0].second;
        QVERIFY(inside(q, pt(22.5, 21)) && inside(q, pt(21, 13.5)) && inside(q, pt(31, 14)) && inside(q, pt(13.5, 28)) && inside(q, pt(24, 28)));
    }

    void aJogIsNoSlot()
    {
        // Two lines 2 µm wide joined by a jog of 3: the under side of one and
        // the top of the other face each other 2.2 µm apart (the rule is 6),
        // corner to corner through the jog's own metal.
        QJsonObject o = diagonalJson({"M1"});
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 6}});
        Problem p = problemOf(tech(o));
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        p.nets = {net("n", at(p, 0, 0, 0, Terminal::Mode::Exact), at(p, 100, -3, 0, Terminal::Mode::Exact))};
        const Coord w = p.units(2);
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, pt(0, 0), pt(24, 0), w}, Run{0, pt(24, 0), pt(24, -3), w}, Run{0, pt(24, -3), pt(100, -3), w}};
        Result r;
        r.nets = {x};
        QVERIFY(openNotches(p, r).isEmpty());
        fillNotches(p, &r);
        QVERIFY(r.nets[0].fills.isEmpty());
    }

    void twoLinesSideBySideAt45AreFilledBetween()
    {
        // Out at 45°, over square to it, and back beside itself 4 µm away
        // (the rule is 10): filled end to end, no corner under 90° left where
        // the fill stops; 12 µm away nothing is.
        for (const double gap : {4.0, 12.0}) {
            Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 0.5)));
            const double over = std::ceil((10 + gap) / std::numbers::sqrt2 * 100) / 100;   // (along x, and back along y)
            const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
            p.nets = {net("n", at(p, 0, 0, 0, Terminal::Mode::Exact), at(p, over, -over, 0, Terminal::Mode::Exact))};
            const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(0, 0), pt(100, 100), w, pen}, Run{0, pt(100, 100), pt(100 + over, 100 - over), w, pen}, Run{0, pt(100 + over, 100 - over), pt(over, -over), w, pen}};
            Result r;
            r.nets = {x};
            QCOMPARE(openNotches(p, r).isEmpty(), gap > 10);
            fillNotches(p, &r);
            QVERIFY(openNotches(p, r).isEmpty());
            double area = 0;
            for (const auto& [metal, q] : r.nets[0].fills) {
                QVERIFY(edgesAt45(q));
                area += std::abs(area2(q)) / 2 * p.unit * p.unit;
            }
            if (gap < 10) QVERIFY2(area > 0.97 * gap * 100 * std::numbers::sqrt2 && area < 1.1 * gap * 100 * std::numbers::sqrt2, qPrintable(QString::number(area)));
            const QString sharp = turnsTooFar(p, r, {});
            QVERIFY2(sharp.isEmpty(), qPrintable(sharp));
        }
    }

    void aPadsOwnSlotIsLeft()
    {
        // A pad in the shape of a U, its slot under the rule, and a line off
        // its far side: the slot was there before, and is none of the line's.
        // One whose line runs past the slot's mouth closes a side of it.
        QJsonObject o = techJson();
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 5}});
        Problem p = problemOf(tech(o));
        p.metal.append({rect(p, 0, 0, 10, 40), 0});
        p.metal.append({rect(p, 13, 0, 23, 40), 0});
        p.metal.append({rect(p, 0, 0, 23, 10), 0});
        p.nets = {net("n", at(p, 5, 5), at(p, -50, 5, 0, Terminal::Mode::Exact))};
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {p.units(18), p.units(5)}, {p.units(-50), p.units(5)}, p.units(2)}};
        Result r;
        r.nets = {x};
        QVERIFY(openNotches(p, r).isEmpty());
        fillNotches(p, &r);
        QVERIFY(r.nets[0].fills.isEmpty());
        x.runs = {Run{0, {p.units(5), p.units(39)}, {p.units(50), p.units(39)}, p.units(2)}};
        r.nets = {x};
        QVERIFY(!openNotches(p, r).isEmpty());
        fillNotches(p, &r);
        QVERIFY(openNotches(p, r).isEmpty() && !r.nets[0].fills.isEmpty());
    }

    void aLineBesideATurnedPadIsFilledToTheRule()
    {
        // A pad turned by an angle that is no multiple of 45°: a fill's corner
        // on its side is rounded off it, and the side stays whole. The way
        // along the fill's own edge, as long as the rule but for rounding, was
        // then taken for one through a slot left open, which nothing filled.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        p.nets = {net("n", at(p, 0, 0), at(p, 200, 0, 0, Terminal::Mode::Exact))};
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        int filled = 0;
        for (int angle = 3; angle < 90; angle += 7)
            for (int y = -20; y <= 20; y += 5) {
                const QByteArray which = "angle " + QByteArray::number(angle) + " y " + QByteArray::number(y);
                const double c = std::cos(angle * std::numbers::pi / 180), s = std::sin(angle * std::numbers::pi / 180);
                Poly turned;
                for (const QPointF& v : {QPointF(-40, -28), QPointF(40, -28), QPointF(40, 28), QPointF(-40, 28)}) turned.push_back(pt(v.x() * c - v.y() * s, v.x() * s + v.y() * c));
                p.metal = {{turned, 0}};
                NetResult x;
                x.status = NetResult::Status::Routed;
                x.runs = {Run{0, pt(0, y), pt(200, y), p.units(10)}};
                Result r;
                r.nets = {x};
                const bool open = !openNotches(p, r).isEmpty();
                fillNotches(p, &r);
                filled += open;
                QVERIFY2(open == !r.nets[0].fills.isEmpty(), which.constData());
                QVERIFY2(openNotches(p, r).isEmpty(), which.constData());
                const QString near = nearItself(p, r, {0});
                QVERIFY2(near.isEmpty(), qPrintable(which + ": " + near));
            }
        QVERIFY2(filled > 90, qPrintable(QString::number(filled)));   // (of 117)
    }

    void aSideNearlySquareToALineIsFilled()
    {
        // A pad's side that leans over the line leaving it by a hair: 50 µm
        // up it is 3 nm out, or 60, or 300. Under 90° it is a slot to a
        // design-rule check, 0 wide at its tip. A square one is none.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        p.nets = {net("n", at(p, -30, 0), at(p, 100, 0, 0, Terminal::Mode::Exact))};
        const auto u = [&](double v) { return p.units(v); };
        for (Coord out : {0, 1, 3, 60, 300}) {
            const QByteArray which = "out by " + QByteArray::number(out);
            p.metal = {{{{u(-60), u(-5)}, {0, u(-5)}, {0, u(5)}, {out, u(55)}, {u(-60), u(55)}}, 0}};
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, {u(-30), 0}, {u(100), 0}, u(10)}};
            Result r;
            r.nets = {x};
            QVERIFY2(openNotches(p, r).isEmpty() == (out == 0), which.constData());
            fillNotches(p, &r);
            QVERIFY2(r.nets[0].fills.isEmpty() == (out == 0), which.constData());
            QVERIFY2(openNotches(p, r).isEmpty(), which.constData());
            for (const auto& [metal, q] : r.nets[0].fills) QVERIFY2(boundsOf(q).width() <= out, which.constData());
        }
    }

    // One net on one metal, laid by hand: a line of \a width along \a path over
    // shapes of its own, in units, with metal of no net (\a others) beside;
    // its slots under \a notch not filled yet.
    static std::pair<Problem, Result> laid(Coord width, Coord notch, const std::vector<Poly>& own, const std::vector<Pt>& path, const std::vector<Poly>& others = {})
    {
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 2, 0.5)));
        p.tech.classes[0].width = p.um(width);
        p.tech.notch = p.um(notch);
        Net n = net("n", at(p, p.um(path.front().x), p.um(path.front().y), 0, Terminal::Mode::Exact), at(p, p.um(path.back().x), p.um(path.back().y), 0, Terminal::Mode::Exact));
        for (const Poly& q : own) {
            p.metal.append({q, 0});
            const Box b = boundsOf(q);
            n.terminals.append(at(p, p.um((b.x0 + b.x1) / 2), p.um((b.y0 + b.y1) / 2)));
        }
        for (const Poly& q : others) p.metal.append({q, 0});
        p.nets = {n};
        NetResult x;
        x.status = NetResult::Status::Routed;
        for (std::size_t i = 0; i + 1 < path.size(); ++i) {
            x.runs.append(Run{0, path[i], path[i + 1], width, Coord(std::floor(double(width) * (1 - std::numbers::sqrt2 / 2)))});
            x.runs.last().capA = i == 0;
            x.runs.last().capB = i + 2 == path.size();
        }
        Result r;
        r.nets = {x};
        return {p, r};
    }

    // The same with its slots filled. What is wrong with it: a slot left, told
    // or not, more than \a most fills or \a area (µm²), or no fill at \a there.
    static QString laidAndFilled(Coord width, Coord notch, const std::vector<Poly>& own, const std::vector<Pt>& path, int most, double area, std::optional<Pt> there = {})
    {
        auto [p, r] = laid(width, notch, own, path);
        if (openNotches(p, r).isEmpty()) return QStringLiteral("no slot to fill");
        fillNotches(p, &r);
        double all = 0;
        for (const auto& [metal, q] : r.nets[0].fills) all += std::abs(area2(q)) / 2 * p.unit * p.unit;
        const int count = int(r.nets[0].fills.size());
        const QString near = nearItself(p, r, QVector<int>(p.metal.size(), 0));   // (by rays)
        if (!near.isEmpty()) return near;
        if (there && std::none_of(r.nets[0].fills.begin(), r.nets[0].fills.end(), [&](const auto& f) { return inside(f.second, *there); })) return QStringLiteral("not filled");
        if (openNotches(p, r).isEmpty() && count <= most && all <= area) return {};
        return QStringLiteral("%1 slots left, %2 fills of %3 µm²").arg(openNotches(p, r).size()).arg(count).arg(all);
    }

    void linesALittleWiderApartThanTheRuleAreFilledOnce()
    {
        // Two edges at 45° a little wider apart than the rule, closed by one
        // along x and one along y: a fill along either leaves the other too
        // short, and so on, a strip at a time, until no round was left.
        const auto box = [](Coord x0, Coord y0, Coord x1, Coord y1) { return Poly{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}; };
        // In a loop of the line: all of it.
        QCOMPARE(laidAndFilled(7584, 4346, {box(-16327, -17923, 14951, 13356), box(-14010, -24015, 4543, -5462)},
                               {{0, 0}, {18640, 18640}, {34864, 18640}, {36405, 17099}, {2483, -16823}, {-3649, -10691}}, 7, 90), QString());
        // In a bay, open at its other end: square across.
        QCOMPARE(laidAndFilled(10406, 23179, {box(-10287, -14506, 13891, 9673), box(-17259, -28649, 19735, 8344)},
                               {{0, 0}, {-13385, 0}, {-13385, -4223}, {-55546, -46384}, {-69210, -46384}, {-69210, 955}, {-34879, 35286}}, 7, 650), QString());
        // Not all of a larger loop, that takes as many rounds.
        QCOMPARE(laidAndFilled(11250, 14516, {box(-6301, -8097, 8215, 6420), box(-50197, -98237, 11675, -36366)},
                               {{0, 0}, {16557, -16557}, {16557, -32510}, {-4065, -53132}, {-56019, -1178}, {-47614, 7227}, {-21397, 7227}}, 5, 1200), QString());
    }

    void aHoleFilledWholeKeepsClearOfOthers()
    {
        // The loop above, a pad of no net in the middle of the hole its line
        // leaves: the hole is not filled whole, nor anything nearer to that
        // pad than the spacing.
        const auto box = [](Coord x0, Coord y0, Coord x1, Coord y1) { return Poly{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}; };
        const Poly other = box(19500, 9900, 19900, 10300);
        auto [p, r] = laid(7584, 4346, {box(-16327, -17923, 14951, 13356), box(-14010, -24015, 4543, -5462)},
                           {{0, 0}, {18640, 18640}, {34864, 18640}, {36405, 17099}, {2483, -16823}, {-3649, -10691}}, {other});
        QVERIFY(!openNotches(p, r).isEmpty());
        fillNotches(p, &r);
        QVERIFY(!r.nets[0].fills.isEmpty());
        for (const auto& [metal, q] : r.nets[0].fills) QVERIFY2(polyDistance(q, other) >= p.units(p.tech.toMetal), qPrintable(QString::number(polyDistance(q, other))));
    }

    void noMoreIsFilledThanTheSlots()
    {
        // Where a fill stands between two edges, one of them nearly square to
        // the other or the way past the fill as long as the rule, the two are
        // no slot any more: filled on, or never done with.
        const auto box = [](Coord x0, Coord y0, Coord x1, Coord y1) { return Poly{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}; };
        QCOMPARE(laidAndFilled(9601, 27108, {box(-10081, -9158, 5805, 6728)},
                               {{0, 0}, {0, -21669}, {-37406, -21669}, {-45279, -29542}, {-45279, -96669}, {-5781, -136167}}, 1, 45), QString());
        QCOMPARE(laidAndFilled(11349, 32388, {box(-29496, -30822, 24130, 22804), box(-53881, -5367, 796, 49310), box(-145644, 10815, -129765, 26694)},
                               {{0, 0}, {-19878, 0}, {-40629, -20751}, {-76715, -20751}, {-82446, -26482}, {-131171, 22243}, {-100842, 52572}}, 5, 350), QString());
        // Nor is a side at an odd angle carried on past its end.
        QCOMPARE(laidAndFilled(8782, 24206, {{{-4609, 23478}, {-26253, -9438}, {-3212, -24589}, {18432, 8327}}, {{36003, 26436}, {38092, 13448}, {47184, 14911}, {45094, 27898}}},
                               {{0, 0}, {27053, 27053}, {40262, 27053}, {55095, 12220}}, 5, 300), QString());
    }

    void whatAFillLeavesBesideALongSideIsFilled()
    {
        // Long bars turned by a degree or two, the lines nearly square to
        // them: past a fill a bare piece of the bar's side, 0.1 µm of it, is
        // still nearer than the rule to what it faces, by 0.1 µm, over a few
        // nanometres. Too short to look at some way from its ends, it was not
        // looked at.
        QCOMPARE(laidAndFilled(3927, 3264, {{{3041, -23878}, {4875, 23200}, {-1009, 23429}, {-2844, -23649}}},
                               {{0, 0}, {13842, 13842}, {24373, 13842}, {38107, 108}}, 5, 10, Pt{4508, 12000}), QString());
        QCOMPARE(laidAndFilled(4944, 5572, {{{-46304, -4778}, {42624, -6842}, {42882, 4274}, {-46046, 6338}}},
                               {{0, 0}, {-2185, 0}, {-22296, -20111}, {-46093, 3686}, {-48284, 3686}}, 7, 40, Pt{-28007, -8000}), QString());
    }

    void aCornerPastAPadIsJoined()
    {
        // A line up from a pad's top, and another pad beside: from the line's
        // foot to that pad's corner the way goes over the first pad. The two
        // are no length of each other's sides apart, and had no fill.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        p.metal = {{rect(p, -20, -20, 15, 15), 0}, {rect(p, 18, -6, 38, 14), 0}};
        p.nets = {net("n", at(p, 0, 0), at(p, 9, 80, 0, Terminal::Mode::Exact))};
        p.nets[0].terminals.append(at(p, 28, 4));
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, pt(9, 0), pt(9, 80), p.units(10)}};
        Result r;
        r.nets = {x};
        QVERIFY(!openNotches(p, r).isEmpty());
        fillNotches(p, &r);
        QVERIFY(openNotches(p, r).isEmpty());
        QVERIFY(std::any_of(r.nets[0].fills.begin(), r.nets[0].fills.end(), [&](const auto& f) { return inside(f.second, pt(16.5, 14.8)); }));
    }

    void theRuleAt45IsTheRuleButForRounding()
    {
        // Between 45° edges on whole units no distance is a whole number: the
        // rule, 10 µm, comes out 0.05 nm short at best. That is no slot; 30 nm
        // short is one.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        p.nets = {net("n", at(p, 0, 0), at(p, 1, 1, 0, Terminal::Mode::Exact))};
        for (Coord apart : {14142, 14100}) {
            NetResult x;
            x.status = NetResult::Status::Routed;
            const Coord far = 60000, wide = 20000;
            x.fills = {{0, {{0, 0}, {far, far}, {far - wide, far + wide}, {-wide, wide}}},
                       {0, {{apart, 0}, {apart + wide, -wide}, {apart + wide + far, far - wide}, {apart + far, far}}}};
            x.runs = {Run{0, {-wide, wide}, {-wide - 1000, wide}, p.units(2)}};
            Result r;
            r.nets = {x};
            QCOMPARE(openNotches(p, r).isEmpty(), apart == 14142);
        }
    }

    void aFillKeepsClearOfTheNextNetsFill()
    {
        // Two nets, each two lines corner to corner; the boxes that would join
        // them come 3.9 µm from each other, and the rule is 5. One is filled.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 5, 1)));
        p.tech.notch = 10;
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        Result r;
        for (int n = 0; n < 2; ++n) {
            const double dx = 20 * n, dy = -15 * n;
            p.nets.append(net(QStringLiteral("n%1").arg(n), at(p, dx - 50, dy - 5, 0, Terminal::Mode::Exact), at(p, dx + 60, dy + 7, 0, Terminal::Mode::Exact)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(dx - 50, dy - 5), pt(dx - 5, dy - 5), p.units(10)}, Run{0, pt(dx + 7, dy + 7), pt(dx + 60, dy + 7), p.units(10)}};
            r.nets.append(x);
        }
        fillNotches(p, &r);
        QCOMPARE(r.nets[0].fills.size() + r.nets[1].fills.size(), 1);
        for (const Finding& f : verify(p, r).findings) QVERIFY2(f.kind != QLatin1String("spacing"), qPrintable(f.text));
    }

    void aSlotsDistanceIsThatOfItsOpenWay()
    {
        // A line along y and a pad's side that leans off it, filled from the
        // tip to where they are 6 µm apart: that is what is told. Where the
        // fill's corner was rounded off the pad's side, the distance from the
        // line across the fill was.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        p.nets = {net("n", at(p, 30, -10), at(p, -5, 100, 0, Terminal::Mode::Exact))};
        for (int angle = 11; angle < 62; ++angle) {
            const double rise = std::tan(angle * std::numbers::pi / 180);
            p.metal = {{{pt(0, -20), pt(60, -20), pt(60, 60 * rise), pt(0, 0)}, 0}};
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(-5, -20), pt(-5, 100), p.units(10)}};
            x.fills = {{0, {pt(0, 0), pt(6, 6 * rise), pt(0, 6 * rise)}}};
            Result r;
            r.nets = {x};
            QStringList told;
            bool right = true;
            for (const Finding& f : verify(p, r).findings)
                if (f.kind == QLatin1String("notch")) {
                    told << QString::number(f.measured);
                    right = right && std::abs(f.measured - 6) < 0.05;
                }
            QVERIFY2(right && told.size() == 1, qPrintable(QStringLiteral("at %1°: %2").arg(angle).arg(told.join(", "))));
        }
    }

    void aLineOffARoundPadsMiddleIsFilledToTheRule()
    {
        // The opening under it, against the pad's round side, is of 75°:
        // under 90° it is a slot to a design-rule check, whatever its angle
        // (under 60° alone were found, and those at no multiple of 45° left
        // open: the net was routed again, or not at all).
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 1)));
        Poly round;
        for (int i = 0; i < 64; ++i) round.push_back({p.units(40 * std::cos(std::numbers::pi * i / 32)), p.units(40 * std::sin(std::numbers::pi * i / 32))});
        p.metal.append({round, 0});
        p.nets = {net("n", at(p, 0, 0), at(p, 200, 15, 0, Terminal::Mode::Exact))};
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, pt(0, 15), pt(200, 15), p.units(10)}};
        Result r;
        r.nets = {x};
        QVERIFY(!openNotches(p, r).isEmpty());
        fillNotches(p, &r);
        QVERIFY(openNotches(p, r).isEmpty());
        bool filled = false;
        double area = 0;
        for (const auto& [metal, q] : r.nets[0].fills) {
            filled = filled || inside(q, pt(39.6, 9));
            area += std::abs(area2(q)) / 2 * p.unit * p.unit;
        }
        QVERIFY2(filled && area < 25, qPrintable(QString::number(area)));
        // So wherever it leaves the pad, across it or along its rim, wide or
        // narrow: filled, no point left sticking out.
        for (int y = 0; y <= 44; y += 4)
            for (int wide : {4, 10, 26}) {
                const QByteArray which = "y " + QByteArray::number(y) + " wide " + QByteArray::number(wide);
                x.runs = {Run{0, pt(0, y), pt(200, y), p.units(wide)}};
                r.nets = {x};
                fillNotches(p, &r);
                QVERIFY2(openNotches(p, r).isEmpty(), which.constData());
                const QString near = nearItself(p, r, {0}), sharp = turnsTooFar(p, r, {0}, 100);
                QVERIFY2(near.isEmpty() && sharp.isEmpty(), qPrintable(which + ": " + near + sharp));
            }
        // And off a round pad turned a little: a fill that fits a steep side
        // exactly may stay an outline of its own, and the slot it fills was
        // still told.
        for (const auto& [sides, turn, y, wide] : {std::tuple{12, 2, 0, 4}, {12, 3, 0, 10}, {12, 3, 2, 4}, {24, 3, 0, 4}, {24, 5, 0, 4}, {40, 4, 0, 4}}) {
            Problem q = p;
            Poly turned;
            for (int i = 0; i < sides; ++i) turned.push_back(pt(40 * std::cos(2 * std::numbers::pi * (i + turn / 12.0) / sides), 40 * std::sin(2 * std::numbers::pi * (i + turn / 12.0) / sides)));
            q.metal = {{turned, 0}};
            x.runs = {Run{0, pt(0, y), pt(200, y), q.units(wide)}};
            r.nets = {x};
            fillNotches(q, &r);
            QVERIFY2(!r.nets[0].fills.isEmpty() && openNotches(q, r).isEmpty(), qPrintable(QStringLiteral("%1 sides turned by %2, y %3 wide %4").arg(sides).arg(turn).arg(y).arg(wide)));
        }
        // Routed, whichever side of the pad its line leaves.
        for (double y : {0.0, 10.0, 20.0, 30.0}) {
            Problem q = p;
            q.nets = {net("n", at(q, 0, 0), at(q, 200, y, 0, Terminal::Mode::Exact))};
            Verification v;
            const Result routed = routeAndCheck(q, &v);
            QVERIFY2(routed.routed() == 1 && v.clean(), qPrintable(describe(v)));
        }
    }

    void cornersOnHalfAUnitAreSquaredOff()
    {
        // A 45° line square off an octagon's slanted side: its edges cross the
        // pad's on whole units or on half ones, as the pad's corner is cut a
        // nanometre more or less. On half ones the corner, rounded, is a hair
        // under 90° (an outside check's slot of no width): a fill of a few
        // nanometres over each. On whole ones nothing.
        int squared = 0, left = 0;
        for (int more = 0; more < 2; ++more) {
            Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 2.5)));
            const Coord h = p.units(40), c = p.units(30) + more;
            p.metal.append({{{-h + c, -h}, {h - c, -h}, {h, -h + c}, {h, h - c}, {h - c, h}, {-h + c, h}, {-h, h - c}, {-h, -h + c}}, 0});
            p.nets = {net("n", at(p, 0, 0), at(p, 100, 100, 0, Terminal::Mode::Exact))};
            const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, {0, 0}, {p.units(100), p.units(100)}, w, pen}};
            Result r;
            r.nets = {x};
            fillNotches(p, &r);
            QVERIFY(openNotches(p, r).isEmpty());
            if (r.nets[0].fills.isEmpty()) ++left;
            else {
                ++squared;
                QCOMPARE(r.nets[0].fills.size(), 2);
                for (const auto& [metal, q] : r.nets[0].fills) QVERIFY(std::max(boundsOf(q).width(), boundsOf(q).height()) < 50);
            }
        }
        QCOMPARE(squared, 1);
        QCOMPARE(left, 1);
        // So where one of the two edges is short: 20 units of it, 0.2 µm at a
        // unit of 10 nm.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 2.5)));
        p.unit = 0.01;
        const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
        p.nets = {net("n", at(p, 0, 0), at(p, 100, 100, 0, Terminal::Mode::Exact))};
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {0, 0}, {p.units(100), p.units(100)}, w, pen}};
        for (int more = 0; more < 2; ++more) {
            const Coord h = p.units(40), c = p.units(7.48) + more;
            p.metal = {{{{-h + c, -h}, {h - c, -h}, {h, -h + c}, {h, h - c}, {h - c, h}, {-h + c, h}, {-h, h - c}, {-h, -h + c}}, 0}};
            Result r;
            r.nets = {x};
            fillNotches(p, &r);
            squared += !r.nets[0].fills.isEmpty();
            for (const auto& [metal, q] : r.nets[0].fills) QVERIFY(std::max(boundsOf(q).width(), boundsOf(q).height()) < 60);
        }
        QCOMPARE(squared, 2);
        // Not where two of its own pads cross so, away from the line.
        p.metal.clear();
        for (const Coord cx : {-2000, -3001}) p.metal.append({{{cx - 3000, 0}, {cx, -3000}, {cx + 3000, 0}, {cx, 3000}}, 0});
        Result r;
        r.nets = {x};
        fillNotches(p, &r);
        for (const auto& [metal, q] : r.nets[0].fills) QVERIFY(boundsOf(q).x0 > -1000);
    }

    void aRuleOfAnOddNumberOfUnitsLeavesNoStrips()
    {
        // Half the rule is no whole number of nanometres: a line got a fill a
        // nanometre thick along its side from where it leaves its pad, where
        // there is no slot. One there is filled exactly.
        QJsonObject o = techJson(10, 10, 2.5);
        o.insert("spacing", QJsonObject{{"same_layer", 10}, {"to_metal", 10}, {"to_terminal", 10}, {"notch", 12.501}});
        Problem p = problemOf(tech(o));
        const auto u = [&](double v) { return p.units(v); };
        pad(p, 0, 0, 0, 80);
        p.nets = {net("n", at(p, 0, 0), at(p, 200, 0, 0, Terminal::Mode::Exact))};
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {u(0), u(0)}, {u(200), u(0)}, u(10)}};
        Result r;
        r.nets = {x};
        fillNotches(p, &r);
        QVERIFY(r.nets[0].fills.isEmpty());
        // A nanometre under the rule is a slot, and the rule is none.
        for (int more = 0; more < 2; ++more) {
            x.runs = {Run{0, {u(-15), u(0)}, {u(-15), u(57.5) + more}, u(10)}, Run{0, {u(-15), u(57.5) + more}, {u(15), u(57.5) + more}, u(10)}};
            r.nets = {x};
            QCOMPARE(openNotches(p, r).isEmpty(), more == 1);
        }
        // ... and back over the pad, 8 µm above its top, down to it at one end.
        p.nets = {net("n", at(p, 0, 0), at(p, 15, 53, 0, Terminal::Mode::Exact))};
        x.runs = {Run{0, {u(-15), u(0)}, {u(-15), u(53)}, u(10)}, Run{0, {u(-15), u(53)}, {u(15), u(53)}, u(10)}};
        r.nets = {x};
        fillNotches(p, &r);
        QVERIFY(openNotches(p, r).isEmpty());
        double area = 0;
        for (const auto& [metal, q] : r.nets[0].fills) {
            area += std::abs(area2(q)) / 2 * p.unit * p.unit;
            QVERIFY(std::min(boundsOf(q).width(), boundsOf(q).height()) > 10);
        }
        // (under the line, 30 µm long past the one down to the pad, 8 high)
        QVERIFY2(std::abs(area - 30 * 8) < 1e-6, qPrintable(QString::number(area, 'g', 12)));
    }

    void aFillsOwnPocketIsFilledToo()
    {
        // The line turning straight up soon after it leaves the pad: what is
        // left between the wedge's fill and the line's bend is filled too.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 2.5)));
        pad(p, 0, 50, 50, 80);
        p.nets = {net("n", at(p, 50, 50), at(p, 40, 400))};
        const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
        const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, pt(50, 50), pt(50, 90), w, pen}, Run{0, pt(50, 90), pt(40, 100), w, pen}, Run{0, pt(40, 100), pt(40, 400), w, pen}};   // (as the router draws a turn)
        Result r;
        r.nets = {x};
        fillNotches(p, &r);
        QVERIFY(!r.nets[0].fills.isEmpty());
        QVERIFY(openNotches(p, r).isEmpty());
        double area = 0;
        for (const auto& [metal, q] : r.nets[0].fills) {
            QVERIFY(edgesAt45(q));
            area += std::abs(area2(q)) / 2 * p.unit * p.unit;
        }
        QVERIFY2(area < 60, qPrintable(QString::number(area)));
    }

    void aSlotAlongTheAxesIsFilledAsItIs()
    {
        // A slot under an overhang and the pit beside it, whose own metal
        // has a step of 5 nm: filled as found, to the nanometre. A polygon
        // at 45° round it, as a 45° line's slot gets, would cross the open
        // corner between the two.
        QJsonObject o = diagonalJson({"M1"});
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 5}});
        Problem p = problemOf(tech(o));
        p.metal.append({rect(p, -20, -5, 10, 0), 0});       // the floor
        p.metal.append({rect(p, 4, 0, 10, 1), 0});          // ... its bump
        p.metal.append({rect(p, -6, 0, -4, 0.005), 0});    // ... and step
        p.metal.append({rect(p, -20, 3, -2, 10), 0});       // over it
        p.nets = {net("n", at(p, -10, 8, 0, Terminal::Mode::Exact), at(p, -1, 4, 0, Terminal::Mode::Exact))};
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, Pt{p.units(-1), p.units(9)}, Pt{p.units(-1), p.units(4)}, p.units(2)}};   // (the overhang's end)
        p.metal.append({rect(p, -22, -5, -20, 10), 0});     // one piece, all of it
        Result r;
        r.nets = {x};
        fillNotches(p, &r);
        double area = 0;
        for (const auto& [metal, q] : r.nets[0].fills) {
            area += std::abs(area2(q)) / 2 * p.unit * p.unit;
            for (std::size_t i = 0; i < q.size(); ++i) QVERIFY(q[i].x == q[(i + 1) % q.size()].x || q[i].y == q[(i + 1) % q.size()].y);
        }
        QVERIFY2(std::abs(area - (20 * 3 + 4 * 1 - 2 * 0.005)) < 1e-6, qPrintable(QString::number(area, 'g', 12)));
    }

    void aFillGoesWhereItsNetMay()
    {
        // The wedge at a pad inside a keep-out: filled where the keep-out
        // lets the net in - a terminal of it inside, or its name given -,
        // as its line is; not in one that lets nothing in.
        for (int how = 0; how < 4; ++how) {
            Problem p = problemOf(tech(diagonalJson({"M1"}, 10, 10, 2.5)));
            pad(p, 0, 0, 0, 80);
            p.nets = {net("n", at(p, 0, 0), at(p, 300, 110, 0, Terminal::Mode::Exact))};
            KeepOut k;
            k.name = "ring";
            k.outline = how == 0 || how == 3 ? rect(p, -60, -60, 60, 60) : rect(p, 8, 35, 60, 60);   // round the pad, or the wedge alone
            if (how == 1) k.except = {"n"};
            if (how == 3) k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts = {k};
            const auto pt = [&](double x, double y) { return Pt{p.units(x), p.units(y)}; };
            const Coord w = p.units(10), pen = Coord(std::floor(double(w) * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, pt(0, 0), pt(0, 32.5), w}, Run{0, pt(0, 32.5), pt(77.5, 110), w, pen}, Run{0, pt(77.5, 110), pt(300, 110), w}};
            Result r;
            r.nets = {x};
            fillNotches(p, &r);
            const bool may = how < 2;
            QVERIFY2(openNotches(p, r).isEmpty() == may && r.nets[0].fills.isEmpty() != may, QByteArray::number(how).constData());
        }
    }

    void slotsAt45AreFilledNotRoutedAgain()
    {
        // Twelve nets between pads on two metals with diagonals, a notch rule
        // half as much again as the spacing: their wedges' fills, as large as
        // the lines were long, ran into other nets - nets were routed again
        // and some then left out. All routed, at most one of them again.
        for (int seed : {0, 1, 12, 18, 20, 27, 28, 30, 34, 42, 103, 176, 240, 270}) {
            QRandomGenerator g(quint32(seed) + 1000);
            const double grid = seed % 3 == 0 ? 0.5 : seed % 3 == 1 ? 1 : 2.5, width = grid * (2 + g.bounded(4)), space = grid * (2 + g.bounded(3));
            QJsonObject o = diagonalJson({"M1", "M2"}, width, space, grid);
            o.insert("spacing", QJsonObject{{"same_layer", space}, {"to_metal", space}, {"to_terminal", space}, {"notch", space * 1.5}});
            Problem p = problemOf(tech(o));
            const double side = width * (2 + g.bounded(5)), pitch = side + (width + 2 * space) * 2.5;
            QVector<QPointF> spots;
            for (int i = 0; i < 6; ++i)
                for (int j = 0; j < 5; ++j) {
                    const double dx = grid * g.bounded(3), dy = grid * g.bounded(3);
                    spots << QPointF(i * pitch + dx, j * pitch + dy);
                }
            for (int i = int(spots.size()) - 1; i > 0; --i) spots.swapItemsAt(i, g.bounded(i + 1));
            for (int i = 0; i < 24; ++i) pad(p, i % 2, spots[i].x(), spots[i].y(), side);
            for (int i = 0; i < 12; ++i)
                p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, spots[2 * i].x(), spots[2 * i].y()), at(p, spots[2 * i + 1].x(), spots[2 * i + 1].y())));
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QVERIFY2(r.routed() == 12 && v.clean(), qPrintable(QStringLiteral("seed %1: %2 routed, %3").arg(seed).arg(r.routed()).arg(describe(v))));
            for (const QString& note : r.notes)
                if (note.contains(QLatin1String("notch rule"))) QCOMPARE(note.section(' ', 0, 0).toInt(), 1);
            for (const NetResult& x : r.nets)
                for (const auto& [metal, q] : x.fills) {
                    QVERIFY(edgesAt45(q));
                    for (std::size_t i = 0; i < q.size(); ++i) {   // (nor one of a nanometre, rounding's)
                        const Pt &u = q[i], &v = q[(i + 1) % q.size()];
                        QVERIFY2(std::max(std::abs(u.x - v.x), std::abs(u.y - v.y)) >= 10, qPrintable(QStringLiteral("seed %1").arg(seed)));
                    }
                }
        }
    }

    void noNetsMetalIsNearerToItselfThanTheRule()
    {
        // Twelve nets on two metals between squares, octagons, rounds and
        // rectangles turned by any angle, the lines at 45° or not, the
        // octagons' corners cut on any nanometre: routed (all but one or two,
        // and those said to be) and clean, and nothing found by two checks
        // that know nothing of the router's.
        int routed = 0;
        for (int kind = 0; kind < 4; ++kind)
            for (int seed : {1, 2, 4, 7, 11, 12, 18, 22}) {
                const QString which = QStringLiteral("kind %1 seed %2").arg(kind).arg(seed);
                QRandomGenerator g(quint32(seed * 3 + kind) + 5000);
                const double grid = seed % 3 == 0 ? 0.5 : seed % 3 == 1 ? 1 : 2.5, width = grid * (2 + g.bounded(4)), space = grid * (2 + g.bounded(3));
                QJsonObject o = diagonalJson(seed % 4 == 3 ? QStringList() : QStringList{"M1", "M2"}, width, space, grid);
                o.insert("spacing", QJsonObject{{"same_layer", space}, {"to_metal", space}, {"to_terminal", space}, {"notch", space * 1.5 + 0.001 * (seed % 2)}});
                Problem p = problemOf(tech(o));
                const double side = width * (2.5 + g.bounded(4)), pitch = side + (width + 2 * space) * 2.5;
                QVector<QPointF> spots;
                for (int i = 0; i < 6; ++i)
                    for (int j = 0; j < 5; ++j) spots << QPointF(i * pitch + grid * g.bounded(3), j * pitch + grid * g.bounded(3));
                for (int i = int(spots.size()) - 1; i > 0; --i) spots.swapItemsAt(i, g.bounded(i + 1));
                QVector<int> owner;
                for (int i = 0; i < 24; ++i) {
                    const Coord cx = p.units(spots[i].x()), cy = p.units(spots[i].y()), h = p.units(side / 2), c = Coord(double(h) * (0.3 + 0.1 * g.bounded(5))) + g.bounded(3);
                    Poly q = polyOf(Box{cx - h, cy - h, cx + h, cy + h});
                    if (kind == 1)
                        q = {{cx - h + c, cy - h}, {cx + h - c, cy - h}, {cx + h, cy - h + c}, {cx + h, cy + h - c}, {cx + h - c, cy + h}, {cx - h + c, cy + h}, {cx - h, cy + h - c}, {cx - h, cy - h + c}};
                    if (kind == 2) {
                        q.clear();
                        for (int k = 0; k < 40; ++k)
                            q.push_back({cx + Coord(std::llround(double(h) * std::cos(std::numbers::pi * (k + 0.5) / 20))), cy + Coord(std::llround(double(h) * std::sin(std::numbers::pi * (k + 0.5) / 20)))});
                    }
                    if (kind == 3) {
                        const double turn = g.generateDouble() * 2 * std::numbers::pi, dx = double(h) * std::cos(turn), dy = double(h) * std::sin(turn);
                        q.clear();
                        for (const auto& [a, b] : {std::pair{-1.0, -0.7}, {1.0, -0.7}, {1.0, 0.7}, {-1.0, 0.7}}) q.push_back({cx + Coord(std::llround(a * dx - b * dy)), cy + Coord(std::llround(a * dy + b * dx))});
                    }
                    p.metal.append({q, i % 2});
                    owner << i / 2;
                }
                for (int i = 0; i < 12; ++i)
                    p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, spots[2 * i].x(), spots[2 * i].y()), at(p, spots[2 * i + 1].x(), spots[2 * i + 1].y())));
                Verification v;
                const Result r = routeAndCheck(p, &v);
                routed += r.routed();
                QVERIFY2(int(v.findings.size()) == 12 - r.routed(), qPrintable(QStringLiteral("%1: %2 routed, %3").arg(which).arg(r.routed()).arg(describe(v))));
                const QString found = nearItself(p, r, owner);
                QVERIFY2(found.isEmpty(), qPrintable(which + ": " + found));
                // (beside a pad's sides at any angle, a nanometre's
                // rounding may be a point of no width)
                const QString sharp = kind < 2 ? turnsTooFar(p, r, owner) : QString();
                QVERIFY2(sharp.isEmpty(), qPrintable(which + ": " + sharp));
            }
        QVERIFY2(routed >= 4 * 8 * 12 - 2, qPrintable(QString::number(routed)));
    }

    void viasAreArraysOfCuts()
    {
        // The black-box test's finding 7: a 2 x 2 array of 1 µm cuts 1 µm
        // apart, 0.5 µm enclosed: a 3 µm outline in a 4 µm landing.
        QJsonObject o = techJson(4, 2);
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 1}, {"cuts", QJsonArray{2, 2}},
                                                {"cut_spacing", 1}, {"enclosure", 0.5}, {"spacing", 3}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.vias[0].outline(), 3.0);
        QCOMPARE(p.tech.vias[0].landingLower, 4.0);
        pad(p, 0, 0, 50, 8);
        pad(p, 0, 100, 50, 8);
        pad(p, 0, 50, 0, 8);
        pad(p, 0, 50, 100, 8);
        p.nets = {net("h", at(p, 0, 50), at(p, 100, 50)), net("v", at(p, 50, 0), at(p, 50, 100))};
        Verification v;
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        v = verify(router.problem(), r);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        int vias = 0, cuts = 0;
        for (int n = 0; n < 2; ++n) {
            vias += r.nets[n].vias.size();
            for (const DrawnShape& d : drawnShapes(router.problem(), r.nets[n], n))
                if (d.layer.layer == 3) {
                    ++cuts;
                    QCOMPARE(d.points[1].x() - d.points[0].x(), 1.0);
                }
        }
        QVERIFY(vias >= 2);
        QCOMPARE(cuts, 4 * vias);
        // Two arrays 2 µm apart (3 needed): found, on their outlines.
        Result bad = r;
        bad.nets[0].vias = {ViaPlaced{0, {p.units(30), p.units(50)}}, ViaPlaced{0, {p.units(35), p.units(50)}}};
        bool near = false;
        for (const Finding& f : verify(router.problem(), bad).findings) near = near || f.kind == QLatin1String("via_spacing");
        QVERIFY(near);
        // An array with no spacing inside it is refused.
        QJsonObject noGap = o;
        QJsonArray vs = noGap.value("vias").toArray();
        QJsonObject v0 = vs[0].toObject();
        v0.remove("cut_spacing");
        vs[0] = v0;
        noGap.insert("vias", vs);
        QString e;
        readTechnology(noGap, &e);
        QVERIFY2(e.contains("cut_spacing"), qPrintable(e));
    }

    void aRunNearItsMemoryCapGoesOnOneSearchAtATime()
    {
        // The black-box test's finding 2: a cap a run nears does not stop it.
        Problem p = problemOf(tech());
        for (int i = 0; i < 6; ++i) {
            pad(p, 0, 0, i * 20);
            pad(p, 0, 200, (5 - i) * 20);
            p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, 0, i * 20), at(p, 200, (5 - i) * 20)));
        }
        p.options.maxMemory = 16;
        p.options.threads = 4;
        Router router(p);
        QVERIFY2(router.prepare(), qPrintable(router.error()));
        const Result r = router.run();
        QCOMPARE(r.routed(), 6);
        QVERIFY2(r.stopped == "converged", qPrintable(r.stopped));
        // Released afterwards, and prepared again for the next run.
        router.releaseMaps();
        QCOMPARE(router.run().routed(), 6);
    }

    void aLineLeavesItsOwnBusPastForeignFingers()
    {
        // The first-use note's case: a 10 µm line from the middle of a 12 µm
        // bus, foreign finger tips 2 µm east of it, 6 µm to metal. The new
        // metal starts west of the bus, 14 µm from the tips: it routes.
        QJsonObject o = techJson(10, 4);
        o.insert("spacing", QJsonObject{{"same_layer", 4}, {"to_metal", 6}, {"to_terminal", 6}});
        o.insert("metals", QJsonArray{QJsonObject{{"name", "M1"}, {"layer", "1/0"}}});
        o.remove("vias");
        Problem p = problemOf(tech(o));
        QVERIFY(p.tech.metals.size() == 1);
        p.metal.append({rect(p, 388, 0, 400, 400), 0});         // the bus
        p.metal.append({rect(p, 402, 180, 450, 190), 0});       // foreign fingers
        p.metal.append({rect(p, 402, 210, 450, 220), 0});
        pad(p, 0, 200, 200, 20);
        p.nets = {net("sig", at(p, 394, 200), at(p, 200, 200))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aWideLineDoesNotLeaveANarrowBusOverForeignFingers()
    {
        // One capacitor of the chip: a 20 µm line, 10 µm to metal, from the
        // middle of its plate's 12 µm bus, the other plate's finger tips 2 µm
        // from the bus. Either it cannot be left, or it leaves clean.
        QJsonObject o = techJson(20, 10, 4);
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 4}, {"enclosure", 2}, {"spacing", 4}}});
        o.insert("classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", 20}}});
        o.insert("spacing", QJsonObject{{"same_layer", 10}, {"to_metal", 10}, {"to_terminal", 10}});
        Problem p = problemOf(tech(o));
        const double x0 = 3500, y0 = 800;
        for (int m = 0; m < 2; ++m) {
            p.metal.append({rect(p, x0, y0, x0 + 12, y0 + 150), m});
            p.metal.append({rect(p, x0 + 188, y0, x0 + 200, y0 + 150), m});
            for (int f = 0; f < 9; ++f) {
                const double fy = y0 + 4 + f * 16;
                p.metal.append({rect(p, x0 + 12, fy, x0 + 186, fy + 4), m});
                p.metal.append({rect(p, x0 + 14, fy + 8, x0 + 188, fy + 12), m});
            }
        }
        pad(p, 1, 3900, 600, 80);
        p.nets = {net("b", at(p, x0 + 194, y0 + 75), at(p, 3900, 600))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QVERIFY2(v.clean() || (r.nets[0].status == NetResult::Status::Failed && r.nets[0].reason.contains("cannot be left")),
                 qPrintable(describe(v)));
    }

    void anOrderedRunFailsWhereNegotiationSucceeds()
    {
        // Two rooms joined by a short corridor wide enough for one line of
        // either class, and by a long narrow one only the thin class fits.
        // The thin net is shorter and goes first: in order it takes the short
        // corridor and the wide net has no way; negotiated, it gives way.
        Problem p = problemOf(tech());
        p.options.threads = 1;
        const auto u = [&](double v) { return p.units(v); };
        const Box area{u(-70), u(-100), u(170), u(30)};
        const QVector<Box> free = {
            {u(-60), u(-20), u(0), u(20)},     // the left room
            {u(100), u(-20), u(160), u(20)},   // the right room
            {u(0), u(-4), u(100), u(4)},       // the short corridor, 8 µm
            {u(-52), u(-90), u(-48), u(-20)},  // the long one, 4 µm
            {u(-52), u(-90), u(154), u(-86)},
            {u(150), u(-90), u(154), u(-20)},
        };
        int w = 0;
        for (const Box& b : wallsAround(area, free)) {
            KeepOut k;
            k.name = QStringLiteral("wall %1").arg(++w);
            k.outline = polyOf(b);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        }
        p.tech.box = {-70, -100, 170, 30};
        p.tech.metals.resize(1);   // one metal
        p.tech.vias.clear();
        p.nets = {net("thin", at(p, -10, 0), at(p, 110, 0), 0), net("wide", at(p, -55, 10), at(p, 155, 10), 1)};

        Problem ordered = p;
        ordered.options.negotiate = false;
        Verification vo;
        const Result ro = routeAndCheck(ordered, &vo);
        QCOMPARE(ro.nets[0].status, NetResult::Status::Routed);
        QCOMPARE(ro.nets[1].status, NetResult::Status::Failed);
        QCOMPARE(ro.stopped, QStringLiteral("ordered"));

        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(r.passes.size() >= 2);
        QCOMPARE(r.stopped, QStringLiteral("converged"));
        // The thin net took the long way, below the rooms.
        bool low = false;
        for (const Run& run : r.nets[0].runs) low = low || run.a.y < u(-80) || run.b.y < u(-80);
        QVERIFY(low);
    }

    void aCrowdedRunSaysSoAndStops()
    {
        // Six nets through a corridor with room for two: crowded before the
        // run, stalled during it, and the four that do not fit reported.
        Problem p = problemOf(tech());
        p.tech.metals.resize(1);
        p.tech.vias.clear();
        const auto u = [&](double v) { return p.units(v); };
        const Box area{u(-60), u(-40), u(160), u(40)};
        const QVector<Box> free = {{u(-60), u(-40), u(0), u(40)}, {u(100), u(-40), u(160), u(40)}, {u(0), u(-5), u(100), u(5)}};
        for (const Box& b : wallsAround(area, free)) {
            KeepOut k;
            k.name = "wall";
            k.outline = polyOf(b);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        }
        p.tech.box = {-60, -40, 160, 40};
        for (int i = 0; i < 6; ++i) p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, -50, -30 + 12 * i), at(p, 150, -30 + 12 * i)));
        p.options.stallPasses = 3;
        p.options.passes = 30;
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QCOMPARE(r.failed(), 4);
        QVERIFY2(r.stopped == "stalled", qPrintable(r.stopped));
        QVERIFY(r.passes.size() < 30);
        QVERIFY(r.passes.last().cleanup);
        bool crowded = false;
        for (const NetResult& n : r.nets) crowded = crowded || n.reason.contains("too crowded");
        QVERIFY(crowded);
        // What did route is correct; the rest are its findings.
        int unroutable = 0;
        for (const Finding& f : v.findings) {
            QCOMPARE(f.kind, QStringLiteral("unroutable"));
            ++unroutable;
        }
        QCOMPARE(unroutable, 4);
        QVERIFY(!r.crowding.isEmpty());
    }

    void crowdingCountsEachMetalsTracks()
    {
        // Nets through a corridor on two metals, M2's lines 2 µm wide or 6:
        // at 6 M2 holds half as many tracks (2 + 2 µm against 6 + 2), so the
        // corridor is the more crowded.
        double use[2] = {0, 0};
        for (const int wide : {0, 1}) {
            Problem p = problemOf(tech(widthsJson(QJsonObject{{"M1", 2}, {"M2", wide ? 6 : 2}})));
            const auto u = [&](double v) { return p.units(v); };
            const Box area{u(-60), u(-40), u(160), u(40)};
            const QVector<Box> free = {{u(-60), u(-40), u(0), u(40)}, {u(100), u(-40), u(160), u(40)}, {u(0), u(-10), u(100), u(10)}};
            for (const Box& b : wallsAround(area, free)) {
                KeepOut k;
                k.name = "wall";
                k.outline = polyOf(b);
                k.letThrough = KeepOut::LetThrough::None;
                p.keepOuts.append(k);
            }
            p.tech.box = {-60, -40, 160, 40};
            for (int i = 0; i < 4; ++i) p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, -50, -30 + 60.0 * i / 4), at(p, 150, -30 + 60.0 * i / 4)));
            Router router(p);
            QVERIFY(router.prepare());
            for (const Crowding& c : router.crowding()) use[wide] = std::max(use[wide], c.use);
        }
        // (1.44 times; counted as tracks of M2's own width it would be 1.13)
        QVERIFY2(use[0] > 0 && use[1] > 1.3 * use[0], qPrintable(QStringLiteral("%1 %2").arg(use[0]).arg(use[1])));
    }

    void aStoppedRunIsCleanedUp()
    {
        // The black-box test's finding 4: stopped after its first pass, a
        // crowded run still routes its contested nets again around the
        // others, or reports them - nothing it calls routed is too near.
        Problem p = problemOf(tech());
        p.tech.metals.resize(1);
        p.tech.vias.clear();
        const auto u = [&](double v) { return p.units(v); };
        const Box area{u(-60), u(-40), u(160), u(40)};
        const QVector<Box> free = {{u(-60), u(-40), u(0), u(40)}, {u(100), u(-40), u(160), u(40)}, {u(0), u(-5), u(100), u(5)}};
        for (const Box& b : wallsAround(area, free)) {
            KeepOut k;
            k.name = "wall";
            k.outline = polyOf(b);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        }
        p.tech.box = {-60, -40, 160, 40};
        for (int i = 0; i < 6; ++i) p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, -50, -30 + 12 * i), at(p, 150, -30 + 12 * i)));
        Router router(p);
        QVERIFY(router.prepare());
        std::atomic_bool cancel{false};
        Progress progress;
        progress.cancel = &cancel;
        progress.pass = [&](const PassRow& row) {
            if (row.pass == 1 && !row.cleanup) cancel = true;
        };
        const Result r = router.run({}, {}, progress);
        QCOMPARE(r.stopped, QStringLiteral("cancelled"));
        QVERIFY(r.passes.last().cleanup);
        const Verification v = verify(router.problem(), r);
        for (const Finding& f : v.findings) QVERIFY2(f.kind == QLatin1String("unroutable"), qPrintable(f.text));
        QCOMPARE(r.routed() + r.failed(), 6);
    }

    void aRunStoppedAnywhereKeepsOnlyLegalRoutes()
    {
        // test_layout_routing's run past its timeout, which a loaded machine
        // stopped part way and kept two lines 1.75 µm apart (2 needed): the
        // same 24 nets on a 0.25 µm grid round the same chip, stopped after
        // each batch of nets in turn. Whenever it stops, what it keeps is
        // legal - only nets not routed are findings.
        QJsonObject o = techJson(2, 2, 0.25);
        o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 3}});
        o.insert("obstacles", QJsonArray{QJsonObject{{"name", "etch"}, {"layer", "30/0"}, {"clearance", 3}}});
        o.insert("area", QJsonObject{{"margin", 30}});
        o.remove("costs");
        Problem p = problemOf(tech(o));
        for (const auto& [x, y] : {std::pair{0.0, 50.0}, {100.0, 50.0}, {50.0, 0.0}, {50.0, 100.0}, {150.0, 50.0}}) pad(p, 0, x, y);
        p.metal.append({rect(p, 20, 70, 28, 78), 0});
        p.obstacles.append({rect(p, 70, 20, 80, 30), 0});
        for (int i = 0; i < 24; ++i)
            p.nets.append(net(QStringLiteral("m%1").arg(i), at(p, -20, -60 + 5 * i), at(p, 120, -60 + 5 * ((i * 7) % 24))));

        // The whole run first: how many batches it draws.
        int batches = 0;
        {
            Router router(p);
            QVERIFY(router.prepare());
            Progress progress;
            progress.batch = [&] { ++batches; };
            const Result r = router.run({}, {}, progress);
            const Verification v = verify(router.problem(), r);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            // Every net: a via's landing is tested where the via is, not
            // wherever a net's lines on two metals share a cell.
            QCOMPARE(r.routed(), 24);
        }
        QVERIFY(batches > 40);
        // Every third batch of the first two passes, where the clean-up has
        // the most to do (stopped after batch 25 the run kept the finding
        // above; after 40, a line 1.75 µm from a via's landing).
        // QUCS_ROUTER_STOPS="1-168" stops at each batch of a range instead.
        int first = 1, last = 48, step = 3;
        const QStringList range = qEnvironmentVariable("QUCS_ROUTER_STOPS").split('-');
        if (range.size() == 2) {
            first = std::max(1, range.at(0).toInt());
            last = std::min(batches, range.at(1).toInt());
            step = 1;
        }
        QList<int> stops;
        for (int stopAt = first; stopAt <= last; stopAt += step) stops << stopAt;
        // (Under the sanitizers the first batch and the two that found the
        // faults, 25 and 40: the sixteen runs, each to its batch, went past
        // QtTest's 900 s on CI's sanitized Linux job.)
        bool sanitized = qEnvironmentVariableIsSet("QUCS_TEST_SLOW");
#if defined(__SANITIZE_ADDRESS__)
        sanitized = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
        sanitized = true;
#endif
#endif
        if (sanitized && range.size() != 2) stops = {1, 25, 40};
        for (const int stopAt : std::as_const(stops)) {
            Router router(p);
            QVERIFY(router.prepare());
            std::atomic_bool cancel{false};
            int seen = 0;
            Progress progress;
            progress.cancel = &cancel;
            progress.batch = [&] {
                if (++seen == stopAt) cancel = true;
            };
            const Result r = router.run({}, {}, progress);
            QCOMPARE(r.stopped, QStringLiteral("cancelled"));
            const Verification v = verify(router.problem(), r);
            for (const Finding& f : v.findings)
                QVERIFY2(f.kind == QLatin1String("unroutable"), qPrintable(QStringLiteral("stopped after batch %1 of %2: %3").arg(stopAt).arg(batches).arg(f.text)));
            QCOMPARE(r.routed() + r.failed(), 24);
        }
    }

    void aNetGoesCornerToCornerOnADiagonal()
    {
        // One metal taking diagonals, nothing between (0, 0) and (100, 100):
        // one diagonal run, its length within a grid of 100 √2, its edges at
        // 0°, 45° or 90°, and the check clean.
        QJsonObject o = diagonalJson({"M1"});
        QJsonArray ms = o.value("metals").toArray();
        QJsonObject m1 = ms.at(0).toObject();
        m1.insert("direction", "any");
        ms[0] = m1;
        o.insert("metals", ms);
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 100);
        p.nets = {net("d", at(p, 0, 0), at(p, 100, 100))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        const NetResult& d = r.nets.at(0);
        QCOMPARE(diagonalRuns(d), 1);
        QVERIFY(d.vias.isEmpty());
        QVERIFY2(std::abs(p.um(d.length) - 100 * std::numbers::sqrt2) <= 1.0 + 1e-9, qPrintable(QString::number(p.um(d.length))));
        for (const Run& run : d.runs) {
            QVERIFY(edgesAt45(run.outline()));
            if (run.diagonal()) QVERIFY(run.chamfer > 0);   // the octagon pen: as wide across as the line
        }
    }

    // One metal, 'any' way, taking diagonals (and the costs given).
    static Problem oneDiagonalMetal(const QJsonObject& costs = {}, double minDiagonal = 0, char direction = 0)
    {
        QJsonObject o = diagonalJson({"M1"}, 2, 2, 1, costs);
        QJsonArray ms;
        QJsonObject m1 = o.value("metals").toArray().at(0).toObject();
        m1.insert("direction", direction == 'h' ? "h" : "any");
        ms.append(m1);
        o.insert("metals", ms);
        o.insert("vias", QJsonArray{});
        if (minDiagonal > 0) o.insert("min_diagonal", minDiagonal);
        return problemOf(tech(o));
    }

    void aDiagonalBusPacksAtItsPitch()
    {
        // Four nets at 45° side by side, 7 µm apart along x: 4.95 µm apart
        // across, 2.95 µm between lines 2 µm wide that need 2 (pads 2.5 µm,
        // 2.18 µm from the next line). Tested as the
        // pen swept, each runs one diagonal the whole way (tested as the
        // squares at the cells round each step, as the first phase did, a
        // line saw less than 2 µm to its neighbour and they could not).
        Problem p = oneDiagonalMetal();
        p.tech.grid = 0.5;
        for (int i = 0; i < 4; ++i) {
            pad(p, 0, 7 * i, 0, 2.5);
            pad(p, 0, 7 * i + 60, 60, 2.5);
            p.nets.append(net(QStringLiteral("b%1").arg(i), at(p, 7 * i, 0), at(p, 7 * i + 60, 60)));
        }
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 4);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        for (const NetResult& x : r.nets) {
            Coord longest = 0;
            for (const Run& run : x.runs)
                if (run.diagonal()) longest = std::max(longest, std::abs(run.b.x - run.a.x));
            QVERIFY2(p.um(longest) >= 50, qPrintable(QString::number(p.um(longest))));
        }
    }

    void aKeptDiagonalIsTestedAsItsMoves()
    {
        // A route kept from a run before (its key the net's) that runs at 45°
        // through a keep-out: its cells on that metal are not what it draws -
        // its moves are, and they are not clear: routed again, round it.
        Problem p = oneDiagonalMetal();
        pad(p, 0, 0, 0, 4);
        pad(p, 0, 40, 40, 4);
        KeepOut wall;
        wall.name = "wall";
        wall.outline = rect(p, 18, 21, 22, 25);
        wall.letThrough = KeepOut::LetThrough::None;
        p.keepOuts.append(wall);
        p.nets = {net("d", at(p, 0, 0), at(p, 40, 40))};
        Router router(p);
        QVERIFY(router.prepare());
        Kept k;
        k.net = "d";
        k.route.status = NetResult::Status::Routed;
        k.route.key = router.keyOf(0);
        k.route.runs = {Run{0, {0, 0}, {p.units(40), p.units(40)}, p.units(2), Coord(std::floor(2000 * (1 - std::numbers::sqrt2 / 2))), true, true}};
        for (int c = 0; c <= 40; ++c) k.route.cells.append((quint64(0) << 60) | (quint64(Coord(c) + (Coord(1) << 29)) << 30) | quint64(Coord(c) + (Coord(1) << 29)));
        const Result r = router.run({}, {k});
        QCOMPARE(r.nets.at(0).status, NetResult::Status::Routed);   // not kept
        const Verification v = verify(router.problem(), r);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aCornerIsChamferedWhenA45BendPays()
    {
        // An L of a corridor 10 µm wide: with bend45 a little of bend the
        // corner is cut at 45°; with bend45 far more, it is not.
        for (const double bend45 : {0.5, 40.0}) {
            Problem p = oneDiagonalMetal(QJsonObject{{"bend", 4}, {"bend45", bend45}});
            const auto u = [&](double v) { return p.units(v); };
            const Box area{u(-40), u(-40), u(140), u(140)};
            for (const Box& b : wallsAround(area, {{u(-40), u(-5), u(105), u(5)}, {u(95), u(-5), u(105), u(140)}})) {
                KeepOut k;
                k.name = "wall";
                k.outline = polyOf(b);
                k.letThrough = KeepOut::LetThrough::None;
                p.keepOuts.append(k);
            }
            p.tech.box = {-40, -40, 140, 140};
            pad(p, 0, 0, 0, 4);
            pad(p, 0, 100, 100, 4);
            p.nets = {net("l", at(p, 0, 0), at(p, 100, 100))};
            Verification v;
            const Result r = routeAndCheck(p, &v);
            QCOMPARE(r.routed(), 1);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            if (bend45 < 1) QVERIFY(diagonalRuns(r.nets.at(0)) >= 1);
            else QCOMPARE(diagonalRuns(r.nets.at(0)), 0);
        }
    }

    void aDiagonalCutsNoCorner()
    {
        // Two dots beside the diagonal step (10, 10) - (11, 11): its two ends
        // free, the cells beside it not. Along it the line (2 µm, its octagon
        // pen 1.0005 µm from its middle across) would come 0.99 µm from each:
        // into them. The step is not taken; the line goes round.
        Problem p = oneDiagonalMetal();
        for (const QVector<double>& d : {QVector<double>{11.2, 9.2, 11.8, 9.8}, QVector<double>{9.2, 11.2, 9.8, 11.8}}) {
            KeepOut k;
            k.name = "dot";
            k.outline = rect(p, d[0], d[1], d[2], d[3]);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        }
        pad(p, 0, 0, 0, 2);
        pad(p, 0, 21, 21, 2);
        p.nets = {net("d", at(p, 0, 0), at(p, 21, 21))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aFanOutTakesDiagonals()
    {
        // 16 pads 10 µm apart into a channel at 4 µm: diagonals, every edge at
        // 0°, 45° or 90°, the check clean.
        Problem p = oneDiagonalMetal();
        for (int i = 0; i < 16; ++i) {
            pad(p, 0, 10 * i, 0, 4);
            pad(p, 0, 45 + 4 * i, 80, 2);
            p.nets.append(net(QStringLiteral("f%1").arg(i), at(p, 10 * i, 0), at(p, 45 + 4 * i, 80)));
        }
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 16);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        int diagonal = 0;
        for (const NetResult& x : r.nets) {
            diagonal += diagonalRuns(x) > 0;
            for (const Run& run : x.runs) QVERIFY(edgesAt45(run.outline()));
        }
        QVERIFY2(diagonal >= 12, qPrintable(QString::number(diagonal)));
    }

    void noDiagonalIsShorterThanTheRule()
    {
        // min_diagonal 5 µm on a 1 µm grid: no diagonal run under 5 µm.
        Problem p = oneDiagonalMetal({}, 5);
        for (int i = 0; i < 16; ++i) {
            pad(p, 0, 10 * i, 0, 4);
            pad(p, 0, 45 + 4 * i, 80, 2);
            p.nets.append(net(QStringLiteral("f%1").arg(i), at(p, 10 * i, 0), at(p, 45 + 4 * i, 80)));
        }
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 16);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        int diagonal = 0;
        for (const NetResult& x : r.nets)
            for (const Run& run : x.runs)
                if (run.diagonal()) {
                    ++diagonal;
                    QVERIFY2(std::numbers::sqrt2 * p.um(std::abs(run.b.x - run.a.x)) >= 5 - 1e-9, qPrintable(QString::number(p.um(std::abs(run.b.x - run.a.x)))));
                }
        QVERIFY(diagonal > 0);
    }

    void aShortDiagonalNoStaircaseClearsIsNotKept()
    {
        // A channel as wide as the line (2 µm) that jogs up a cell at 45°
        // between x = 10 and 11, its walls placed by the octagon pen's
        // chamfers (0.585 µm): the one diagonal step fits, a staircase either
        // way runs into a wall, and min_diagonal (3 µm) wants more than the
        // step's 1.41. Routed again along x and y there is no way either: the
        // net is reported as not routed, and no diagonal under the rule is
        // left in what is drawn.
        Problem p = oneDiagonalMetal({}, 3);
        const auto wall = [&](std::initializer_list<std::pair<double, double>> pts) {
            KeepOut k;
            k.name = "wall";
            for (const auto& [x, y] : pts) k.outline.push_back(Pt{p.units(x), p.units(y)});
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        };
        // (rectangles, each touching the diagonal's sweep at an edge or a
        // corner; a slanted one would be held as boxes a little larger)
        wall({{-5, -5}, {10.415, -5}, {10.415, 9}, {-5, 9}});
        wall({{11.415, -5}, {30, -5}, {30, 10}, {11.415, 10}});
        wall({{-5, 11}, {9.585, 11}, {9.585, 30}, {-5, 30}});
        wall({{9.585, 12}, {30, 12}, {30, 30}, {9.585, 30}});
        p.tech.box = {-5, -5, 30, 30};
        p.nets = {net("j", at(p, 0, 10), at(p, 20, 11))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        for (const Finding& f : v.findings) QVERIFY2(f.kind == QLatin1String("unroutable"), qPrintable(f.text));
        QCOMPARE(r.nets.at(0).status, NetResult::Status::Failed);
        QVERIFY2(r.nets.at(0).reason.contains("shorter than min_diagonal"), qPrintable(r.nets.at(0).reason));
        QVERIFY(r.nets.at(0).runs.isEmpty());
        // The check finds such a run, drawn by hand.
        Result drawn;
        NetResult x;
        x.status = NetResult::Status::Routed;
        const Coord pen = Coord(std::floor(2000 * (1 - std::numbers::sqrt2 / 2)));
        x.runs = {Run{0, {0, p.units(10)}, {p.units(10), p.units(10)}, p.units(2), pen, true, false},
                  Run{0, {p.units(10), p.units(10)}, {p.units(11), p.units(11)}, p.units(2), pen},
                  Run{0, {p.units(11), p.units(11)}, {p.units(20), p.units(11)}, p.units(2), pen, false, true}};
        drawn.nets = {x};
        bool found = false;
        for (const Finding& f : verify(p, drawn).findings) found = found || f.kind == QLatin1String("diagonal");
        QVERIFY(found);
    }

    void aPreferredDirectionStillLeads()
    {
        // An h metal with diagonals: a long net runs mostly along x, at 45°
        // only to change track.
        Problem p = oneDiagonalMetal({}, 0, 'h');
        pad(p, 0, 0, 0, 4);
        pad(p, 0, 200, 20, 4);
        p.nets = {net("h", at(p, 0, 0), at(p, 200, 20))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        Coord along = 0, all = 0;
        for (const Run& run : r.nets.at(0).runs) {
            const Coord len = run.diagonal() ? Coord(std::llround(std::numbers::sqrt2 * double(std::abs(run.b.x - run.a.x)))) : std::abs(run.b.x - run.a.x) + std::abs(run.b.y - run.a.y);
            all += len;
            if (!run.diagonal() && run.a.y == run.b.y) along += len;
        }
        QVERIFY2(double(along) >= 0.8 * double(all), qPrintable(QStringLiteral("%1 of %2").arg(along).arg(all)));
    }

    void theCheckMeasuresADiagonal()
    {
        // Diagonals drawn by hand: one too thin (its pen's corners cut by half
        // its width: √2 µm across), and two nets' 0.12 µm apart across
        // (centres 3 µm apart along x): the check finds the width and the
        // spacing. Drawn rightly (the router's pen, 2.24 µm apart): clean.
        QJsonObject o = diagonalJson({"M1"});
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.W.1"}, {"type", "width"}, {"layer", "M1"}, {"min", 2}}});
        const Coord pen = Coord(std::floor(2000 * (1 - std::numbers::sqrt2 / 2)));
        for (const double apart : {3.0, 7.0}) {
            Problem p = problemOf(tech(o));
            for (const auto& [x, y] : {std::pair{0.0, 0.0}, {40.0, 40.0}, {100.0, 0.0}, {140.0, 40.0}, {100.0 + apart, 0.0}, {140.0 + apart, 40.0}}) pad(p, 0, x, y, 2);
            p.nets = {net("thin", at(p, 0, 0), at(p, 40, 40)), net("a", at(p, 100, 0), at(p, 140, 40)), net("b", at(p, 100 + apart, 0), at(p, 140 + apart, 40))};
            const auto diag = [&](double x0, double y0, double x1, double y1, Coord chamfer) {
                NetResult x;
                x.status = NetResult::Status::Routed;
                x.runs = {Run{0, {p.units(x0), p.units(y0)}, {p.units(x1), p.units(y1)}, p.units(2), chamfer}};
                return x;
            };
            Result r;
            r.nets = {diag(0, 0, 40, 40, apart < 5 ? p.units(1) : pen), diag(100, 0, 140, 40, pen), diag(100 + apart, 0, 140 + apart, 40, pen)};
            const Verification v = verify(p, r);
            if (apart > 5) {
                QVERIFY2(v.clean(), qPrintable(describe(v)));
                continue;
            }
            bool width = false, spacing = false;
            for (const Finding& f : v.findings) {
                width = width || (f.kind == QLatin1String("width") && f.net == QLatin1String("thin"));
                spacing = spacing || (f.kind == QLatin1String("spacing") && f.net == QLatin1String("a") && f.other == QLatin1String("b"));
            }
            QVERIFY2(width && spacing, qPrintable(describe(v)));
        }
    }

    void fillsAt45DegreesAreClean()
    {
        // Routes drawn by hand with the octagon pen, as the fuzzer found
        // them: a tail of two short runs 4 µm wide whose chamfers the
        // notch closing rounded into slivers a nanometre thick (seed 19), and
        // a branch leaving a straight run at 45° whose wedge the closing
        // filled with a 22.5° spike (seed 48). Every fill has its edges at
        // 0°, 45° or 90° and is thicker than the rounding.
        for (const double notch : {2.0, 3.0}) {
        QJsonObject o = diagonalJson({"M1"}, 2, 2, 0.5);
        o.insert("spacing", QJsonObject{{"same_layer", 3}, {"to_metal", 3}, {"to_terminal", 3}, {"notch", notch}});
        QJsonArray cls = o.value("classes").toArray();
        cls[1] = QJsonObject{{"name", "wide"}, {"width", 4}};
        o.insert("classes", cls);
        Problem p = problemOf(tech(o));
        p.nets = {net("tail", at(p, 15, 4.5), at(p, 69, 5)), net("branch", at(p, 30, 120), at(p, -13, 152))};
        p.nets[0].netClass = 1;
        p.nets[1].terminals.append(at(p, 10, 120));
        const auto run = [&](double x0, double y0, double x1, double y1, double w) {
            Run r{0, {p.units(x0), p.units(y0)}, {p.units(x1), p.units(y1)}, p.units(w), Coord(std::floor(double(p.units(w)) * (1 - std::numbers::sqrt2 / 2)))};
            return r;
        };
        Result r;
        NetResult tail, branch;
        tail.status = branch.status = NetResult::Status::Routed;
        tail.runs = {run(15.5, 5, 69, 5, 4), run(15.5, 5, 15, 5, 4), run(15, 5, 15, 4.5, 4)};
        branch.runs = {run(30, 120, 10, 120, 2), run(19, 120, -13, 152, 2)};
        r.nets = {tail, branch};
        fillNotches(p, &r);
        int fills = 0;
        for (const NetResult& x : r.nets)
            for (const auto& [metal, poly] : x.fills) {
                ++fills;
                QVERIFY2(edgesAt45(poly), qPrintable(QStringLiteral("a fill with an edge off 0°, 45° and 90°")));
                double perimeter = 0;
                for (std::size_t i = 0; i < poly.size(); ++i)
                    perimeter += std::hypot(double(poly[(i + 1) % poly.size()].x - poly[i].x), double(poly[(i + 1) % poly.size()].y - poly[i].y));
                QVERIFY2(std::abs(area2(poly)) / perimeter >= 2, qPrintable(QStringLiteral("a fill %1 units thick").arg(std::abs(area2(poly)) / perimeter)));
            }
        QVERIFY(fills >= 1);   // (the branch's wedge, filled cleanly)
        }
    }

    void aDiagonalOnAnHMetalPaysItsWrongWayShare()
    {
        // 100 µm along y between two pads on M1, an h metal taking diagonals,
        // under the v metal M2 (wrong way 3, a via 30, a diagonal 0.75): at
        // 45° each step is half the wrong way, 1.06 (1 + 3) / 2 a cell up, so
        // up on M2 and down again (100 + 2 vias, 160) is cheaper than a
        // zigzag on M1 (about 212). Charged no wrong way, the zigzag (about
        // 106) would win.
        Problem p = problemOf(tech(diagonalJson({"M1"}, 2, 2, 1, QJsonObject{{"via", 30}, {"diagonal", 0.75}})));
        pad(p, 0, 0, 0, 4);
        pad(p, 0, 0, 100, 4);
        p.nets = {net("up", at(p, 0, 0), at(p, 0, 100))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(usesMetal(r.nets.at(0), 1));
        Coord slanted = 0;
        for (const Run& run : r.nets.at(0).runs)
            if (run.diagonal()) slanted += std::abs(run.b.y - run.a.y);
        QVERIFY2(p.um(slanted) < 20, qPrintable(QString::number(p.um(slanted))));
    }

    void aDiagonalCheaperThanAStraightStepIsRefused()
    {
        // 'diagonal' under √2/2: a step at 45° would cost less than one along
        // x, and the octile estimate would overestimate. Refused; √2/2 itself
        // is taken.
        for (const double cost : {0.6, 0.71}) {
            QString error;
            readTechnology(diagonalJson({"M1"}, 2, 2, 1, QJsonObject{{"diagonal", cost}}), &error);
            QVERIFY2(error.isEmpty() == (cost > std::numbers::sqrt2 / 2), qPrintable(QStringLiteral("%1: %2").arg(cost).arg(error)));
            if (!error.isEmpty()) QVERIFY(error.contains("diagonal"));
        }
    }

    void aGridCoarserThanTheLineTakesNoDiagonals()
    {
        // A grid of 3 µm under a line of 2: a step at 45° crosses cells the
        // squares at its ends do not cover, and the pen would leave gaps
        // between its moves' tests. No diagonals there; routed along x and
        // y, clean.
        Problem p = oneDiagonalMetal();
        p.tech.grid = 3;
        pad(p, 0, 0, 0, 4);
        pad(p, 0, 60, 60, 4);
        p.nets = {net("d", at(p, 0, 0), at(p, 60, 60))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(diagonalRuns(r.nets.at(0)), 0);
    }

    void aNetWithAShortDiagonalIsRoutedAgainAlongXAndY()
    {
        // The channel of aShortDiagonalNoStaircaseClearsIsNotKept, with a
        // detour round it 4 µm wide: the jog's one diagonal step is under
        // min_diagonal and no staircase clears it, so the net is routed again
        // along x and y - round the detour, no diagonal at all - and the note
        // says so.
        Problem p = oneDiagonalMetal({}, 3);
        const auto u = [&](double v) { return p.units(v); };
        const Box area{u(-16), u(5), u(42), u(49)};
        const QVector<Box> free{{u(-16), u(9), u(9.585), u(11)},    {u(9.585), u(9), u(10.415), u(12)}, {u(10.415), u(9), u(11.415), u(12)},
                                {u(11.415), u(10), u(42), u(12)},   {u(-16), u(9), u(-12), u(49)},      {u(-16), u(45), u(42), u(49)},
                                {u(38), u(10), u(42), u(49)}};
        for (const Box& b : wallsAround(area, free)) {
            KeepOut k;
            k.name = "wall";
            k.outline = polyOf(b);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        }
        p.tech.box = {-16, 5, 42, 49};
        p.nets = {net("j", at(p, 0, 10), at(p, 20, 11))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(diagonalRuns(r.nets.at(0)), 0);
        QVERIFY2(p.um(r.nets.at(0).length) > 100, qPrintable(QString::number(p.um(r.nets.at(0).length))));
        QVERIFY2(r.notes.join(' ').contains("routed again along x and y"), qPrintable(r.notes.join('\n')));
    }

    void aStaircaseTakesTheOtherOrderWhereTheFirstIsBlocked()
    {
        // A channel along x that jogs up a cell at 45°, its 1.41 µm step
        // under min_diagonal (3): along x first (through (11, 10)) runs into
        // the wall below right, up first (through (10, 11)) is clear. The step is
        // made a staircase up first, in the route itself: not routed again.
        Problem p = oneDiagonalMetal(QJsonObject{{"bend", 4}, {"bend45", 0.5}}, 3);
        const auto wall = [&](double x0, double y0, double x1, double y1) {
            KeepOut k;
            k.name = "wall";
            k.outline = rect(p, x0, y0, x1, y1);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        };
        // (back from the staircase's bends by more than its chamfers, so
        // the fills squaring them fit)
        wall(-5, -5, 10.415, 9);
        wall(11.9, -5, 30, 10);
        wall(-5, 11, 8.5, 30);
        wall(9.585, 12, 30, 30);
        p.tech.box = {-5, -5, 30, 30};
        p.nets = {net("j", at(p, 0, 10), at(p, 20, 11))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QVERIFY2(r.routed() == 1, qPrintable(r.nets.at(0).reason + QStringLiteral(" | ") + r.notes.join(' ')));
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(diagonalRuns(r.nets.at(0)), 0);
        QVERIFY2(!r.notes.join(' ').contains("routed again along x and y"), qPrintable(r.notes.join('\n')));
    }

    void keptDiagonalRoutesStayKept()
    {
        // The fan-out routed, then routed again with every route kept: each
        // is still clear, so each is kept as it was.
        Problem p = oneDiagonalMetal();
        for (int i = 0; i < 8; ++i) {
            pad(p, 0, 10 * i, 0, 4);
            pad(p, 0, 25 + 4 * i, 60, 2);
            p.nets.append(net(QStringLiteral("f%1").arg(i), at(p, 10 * i, 0), at(p, 25 + 4 * i, 60)));
        }
        Router router(p);
        QVERIFY(router.prepare());
        const Result first = router.run();
        QCOMPARE(first.routed(), 8);
        QVector<Kept> keep;
        for (int n = 0; n < first.nets.size(); ++n) keep.append({p.nets.at(n).name, first.nets.at(n)});
        int slanted = 0;
        for (const NetResult& x : first.nets) slanted += diagonalRuns(x) > 0;
        QVERIFY(slanted >= 4);
        const Result again = router.run({}, keep);
        for (int n = 0; n < again.nets.size(); ++n) {
            QVERIFY2(again.nets.at(n).status == NetResult::Status::Kept, qPrintable(p.nets.at(n).name));
            QCOMPARE(again.nets.at(n).runs.size(), first.nets.at(n).runs.size());
        }
    }

    void aKeptDiagonalsSideCellsAreTestedAgain()
    {
        // A route kept from a run before at 45° from (0, 0) to (21, 21) past
        // the two dots of aDiagonalCutsNoCorner: the squares at the step's
        // ends are clear of them, the cells beside it are not (and the line
        // goes into both). Not kept: routed again, round them.
        Problem p = oneDiagonalMetal();
        for (const QVector<double>& d : {QVector<double>{11.2, 9.2, 11.8, 9.8}, QVector<double>{9.2, 11.2, 9.8, 11.8}}) {
            KeepOut k;
            k.name = "dot";
            k.outline = rect(p, d[0], d[1], d[2], d[3]);
            k.letThrough = KeepOut::LetThrough::None;
            p.keepOuts.append(k);
        }
        pad(p, 0, 0, 0, 2);
        pad(p, 0, 21, 21, 2);
        p.nets = {net("d", at(p, 0, 0), at(p, 21, 21))};
        Router router(p);
        QVERIFY(router.prepare());
        Kept k;
        k.net = "d";
        k.route.status = NetResult::Status::Routed;
        k.route.key = router.keyOf(0);
        k.route.runs = {Run{0, {0, 0}, {p.units(21), p.units(21)}, p.units(2), Coord(std::floor(2000 * (1 - std::numbers::sqrt2 / 2))), true, true}};
        for (int c = 0; c <= 21; ++c) k.route.cells.append((quint64(0) << 60) | (quint64(Coord(c) + (Coord(1) << 29)) << 30) | quint64(Coord(c) + (Coord(1) << 29)));
        const Result r = router.run({}, {k});
        QCOMPARE(r.nets.at(0).status, NetResult::Status::Routed);   // not kept
        const Verification v = verify(router.problem(), r);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aDiagonalsFreeEndsAreSquare()
    {
        // Pads 1 µm across under a line of 2 at 45°, a width rule of 2: the
        // line's ends at the pads are squares (the octagon pen alone would
        // taper off them, narrower than the rule across its chamfers), drawn
        // and so checked clean.
        QJsonObject o = diagonalJson({"M1"});
        QJsonArray ms;
        QJsonObject m1 = o.value("metals").toArray().at(0).toObject();
        m1.insert("direction", "any");
        ms.append(m1);
        o.insert("metals", ms);
        o.insert("vias", QJsonArray{});
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.W.1"}, {"type", "width"}, {"layer", "M1"}, {"min", 2}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 1);
        pad(p, 0, 40, 40, 1);
        p.nets = {net("d", at(p, 0, 0), at(p, 40, 40))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        int squares = 0;
        for (const Run& run : r.nets.at(0).runs) squares += run.outlines().size() - 1;
        QCOMPARE(squares, 2);
    }

    void anotherNetKeepsClearOfADiagonalsSquareEnd()
    {
        // A diagonal from a pad 1 µm across, its end a square 2 µm across
        // at (0, 0); a thin net (0.5 µm, no diagonals on a grid of 1) whose
        // one bend would be at (-3, -2). That bend's corner is 1.9 µm from
        // the square's corner - under the spacing of 2 - and 2.2 µm from the
        // octagon pen's chamfer: the square, not the pen alone, must keep it
        // away (else the two are found too near only once routed, and one is
        // left unrouted). A wall leaves no other way with one bend.
        QJsonObject o = diagonalJson({"M1"});
        QJsonObject m1 = o.value("metals").toArray().at(0).toObject();
        m1.insert("direction", "any");
        o.insert("metals", QJsonArray{m1});
        o.insert("vias", QJsonArray{});
        QJsonArray cls = o.value("classes").toArray();
        cls.append(QJsonObject{{"name", "thin"}, {"width", 0.5}});
        o.insert("classes", cls);
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 1);
        pad(p, 0, 40, 40, 1);
        pad(p, 0, -20, -2, 0.5);
        pad(p, 0, -3, -20, 0.5);
        KeepOut wall;
        wall.name = "wall";
        wall.outline = rect(p, -25, -25, -5.5, -4.5);
        wall.letThrough = KeepOut::LetThrough::None;
        p.keepOuts.append(wall);
        p.nets = {net("d", at(p, 0, 0), at(p, 40, 40)), net("e", at(p, -20, -2), at(p, -3, -20), 2)};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(diagonalRuns(r.nets.at(0)), 1);
        int capped = 0;
        for (const Run& run : r.nets.at(0).runs) capped += run.capA + run.capB;
        QCOMPARE(capped, 2);
    }

    void aBranchOnARunsMiddleIsNoFreeEnd()
    {
        // A net of three pads at 45°: where one run ends on another's middle
        // it is joined there, no square drawn; an end on no other run has
        // its square.
        Problem p = oneDiagonalMetal();
        pad(p, 0, 0, 0, 4);
        pad(p, 0, 60, 60, 4);
        pad(p, 0, 60, 20, 4);
        Net three = net("t", at(p, 0, 0), at(p, 60, 60));
        three.terminals.append(at(p, 60, 20));
        p.nets = {three};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        const auto onRun = [](const Pt& q, const Run& run) {
            const double cross = double(q.x - run.a.x) * double(run.b.y - run.a.y) - double(q.y - run.a.y) * double(run.b.x - run.a.x);
            return cross == 0 && q.x >= std::min(run.a.x, run.b.x) && q.x <= std::max(run.a.x, run.b.x) && q.y >= std::min(run.a.y, run.b.y)
                   && q.y <= std::max(run.a.y, run.b.y);
        };
        const QVector<Run>& runs = r.nets.at(0).runs;
        int middles = 0;
        for (const Run& run : runs) {
            if (run.chamfer <= 0) continue;
            for (const auto& [end, cap] : {std::pair{run.a, run.capA}, std::pair{run.b, run.capB}}) {
                bool joined = false, middle = false;
                for (const Run& other : runs)
                    if (&other != &run && onRun(end, other)) {
                        joined = true;
                        middle = middle || (end != other.a && end != other.b);
                    }
                QCOMPARE(cap, !joined);
                middles += middle;
            }
        }
        QVERIFY(middles >= 1);
    }

    void shapesWhoseBoxesMeetAreNotJoined()
    {
        // A net drawn by hand as two runs at 45°, (0, 0) - (10, 10) and
        // (10, 0) - (20, 10): their boxes overlap, their lines are 7 µm
        // apart. Not joined: the net is open.
        QJsonObject o = diagonalJson({"M1"});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 2);
        pad(p, 0, 20, 10, 2);
        p.nets = {net("o", at(p, 0, 0), at(p, 20, 10))};
        const Coord pen = Coord(std::floor(2000 * (1 - std::numbers::sqrt2 / 2)));
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {0, 0}, {p.units(10), p.units(10)}, p.units(2), pen, true, true}, Run{0, {p.units(10), 0}, {p.units(20), p.units(10)}, p.units(2), pen, true, true}};
        Result r;
        r.nets = {x};
        bool open = false;
        for (const Finding& f : verify(p, r).findings) open = open || f.kind == QLatin1String("open");
        QVERIFY(open);
    }

    void aSliverOfALineAt45IsNoRounding()
    {
        // A line at 45° drawn by hand 10 nm wide under a width rule of 2 µm:
        // a sliver, but ten times what an offset's rounding leaves - found.
        QJsonObject o = diagonalJson({"M1"});
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.W.1"}, {"type", "width"}, {"layer", "M1"}, {"min", 2}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 2);
        pad(p, 0, 40, 40, 2);
        p.nets = {net("thin", at(p, 0, 0), at(p, 40, 40))};
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {0, 0}, {p.units(40), p.units(40)}, 10, 2}};
        Result r;
        r.nets = {x};
        bool width = false;
        const Verification v = verify(p, r);
        for (const Finding& f : v.findings) width = width || f.kind == QLatin1String("width");
        QVERIFY2(width, qPrintable(describe(v)));
    }

    // One metal taking diagonals and a width rule of 3 µm, for the check's
    // width test on a plane with 45° runs, drawn by hand.
    static Problem widthAt45()
    {
        QJsonObject o = diagonalJson({"M1"}, 3, 2);
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.W.1"}, {"type", "width"}, {"layer", "M1"}, {"min", 3}}});
        return problemOf(tech(o));
    }

    // Width findings of \a x checked alone, whose place lies in \a where.
    static int widthFindingsIn(const Problem& p, const NetResult& x, const Box& where)
    {
        Result r;
        r.nets = {x};
        int n = 0;
        for (const Finding& f : verify(p, r).findings) n += f.kind == QLatin1String("width") && where.contains(f.at);
        return n;
    }

    void aNeckUnderTheRuleAt45IsFound()
    {
        // Two of a net's pads 6 µm across, 2 µm apart, joined by a neck 2 and
        // 10 nm narrower than the rule (3 µm), on a plane with a 45° run (to
        // the third pad): the neck is shorter than the rule, but no square
        // of the rule's side fits in the neck, whatever play the check allows
        // for rounding - found.
        for (const Coord under : {2, 10}) {
            Problem p = widthAt45();
            pad(p, 0, 0, 0);
            pad(p, 0, 8, 0);
            pad(p, 0, 20, 12, 4);
            p.nets = {net("n", at(p, 0, 0), at(p, 8, 0))};
            p.nets[0].terminals.append(at(p, 20, 12));
            const Coord ch = Coord(std::floor(3000 * (1 - std::numbers::sqrt2 / 2)));
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, {p.units(1), 0}, {p.units(7), 0}, p.units(3) - under, 0}, Run{0, {p.units(8), 0}, {p.units(20), p.units(12)}, 3000, ch, true, true}};
            QVERIFY2(widthFindingsIn(p, x, Box{p.units(3), p.units(-2), p.units(5), p.units(2)}) == 1, qPrintable(QString::number(under)));
        }
    }

    void aNarrowLWrappingAPadIsFound()
    {
        // Lines 1 µm wide round two sides of a pad 6 µm across, 1 µm from it,
        // under a width rule of 3 µm, on a plane with a 45° run: the L is
        // narrow from end to end. A square of the rule's side fits in the pad
        // inside its bounds, but holds none of it - found.
        Problem p = widthAt45();
        pad(p, 0, 3, 3);
        pad(p, 0, 30, 12, 4);
        p.nets = {net("n", at(p, 3, 3), at(p, 30, 12))};
        const Coord ch = Coord(std::floor(3000 * (1 - std::numbers::sqrt2 / 2)));
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {p.units(0.5), p.units(7.5)}, {p.units(7.5), p.units(7.5)}, p.units(1), 0}, Run{0, {p.units(7.5), p.units(7.5)}, {p.units(7.5), p.units(0.5)}, p.units(1), 0},
                  Run{0, {p.units(18), 0}, {p.units(30), p.units(12)}, 3000, ch, true, true}};
        QVERIFY(widthFindingsIn(p, x, Box{0, 0, p.units(8), p.units(8)}) >= 1);
    }

    void aFillBesideAChamferIsNoNarrowness()
    {
        // The fuzzer's seed 283 drawn by hand: a line 3 µm wide leaving a pad
        // (73 - 77, 75 - 79) at 45°, and the fill squaring the pad's corner
        // beside the line's chamfer (76.5 - 77, 74.378 - 75). A square of the
        // rule's side inside the metal holds the fill: no width finding.
        Problem p = widthAt45();
        p.metal.append({rect(p, 73, 75, 77, 79), 0});
        pad(p, 0, 74, 40, 3);
        p.nets = {net("n", at(p, 75, 77), at(p, 74, 40))};
        const Coord ch = Coord(std::floor(3000 * (1 - std::numbers::sqrt2 / 2)));
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {p.units(75), p.units(77)}, {p.units(75), p.units(75)}, 3000, ch}, Run{0, {p.units(75), p.units(75)}, {p.units(74), p.units(74)}, 3000, ch},
                  Run{0, {p.units(74), p.units(74)}, {p.units(74), p.units(40)}, 3000, ch}};
        x.fills = {{0, rect(p, 76.5, 74.378, 77, 75)}};
        QCOMPARE(widthFindingsIn(p, x, Box{p.units(70), p.units(70), p.units(80), p.units(80)}), 0);
    }

    void diagonalsOffChangeNothing()
    {
        // A technology that names no diagonals, and one that turns them off
        // by name: the same routes, keys and technology as read.
        QJsonObject off = techJson();
        QJsonArray ms = off.value("metals").toArray();
        for (int i = 0; i < ms.size(); ++i) {
            QJsonObject m = ms.at(i).toObject();
            m.insert("diagonals", false);
            ms[i] = m;
        }
        off.insert("metals", ms);
        QCOMPARE(technologyJson(tech(off)), technologyJson(tech()));
        // (none of the diagonals' keys either: the technology as read, and so
        // every net's key, as before)
        const QJsonObject read = technologyJson(tech());
        QVERIFY(!read.contains("min_diagonal") && !read.value("costs").toObject().contains("bend45") && !read.value("costs").toObject().contains("diagonal"));
        Result ra, rb;
        for (const QJsonObject& o : {techJson(), off}) {
            Problem p = problemOf(tech(o));
            for (int i = 0; i < 6; ++i) {
                pad(p, 0, 0, i * 20);
                pad(p, 0, 200, (5 - i) * 20);
                p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, 0, i * 20), at(p, 200, (5 - i) * 20)));
            }
            Router router(p);
            QVERIFY(router.prepare());
            (o == off ? rb : ra) = router.run();
        }
        for (int n = 0; n < 6; ++n) {
            QCOMPARE(ra.nets.at(n).runs.size(), rb.nets.at(n).runs.size());
            for (int k = 0; k < ra.nets.at(n).runs.size(); ++k) {
                QVERIFY(ra.nets.at(n).runs.at(k).a == rb.nets.at(n).runs.at(k).a && ra.nets.at(n).runs.at(k).b == rb.nets.at(n).runs.at(k).b);
                QCOMPARE(ra.nets.at(n).runs.at(k).chamfer, Coord(0));
            }
            QCOMPARE(ra.nets.at(n).key, rb.nets.at(n).key);
        }
    }

    void aGuideIsFollowed()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        Net n = net("g", at(p, 0, 0), at(p, 100, 0));
        n.guide = {{p.units(0), p.units(0)}, {p.units(0), p.units(40)}, {p.units(60), p.units(40)}};
        n.band = p.units(6);
        p.nets = {n};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // Up the guide to y = 40 and along it, not straight across.
        bool high = false;
        for (const Run& run : r.nets[0].runs) high = high || (run.a.y >= p.units(34) && run.b.y >= p.units(34) && run.a.x != run.b.x);
        QVERIFY(high);
    }

    void aNetMayGoIntoAKeepOutItsTerminalIsIn()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        KeepOut k;
        k.name = "device";
        k.outline = rect(p, -20, -20, 20, 20);
        p.keepOuts = {k};
        p.nets = {net("lead", at(p, 0, 0), at(p, 100, 0)), net("other", at(p, -60, 30), at(p, -60, -30))};
        pad(p, 0, -60, 30);
        pad(p, 0, -60, -30);
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(!v.notes.isEmpty());   // "lead goes into the keep-out device ... as it may"
        // Only its way in: the lead leaves the box eastwards, straight.
        QVERIFY(double(r.nets[0].length) / 1000 < 110);
    }

    void threeMetalsStackTheirVias()
    {
        QJsonObject o = techJson();
        o.insert("metals", QJsonArray{QJsonObject{{"name", "M1"}, {"layer", "1/0"}}, QJsonObject{{"name", "M2"}, {"layer", "2/0"}},
                                      QJsonObject{{"name", "M3"}, {"layer", "4/0"}}});
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}},
                                    QJsonObject{{"name", "V2"}, {"layer", "5/0"}, {"between", QJsonArray{"M2", "M3"}}, {"size", 2}, {"enclosure", 1}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.metals.size(), 3);
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        KeepOut k;
        k.name = "low";
        k.outline = rect(p, 40, -80, 60, 80);
        k.metals = {0, 1};
        p.keepOuts = {k};
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(usesMetal(r.nets[0], 2));
        QCOMPARE(viaCount(r), 4);
    }

    void manyPadsAreJoinedAsOneTree()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 80, 0);
        pad(p, 0, 80, 60);
        pad(p, 0, 0, 60);
        Net n = net("t", at(p, 0, 0), at(p, 80, 0));
        n.terminals.append(at(p, 80, 60));
        n.terminals.append(at(p, 0, 60));
        p.nets = {n};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // Three legs of a tree: some 80 + 60 + 80 µm, no more than a loop.
        QVERIFY(double(r.nets[0].length) / 1000 < 240);
    }

    void threadsDoNotChangeTheRoutes()
    {
        Problem p = problemOf(tech());
        for (int i = 0; i < 12; ++i) {
            pad(p, 0, 0, i * 20);
            pad(p, 0, 300, (11 - i) * 20);   // each crossing every other
            p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, 0, i * 20), at(p, 300, (11 - i) * 20)));
        }
        QList<QByteArray> answers;
        for (const int threads : {1, 4}) {
            Problem q = p;
            q.options.threads = threads;
            Verification v;
            const Result r = routeAndCheck(q, &v);
            QCOMPARE(r.routed(), 12);
            QVERIFY2(v.clean(), qPrintable(describe(v)));
            QByteArray a;
            for (const NetResult& n : r.nets)
                for (const Run& run : n.runs) a += QByteArray::number(run.metal) + ':' + QByteArray::number(run.a.x) + ',' + QByteArray::number(run.a.y) + '-'
                                                 + QByteArray::number(run.b.x) + ',' + QByteArray::number(run.b.y) + ';';
            answers << a;
        }
        QCOMPARE(answers[0], answers[1]);
    }

    void onlyWhatChangedIsRoutedAgain()
    {
        Problem p = problemOf(tech());
        for (int i = 0; i < 3; ++i) {
            pad(p, 0, 0, i * 100);
            pad(p, 0, 200, i * 100);
            p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, 0, i * 100), at(p, 200, i * 100)));
        }
        Router first(p);
        QVERIFY(first.prepare());
        const Result r1 = first.run();
        QCOMPARE(r1.routed(), 3);
        QVector<Kept> kept;
        for (int i = 0; i < 3; ++i) kept.append({p.nets[i].name, r1.nets[i]});

        // Net n1's pad moves; the others keep their routes.
        Problem q = p;
        q.metal[3] = {rect(q, 197, 107, 203, 113), 0};
        q.nets[1].terminals[1] = at(q, 200, 110);
        Router second(q);
        QVERIFY(second.prepare());
        QCOMPARE(second.keyOf(0), first.keyOf(0));
        QVERIFY(second.keyOf(1) != first.keyOf(1));
        {   // A terminal's mode alone, no shape moved: another key.
            Problem m = p;
            m.nets[2].terminals[1].mode = Terminal::Mode::Exact;
            Router third(m);
            QVERIFY(third.prepare());
            QCOMPARE(third.keyOf(0), first.keyOf(0));
            QVERIFY(third.keyOf(2) != first.keyOf(2));
        }
        const Result r2 = second.run({}, kept);
        QCOMPARE(r2.nets[0].status, NetResult::Status::Kept);
        QCOMPARE(r2.nets[2].status, NetResult::Status::Kept);
        QCOMPARE(r2.nets[1].status, NetResult::Status::Routed);
        QCOMPARE(r2.nets[0].runs.size(), r1.nets[0].runs.size());
        const Verification v = verify(second.problem(), r2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // Asked for by name, a kept net is routed again.
        const Result r3 = second.run({"n0"}, kept);
        QCOMPARE(r3.nets[0].status, NetResult::Status::Routed);
    }

    void verificationCatchesBrokenRoutes()
    {
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        pad(p, 0, 0, 30);
        pad(p, 0, 100, 30);
        pad(p, 0, 50, 60);   // a pad of no net
        KeepOut k;
        k.name = "hole";
        k.outline = rect(p, 40, -40, 60, -30);
        p.keepOuts = {k};
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0)), net("b", at(p, 0, 30), at(p, 100, 30))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result good = router.run();
        QCOMPARE(good.routed(), 2);
        QVERIFY(verify(router.problem(), good).clean());
        const auto kinds = [&](const Result& r) {
            QStringList k;
            for (const Finding& f : verify(router.problem(), r).findings) k << f.kind;
            return k;
        };
        const Coord w = p.units(2);
        {   // An open: a's runs cut in the middle.
            Result r = good;
            r.nets[0].runs = {Run{0, {0, 0}, {p.units(40), 0}, w}, Run{0, {p.units(60), 0}, {p.units(100), 0}, w}};
            QVERIFY2(kinds(r).contains("open"), qPrintable(kinds(r).join(',')));
        }
        {   // Too near: a piece of b 1.5 µm from a's line (2 needed), away from every pad.
            Result r = good;
            r.nets[1].runs.append(Run{0, {p.units(40), p.units(3.5)}, {p.units(60), p.units(3.5)}, w});
            const QStringList k = kinds(r);
            QVERIFY2(k.contains("spacing") && !k.contains("short"), qPrintable(k.join(',')));
        }
        {   // Touching it: a short between the two nets.
            Result r = good;
            r.nets[1].runs.append(Run{0, {p.units(40), p.units(1.5)}, {p.units(60), p.units(1.5)}, w});
            QVERIFY2(kinds(r).contains("short"), qPrintable(kinds(r).join(',')));
        }
        {   // Over another net's pad: a short.
            Result r = good;
            r.nets[0].runs.append(Run{0, {p.units(100), 0}, {p.units(100), p.units(30)}, w});
            QVERIFY2(kinds(r).contains("short"), qPrintable(kinds(r).join(',')));
        }
        {   // Near a pad of no net: metal.
            Result r = good;
            r.nets[1].runs.append(Run{0, {p.units(50), p.units(30)}, {p.units(50), p.units(55)}, w});
            QVERIFY2(kinds(r).contains("metal"), qPrintable(kinds(r).join(',')));
        }
        {   // Into the keep-out.
            Result r = good;
            r.nets[0].runs.append(Run{0, {p.units(50), 0}, {p.units(50), p.units(-35)}, w});
            QVERIFY2(kinds(r).contains("keep_out"), qPrintable(kinds(r).join(',')));
        }
        {   // Two vias 1 µm apart (2 needed).
            Result r = good;
            r.nets[0].vias = {ViaPlaced{0, {p.units(20), 0}}, ViaPlaced{0, {p.units(23), 0}}};
            QVERIFY2(kinds(r).contains("via_spacing"), qPrintable(kinds(r).join(',')));
        }
        {   // A net marked failed is a finding.
            Result r = good;
            r.nets[1].status = NetResult::Status::Failed;
            r.nets[1].reason = "test";
            QVERIFY2(kinds(r).contains("unroutable"), qPrintable(kinds(r).join(',')));
        }
    }

    void anObstacleIsCheckedOnTheShapesDrawn()
    {
        QJsonObject o = techJson();
        o.insert("obstacles", QJsonArray{QJsonObject{{"name", "heater"}, {"layer", "40/0"}, {"clearance", 5}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        p.obstacles.append({rect(p, 45, 3, 55, 20), 0});
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        QCOMPARE(r.routed(), 1);
        QVERIFY(verify(router.problem(), r).clean());
        // Straight through, 2 µm from it: a finding with its distance.
        Result bad = r;
        bad.nets[0].runs = {Run{0, {0, 0}, {p.units(100), 0}, p.units(2)}};
        const Verification v = verify(router.problem(), bad);
        QCOMPARE(v.findings.size(), 1);
        QCOMPARE(v.findings[0].kind, QStringLiteral("obstacle"));
        QCOMPARE(v.findings[0].measured, 2.0);
        QCOMPARE(v.findings[0].required, 5.0);
    }

    void theCellIsWrittenAndReadBack()
    {
        QTemporaryDir dir;
        const QString source = dir.filePath("chip.gds"), routed = dir.filePath("chip_routed.gds");
        // A source with pads on 1/0 in TOP.
        {
            gdstk::Library lib = {};
            lib.init("LIB", 1e-6, 1e-9);
            auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            top->init("TOP");
            for (const auto& c : {std::pair{0.0, 0.0}, {100.0, 0.0}, {50.0, -50.0}, {50.0, 50.0}}) {
                auto* poly = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
                *poly = gdstk::rectangle(gdstk::Vec2{c.first - 3, c.second - 3}, gdstk::Vec2{c.first + 3, c.second + 3}, gdstk::make_tag(1, 0));
                top->polygon_array.append(poly);
            }
            lib.cell_array.append(top);
            QCOMPARE(int(lib.write_gds(QFile::encodeName(source).constData(), 0, nullptr)), 0);
            lib.free_all();
        }
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        pad(p, 0, 50, -50);
        pad(p, 0, 50, 50);
        p.nets = {net("h", at(p, 0, 0), at(p, 100, 0)), net("v", at(p, 50, -50), at(p, 50, 50))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        QCOMPARE(r.routed(), 2);
        int expected = 0;
        QMap<quint32, int> perLayer;
        for (int n = 0; n < 2; ++n)
            for (const DrawnShape& s : drawnShapes(router.problem(), r.nets[n], n)) {
                ++expected;
                ++perLayer[s.layer.layer];
            }
        QVERIFY(perLayer.value(3) >= 2);   // the crossing's cuts

        const auto readBack = [&](const QString& file, int* polygons, int* placements, QMap<quint32, int>* layers) {
            gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
            gdstk::Library lib = gdstk::read_gds(QFile::encodeName(file).constData(), 0, 0, nullptr, &e);
            *polygons = *placements = -1;
            gdstk::Cell* cell = lib.get_cell("ROUTES");
            gdstk::Cell* top = lib.get_cell("TOP");
            if (cell && top) {
                *polygons = int(cell->polygon_array.count);
                *placements = 0;
                for (uint64_t i = 0; i < top->reference_array.count; ++i)
                    *placements += top->reference_array[i]->type == gdstk::ReferenceType::Cell && top->reference_array[i]->cell == cell;
                if (layers)
                    for (uint64_t i = 0; i < cell->polygon_array.count; ++i) ++(*layers)[gdstk::get_layer(cell->polygon_array[i]->tag)];
                QCOMPARE(int(top->polygon_array.count), 4);   // the source's own, untouched
            }
            lib.free_all();
        };
        Commit c;
        c.source = source;
        c.target = routed;
        CommitReport report = commitRoutes(c, router.problem(), r);
        QVERIFY2(report.ok, qPrintable(report.error));
        QVERIFY(!report.replaced);
        QVERIFY(report.placed);
        int polygons, placements;
        QMap<quint32, int> layers;
        readBack(routed, &polygons, &placements, &layers);
        QCOMPARE(polygons, expected);
        QCOMPARE(placements, 1);
        QCOMPARE(layers, perLayer);
        QVERIFY(QFileInfo::exists(source));

        // Again, over the routed file, one net only: replaced, placed once.
        c.source = c.target = routed;
        c.nets = {"h"};
        report = commitRoutes(c, router.problem(), r);
        QVERIFY2(report.ok, qPrintable(report.error));
        QVERIFY(report.replaced);
        QVERIFY(!report.placed);
        readBack(routed, &polygons, &placements, nullptr);
        QCOMPARE(polygons, int(drawnShapes(router.problem(), r.nets[0], 0).size()));
        QCOMPARE(placements, 1);

        // Taken away.
        c.remove = true;
        report = commitRoutes(c, router.problem(), r);
        QVERIFY(report.ok);
        readBack(routed, &polygons, &placements, nullptr);
        QCOMPARE(polygons, -1);

        // OASIS, by the suffix.
        Commit oas;
        oas.source = source;
        oas.target = dir.filePath("chip_routed.oas");
        QVERIFY(commitRoutes(oas, router.problem(), r).ok);
        gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
        gdstk::Library lib = gdstk::read_oas(QFile::encodeName(oas.target).constData(), 0, 0, &e);
        QVERIFY(lib.get_cell("ROUTES") != nullptr);
        QCOMPARE(int(lib.get_cell("ROUTES")->polygon_array.count), expected);
        lib.free_all();
        // Refused: a .gds.gz, a cell routed into itself.
        Commit gz = c;
        gz.remove = false;
        gz.source = dir.filePath("x.gds.gz");
        QVERIFY(!commitRoutes(gz, router.problem(), r).ok);
        Commit self = c;
        self.remove = false;
        self.topCell = "ROUTES";
        QVERIFY(!commitRoutes(self, router.problem(), r).ok);
    }

    void aLongNetNamesTagStaysWithinGds()
    {
        // GDSII holds a property's value to 126 bytes; gdstk writes a longer
        // one off the standard (and says so on stderr). A net named at length
        // - 150 two-byte characters - has its name cut short in the tag, at a
        // whole character, and its polygons are still the commit's.
        QTemporaryDir dir;
        const QString source = dir.filePath("chip.gds"), routed = dir.filePath("routed.gds");
        {
            gdstk::Library lib = {};
            lib.init("LIB", 1e-6, 1e-9);
            auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            top->init("TOP");
            for (const double x : {0.0, 100.0}) {
                auto* poly = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
                *poly = gdstk::rectangle(gdstk::Vec2{x - 3, -3}, gdstk::Vec2{x + 3, 3}, gdstk::make_tag(1, 0));
                top->polygon_array.append(poly);
            }
            lib.cell_array.append(top);
            QCOMPARE(int(lib.write_gds(QFile::encodeName(source).constData(), 0, nullptr)), 0);
            lib.free_all();
        }
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        const QString name = QString(150, QChar(0x00E9));
        p.nets = {net(name, at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        QCOMPARE(r.routed(), 1);
        Commit c;
        c.source = source;
        c.target = routed;
        CommitReport report = commitRoutes(c, router.problem(), r);
        QVERIFY2(report.ok, qPrintable(report.error));
        {
            gdstk::Library lib = {};
            QString error;
            QVERIFY2(readLibrary(routed, &lib, &error), qPrintable(error));
            gdstk::Cell* cell = lib.get_cell("ROUTES");
            QVERIFY(cell && cell->polygon_array.count > 0);
            for (uint64_t i = 0; i < cell->polygon_array.count; ++i) {
                const gdstk::PropertyValue* v = gdstk::get_gds_property(cell->polygon_array[i]->properties, 126);
                QVERIFY(v && v->type == gdstk::PropertyType::String);
                QByteArray tag(reinterpret_cast<const char*>(v->bytes), int(v->count));
                QVERIFY2(tag.size() <= 126, qPrintable(QString::number(tag.size())));
                while (tag.endsWith('\0')) tag.chop(1);   // (GDSII pads a string to an even length)
                QVERIFY(tag.startsWith("qucs-s route "));
                const QString back = QString::fromUtf8(tag.mid(13));
                QVERIFY(!back.contains(QChar::ReplacementCharacter));
                QVERIFY(name.startsWith(back) && back.size() >= 50);
            }
            lib.free_all();
        }
        c.source = routed;
        QVERIFY2((report = commitRoutes(c, router.problem(), r)).ok, qPrintable(report.error));
        QVERIFY(report.replaced);
    }

    void aShapelessAnywhereTerminalIsReachedAtItsPoint()
    {
        // 'anywhere' on a terminal with no shape under it: its point, which
        // the line reaches with a tail, and the reading says so.
        Problem p = problemOf(tech());
        pad(p, 0, 100, 0);
        p.nets = {net("a", at(p, 0.5, 0.25, -1, Terminal::Mode::Anywhere), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        bool said = false;
        for (const TerminalReading& t : router.terminals()) said = said || (t.index == 0 && t.note.contains("no shape under this terminal for 'anywhere'"));
        QVERIFY(said);
        const Result r = router.run();
        QCOMPARE(r.routed(), 1);
        const Verification v = verify(router.problem(), r);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
    }

    void aCommitLeavesTheDesignsCellsAlone()
    {
        // A cell of the design named as the route cell was emptied and
        // filled with routes (route_commit's 'cell'), or taken away with
        // every placement of it ('remove'); its shapes had been routed
        // around. A commit now replaces or removes only routes: shapes it
        // wrote itself (each carries its GDS property), or the job's route
        // cell holding routes alone.
        QTemporaryDir dir;
        const QString source = dir.filePath("chip.gds");
        const auto rectOn = [](gdstk::Cell* c, double x0, double y0, double x1, double y1, uint32_t layer) {
            auto* poly = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
            *poly = gdstk::rectangle(gdstk::Vec2{x0, y0}, gdstk::Vec2{x1, y1}, gdstk::make_tag(layer, 0));
            c->polygon_array.append(poly);
        };
        {
            gdstk::Library lib = {};
            lib.init("LIB", 1e-6, 1e-9);
            auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            top->init("TOP");
            for (const auto& c : {std::pair{0.0, 0.0}, {100.0, 0.0}}) rectOn(top, c.first - 3, c.second - 3, c.first + 3, c.second + 3, 1);
            auto* block = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            block->init("BLOCK");
            rectOn(block, 0, 0, 8, 8, 1);   // metal of the design, on a routing metal
            auto* ref = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
            ref->init(block);
            ref->origin = gdstk::Vec2{40, 30};
            top->reference_array.append(ref);
            auto* old = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            old->init("ROUTES");   // a route cell from before, with a label put in by hand
            rectOn(old, -10, 40, 110, 42, 1);
            auto* label = static_cast<gdstk::Label*>(gdstk::allocate_clear(sizeof(gdstk::Label)));
            label->init("note");
            label->magnification = 1;
            old->label_array.append(label);
            lib.cell_array.append(top);
            lib.cell_array.append(block);
            lib.cell_array.append(old);
            QCOMPARE(int(lib.write_gds(QFile::encodeName(source).constData(), 0, nullptr)), 0);
            lib.free_all();
        }
        const auto cellOf = [](const QString& file, const char* name, int* polygons, int* labels) {
            gdstk::Library lib = {};
            QString error;
            *polygons = *labels = -1;
            if (!readLibrary(file, &lib, &error)) return;
            if (gdstk::Cell* c = lib.get_cell(name)) {
                *polygons = int(c->polygon_array.count);
                *labels = int(c->label_array.count);
            }
            lib.free_all();
        };
        Problem p = problemOf(tech());
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        p.metal.append({rect(p, 40, 30, 48, 38), 0});
        p.nets = {net("h", at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        QCOMPARE(r.routed(), 1);
        const QByteArray before = [&] {
            QFile f(source);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        }();
        const auto unchanged = [&] {
            QFile f(source);
            return f.open(QIODevice::ReadOnly) && f.readAll() == before;
        };
        int polygons, labels;

        // The design's cell: neither filled nor taken away.
        Commit c;
        c.source = c.target = source;
        c.cell = "BLOCK";
        CommitReport report = commitRoutes(c, router.problem(), r);
        QVERIFY(!report.ok);
        QVERIFY2(report.error.contains("BLOCK holds more than routes") && report.error.contains("no commit wrote"), qPrintable(report.error));
        c.remove = true;
        QVERIFY(!commitRoutes(c, router.problem(), r).ok);
        QVERIFY(unchanged());
        cellOf(source, "BLOCK", &polygons, &labels);
        QCOMPARE(polygons, 1);

        // The route cell with a label in it: left as it is.
        c.cell = "ROUTES";
        c.remove = false;
        report = commitRoutes(c, router.problem(), r);
        QVERIFY(!report.ok);
        QVERIFY2(report.error.contains("1 label(s)"), qPrintable(report.error));
        QVERIFY(unchanged());

        // A cell of its own: written, written again, taken away - in GDSII
        // and in OASIS, whose property is read back the same.
        for (const QString& target : {dir.filePath("routed.gds"), dir.filePath("routed.oas")}) {
            Commit w;
            w.source = source;
            w.target = target;
            w.cell = "WIRES";
            QVERIFY2((report = commitRoutes(w, router.problem(), r)).ok, qPrintable(report.error));
            QVERIFY(!report.replaced);
            w.source = target;
            QVERIFY2((report = commitRoutes(w, router.problem(), r)).ok, qPrintable(report.error));
            QVERIFY(report.replaced);
            cellOf(target, "WIRES", &polygons, &labels);
            QCOMPARE(polygons, int(drawnShapes(router.problem(), r.nets[0], 0).size()));
            w.remove = true;
            QVERIFY2((report = commitRoutes(w, router.problem(), r)).ok, qPrintable(report.error));
            cellOf(target, "WIRES", &polygons, &labels);
            QCOMPARE(polygons, -1);
            cellOf(target, "BLOCK", &polygons, &labels);
            QCOMPARE(polygons, 1);
        }

        // A cell of the router's own, placed in another cell besides the
        // top: the design's now, left as it is.
        {
            const QString placed = dir.filePath("placed.gds");
            Commit w;
            w.source = source;
            w.target = placed;
            w.cell = "WIRES";
            QVERIFY2((report = commitRoutes(w, router.problem(), r)).ok, qPrintable(report.error));
            gdstk::Library lib = {};
            QString error;
            QVERIFY2(readLibrary(placed, &lib, &error), qPrintable(error));
            auto* ref = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
            ref->init(lib.get_cell("WIRES"));
            lib.get_cell("BLOCK")->reference_array.append(ref);
            QVERIFY2(writeLibrary(lib, placed, &error), qPrintable(error));
            lib.free_all();
            w.source = placed;
            report = commitRoutes(w, router.problem(), r);
            QVERIFY(!report.ok);
            QVERIFY2(report.error.contains("a placement in BLOCK"), qPrintable(report.error));
            w.remove = true;
            QVERIFY(!commitRoutes(w, router.problem(), r).ok);
            cellOf(placed, "WIRES", &polygons, &labels);
            QCOMPARE(polygons, int(drawnShapes(router.problem(), r.nets[0], 0).size()));
        }

        // The job's route cell holding routes alone, though no commit wrote
        // them (an earlier build's): replaced, as before.
        {
            gdstk::Library lib = {};
            QString error;
            QVERIFY2(readLibrary(source, &lib, &error), qPrintable(error));
            gdstk::Cell* old = lib.get_cell("ROUTES");
            QVERIFY(old);
            old->label_array[0]->clear();
            gdstk::free_allocation(old->label_array[0]);
            old->label_array.clear();
            QVERIFY2(writeLibrary(lib, source, &error), qPrintable(error));
            lib.free_all();
        }
        report = commitRoutes(c, router.problem(), r);
        QVERIFY2(report.ok, qPrintable(report.error));
        QVERIFY(report.replaced);
    }

    // A polygon of more corners than GDSII's 8190 a boundary holds, saved:
    // written in pieces under it, which every reader takes - not as one
    // boundary over several XY records, which gdstk wrote and passed as no
    // error of its own.
    void aShapeOfManyCornersIsSavedInPieces()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath("many.gds");
        gdstk::Library lib = {};
        lib.init("LIB", 1e-6, 1e-9);
        auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
        top->name = gdstk::copy_string("TOP", nullptr);
        lib.cell_array.append(top);
        auto* disc = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
        disc->tag = gdstk::make_tag(1, 0);
        constexpr int kCorners = 8500;
        for (int i = 0; i < kCorners; ++i) {
            const double a = 2 * std::numbers::pi * i / kCorners;
            disc->point_array.append(gdstk::Vec2{100 * std::cos(a), 100 * std::sin(a)});
        }
        top->polygon_array.append(disc);
        QString error;
        QVERIFY2(writeLibrary(lib, file, &error), qPrintable(error));
        lib.free_all();
        gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
        gdstk::Library back = gdstk::read_gds(QFile::encodeName(file).constData(), 0, 0, nullptr, &e);
        QVERIFY(back.cell_array.count == 1);
        const gdstk::Cell* read = back.cell_array[0];
        QCOMPARE(int(read->polygon_array.count), 2);
        double area = 0;
        for (uint64_t k = 0; k < read->polygon_array.count; ++k) {
            QVERIFY(read->polygon_array[k]->point_array.count < 8190);
            area += std::abs(read->polygon_array[k]->area());
        }
        const double want = 0.5 * kCorners * 100 * 100 * std::sin(2 * std::numbers::pi / kCorners);
        QVERIFY2(std::abs(area / want - 1) < 1e-6, qPrintable(QString::number(area / want - 1)));
        back.free_all();
    }

    // A simple path past GDSII's 8190 points, saved: as the polygons of its
    // outline, each under the limit - not one path over several XY records
    // - and kept a path in the library; a short one stays a path.
    void aPathOfManyPointsIsSavedAsItsOutline()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath("paths.gds");
        gdstk::Library lib = {};
        lib.init("LIB", 1e-6, 1e-9);
        auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
        top->name = gdstk::copy_string("TOP", nullptr);
        lib.cell_array.append(top);
        const auto path = [top](int points, double y0) {
            auto* p = static_cast<gdstk::FlexPath*>(gdstk::allocate_clear(sizeof(gdstk::FlexPath)));
            p->num_elements = 1;
            p->elements = static_cast<gdstk::FlexPathElement*>(gdstk::allocate_clear(sizeof(gdstk::FlexPathElement)));
            p->init(gdstk::Vec2{0, y0}, 0.5, 0, 0.01, gdstk::make_tag(1, 0));
            p->simple_path = true;
            gdstk::Array<gdstk::Vec2> rest = {};
            for (int i = 1; i < points; ++i) rest.append(gdstk::Vec2{double(i), y0 + (i % 2 == 0 ? 0.0 : 2.0)});   // (a zigzag: no corner left out)
            p->segment(rest, nullptr, nullptr, false);
            rest.clear();
            top->flexpath_array.append(p);
            return p;
        };
        const gdstk::FlexPath* longPath = path(9000, 0);
        path(20, 100);
        QString error;
        QVERIFY2(writeLibrary(lib, file, &error), qPrintable(error));
        QVERIFY(longPath->simple_path);   // (a path still, in the library)
        lib.free_all();
        gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
        gdstk::Library back = gdstk::read_gds(QFile::encodeName(file).constData(), 0, 0, nullptr, &e);
        QVERIFY(back.cell_array.count == 1);
        const gdstk::Cell* read = back.cell_array[0];
        QCOMPARE(int(read->flexpath_array.count), 1);   // the short one
        QCOMPARE(int(read->flexpath_array[0]->spine.point_array.count), 20);
        QVERIFY(read->polygon_array.count > 0);
        for (uint64_t k = 0; k < read->polygon_array.count; ++k) QVERIFY(read->polygon_array[k]->point_array.count < 8190);
        back.free_all();
    }

    // The limit itself: a FlexPath of 8190 points stays a path, of 8191 its
    // outline; a RobustPath is counted as gdstk writes it - its centre line
    // sampled, four points to a straight segment - and outlined past the
    // same; and a write that fails leaves every path a path all the same.
    void aPathIsOutlinedFrom8191Points()
    {
        QTemporaryDir dir;
        gdstk::Library lib = {};
        lib.init("LIB", 1e-6, 1e-9);
        auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
        top->name = gdstk::copy_string("TOP", nullptr);
        lib.cell_array.append(top);
        const auto zigzag = [](int i, double y0) { return gdstk::Vec2{double(i), y0 + (i % 2 == 0 ? 0.0 : 2.0)}; };
        const auto flex = [&](int points, double y0) {
            auto* p = static_cast<gdstk::FlexPath*>(gdstk::allocate_clear(sizeof(gdstk::FlexPath)));
            p->num_elements = 1;
            p->elements = static_cast<gdstk::FlexPathElement*>(gdstk::allocate_clear(sizeof(gdstk::FlexPathElement)));
            p->init(zigzag(0, y0), 0.5, 0, 0.01, gdstk::make_tag(1, 0));
            p->simple_path = true;
            gdstk::Array<gdstk::Vec2> rest = {};
            for (int i = 1; i < points; ++i) rest.append(zigzag(i, y0));
            p->segment(rest, nullptr, nullptr, false);
            rest.clear();
            top->flexpath_array.append(p);
            return p;
        };
        const auto robust = [&](int points, double y0) {
            auto* p = static_cast<gdstk::RobustPath*>(gdstk::allocate_clear(sizeof(gdstk::RobustPath)));
            p->init(zigzag(0, y0), 1, 0.5, 0, 0.01, 1000, gdstk::make_tag(2, 0));
            p->simple_path = true;
            for (int i = 1; i < points; ++i) p->segment(zigzag(i, y0), nullptr, nullptr, false);
            top->robustpath_array.append(p);
            return p;
        };
        QList<const bool*> simple;
        simple << &flex(8190, 0)->simple_path << &flex(8191, 100)->simple_path << &robust(100, 200)->simple_path
               << &robust(2100, 300)->simple_path;
        const QString file = dir.filePath("limit.gds");
        QString error;
        QVERIFY2(writeLibrary(lib, file, &error), qPrintable(error));
        for (const bool* s : simple) QVERIFY(*s);
        // A write that fails - its temporary file's name a folder's -: the
        // paths are paths again.
        const QString blocked = dir.filePath("blocked.gds");
        QVERIFY(QDir().mkpath(dir.filePath(".blocked.gds.routing")));
        QVERIFY(!writeLibrary(lib, blocked, &error));
        for (const bool* s : simple) QVERIFY(*s);
        lib.free_all();
        gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
        gdstk::Library back = gdstk::read_gds(QFile::encodeName(file).constData(), 0, 0, nullptr, &e);
        QVERIFY(back.cell_array.count == 1);
        const gdstk::Cell* read = back.cell_array[0];
        // (The two kept as paths: the 8190-point FlexPath and the short
        //  RobustPath, read back as paths of 8190 and of its centre line's.)
        QCOMPARE(int(read->flexpath_array.count), 2);
        QList<uint64_t> kept;
        for (uint64_t k = 0; k < read->flexpath_array.count; ++k) kept << read->flexpath_array[k]->spine.point_array.count;
        QVERIFY2(kept.contains(8190), qPrintable(QStringLiteral("%1, %2").arg(kept.value(0)).arg(kept.value(1))));
        bool layer1 = false, layer2 = false;
        for (uint64_t k = 0; k < read->polygon_array.count; ++k) {
            QVERIFY(read->polygon_array[k]->point_array.count < 8190);
            layer1 = layer1 || gdstk::get_layer(read->polygon_array[k]->tag) == 1;
            layer2 = layer2 || gdstk::get_layer(read->polygon_array[k]->tag) == 2;
        }
        QVERIFY(layer1 && layer2);   // the 8191-point FlexPath's outline, and the long RobustPath's
        back.free_all();
    }

    // A path counted as gdstk draws it: each element's own centre line, its
    // bends' arcs and all - not the spine, and not the first element alone.
    // A path that is not simple is left so; OASIS, which has no 8190-point
    // limit, keeps a long path a path.
    void aPathIsCountedAsGdstkDrawsIt()
    {
        QTemporaryDir dir;
        const auto zigzag = [](int i, double y0) { return gdstk::Vec2{double(i), y0 + (i % 2 == 0 ? 0.0 : 2.0)}; };
        const auto flex = [&](gdstk::Cell* top, int points, double y0, uint64_t elements, int layer) {
            auto* p = static_cast<gdstk::FlexPath*>(gdstk::allocate_clear(sizeof(gdstk::FlexPath)));
            p->init(zigzag(0, y0), elements, 0.2, 0.5, 0.01, gdstk::make_tag(layer, 0));
            p->simple_path = true;
            gdstk::Array<gdstk::Vec2> rest = {};
            for (int i = 1; i < points; ++i) rest.append(zigzag(i, y0));
            p->segment(rest, nullptr, nullptr, false);
            rest.clear();
            top->flexpath_array.append(p);
            return p;
        };
        const auto bend = [](gdstk::FlexPathElement& el) {
            el.bend_type = gdstk::BendType::Circular;
            el.bend_radius = 0.4;
        };
        const auto centreCount = [](gdstk::FlexPath* p, uint64_t k) {
            gdstk::Array<gdstk::Vec2> centre = {};
            p->element_center(p->elements + k, centre);
            const uint64_t n = centre.count;
            centre.clear();
            return n;
        };
        const auto library = [](const char* cell) {
            gdstk::Library lib = {};
            lib.init("LIB", 1e-6, 1e-9);
            auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            top->name = gdstk::copy_string(cell, nullptr);
            lib.cell_array.append(top);
            return lib;
        };
        QString error;
        {
            // 2000 points on the spine; bent, each element's centre line has
            // thousands more. One of a single bent element, and one of two
            // whose second alone is bent.
            gdstk::Library lib = library("TOP");
            gdstk::Cell* top = lib.cell_array[0];
            gdstk::FlexPath* one = flex(top, 2000, 0, 1, 1);
            bend(one->elements[0]);
            gdstk::FlexPath* two = flex(top, 2000, 100, 2, 2);
            bend(two->elements[1]);
            flex(top, 2000, 200, 1, 3);   // unbent: a path still
            QVERIFY(centreCount(one, 0) > 8190);
            QVERIFY(centreCount(two, 0) <= 8190);
            QVERIFY(centreCount(two, 1) > 8190);
            const QString file = dir.filePath("bent.gds");
            QVERIFY2(writeLibrary(lib, file, &error), qPrintable(error));
            QVERIFY(one->simple_path && two->simple_path);
            lib.free_all();
            gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
            gdstk::Library back = gdstk::read_gds(QFile::encodeName(file).constData(), 0, 0, nullptr, &e);
            QVERIFY(back.cell_array.count == 1);
            const gdstk::Cell* read = back.cell_array[0];
            QCOMPARE(int(read->flexpath_array.count), 1);
            QCOMPARE(int(gdstk::get_layer(read->flexpath_array[0]->elements[0].tag)), 3);
            bool layer1 = false, layer2 = false;
            for (uint64_t k = 0; k < read->polygon_array.count; ++k) {
                QVERIFY(read->polygon_array[k]->point_array.count < 8190);
                layer1 = layer1 || gdstk::get_layer(read->polygon_array[k]->tag) == 1;
                layer2 = layer2 || gdstk::get_layer(read->polygon_array[k]->tag) == 2;
            }
            QVERIFY(layer1 && layer2);
            back.free_all();
        }
        {
            // A long path that is not simple stays not simple, through a
            // write and through one that fails.
            gdstk::Library lib = library("TOP");
            gdstk::FlexPath* polygonal = flex(lib.cell_array[0], 9000, 0, 1, 1);
            polygonal->simple_path = false;
            // (And a RobustPath: 2100 points, its centre line sampled past
            //  8190.)
            auto* robust = static_cast<gdstk::RobustPath*>(gdstk::allocate_clear(sizeof(gdstk::RobustPath)));
            robust->init(zigzag(0, 100), 1, 0.5, 0, 0.01, 1000, gdstk::make_tag(2, 0));
            for (int i = 1; i < 2100; ++i) robust->segment(zigzag(i, 100), nullptr, nullptr, false);
            robust->simple_path = false;
            lib.cell_array[0]->robustpath_array.append(robust);
            QVERIFY2(writeLibrary(lib, dir.filePath("polygonal.gds"), &error), qPrintable(error));
            QVERIFY(!polygonal->simple_path);
            QVERIFY(!robust->simple_path);
            QVERIFY(QDir().mkpath(dir.filePath(".polygonalBlocked.gds.routing")));
            QVERIFY(!writeLibrary(lib, dir.filePath("polygonalBlocked.gds"), &error));
            QVERIFY(!polygonal->simple_path);
            QVERIFY(!robust->simple_path);
            lib.free_all();
        }
        {
            // To OASIS a long simple path is written whole, and read back as
            // one path of all its points.
            gdstk::Library lib = library("TOP");
            flex(lib.cell_array[0], 9000, 0, 1, 1);
            const QString file = dir.filePath("long.oas");
            QVERIFY2(writeLibrary(lib, file, &error), qPrintable(error));
            lib.free_all();
            gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
            gdstk::Library back = gdstk::read_oas(QFile::encodeName(file).constData(), 0, 0, &e);
            QVERIFY(back.cell_array.count == 1);
            const gdstk::Cell* read = back.cell_array[0];
            QCOMPARE(int(read->flexpath_array.count), 1);
            QCOMPARE(int(read->flexpath_array[0]->spine.point_array.count), 9000);
            QCOMPARE(int(read->polygon_array.count), 0);
            back.free_all();
        }
    }

    void theTechnologyIsReadKeyByKey()
    {
        QString e;
        Technology t = readTechnology(techJson(), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(t.metals.size(), 2);
        QCOMPARE(t.vias[0].landingLower, 4.0);
        QCOMPARE(t.classes[1].width, 6.0);
        QCOMPARE(t.toTerminal, 2.0);
        // Round trip.
        const Technology again = readTechnology(technologyJson(t), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(QJsonDocument(technologyJson(again)).toJson(), QJsonDocument(technologyJson(t)).toJson());
        const auto refused = [&](QJsonObject o, const char* word) {
            QString why;
            readTechnology(o, &why);
            return why.contains(QLatin1String(word)) ? QString() : why + QStringLiteral(" [wanted ") + QLatin1String(word) + QLatin1Char(']');
        };
        QJsonObject o = techJson();
        o.insert("grdi", 1);
        QCOMPARE(refused(o, "'grdi'"), QString());
        o = techJson();
        o.remove("spacing");
        QCOMPARE(refused(o, "spacing"), QString());
        o = techJson();
        o.insert("vias", QJsonArray{});
        QCOMPARE(refused(o, "No via joins M1 and M2"), QString());
        o = techJson();
        o.insert("grid", -1);
        QCOMPARE(refused(o, "grid"), QString());
        o = techJson();
        QJsonArray metals = o.value("metals").toArray();
        QJsonObject m2 = metals[1].toObject();
        m2.insert("layer", "1/0");
        metals[1] = m2;
        o.insert("metals", metals);
        QCOMPARE(refused(o, "both on 1/0"), QString());
        o = techJson();
        o.insert("default_class", "nope");
        QCOMPARE(refused(o, "default_class"), QString());
    }

    void netsAreReadFromCsvAndJson()
    {
        QString e;
        QVector<JobNet> nets = readNetsCsv("a, 0, 0, 100, 0\nb, 0, 10, 100, 10, wide\n", &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(nets.size(), 2);
        QCOMPARE(nets[1].netClass, QStringLiteral("wide"));
        QCOMPARE(nets[0].terminals[1].at, QPointF(100, 0));
        nets = readNetsCsv("net,start_text,pad_text,pad_x,pad_y\nG1,C1,,50,50\nG1,,P2,,\n", &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(nets.size(), 1);
        QCOMPARE(nets[0].terminals.size(), 3);
        QCOMPARE(nets[0].terminals[0].text, QStringLiteral("C1"));
        QCOMPARE(nets[0].terminals[1].at, QPointF(50, 50));
        QCOMPARE(nets[0].terminals[2].text, QStringLiteral("P2"));
        nets = readNetsCsv("x;S1;P1\n", &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(nets[0].terminals[0].text, QStringLiteral("S1"));
        readNetsCsv("a\n", &e);
        QVERIFY(!e.isEmpty());
        readNetsCsv("a,0,0,1,1\na,0,0,1,1\n", &e);
        QVERIFY(e.contains("twice"));

        const QJsonObject jobJsonIn{
            {"layout", "chip.gds"},
            {"technology", "tech.json"},
            {"nets", QJsonArray{QJsonObject{{"name", "a"}, {"start", QJsonArray{0, 0}}, {"pads", QJsonArray{QJsonObject{{"text", "P1"}, {"mode", "anywhere"}}}},
                                            {"guide", QJsonArray{QJsonArray{0, 0}, QJsonArray{10, 0}}}}}},
            {"keep_outs", QJsonArray{QJsonObject{{"name", "k"}, {"box", QJsonArray{0, 0, 10, 10}}, {"except_nets", QJsonArray{"a"}}}}},
            {"options", QJsonObject{{"passes", 5}}}};
        const Job job = readJob(jobJsonIn, &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(job.nets[0].terminals[1].mode, Terminal::Mode::Anywhere);
        QCOMPARE(job.keepOuts[0].outline.size(), 4);
        QCOMPARE(job.options.passes, 5);
        const Job again = readJob(jobJson(job), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(QJsonDocument(jobJson(again)).toJson(), QJsonDocument(jobJson(job)).toJson());
        QJsonObject badJob = jobJsonIn;
        badJob.insert("netz", QJsonArray{});
        readJob(badJob, &e);
        QVERIFY(e.contains("'netz'"));
    }

    // Damaged technologies, jobs and CSVs, the same each run: refused or
    // read, never a crash (under the sanitizers on CI). QUCS_ROUTER_FUZZ
    // seconds of it at random.
    void damagedInputIsRefusedNotACrash()
    {
        const QByteArray tech = QJsonDocument(techJson()).toJson();
        QJsonArray onePad;
        onePad.append(QJsonArray{1, 1});   // (built by append: [[1, 1]] on every compiler)
        const QByteArray job = QJsonDocument(QJsonObject{
                                                 {"nets", QJsonArray{QJsonObject{{"name", "a"}, {"start", QJsonArray{0, 0}}, {"pads", onePad}}}},
                                                 {"keep_outs", QJsonArray{QJsonObject{{"outline", QJsonArray{QJsonArray{0, 0}, QJsonArray{1, 0}, QJsonArray{1, 1}}}}}},
                                                 {"options", QJsonObject{{"passes", 3}}}})
                                   .toJson();
        const QByteArray csv = "net,start_x,start_y,pad_x,pad_y,class\na,0,0,10,0,signal\nb,\"1\",2,3,4,\n";
        const qint64 seconds = qEnvironmentVariableIntValue("QUCS_ROUTER_FUZZ");
        QRandomGenerator random(seconds > 0 ? QRandomGenerator::global()->generate() : 20261107u);
        QElapsedTimer timer;
        timer.start();
        const QByteArray tokens[] = {"-1", "1e400", "null", "[]", "{}", "\"\"", "true", "0", "1e9", "\"1/0/0\"", "\"M1\"", "[1,2,3]"};
        int read = 0;
        for (int round = 0; round < 3000 || timer.elapsed() < seconds * 1000; ++round) {
            for (const QByteArray* source : {&tech, &job, &csv}) {
                QByteArray d = *source;
                const int changes = 1 + int(random.bounded(4));
                for (int c = 0; c < changes && !d.isEmpty(); ++c) {
                    const int at = int(random.bounded(d.size()));
                    switch (random.bounded(4)) {
                    case 0: d[at] = char(random.bounded(256)); break;
                    case 1: d.remove(at, int(random.bounded(8))); break;
                    case 2: d.insert(at, tokens[random.bounded(int(std::size(tokens)))]); break;
                    default: d.truncate(at); break;
                    }
                }
                QString e;
                if (source == &csv) {
                    readNetsCsv(QString::fromUtf8(d), &e);
                } else {
                    const QJsonDocument doc = QJsonDocument::fromJson(d);
                    if (!doc.isObject()) continue;
                    if (source == &tech) {
                        const Technology t = readTechnology(doc.object(), &e);
                        if (e.isEmpty()) {
                            ++read;
                            // What reads routes, or is refused by prepare(): never a crash.
                            Problem p;
                            p.tech = t;
                            p.options.threads = 1;
                            p.options.maxMemory = 64;
                            p.options.passes = 2;
                            pad(p, 0, 0, 0);
                            pad(p, 0, 20, 0);
                            p.nets = {net("a", at(p, 0, 0), at(p, 20, 0), std::min<int>(t.defaultClass, int(t.classes.size()) - 1))};
                            Router router(p);
                            if (router.prepare()) router.run();
                        }
                    } else {
                        readJob(doc.object(), &e);
                    }
                }
            }
        }
        QVERIFY(read > 0);
    }

    void eachClassAndNetTakesItsOwnVia()
    {
        // Two vias between M1 and M2: one cut (the pair's default, listed
        // first) and a 2 x 2 array. The wide class takes the array; a signal
        // net may ask for it too.
        QJsonObject o = techJson();
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 2}},
                                    QJsonObject{{"name", "V1x2"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 1}, {"cuts", QJsonArray{2, 2}},
                                                {"cut_spacing", 1}, {"enclosure", 1}, {"spacing", 2}}});
        QJsonArray classes = o.value("classes").toArray();
        QJsonObject wide = classes[1].toObject();
        QJsonArray array;
        array.append("V1x2");
        wide.insert("vias", array);
        classes[1] = wide;
        o.insert("classes", classes);
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.vias.size(), 2);
        QCOMPARE(p.tech.defaultVias, QVector<int>{0});
        QCOMPARE(p.tech.viaFor(0, {}, 0), 0);
        QCOMPARE(p.tech.viaFor(1, {}, 0), 1);
        QCOMPARE(p.tech.viaFor(0, {1}, 0), 1);
        // Each net from an M1 pad to an M2 pad: a via each, at least.
        for (int i = 0; i < 3; ++i) {
            pad(p, 0, 0, 30.0 * i, 8);
            pad(p, 1, 100, 30.0 * i, 8);
        }
        p.nets = {net("signal", at(p, 0, 0), at(p, 100, 0)), net("power", at(p, 0, 30), at(p, 100, 30), 1),
                  net("chosen", at(p, 0, 60), at(p, 100, 60))};
        p.nets[2].vias = {1};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        QCOMPARE(r.routed(), 3);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        for (int n = 0; n < 3; ++n) {
            QVERIFY(!r.nets[n].vias.isEmpty());
            int cuts = 0;
            for (const ViaPlaced& x : r.nets[n].vias) QCOMPARE(x.via, n == 0 ? 0 : 1);
            for (const DrawnShape& d : drawnShapes(router.problem(), r.nets[n], n)) cuts += d.layer.layer == 3;
            QCOMPARE(cuts, (n == 0 ? 1 : 4) * int(r.nets[n].vias.size()));
        }
        // The class's vias and a net's by name; refused when unknown or two
        // between one pair of metals.
        QVector<int> choice;
        QString e;
        QJsonArray names;
        names.append("V1x2");
        QVERIFY(readViaChoice(p.tech, names, &choice, "Net x", &e));
        QCOMPARE(choice, QVector<int>{1});
        names.append("V1");
        QVERIFY(!readViaChoice(p.tech, names, &choice, "Net x", &e));
        QVERIFY2(e.contains("Net x"), qPrintable(e));
        QJsonArray unknown;
        unknown.append("V9");
        QVERIFY(!readViaChoice(p.tech, unknown, &choice, "Net x", &e));
        QVERIFY2(e.contains("V9"), qPrintable(e));
        // Read back as written.
        const Technology again = readTechnology(technologyJson(p.tech), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(again.classes[1].vias, QVector<int>{1});
        QCOMPARE(again.vias.size(), 2);
        // Two vias with one name are refused.
        QJsonObject twice = o;
        QJsonArray vs = twice.value("vias").toArray();
        QJsonObject second = vs[1].toObject();
        second.insert("name", "V1");
        vs[1] = second;
        twice.insert("vias", vs);
        readTechnology(twice, &e);
        QVERIFY2(e.contains("V1"), qPrintable(e));
    }

    void aWidthRuleKeepsNarrowLinesOffAMetal()
    {
        // M2 at least 5 µm wide: the 2 µm signal never runs on it (it may
        // land there, 5 µm square); the 6 µm class does - so of two nets
        // crossing, the wide one takes M2.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M2.W.1"}, {"type", "width"}, {"layer", "M2"}, {"min", 5}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.minWidth[1], 5.0);
        QVERIFY(!p.tech.classOn(0, 1));
        QVERIFY(p.tech.classOn(1, 1));
        QCOMPARE(p.tech.landing(0, 1, 2), 5.0);
        QCOMPARE(p.tech.landing(0, 0, 2), 4.0);
        pad(p, 0, 0, 50, 8);
        pad(p, 0, 100, 50, 8);
        pad(p, 0, 50, 0, 8);
        pad(p, 0, 50, 100, 8);
        p.nets = {net("h", at(p, 0, 50), at(p, 100, 50)), net("v", at(p, 50, 0), at(p, 50, 100), 1)};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(!usesMetal(r.nets[0], 1));
        QVERIFY(usesMetal(r.nets[1], 1));
        // The signal drawn on M2 by hand: found, with the rule.
        Result bad = r;
        bad.nets[0].runs = {Run{0, {0, p.units(50)}, {p.units(20), p.units(50)}, p.units(2)}, Run{1, {p.units(20), p.units(50)}, {p.units(80), p.units(50)}, p.units(2)},
                            Run{0, {p.units(80), p.units(50)}, {p.units(100), p.units(50)}, p.units(2)}};
        bad.nets[0].vias = {ViaPlaced{0, {p.units(20), p.units(50)}}, ViaPlaced{0, {p.units(80), p.units(50)}}};
        bool found = false;
        for (const Finding& f : verify(router.problem(), bad).findings)
            found = found || (f.kind == QLatin1String("width") && f.rule == QLatin1String("M2.W.1") && f.metal == 1);
        QVERIFY2(found, qPrintable(describe(verify(router.problem(), bad))));
        // A wall of M1 across the whole way: the signal cannot get over it
        // (on M2 it may only land, not run), the wide class can.
        for (const int cls : {0, 1}) {
            Problem wall = problemOf(tech(o));
            pad(wall, 0, 0, 50, 8);
            pad(wall, 0, 100, 50, 8);
            wall.metal.append({rect(wall, 48, -100, 52, 200), 0});
            wall.nets = {net("h", at(wall, 0, 50), at(wall, 100, 50), cls)};
            Verification wv;
            const Result wr = routeAndCheck(wall, &wv);
            QCOMPARE(wr.routed(), cls);
            if (cls == 1) QVERIFY2(wv.clean(), qPrintable(describe(wv)));
        }
    }

    void aMetalSpacingRuleIsKept()
    {
        // Metal of no net 3 µm beside the straight way (2 µm would do): with
        // M1's spacing rule at 6 the line keeps 6 from it, and the check
        // names the rule when it does not.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.S.1"}, {"type", "spacing"}, {"layer", "M1"}, {"min", 6}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.metalSpacing[0], 6.0);
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        p.metal.append({rect(p, 40, 4, 60, 10), 0});
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        Result bad = r;
        bad.nets[0].runs = {Run{0, {0, 0}, {p.units(100), 0}, p.units(2)}};
        bad.nets[0].vias.clear();
        const Verification w = verify(router.problem(), bad);
        QCOMPARE(w.findings.size(), 1);
        QCOMPARE(w.findings[0].kind, QStringLiteral("metal"));
        QCOMPARE(w.findings[0].rule, QStringLiteral("M1.S.1"));
        QCOMPARE(w.findings[0].required, 6.0);
        // Between two nets' lines too.
        Problem two = problemOf(tech(o));
        pad(two, 0, 0, 0);
        pad(two, 0, 100, 0);
        pad(two, 0, 0, 20);
        pad(two, 0, 100, 20);
        two.nets = {net("a", at(two, 0, 0), at(two, 100, 0)), net("b", at(two, 0, 20), at(two, 100, 20))};
        Router pair(two);
        QVERIFY(pair.prepare());
        Result lines;
        lines.nets.resize(2);
        for (int n = 0; n < 2; ++n) lines.nets[n].status = NetResult::Status::Routed;
        lines.nets[0].runs = {Run{0, {0, 0}, {two.units(100), 0}, two.units(2)}};
        lines.nets[1].runs = {Run{0, {0, two.units(20)}, {0, two.units(6)}, two.units(2)}, Run{0, {0, two.units(6)}, {two.units(100), two.units(6)}, two.units(2)},
                              Run{0, {two.units(100), two.units(6)}, {two.units(100), two.units(20)}, two.units(2)}};
        bool named = false;
        for (const Finding& f : verify(pair.problem(), lines).findings) named = named || (f.kind == QLatin1String("spacing") && f.rule == QLatin1String("M1.S.1"));
        QVERIFY(named);
        // Routed: two nets from pads on M2 (where M2's width rule lets no
        // line run) 1 µm apart, their lines and landings on M1 kept 6 apart
        // (from the pads' middles their landings would be 5).
        QJsonObject o2 = techJson();
        o2.insert("rules", QJsonArray{QJsonObject{{"name", "M1.S.1"}, {"type", "spacing"}, {"layer", "M1"}, {"min", 6}},
                                      QJsonObject{{"name", "M2.W.1"}, {"type", "width"}, {"layer", "M2"}, {"min", 5}}});
        Problem near = problemOf(tech(o2));
        for (const double x : {0.0, 100.0}) {
            pad(near, 1, x, 0, 8);
            pad(near, 1, x, 9, 8);
        }
        near.nets = {net("a", at(near, 0, 0), at(near, 100, 0)), net("b", at(near, 0, 9), at(near, 100, 9))};
        Verification nv;
        const Result nr = routeAndCheck(near, &nv);
        QCOMPARE(nr.routed(), 2);
        QVERIFY2(nv.clean(), qPrintable(describe(nv)));
        QVERIFY(usesMetal(nr.nets[0], 0) && usesMetal(nr.nets[1], 0));
    }

    void anExclusionRuleKeepsLinesFromALayer()
    {
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.EX.1"}, {"type", "exclusion"}, {"layer", "M1"}, {"to", "40/0"}, {"min", 5}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.obstacles.size(), 1);
        QCOMPARE(p.tech.obstacles[0].metals, QVector<int>{0});
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        p.obstacles.append({rect(p, 45, 3, 55, 20), 0});
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        QCOMPARE(r.routed(), 1);
        QVERIFY2(verify(router.problem(), r).clean(), qPrintable(describe(verify(router.problem(), r))));
        Result bad = r;
        bad.nets[0].runs = {Run{0, {0, 0}, {p.units(100), 0}, p.units(2)}};
        bad.nets[0].vias.clear();
        const Verification v = verify(router.problem(), bad);
        QCOMPARE(v.findings.size(), 1);
        QCOMPARE(v.findings[0].kind, QStringLiteral("obstacle"));
        QCOMPARE(v.findings[0].rule, QStringLiteral("M1.EX.1"));
        // Written back as a rule, not as an obstacle too.
        const QJsonObject j = technologyJson(p.tech);
        QVERIFY(!j.contains("obstacles") || j.value("obstacles").toArray().isEmpty());
        QCOMPARE(j.value("rules").toArray().size(), 1);
    }

    void linesStayInsideAnInclusionRegion()
    {
        // Lines on both metals inside a corridor's shapes by 2 µm (within
        // the lattice's 40 µm margin round the pads): the way
        // straight across is outside it, so the line goes round by the
        // corridor - up, across and down.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.IN.1"}, {"type", "inclusion"}, {"layer", "M1"}, {"of", "50/0"}, {"min", 2}},
                                     QJsonObject{{"name", "M2.IN.1"}, {"type", "inclusion"}, {"layer", "M2"}, {"of", "50/0"}, {"min", 2}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.inclusions.size(), 2);
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        for (const Box& b : {Box{-10, -6, 22, 6}, Box{10, -6, 22, 36}, Box{10, 24, 90, 36}, Box{78, -6, 90, 36}, Box{78, -6, 110, 6}})
            for (int r = 0; r < 2; ++r) p.regions.append({rect(p, double(b.x0), double(b.y0), double(b.x1), double(b.y1)), r});
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY2(r.nets[0].length > p.units(150), qPrintable(QString::number(p.um(r.nets[0].length))));
        // Straight across: outside, found by the rule's name.
        Result bad = r;
        bad.nets[0].runs = {Run{0, {0, 0}, {p.units(100), 0}, p.units(2)}};
        bad.nets[0].vias.clear();
        const Verification w = verify(router.problem(), bad);
        QVERIFY(!w.findings.isEmpty());
        QCOMPARE(w.findings[0].kind, QStringLiteral("inclusion"));
        QCOMPARE(w.findings[0].rule, QStringLiteral("M1.IN.1"));
        // No region at all: no line can run on that metal.
        Problem none = p;
        none.regions.clear();
        Router nowhere(none);
        QVERIFY(nowhere.prepare());
        QCOMPARE(nowhere.run().failed(), 1);
    }

    void areaAndEnclosureRulesGrowTheLandings()
    {
        // M1's metal at least 49 µm² a piece: its landings 7 µm square, to
        // whole steps of two grids 8 (centred on a grid point, its edges on
        // the grid); V1 enclosed by M2 by 2 µm: its 2 µm cut in a 6 µm
        // landing there.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.A.1"}, {"type", "area"}, {"layer", "M1"}, {"min", 49}},
                                     QJsonObject{{"name", "V1.EN.2"}, {"type", "enclosure"}, {"layer", "V1"}, {"by", "M2"}, {"min", 2}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.vias[0].landingUpper, 6.0);
        QCOMPARE(p.tech.landing(0, 0, 2), 8.0);
        QCOMPARE(p.tech.landing(0, 1, 2), 6.0);
        Technology other = p.tech;
        other.minArea[0] = 300;   // (a root of 17.32 µm)
        QCOMPARE(other.landing(0, 0, 2), 18.0);
        other.grid = 0.25;
        QCOMPARE(other.landing(0, 0, 2), 17.5);
        pad(p, 0, 0, 50, 8);
        pad(p, 0, 100, 50, 8);
        pad(p, 0, 50, 0, 8);
        pad(p, 0, 50, 100, 8);
        p.nets = {net("h", at(p, 0, 50), at(p, 100, 50)), net("v", at(p, 50, 0), at(p, 50, 100))};
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(viaCount(r) >= 2);
        for (int n = 0; n < 2; ++n)
            for (const DrawnShape& d : drawnShapes(router.problem(), r.nets[n], n)) {
                if (r.nets[n].vias.isEmpty() || d.layer.layer == 3) continue;
                const double side = d.points[1].x() - d.points[0].x(), tall = d.points[2].y() - d.points[1].y();
                if (std::abs(side - tall) < 1e-9 && side > 2.5) QCOMPARE(side, d.layer.layer == 1 ? 8.0 : 6.0);   // the landings
            }
        // A landing narrower than the enclosure asks: found by the rule.
        Problem thin = router.problem();
        thin.tech.vias[0].landingUpper = 4;
        bool enclosure = false;
        for (const Finding& f : verify(thin, r).findings) enclosure = enclosure || (f.kind == QLatin1String("enclosure") && f.rule == QLatin1String("V1.EN.2"));
        QVERIFY2(enclosure, qPrintable(describe(verify(thin, r))));
        // A scrap of M1 less than 49 µm²: found.
        Result scrap = r;
        scrap.nets[0].runs.append(Run{0, {p.units(30), p.units(80)}, {p.units(33), p.units(80)}, p.units(2)});
        bool area = false;
        for (const Finding& f : verify(router.problem(), scrap).findings) area = area || (f.kind == QLatin1String("area") && f.rule == QLatin1String("M1.A.1"));
        QVERIFY2(area, qPrintable(describe(verify(router.problem(), scrap))));
    }

    void aMetalsOwnNotchRuleIsFilled()
    {
        // The notch scene, the rule M1's own ('spacing' with its notch 0): a
        // notch rule, or a spacing rule alone (a deck's spacing holds
        // between a net's own shapes too).
        for (const char* type : {"notch", "spacing"}) {
            const QString name = QLatin1String(type) == QLatin1String("notch") ? QStringLiteral("M1.N.1") : QStringLiteral("M1.S.1");
            QJsonObject o = techJson();
            o.insert("spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 2}, {"notch", 0}});
            o.insert("rules", QJsonArray{QJsonObject{{"name", name}, {"type", type}, {"layer", "M1"}, {"min", 5}}});
            Problem p = problemOf(tech(o));
            QCOMPARE(p.tech.notch, 0.0);
            QCOMPARE(p.tech.notchOn(0), 5.0);
            QCOMPARE(p.tech.notchOn(1), 0.0);
            p.metal.append({rect(p, 0, 0, 100, 4), 0});
            p.nets = {net("n", at(p, 95, 2, -1, Terminal::Mode::Exact), at(p, 10, 9, 0, Terminal::Mode::Exact))};
            Router router(p);
            QVERIFY(router.prepare());
            Result r;
            NetResult x;
            x.status = NetResult::Status::Routed;
            x.runs = {Run{0, {p.units(95), p.units(2)}, {p.units(95), p.units(9)}, p.units(2)}, Run{0, {p.units(95), p.units(9)}, {p.units(10), p.units(9)}, p.units(2)}};
            r.nets = {x};
            const Verification before = verify(router.problem(), r);
            QCOMPARE(before.findings.size(), 1);
            QCOMPARE(before.findings[0].kind, QStringLiteral("notch"));
            QCOMPARE(before.findings[0].rule, name);
            fillNotches(router.problem(), &r);
            QCOMPARE(r.nets[0].fills.size(), 1);
            QVERIFY2(verify(router.problem(), r).clean(), qPrintable(describe(verify(router.problem(), r))));
        }
        // A metal's own notch rule over its spacing rule.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.S.1"}, {"type", "spacing"}, {"layer", "M1"}, {"min", 6}},
                                     QJsonObject{{"name", "M1.N.1"}, {"type", "notch"}, {"layer", "M1"}, {"min", 3}}});
        QCOMPARE(tech(o).notchOn(0), 3.0);
    }

    void aSlotInsideOneNetIsHeldToItsSpacingByDefault()
    {
        // No notch in 'spacing', and no rules: a slot inside one net is held
        // to 'same_layer', as a deck holds its spacing inside a net too. The
        // notch scene's 4 µm slot under a spacing of 5: found, then filled.
        Problem p = problemOf(tech(techJson(2, 5)));
        QCOMPARE(p.tech.notch, 5.0);
        QCOMPARE(p.tech.notchOn(0), 5.0);
        QCOMPARE(p.tech.notchOn(1), 5.0);
        p.metal.append({rect(p, 0, 0, 100, 4), 0});
        p.nets = {net("n", at(p, 95, 2, -1, Terminal::Mode::Exact), at(p, 10, 9, 0, Terminal::Mode::Exact))};
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.runs = {Run{0, {p.units(95), p.units(2)}, {p.units(95), p.units(9)}, p.units(2)}, Run{0, {p.units(95), p.units(9)}, {p.units(10), p.units(9)}, p.units(2)}};
        {
            Router router(p);
            QVERIFY(router.prepare());
            Result r;
            r.nets = {x};
            const Verification before = verify(router.problem(), r);
            QCOMPARE(before.findings.size(), 1);
            QCOMPARE(before.findings[0].kind, QStringLiteral("notch"));
            QCOMPARE(before.findings[0].required, 5.0);
            fillNotches(router.problem(), &r);
            QCOMPARE(r.nets[0].fills.size(), 1);
            QVERIFY2(verify(router.problem(), r).clean(), qPrintable(describe(verify(router.problem(), r))));
        }
        // Written back as read.
        QString e;
        QCOMPARE(readTechnology(technologyJson(p.tech), &e).notch, 5.0);
        // A notch of 0 given: slots inside a net not looked at.
        QJsonObject o = techJson(2, 5);
        o.insert("spacing", QJsonObject{{"same_layer", 5}, {"to_metal", 5}, {"to_terminal", 5}, {"notch", 0}});
        Problem q = problemOf(tech(o));
        QCOMPARE(q.tech.notchOn(0), 0.0);
        QCOMPARE(readTechnology(technologyJson(q.tech), &e).notch, 0.0);
        q.metal = p.metal;
        q.nets = p.nets;
        Router router(q);
        QVERIFY(router.prepare());
        Result r;
        r.nets = {x};
        QVERIFY2(verify(router.problem(), r).clean(), qPrintable(describe(verify(router.problem(), r))));
        fillNotches(router.problem(), &r);
        QVERIFY(r.nets[0].fills.isEmpty());
    }

    void designRulesAreReadAndRefusedByName()
    {
        QJsonObject o = techJson();
        // (an array on V1's cut layer: a rule on V1 is a rule on its layer)
        QJsonArray vias = o.value("vias").toArray();
        vias.append(QJsonObject{{"name", "V1x2"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"cuts", QJsonArray{2, 2}},
                                {"cut_spacing", 1}, {"enclosure", 1}, {"spacing", 2}});
        o.insert("vias", vias);
        const QJsonArray rules{QJsonObject{{"name", "M1.W"}, {"type", "width"}, {"layer", "M1"}, {"min", 1}},
                               QJsonObject{{"name", "M2.S"}, {"type", "spacing"}, {"layer", "M2"}, {"min", 3}},
                               QJsonObject{{"name", "V1.S"}, {"type", "spacing"}, {"layer", "V1"}, {"min", 4}},
                               QJsonObject{{"name", "M1.X"}, {"type", "spacing"}, {"layer", "M1"}, {"to", "40/0"}, {"min", 2}},
                               QJsonObject{{"name", "M2.I"}, {"type", "inclusion"}, {"layer", "M2"}, {"of", "50/0"}, {"min", 1}},
                               QJsonObject{{"name", "V1.E"}, {"type", "enclosure"}, {"layer", "3/0"}, {"by", "M1"}, {"min", 1.5}},
                               QJsonObject{{"name", "M2.A"}, {"type", "area"}, {"layer", "M2"}, {"min", 20}},
                               QJsonObject{{"name", "M2.N"}, {"type", "notch"}, {"layer", "M2"}, {"min", 3}},
                               QJsonObject{{"name", "V1.E2"}, {"type", "enclosure"}, {"layer", "V1"}, {"by", "M2"}, {"min", 2}}};
        o.insert("rules", rules);
        QString e;
        const Technology t = readTechnology(o, &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(t.rules.size(), 9);
        QCOMPARE(t.vias[1].spacing, 4.0);          // V1.S on the array too
        QCOMPARE(t.vias[1].landingLower, 8.0);     // its 5 µm outline, 1.5 round it (V1.E, by layer)
        QCOMPARE(t.vias[1].landingUpper, 9.0);     // and 2 (V1.E2, by V1's name)
        QCOMPARE(t.vias[0].landingUpper, 6.0);
        QCOMPARE(t.minWidth[0], 1.0);
        QCOMPARE(t.metalSpacing[1], 3.0);
        QCOMPARE(t.vias[0].spacing, 4.0);
        QCOMPARE(t.obstacles.size(), 1);
        QCOMPARE(t.inclusions.size(), 1);
        QCOMPARE(t.vias[0].landingLower, 5.0);
        QCOMPARE(t.minArea[1], 20.0);
        QCOMPARE(t.notchOn(1), 3.0);
        // Read back as written, the rules as given.
        const Technology again = readTechnology(technologyJson(t), &e);
        QVERIFY2(e.isEmpty(), qPrintable(e));
        QCOMPARE(QJsonDocument(technologyJson(again)).toJson(), QJsonDocument(technologyJson(t)).toJson());
        QCOMPARE(again.obstacles.size(), 1);
        QCOMPARE(again.vias[0].spacing, 4.0);
        const auto refused = [&](const QJsonObject& rule, const char* word) {
            QJsonObject x = techJson();
            x.insert("rules", QJsonArray{rule});
            QString why;
            readTechnology(x, &why);
            return why.contains(QLatin1String(word)) ? QString() : why + QStringLiteral(" [wanted ") + QLatin1String(word) + QLatin1Char(']');
        };
        QCOMPARE(refused({{"name", "r"}, {"type", "density"}, {"layer", "M1"}, {"min", 1}}, "'type'"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "width"}, {"layer", "M1"}, {"min", 0}}, "'min'"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "width"}, {"layer", "M9"}, {"min", 1}}, "routing metal"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "width"}, {"layer", "M1"}, {"min", 1}, {"mni", 1}}, "'mni'"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "width"}, {"layer", "M1"}, {"min", 1}, {"to", "40/0"}}, "'to'"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "exclusion"}, {"layer", "M1"}, {"to", "2/0"}, {"min", 1}}, "metals do not meet"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "exclusion"}, {"layer", "M1"}, {"to", "M2"}, {"min", 1}}, "names the routing metal M2"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "inclusion"}, {"layer", "M1"}, {"min", 1}}, "'of'"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "enclosure"}, {"layer", "M1"}, {"by", "M2"}, {"min", 1}}, "enclosure"), QString());
        QCOMPARE(refused({{"name", "r"}, {"type", "spacing"}, {"layer", "9/9"}, {"min", 1}}, "spacing rule"), QString());
        // Two rules of one name: which a finding broke would not be known.
        QJsonObject twice = techJson();
        twice.insert("rules", QJsonArray{QJsonObject{{"name", "M1.W"}, {"type", "width"}, {"layer", "M1"}, {"min", 1}},
                                         QJsonObject{{"name", "m1.w"}, {"type", "width"}, {"layer", "M1"}, {"min", 2}}});
        readTechnology(twice, &e);
        QVERIFY2(e.contains("Two rules are named m1.w"), qPrintable(e));
        // A class asking for a via the technology has not.
        QJsonObject x = techJson();
        QJsonArray classes = x.value("classes").toArray();
        QJsonObject c0 = classes[0].toObject();
        QJsonArray v9;
        v9.append("V9");
        c0.insert("vias", v9);
        classes[0] = c0;
        x.insert("classes", classes);
        readTechnology(x, &e);
        QVERIFY2(e.contains("V9"), qPrintable(e));
    }

    void cutsOfOneLayerKeepTheirSpacingWhicheverVia()
    {
        // V1 and its array on one cut layer: a cut of one 1 µm from the
        // other's (2 needed) is found, whichever via each is.
        QJsonObject o = techJson();
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 2}},
                                    QJsonObject{{"name", "V1x2"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 1}, {"cuts", QJsonArray{2, 2}},
                                                {"cut_spacing", 1}, {"enclosure", 1}, {"spacing", 2}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0);
        pad(p, 0, 100, 0);
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0))};
        p.cuts.append({rect(p, 49, 2, 51, 4), 1});   // a cut already there, of the array's layer
        Router router(p);
        QVERIFY(router.prepare());
        Result r;
        r.nets.resize(1);
        r.nets[0].status = NetResult::Status::Routed;
        r.nets[0].runs = {Run{0, {0, 0}, {p.units(100), 0}, p.units(2)}};
        r.nets[0].vias = {ViaPlaced{0, {p.units(50), 0}}};
        bool near = false;
        for (const Finding& f : verify(router.problem(), r).findings) near = near || f.kind == QLatin1String("via_spacing");
        QVERIFY2(near, qPrintable(describe(verify(router.problem(), r))));
        // A rule on V1 is a rule on its cut layer: the array's cuts, 1 µm
        // inside its 5 µm landing, are not enclosed by 2 µm of M2.
        Problem ruled = router.problem();
        ruled.tech.rules.append(DesignRule{QStringLiteral("enclosure"), QStringLiteral("V1.EN.9"), QStringLiteral("V1"), QStringLiteral("M2"), 2});
        Result arrayed;
        arrayed.nets.resize(1);
        arrayed.nets[0].status = NetResult::Status::Routed;
        arrayed.nets[0].runs = {Run{0, {0, 0}, {p.units(50), 0}, p.units(2)}, Run{1, {p.units(50), 0}, {p.units(50), p.units(30)}, p.units(2)},
                                Run{0, {p.units(50), p.units(30)}, {p.units(100), p.units(30)}, p.units(2)}};
        pad(ruled, 0, 100, 30);
        ruled.nets[0].terminals[1] = at(ruled, 100, 30);
        arrayed.nets[0].vias = {ViaPlaced{1, {p.units(50), 0}}, ViaPlaced{1, {p.units(50), p.units(30)}}};
        bool enclosed = true;
        for (const Finding& f : verify(ruled, arrayed).findings) enclosed = enclosed && !(f.kind == QLatin1String("enclosure") && f.rule == QLatin1String("V1.EN.9"));
        QVERIFY2(!enclosed, qPrintable(describe(verify(ruled, arrayed))));
    }

    void newCutsKeepApartBetweenNetsAndFromCutsThere()
    {
        // V1's cuts 7 µm apart (a rule), the array on the same cut layer 2.
        QJsonObject o = techJson();
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 2}},
                                    QJsonObject{{"name", "V1x2"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 1}, {"cuts", QJsonArray{2, 2}},
                                                {"cut_spacing", 1}, {"enclosure", 1}, {"spacing", 2}}});
        o.insert("rules", QJsonArray{QJsonObject{{"name", "V1.S.1"}, {"type", "spacing"}, {"layer", "V1"}, {"min", 7}}});
        // Two nets from M1 pads to M2 pads 8 µm apart: from the pads' middles
        // their cuts would be 6 µm apart, so one via keeps off the other's.
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.vias[0].spacing, 7.0);
        for (const double y : {0.0, 8.0}) {
            pad(p, 0, 0, y);
            pad(p, 1, 100, y);
        }
        p.nets = {net("a", at(p, 0, 0), at(p, 100, 0)), net("b", at(p, 0, 8), at(p, 100, 8))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 2);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QVERIFY(viaCount(r) >= 2);
        // A cut of the array's already there by a's pad on M2: a's V1 keeps
        // 7 µm from it whichever via made it.
        Problem q = problemOf(tech(o));
        pad(q, 0, 0, 0);
        pad(q, 1, 100, 0);
        q.cuts.append({rect(q, 99.5, 6, 100.5, 7), 1});
        q.nets = {net("a", at(q, 0, 0), at(q, 100, 0))};
        Verification w;
        const Result s = routeAndCheck(q, &w);
        QCOMPARE(s.routed(), 1);
        QVERIFY2(w.clean(), qPrintable(describe(w)));
        QVERIFY(viaCount(s) >= 1);
        // A cut layer for two pairs of metals is refused.
        QJsonObject three = techJson();
        QJsonArray metals = three.value("metals").toArray();
        metals.append(QJsonObject{{"name", "M3"}, {"layer", "4/0"}, {"direction", "h"}});
        three.insert("metals", metals);
        QJsonArray vias = three.value("vias").toArray();
        vias.append(QJsonObject{{"name", "V2"}, {"layer", "3/0"}, {"between", QJsonArray{"M2", "M3"}}, {"size", 2}, {"enclosure", 1}});
        three.insert("vias", vias);
        QString e;
        readTechnology(three, &e);
        QVERIFY2(e.contains("V1") && e.contains("V2") && e.contains("3/0"), qPrintable(e));
    }

    void aClockwisePadIsItsNetsOwnMetal()
    {
        // KLayout writes its polygons clockwise. A 10 µm contact so, and a
        // via on it whose 18 µm landing (M1's area rule) holds it whole: the
        // check's nonzero unions took the clockwise contact against the
        // counterclockwise landing for a hole - the piece 224 µm², narrower
        // than M1's width rule round the hole, and the cut not enclosed.
        QJsonObject o = techJson();
        o.insert("rules", QJsonArray{QJsonObject{{"name", "M1.A.1"}, {"type", "area"}, {"layer", "M1"}, {"min", 300}},
                                     QJsonObject{{"name", "M1.W.1"}, {"type", "width"}, {"layer", "M1"}, {"min", 2}},
                                     QJsonObject{{"name", "V1.EN.1"}, {"type", "enclosure"}, {"layer", "V1"}, {"by", "M1"}, {"min", 2}}});
        Problem p = problemOf(tech(o));
        QCOMPARE(p.tech.landing(0, 0, 2), 18.0);
        Poly contact = rect(p, -5, -5, 5, 5);
        std::reverse(contact.begin(), contact.end());
        QVERIFY(area2(contact) < 0);
        p.metal.append({contact, 0});
        pad(p, 1, 60, 0, 10);
        p.nets = {net("n", at(p, 0, 0, 0), at(p, 60, 0, 1))};
        QVERIFY(!p.oriented());
        Result r;
        NetResult x;
        x.status = NetResult::Status::Routed;
        x.vias = {ViaPlaced{0, {p.units(3), 0}}};
        x.runs = {Run{1, {p.units(3), 0}, {p.units(60), 0}, p.units(2)}};
        r.nets = {x};
        const Verification v = verify(p, r);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        // The router turns them as it reads them.
        Router router(p);
        QVERIFY(router.problem().oriented());
        QVERIFY(router.prepare());
        const Result routed = router.run();
        QCOMPARE(routed.routed(), 1);
        QVERIFY2(verify(p, routed).clean(), qPrintable(describe(verify(p, routed))));
    }

    void viasStackWhereTheWayUpIsOneCell()
    {
        // A contact on M1 under its pad on M3, each as small as its landing:
        // the way is V1 and V2 stacked at its middle. A net's vias were
        // kept a cut's spacing apart whatever their layers, so that after V1
        // no V2 could follow there - and A*, a cell closed once, lost ways
        // through such cells (a signal M3's width rule kept off it, under
        // its pad on M1, went no further).
        QJsonObject o = techJson();
        o.insert("metals", QJsonArray{QJsonObject{{"name", "M1"}, {"layer", "1/0"}, {"direction", "h"}}, QJsonObject{{"name", "M2"}, {"layer", "2/0"}, {"direction", "v"}},
                                      QJsonObject{{"name", "M3"}, {"layer", "4/0"}, {"direction", "h"}}});
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 3}},
                                    QJsonObject{{"name", "V2"}, {"layer", "5/0"}, {"between", QJsonArray{"M2", "M3"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 3}}});
        Problem p = problemOf(tech(o));
        pad(p, 0, 0, 0, 4);
        pad(p, 2, 0, 0, 4);
        p.nets = {net("n", at(p, 0, 0, 0), at(p, 0, 0, 2))};
        Verification v;
        const Result r = routeAndCheck(p, &v);
        QCOMPARE(r.routed(), 1);
        QVERIFY2(v.clean(), qPrintable(describe(v)));
        QCOMPARE(viaCount(r), 2);
        QCOMPARE(r.nets[0].vias[0].at, r.nets[0].vias[1].at);
    }

    void padsArePairedByLeastDistance()
    {
        const QVector<Pt> starts = {{0, 0}, {0, 10}, {0, 20}};
        const QVector<Pt> pads = {{100, 21}, {100, 1}, {100, 11}, {100, 500}};
        QCOMPARE(assignPads(starts, pads), (QVector<int>{1, 2, 0}));
        // A pair kept by hand, the rest paired round it.
        QCOMPARE(assignPads(starts, pads, {{0, 0}}), (QVector<int>{0, 1, 2}));
        // More starts than pads: one left without.
        QCOMPARE(assignPads(starts, {{100, 9}}).count(-1), 2);
    }

    void padsArePairedByALineAt45sLength()
    {
        // Where lines may run at 45° an offset along both x and y is
        // shorter: the other pairing is the least (143 against 152; along x
        // and y 190 against 170).
        const QVector<Pt> starts = {{90, 0}, {20, 0}}, pads = {{90, 80}, {80, 30}};
        QCOMPARE(assignPads(starts, pads), (QVector<int>{0, 1}));
        QCOMPARE(assignPads(starts, pads, {}, true), (QVector<int>{1, 0}));
        QCOMPARE(lineDistance({0, 0}, {-30, 40}, false), 70.0);
        QVERIFY(std::abs(lineDistance({0, 0}, {-30, 40}, true) - (10 + 30 * std::numbers::sqrt2)) < 1e-9);
    }

    void tooMuchMemoryIsRefusedBeforeARun()
    {
        Problem p = problemOf(tech(techJson(2, 2, 0.1)));   // a 0.1 µm grid over 4 mm
        p.options.maxMemory = 16;
        pad(p, 0, 0, 0);
        pad(p, 0, 4000, 0);
        p.nets = {net("a", at(p, 0, 0), at(p, 4000, 0))};
        Router router(p);
        QVERIFY(!router.prepare());
        QVERIFY2(router.error().contains("max_memory_mb"), qPrintable(router.error()));
    }

    // A chip rebuilt from its
    // description: 8 x 5 mm, 100 two-metal MoM capacitors in a 10 x 10
    // array, 200 pads round the edge, a net from each plate to its own pad.
    // Line/space and the pairing as QUCS_ROUTER_BENCH says: "10/4",
    // "10/4 random", "20/10 random"... Prints what it took; asserts only that
    // the routes it reports are correct.
    void aLargeChip()
    {
        const QString spec = qEnvironmentVariable("QUCS_ROUTER_BENCH");
        if (spec.isEmpty()) QSKIP("QUCS_ROUTER_BENCH=\"10/4\" (or \"20/10 random\", ...) to run it");
        const QStringList parts = spec.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        const double width = parts.value(0).section('/', 0, 0).toDouble(), space = parts.value(0).section('/', 1, 1).toDouble();
        const bool random = parts.contains("random");
        const double grid = qEnvironmentVariableIsSet("QUCS_ROUTER_GRID") ? qEnvironmentVariable("QUCS_ROUTER_GRID").toDouble() : 2.0;
        QJsonObject o = techJson(width, space, grid);
        o.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 4}, {"enclosure", 2}, {"spacing", 4}}});
        o.insert("classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", width}}});
        o.insert("area", QJsonObject{{"box", QJsonArray{0, 0, 8000, 5000}}});
        // QUCS_ROUTER_BENCH_DIAGONALS="M1" (or "M1 M2"): those metals take 45° runs.
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_BENCH_DIAGONALS")) {
            const QStringList names = qEnvironmentVariable("QUCS_ROUTER_BENCH_DIAGONALS").split(QLatin1Char(' '), Qt::SkipEmptyParts);
            QJsonArray ms = o.value("metals").toArray();
            for (int i = 0; i < ms.size(); ++i) {
                QJsonObject m = ms.at(i).toObject();
                if (names.contains(m.value("name").toString())) m.insert("diagonals", true);
                ms[i] = m;
            }
            o.insert("metals", ms);
        }
        Problem p = problemOf(tech(o));
        p.options.threads = qEnvironmentVariableIntValue("QUCS_ROUTER_THREADS");
        p.options.maxMemory = 32768;
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_WEIGHT")) p.options.searchWeight = qEnvironmentVariable("QUCS_ROUTER_WEIGHT").toDouble();
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_GROWTH")) p.options.presentGrowth = qEnvironmentVariable("QUCS_ROUTER_GROWTH").toDouble();
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_HISTORY")) p.options.historyGain = qEnvironmentVariable("QUCS_ROUTER_HISTORY").toDouble();
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_PASSES")) p.options.passes = qEnvironmentVariableIntValue("QUCS_ROUTER_PASSES");
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_NOTCH")) p.tech.notch = qEnvironmentVariable("QUCS_ROUTER_NOTCH").toDouble();
        if (qEnvironmentVariable("QUCS_ROUTER_ARRAY") == QLatin1String("2x2")) {
            // The black-box test's array: four 3 µm cuts 2 µm apart, 1 µm enclosed.
            Via& v = p.tech.vias[0];
            v.size = 3;
            v.cols = v.rows = 2;
            v.cutSpacing = 2;
            v.landingLower = v.landingUpper = v.outline() + 2;
        }
        // Capacitors: 200 x 150 µm, buses 12 µm at either side on both
        // metals with a row of cuts, fingers 4 µm wide 4 µm apart, their tips
        // 2 µm from the other bus.
        QVector<Pt> plates;
        for (int cy = 0; cy < 10; ++cy)
            for (int cx = 0; cx < 10; ++cx) {
                const double x0 = 1100 + cx * 600, y0 = 800 + cy * 340;
                for (int m = 0; m < 2; ++m) {
                    p.metal.append({rect(p, x0, y0, x0 + 12, y0 + 150), m});
                    p.metal.append({rect(p, x0 + 188, y0, x0 + 200, y0 + 150), m});
                    for (int f = 0; f < 9; ++f) {
                        const double fy = y0 + 4 + f * 16;
                        p.metal.append({rect(p, x0 + 12, fy, x0 + 186, fy + 4), m});
                        p.metal.append({rect(p, x0 + 14, fy + 8, x0 + 188, fy + 12), m});
                    }
                }
                for (int k = 0; k < 14; ++k) {
                    p.cuts.append({rect(p, x0 + 4, y0 + 5 + k * 10, x0 + 8, y0 + 9 + k * 10), 0});
                    p.cuts.append({rect(p, x0 + 192, y0 + 5 + k * 10, x0 + 196, y0 + 9 + k * 10), 0});
                }
                plates.append({p.units(x0 + 6), p.units(y0 + 75)});
                plates.append({p.units(x0 + 194), p.units(y0 + 75)});
            }
        // Pads: 80 µm on M2, 66 along each long side, 34 along each short one.
        QVector<Pt> pads;
        for (int i = 0; i < 66; ++i) {
            pads.append({p.units(250 + i * 115), p.units(150)});
            pads.append({p.units(250 + i * 115), p.units(4850)});
        }
        for (int i = 0; i < 34; ++i) {
            pads.append({p.units(150), p.units(560 + i * 115)});
            pads.append({p.units(7850), p.units(560 + i * 115)});
        }
        for (const Pt& q : pads) p.metal.append({rect(p, p.um(q.x) - 40, p.um(q.y) - 40, p.um(q.x) + 40, p.um(q.y) + 40), 1});
        QVector<int> pairing;
        if (random) {
            QRandomGenerator g(5112026);
            pairing.resize(200);
            std::iota(pairing.begin(), pairing.end(), 0);
            std::shuffle(pairing.begin(), pairing.end(), g);
        } else {
            pairing = assignPads(plates, pads);
        }
        for (int i = 0; i < 200; ++i) {
            // "anywhere": the line ends where it meets its plate (a 20 µm line
            // cannot reach a 12 µm bus's middle past the other plate's fingers).
            const Terminal::Mode mode = parts.contains("anywhere") ? Terminal::Mode::Anywhere : Terminal::Mode::Centre;
            Net n = net(QStringLiteral("c%1%2").arg(i / 2).arg(i % 2 ? 'b' : 'a'), at(p, p.um(plates[i].x), p.um(plates[i].y), -1, mode),
                        at(p, p.um(pads[pairing[i]].x), p.um(pads[pairing[i]].y)));
            p.nets.append(n);
        }
        double lower = 0;
        for (int i = 0; i < 200; ++i) lower += p.um(std::abs(plates[i].x - pads[pairing[i]].x) + std::abs(plates[i].y - pads[pairing[i]].y));
        QElapsedTimer timer;
        timer.start();
        Router router(p);
        QVERIFY2(router.prepare(), qPrintable(router.error()));
        const double prepared = timer.elapsed() / 1000.0;
        Progress progress;
        progress.pass = [](const PassRow& row) {
            printf("  pass %d%s: routed %d, failed %d, contested %d, %.1f mm, %.2f s\n", row.pass, row.cleanup ? " (clean-up)" : "", row.routed,
                   row.failed, row.contested, row.length / 1000, row.seconds);
            fflush(stdout);
        };
        const Result r = router.run({}, {}, progress);
        const double routed = timer.elapsed() / 1000.0;
        const Verification v = verify(router.problem(), r);
        const double checked = timer.elapsed() / 1000.0;
        // The process's peak: none on Windows, which has no getrusage (0
        // there); ru_maxrss is bytes on macOS and kilobytes on Linux.
        double processPeakMb = 0;
#ifndef _WIN32
        struct rusage use {};
        getrusage(RUSAGE_SELF, &use);
#ifdef __APPLE__
        processPeakMb = double(use.ru_maxrss) / 1048576.0;
#else
        processPeakMb = double(use.ru_maxrss) / 1024.0;
#endif
#endif
        int vias = 0, fills = 0;
        for (const NetResult& n : r.nets) {
            vias += n.vias.size();
            fills += n.fills.size();
        }
        double length = 0;
        for (const NetResult& n : r.nets) length += p.um(n.length);
        QMap<QString, int> kinds;
        for (const Finding& f : v.findings) ++kinds[f.kind];
        printf("%s, grid %g µm, %d threads: prepare %.2f s, route %.2f s (%s, %d passes), check %.2f s; routed %d of 200, %d vias, %.1f mm (%.1f mm "
               "lower bound); %lld states searched; router peak %.0f MB, process peak %.0f MB; findings %d",
               qPrintable(spec), grid, router.problem().options.threads, prepared, routed - prepared, qPrintable(r.stopped), int(r.passes.size()),
               checked - routed, r.routed(), vias, length / 1000, lower / 1000, (long long)r.statesSearched, r.peakBytes / 1048576.0,
               processPeakMb, int(v.findings.size()));
        for (auto it = kinds.begin(); it != kinds.end(); ++it) printf(" %s %d", qPrintable(it.key()), it.value());
        printf("; notch fills %d\n", fills);
        for (const QString& n : r.notes) printf("  note: %s\n", qPrintable(n));
        for (const Crowding& c : r.crowding) printf("  crowding %.0f %%\n", c.use * 100);
        for (int i = 0, shown = 0; i < v.findings.size() && shown < 6; ++i)
            if (v.findings[i].kind != QLatin1String("unroutable") || i < 2) {
                printf("  finding: %s\n", qPrintable(v.findings[i].text));
                ++shown;
            }
        if (qEnvironmentVariableIsSet("QUCS_ROUTER_DUMP")) {
            const NetResult& d = r.nets[qEnvironmentVariableIntValue("QUCS_ROUTER_DUMP")];
            for (const Run& run : d.runs) printf("  run M%d (%g,%g)-(%g,%g)\n", run.metal + 1, p.um(run.a.x), p.um(run.a.y), p.um(run.b.x), p.um(run.b.y));
            for (const ViaPlaced& vp : d.vias) printf("  via (%g,%g)\n", p.um(vp.at.x), p.um(vp.at.y));
        }
        int wrong = 0;
        for (const Finding& f : v.findings) wrong += f.kind != QLatin1String("unroutable");
        QCOMPARE(wrong, 0);
    }

    void cancelledRunKeepsWhatItHas()
    {
        Problem p = problemOf(tech());
        for (int i = 0; i < 6; ++i) {
            pad(p, 0, 0, i * 20);
            pad(p, 0, 200, (5 - i) * 20);
            p.nets.append(net(QStringLiteral("n%1").arg(i), at(p, 0, i * 20), at(p, 200, (5 - i) * 20)));
        }
        Router router(p);
        QVERIFY(router.prepare());
        std::atomic_bool cancel{true};
        Progress progress;
        progress.cancel = &cancel;
        const Result r = router.run({}, {}, progress);
        QCOMPARE(r.stopped, QStringLiteral("cancelled"));
        QCOMPARE(r.nets.size(), 6);
    }

    // Random jobs, each routed whole, stopped after a random batch, on one
    // thread and on three, and again with its routes kept after a net moved:
    // whatever the router keeps, the check on the shapes drawn finds no fault
    // in it - only nets not routed. QUCS_ROUTER_FUZZ=<seconds> to run it,
    // QUCS_ROUTER_FUZZ_SEED=<n> its first round, QUCS_ROUTER_FUZZ_ONE=1 that
    // round alone (with its routes printed).
    void fuzzRandomJobs()
    {
        const int seconds = qEnvironmentVariableIntValue("QUCS_ROUTER_FUZZ");
        if (seconds <= 0) QSKIP("QUCS_ROUTER_FUZZ=<seconds> to run it");
        const quint32 first = quint32(qEnvironmentVariableIntValue("QUCS_ROUTER_FUZZ_SEED"));
        const bool one = qEnvironmentVariableIsSet("QUCS_ROUTER_FUZZ_ONE");
        const bool diagonals = qEnvironmentVariableIsSet("QUCS_ROUTER_FUZZ_DIAGONALS");
        QElapsedTimer clock;
        clock.start();
        int rounds = 0, faults = 0, notches = 0;
        for (quint32 seed = first; clock.elapsed() < seconds * 1000LL; ++seed) {
            ++rounds;
            const QString fault = fuzzRound(seed, one, &notches, nullptr, diagonals);
            if (!fault.isEmpty()) {
                ++faults;
                printf("FUZZ seed %u: %s\n", seed, qPrintable(fault));
                fflush(stdout);
            }
            if (one) break;
        }
        printf("FUZZ %d rounds from seed %u, %d with faults; %d notch findings\n", rounds, first, faults, notches);
        QCOMPARE(faults, 0);
    }

    void padsMeetingAtACornerAreOnePiece()
    {
        // Two nets' pads corner to corner: one piece of metal to the check
        // on the drawn shapes (a short), and so to the router - the job is
        // refused as for pads that overlap, not routed and then found short.
        Problem p = problemOf(tech());
        p.metal.append({rect(p, 50, 27, 60, 37), 0});
        p.metal.append({rect(p, 60, 17, 70, 27), 0});
        pad(p, 0, 0, 32);
        pad(p, 0, 120, 22);
        p.nets = {net("a", at(p, 55, 32), at(p, 0, 32)), net("b", at(p, 65, 22), at(p, 120, 22))};
        Router router(p);
        QVERIFY(!router.prepare());
        QVERIFY2(router.error().contains("Nets a and b have terminals on the same metal"), qPrintable(router.error()));
        // Apart by a unit: two pieces, routed.
        p.metal[1] = {rect(p, 60.001, 17, 70, 26.999), 0};
        Router apart(p);
        QVERIFY2(apart.prepare(), qPrintable(apart.error()));
    }

    void aTreesViasKeepTheirSpacing()
    {
        // The fuzzer's job that found it (seed 1144 as the generator was
        // then): n2's second leg left the tree on M2 a cell from its first
        // leg's via and dropped through a via of its own there - two 2 x 1
        // arrays overlapping. A leg's search kept its via from the vias on
        // its own way only, and that way stops where it leaves the tree.
        QJsonObject o{{"name", "fuzz"},
                      {"grid", 0.25},
                      {"metals", QJsonArray{QJsonObject{{"name", "M1"}, {"layer", "1/0"}, {"direction", "h"}}, QJsonObject{{"name", "M2"}, {"layer", "2/0"}, {"direction", "v"}}}},
                      {"vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "11/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"cuts", QJsonArray{2, 1}},
                                                      {"cut_spacing", 1}, {"enclosure", 0.5}, {"spacing", 1}}}},
                      {"classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", 3}}, QJsonObject{{"name", "wide"}, {"width", 6}, {"spacing", 1.5}}}},
                      {"spacing", QJsonObject{{"same_layer", 1}, {"to_metal", 3}, {"to_terminal", 1}, {"notch", 1}}},
                      {"obstacles", QJsonArray{QJsonObject{{"name", "etch"}, {"layer", "30/0"}, {"clearance", 1}}}},
                      {"area", QJsonObject{{"margin", 20}}}};
        Problem p = problemOf(tech(o));
        const double boxes[][4] = {{74, 80.25, 84, 90.25},     {105, 94.5, 111, 100.5}, {167, 4.5, 177, 14.5},     {90.75, 33, 96.75, 39},
                                   {22.5, 87, 32.5, 97},       {86.25, 130, 90.25, 134}, {-1.75, 13.75, 2.25, 17.75}, {130, 13.75, 136, 19.75},
                                   {129.5, 98.25, 133.5, 102.25}, {132, 60.75, 136, 64.75}, {99.25, 132.25, 105.25, 138.25}, {12.25, 76.5, 16.25, 80.5},
                                   {22, 27.5, 26, 31.5},       {40, 136, 44, 140},       {144.75, 115, 148.75, 119}, {60, 94.5, 70, 104.5}};
        for (const auto& b : boxes) p.metal.append({rect(p, b[0], b[1], b[2], b[3]), 0});
        p.metal.append({rect(p, 178.75, 55, 184.75, 61), 1});
        struct End {
            double x, y;
            int metal;
            Terminal::Mode mode;
        };
        const auto C = Terminal::Mode::Centre, E = Terminal::Mode::Exact;
        const QVector<QPair<int, QVector<End>>> nets = {
            {0, {{79, 85.25, -1, E}, {108, 97.5, -1, E}, {55.25, 42.5, 0, C}}},     {0, {{172, 9.5, 0, C}, {93.75, 36, 0, C}, {27.5, 92, 0, C}}},
            {0, {{88.25, 132, 0, C}, {0.25, 15.75, 0, C}, {133, 16.75, 0, C}}},    {0, {{131.5, 100.25, 0, C}, {114.25, 70.5, 0, C}, {134, 62.75, 0, C}}},
            {1, {{102.25, 135.25, -1, C}, {177.75, 77.5, 0, C}}},                  {0, {{59.25, 64, -1, C}, {14.25, 78.5, -1, C}, {24, 29.5, -1, C}}},
            {0, {{181.75, 58, 1, C}, {42, 138, -1, C}}},                           {0, {{146.75, 117, 0, E}, {65, 99.5, -1, C}}}};
        for (int n = 0; n < nets.size(); ++n) {
            Net x;
            x.name = QStringLiteral("n%1").arg(n);
            x.netClass = nets.at(n).first;
            for (const End& e : nets.at(n).second) x.terminals.append(at(p, e.x, e.y, e.metal, e.mode));
            p.nets.append(x);
        }
        Router router(p);
        QVERIFY(router.prepare());
        const Result r = router.run();
        const Verification v = verify(router.problem(), r);
        for (const Finding& f : v.findings) QVERIFY2(f.kind == QLatin1String("unroutable"), qPrintable(f.text));
        QCOMPARE(r.nets.at(2).status, NetResult::Status::Routed);
        QVERIFY(r.nets.at(2).vias.size() >= 2);
    }

    // The rounds of fuzzRandomJobs that found faults, again (a round is its
    // seed's): an 'anywhere' terminal with no shape under it left short of
    // its point (5038, 5046); a slot under the notch rule that no fill fits,
    // left by a run whole (7203), stopped (9139) and from kept routes (9177,
    // 9195). (The via of seeds 1116 and 1144 is aTreesViasKeepTheirSpacing:
    // the generator has drawn more since.)
    void theFuzzersFaultsStayFixed()
    {
        for (const quint32 seed : {1116u, 1144u, 5038u, 5046u, 7203u, 9139u, 9177u, 9195u}) {
            int givenUp = 0;
            const QString fault = fuzzRound(seed, false, nullptr, &givenUp);
            QVERIFY2(fault.isEmpty(), qPrintable(QStringLiteral("seed %1: %2").arg(seed).arg(fault)));
            // 9177's net finds its way round its slot, once the keep-out
            // takes in the metal that only touches the slot.
            if (seed == 9177) QCOMPARE(givenUp, 0);
        }
        // With 45° runs (QUCS_ROUTER_FUZZ_DIAGONALS): a width rule a square
        // measured across a diagonal (15, 39, 101), the rounding along a 45°
        // edge (19, 104), a line's tapered end off its pad's corner (87), a
        // branch's acute wedge filled with a spike (48), a step over a pad's
        // corner (38, 80, 134).
        // ... a route kept through a notch's re-route next to the keep-out of
        // another net's slot (142), the opening's rounding beside
        // a 45° edge taken for a narrowness (40093), a staircase for a short
        // diagonal through a cell its moves were not tested at (151), and a
        // slot's keep-out kept for a net that failed after, in another's way
        // (90145), and a net near a kept route left as it was, the route's
        // 45° runs not counted in its bounds (130065), and the fill squaring
        // a pad's corner by a 45° run's end found narrower than the width
        // rule, inside metal wider than it both ways (283).
        for (const quint32 seed : {15u, 19u, 38u, 39u, 48u, 80u, 87u, 101u, 104u, 134u, 142u, 151u, 283u, 40093u, 90145u, 130065u}) {
            const QString fault = fuzzRound(seed, false, nullptr, nullptr, true);
            QVERIFY2(fault.isEmpty(), qPrintable(QStringLiteral("seed %1 with diagonals: %2").arg(seed).arg(fault)));
        }
    }

private:
    // \a diagonals: lines at 45° on metals a second stream of the seed picks
    // (the first's draws as they are, so a round without is its seed's still).
    static QString fuzzRound(quint32 seed, bool print, int* notchFindings = nullptr, int* givenUp = nullptr, bool diagonals = false)
    {
        int notches = 0;
        int dropped = 0;   // nets given up over a slot no fill fits
        struct Dropped {
            int* to;
            int* from;
            ~Dropped()
            {
                if (to) *to += *from;
            }
        } droppedCount{givenUp, &dropped};
        struct Count {
            int* to;
            int* from;
            ~Count()
            {
                if (to) *to += *from;
            }
        } count{notchFindings, &notches};
        QRandomGenerator rng(seed);
        const auto pick = [&](std::initializer_list<double> v) { return *(v.begin() + rng.bounded(int(v.size()))); };
        const auto chance = [&](int percent) { return int(rng.bounded(100)) < percent; };
        const double grid = pick({0.25, 0.5, 1, 1});
        const double width = pick({1, 1.5, 2, 3});
        const double space = pick({1, 1.5, 2, 3});
        const int metals = 1 + int(rng.bounded(3));
        QJsonArray ms, vs;
        for (int m = 0; m < metals; ++m) {
            ms.append(QJsonObject{{"name", QStringLiteral("M%1").arg(m + 1)}, {"layer", QStringLiteral("%1/0").arg(m + 1)},
                                  {"direction", m % 2 ? "v" : (chance(80) ? "h" : "any")}});
            if (m + 1 < metals) {
                QJsonObject v{{"name", QStringLiteral("V%1").arg(m + 1)}, {"layer", QStringLiteral("%1/0").arg(m + 11)},
                              {"between", QJsonArray{QStringLiteral("M%1").arg(m + 1), QStringLiteral("M%1").arg(m + 2)}},
                              {"size", pick({0.5, 1, 2})}, {"enclosure", pick({0.25, 0.5, 1})}};
                if (chance(30)) {
                    v.insert("cuts", QJsonArray{1 + int(rng.bounded(2)), 1 + int(rng.bounded(2))});
                    v.insert("cut_spacing", pick({0.5, 1}));
                }
                if (chance(60)) v.insert("spacing", pick({1, 2, 3}));
                vs.append(v);
            }
        }
        // Now and then a second via between M1 and M2, the wide class's.
        const bool twoVias = metals > 1 && chance(25);
        if (twoVias)
            vs.append(QJsonObject{{"name", "VW"}, {"layer", "21/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", pick({1, 2})}, {"cuts", QJsonArray{2, 2}},
                                  {"cut_spacing", 0.5}, {"enclosure", 0.5}, {"spacing", pick({1, 2})}});
        QJsonObject spacing{{"same_layer", space}, {"to_metal", pick({1, 2, 3})}, {"to_terminal", pick({1, 2, 3})}};
        if (chance(30)) spacing.insert("notch", pick({1, 2, 3}));
        QJsonObject o{{"name", "fuzz"},
                      {"grid", grid},
                      {"metals", ms},
                      {"vias", vs},
                      {"classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", width}},
                                             twoVias ? QJsonObject{{"name", "wide"}, {"width", width * 2}, {"spacing", space * 1.5}, {"vias", QJsonArray{"VW"}}}
                                                     : QJsonObject{{"name", "wide"}, {"width", width * 2}, {"spacing", space * 1.5}}}},
                      {"spacing", spacing},
                      {"obstacles", QJsonArray{QJsonObject{{"name", "etch"}, {"layer", "30/0"}, {"clearance", pick({0, 1, 3})}}}},
                      {"area", QJsonObject{{"margin", 20}}}};
        if (chance(30)) {
            QJsonArray rules;
            rules.append(QJsonObject{{"name", "M1.S.1"}, {"type", "spacing"}, {"layer", "M1"}, {"min", space + pick({0.5, 1})}});
            if (chance(50)) rules.append(QJsonObject{{"name", "M1.A.1"}, {"type", "area"}, {"layer", "M1"}, {"min", pick({4, 10, 30})}});
            if (chance(30)) rules.append(QJsonObject{{"name", "M1.W.1"}, {"type", "width"}, {"layer", "M1"}, {"min", width}});
            o.insert("rules", rules);
        }
        if (diagonals) {
            QRandomGenerator d(seed ^ 0x5bd1e995u);
            QJsonArray withDiagonals = o.value("metals").toArray();
            bool any = false;
            for (int m = 0; m < withDiagonals.size(); ++m)
                if (d.bounded(100) < 60 || (m + 1 == withDiagonals.size() && !any)) {
                    QJsonObject x = withDiagonals.at(m).toObject();
                    x.insert("diagonals", true);
                    withDiagonals[m] = x;
                    any = true;
                }
            o.insert("metals", withDiagonals);
            const double dCosts[] = {0.75, 1, 1.2, 2};
            o.insert("costs", QJsonObject{{"bend", 2}, {"bend45", d.bounded(100) < 50 ? 0.5 : 1.5}, {"diagonal", dCosts[d.bounded(4)]}});
            if (d.bounded(100) < 30) o.insert("min_diagonal", 3 * grid);
        }
        QString error;
        const Technology t = readTechnology(o, &error);
        if (!error.isEmpty()) return QStringLiteral("the technology refused: ") + error;
        Problem p = problemOf(t);
        p.options.threads = 2;
        // Terminals well apart (no input fault for the check to find), pads
        // under most, a few pieces of metal of no net, obstacles and
        // keep-outs away from the terminals.
        const double reach = std::max(14.0, chance(50) ? 2 * (width + space) + 6 : 4 * (2 * width + 2 * space) + 6);
        const double sizeX = pick({80, 120, 200}), sizeY = sizeX * 0.7;
        QVector<QPointF> used;
        const auto spot = [&](QPointF* out) {
            for (int tries = 0; tries < 200; ++tries) {
                const QPointF c(std::round(rng.bounded(sizeX) / grid) * grid, std::round(rng.bounded(sizeY) / grid) * grid);
                bool clear = true;
                for (const QPointF& u : std::as_const(used)) clear = clear && std::hypot(c.x() - u.x(), c.y() - u.y()) >= reach;
                if (!clear) continue;
                used.append(c);
                *out = c;
                return true;
            }
            return false;
        };
        const int netCount = 2 + int(rng.bounded(16));
        for (int n = 0; n < netCount; ++n) {
            Net x;
            x.name = QStringLiteral("n%1").arg(n);
            x.netClass = chance(20) ? 1 : 0;
            const int ends = chance(20) ? 3 : 2;
            for (int e = 0; e < ends; ++e) {
                QPointF c;
                if (!spot(&c)) break;
                const int metal = chance(70) ? 0 : int(rng.bounded(metals));
                if (chance(80)) pad(p, metal, c.x(), c.y(), pick({4, 6, 10}));
                const int mode = int(rng.bounded(20));
                Terminal term = at(p, c.x(), c.y(), chance(50) ? metal : -1,
                                   mode < 3 ? Terminal::Mode::Exact : (mode < 5 ? Terminal::Mode::Anywhere : Terminal::Mode::Centre));
                x.terminals.append(term);
            }
            if (x.terminals.size() < 2) continue;
            x.fixed = chance(4);
            if (chance(10) && x.terminals.size() == 2) {
                const Pt a = x.terminals.at(0).at, b = x.terminals.at(1).at;
                x.guide = {a, Pt{b.x, a.y}};
                x.band = p.units(10);
            }
            p.nets.append(x);
        }
        if (p.nets.isEmpty()) return {};
        for (int k = int(rng.bounded(6)); k > 0; --k) {
            QPointF c;
            if (!spot(&c)) break;
            const double s = pick({3, 6, 12});
            const Poly box = rect(p, c.x() - s / 2, c.y() - s / 2, c.x() + s / 2, c.y() + s / 2);
            switch (rng.bounded(3)) {
            case 0: p.metal.append({box, int(rng.bounded(metals))}); break;
            case 1: p.obstacles.append({box, 0}); break;
            default: {
                KeepOut k;
                k.name = QStringLiteral("k%1").arg(p.keepOuts.size());
                k.outline = box;
                if (chance(50)) k.metals = {int(rng.bounded(metals))};
                k.letThrough = KeepOut::LetThrough(rng.bounded(3));
                if (chance(30) && !p.nets.isEmpty()) k.except = {p.nets.at(int(rng.bounded(p.nets.size()))).name};
                p.keepOuts.append(k);
            }
            }
        }
        // Pads and pieces of metal of different terminals as near as their
        // spacing (touching at a corner, say) are a fault of the job itself:
        // such a round is passed over (with no draw, so that later rounds
        // stay their seeds').
        for (int a = 0; a < p.metal.size(); ++a)
            for (int b = a + 1; b < p.metal.size(); ++b)
                if (p.metal.at(a).layer == p.metal.at(b).layer
                    && boxDistance2(boundsOf(p.metal.at(a).outline), boundsOf(p.metal.at(b).outline)) < double(p.units(t.toTerminal + t.toMetal)) * double(p.units(t.toTerminal + t.toMetal)))
                    return {};
        if (print) {
            printf("technology %s\n", QJsonDocument(o).toJson(QJsonDocument::Compact).constData());
            for (const Net& x : std::as_const(p.nets)) {
                printf("net %s class %d:", qPrintable(x.name), x.netClass);
                for (const Terminal& term : x.terminals) printf(" (%g, %g) m%d mode %d", p.um(term.at.x), p.um(term.at.y), term.metal, int(term.mode));
                printf("%s\n", x.guide.empty() ? "" : " guided");
            }
            for (const Shape& s : std::as_const(p.metal)) printf("metal %d box %g %g %g %g\n", s.layer, p.um(boundsOf(s.outline).x0), p.um(boundsOf(s.outline).y0), p.um(boundsOf(s.outline).x1), p.um(boundsOf(s.outline).y1));
            for (const Shape& s : std::as_const(p.obstacles)) printf("obstacle box %g %g %g %g\n", p.um(boundsOf(s.outline).x0), p.um(boundsOf(s.outline).y0), p.um(boundsOf(s.outline).x1), p.um(boundsOf(s.outline).y1));
            for (const KeepOut& k : std::as_const(p.keepOuts)) printf("keep-out %s metals %d\n", qPrintable(k.name), int(k.metals.size()));
        }
        const auto faultsOf = [&](const Router& router, const Result& r, const QString& how) -> QString {
            if (r.nets.size() != router.problem().nets.size()) return how + QStringLiteral(": %1 results for %2 nets").arg(r.nets.size()).arg(router.problem().nets.size());
            const Verification v = verify(router.problem(), r);
            QStringList bad;
            // Every net was asked for: each routed, kept, fixed or failed with
            // its reason - none left not run.
            for (int n = 0; n < r.nets.size(); ++n) {
                if (r.nets.at(n).status == NetResult::Status::NotRun) bad << QStringLiteral("%1 not run").arg(router.problem().nets.at(n).name);
                // Given no routes to keep, none is kept from a last run - not
                // even those a reroute round a slot keeps as they were.
                if (!how.startsWith(QLatin1String("kept")) && r.nets.at(n).status == NetResult::Status::Kept)
                    bad << QStringLiteral("%1 kept, though no routes were given to keep").arg(router.problem().nets.at(n).name);
                dropped += r.nets.at(n).reason.startsWith(QLatin1String("every way found leaves a slot"));
            }
            // (A notch no fill fits is a fault too: the net is routed again
            // around it, or not routed. Counted as well.)
            for (const Finding& f : v.findings) {
                if (f.kind == QLatin1String("notch")) ++notches;
                if (f.kind != QLatin1String("unroutable")) bad << f.kind + QStringLiteral(": ") + f.text;
            }
            if (print)
                for (int n = 0; n < r.nets.size(); ++n) {
                    const NetResult& x = r.nets.at(n);
                    printf("%s %s: %d status %s\n", qPrintable(how), qPrintable(router.problem().nets.at(n).name), int(x.status), qPrintable(x.reason));
                    for (const Run& run : x.runs) printf("  run m%d (%g, %g) (%g, %g) w %g\n", run.metal, p.um(run.a.x), p.um(run.a.y), p.um(run.b.x), p.um(run.b.y), p.um(run.width));
                    for (const ViaPlaced& vp : x.vias) printf("  via %d (%g, %g)\n", vp.via, p.um(vp.at.x), p.um(vp.at.y));
                    for (const auto& [fm, fq] : x.fills) {
                        printf("  fill m%d:", fm);
                        for (const Pt& v : fq) printf(" (%g, %g)", p.um(v.x), p.um(v.y));
                        printf("\n");
                    }
                }
            if (print && qEnvironmentVariableIsSet("QUCS_ROUTER_FUZZ_SHAPES")) {
                // Every metal shape, for a check outside: "SHAPE how layer x y ..." in units.
                for (const Shape& m : router.problem().metal) {
                    printf("SHAPE %s %d", qPrintable(how), m.layer);
                    for (const Pt& v : m.outline) printf(" %lld %lld", (long long)v.x, (long long)v.y);
                    printf("\n");
                }
                for (int n = 0; n < r.nets.size(); ++n)
                    for (const DrawnShape& d : drawnShapes(router.problem(), r.nets.at(n), n)) {
                        int layer = -1;
                        for (int l = 0; l < router.problem().tech.metals.size(); ++l)
                            if (router.problem().tech.metals.at(l).layer == d.layer) layer = l;
                        if (layer < 0) continue;
                        printf("SHAPE %s %d", qPrintable(how), layer);
                        for (const QPointF& v : d.points) printf(" %lld %lld", (long long)std::llround(v.x() / p.unit), (long long)std::llround(v.y() / p.unit));
                        printf("\n");
                    }
            }
            return bad.isEmpty() ? QString() : how + QStringLiteral(": ") + bad.join(QStringLiteral(" | "));
        };
        // Whole.
        int batches = 0;
        Result whole;
        {
            Router router(p);
            if (!router.prepare()) return {};   // refused before a run: nothing to check
            Progress progress;
            progress.batch = [&] { ++batches; };
            whole = router.run({}, {}, progress);
            const QString f = faultsOf(router, whole, QStringLiteral("whole"));
            if (!f.isEmpty()) return f;
        }
        // Stopped after a random batch.
        if (batches > 0) {
            Router router(p);
            router.prepare();
            const int stopAt = 1 + int(rng.bounded(batches));
            std::atomic_bool cancel{false};
            int seen = 0;
            Progress progress;
            progress.cancel = &cancel;
            progress.batch = [&] {
                if (++seen == stopAt) cancel = true;
            };
            const QString f = faultsOf(router, router.run({}, {}, progress), QStringLiteral("stopped after batch %1 of %2").arg(stopAt).arg(batches));
            if (!f.isEmpty()) return f;
        }
        // One thread and three: the same routes.
        {
            Problem q = p;
            q.options.threads = 1;
            Router a(q);
            a.prepare();
            const Result ra = a.run();
            q.options.threads = 3;
            Router b(q);
            b.prepare();
            const Result rb = b.run();
            for (int n = 0; n < ra.nets.size() && n < rb.nets.size(); ++n) {
                const NetResult &x = ra.nets.at(n), &y = rb.nets.at(n);
                bool same = x.status == y.status && x.runs.size() == y.runs.size() && x.vias.size() == y.vias.size();
                for (int k = 0; same && k < x.runs.size(); ++k) same = x.runs.at(k).a == y.runs.at(k).a && x.runs.at(k).b == y.runs.at(k).b;
                if (!same) return QStringLiteral("net %1 routed differently on one thread and on three").arg(p.nets.at(n).name);
            }
        }
        // Kept: one net's last pad moved, everything routed again from the
        // routes kept.
        {
            QVector<Kept> kept;
            for (int n = 0; n < whole.nets.size(); ++n)
                if (whole.nets.at(n).status == NetResult::Status::Routed) kept.append({p.nets.at(n).name, whole.nets.at(n)});
            Problem q = p;
            const int moved = int(rng.bounded(q.nets.size()));
            Terminal& last = q.nets[moved].terminals.last();
            QPointF c;
            if (spot(&c)) {
                last.at = {q.units(c.x()), q.units(c.y())};
                if (chance(70)) pad(q, last.metal < 0 ? 0 : last.metal, c.x(), c.y());
            }
            Router router(q);
            if (router.prepare()) {
                const QString f = faultsOf(router, router.run({}, kept), QStringLiteral("kept, %1 moved").arg(q.nets.at(moved).name));
                if (!f.isEmpty()) return f;
            }
        }
        return {};
    }
};

QTEST_GUILESS_MAIN(TestLayoutRouter)
#include "test_layout_router.moc"
