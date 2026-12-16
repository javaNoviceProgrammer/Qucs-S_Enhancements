/*
 * test_fem3_bands.cpp - a 3D mesh by band of layers' interfaces joined
 *                       (multiphysics/fem3_bands.h): the two plans' overlay
 *                       covering each triangle, the constraints exact on
 *                       what both bands' spaces hold - a uniform B's
 *                       potential across an interface among them -, the
 *                       gradients kept (the interpolations commuting with
 *                       ∇), the reduction's masters never constrained
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_bands.h"
#include "fem3_results.h"
#include "fem3_solver.h"
#include "fem_edge.h"

#include <QJsonDocument>
#include <QRegularExpression>
#include <QtTest>

#include <array>
#include <cmath>
#include <map>
#include <random>
#include <set>

using namespace qucs_s::fem;

namespace {

/// Whether this build is one whose solves are many times slower - a
/// sanitized one, as CI's Linux job is (QUCS_TEST_SLOW: its path in any).
bool slowBuild()
{
    if (qEnvironmentVariableIsSet("QUCS_TEST_SLOW")) return true;
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
    return false;
}

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

void addBox(Model& m, const QString& label, double x, double y, double z, double w, double d, double h)
{
    Node n = m.make(QStringLiteral("box"));
    n.label = label;
    n.props.insert(QStringLiteral("position"), pairOf(x, y));
    n.props.insert(QStringLiteral("size"), pairOf(w, d));
    n.props.insert(QStringLiteral("z"), QString::number(z, 'g', 17));
    n.props.insert(QStringLiteral("height"), QString::number(h, 'g', 17));
    m.add(m.geometry().tag, n);
}

/// A box of air 10 × 10 × 20 (mm) meshed to 2 by band, two blocks 1 × 1 × 1
/// in it asked to 0.2 - one near its floor at (\a x1, \a y1), one near its
/// top at (\a x2, \a y2): bands between them.
std::shared_ptr<const Mesh3> bandedMesh(double x1, double y1, double x2, double y2)
{
    Model m = Model::blank3d();
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("2"));
    m.mesh().props.insert(QStringLiteral("plan"), QStringLiteral("band"));
    addBox(m, QStringLiteral("air"), -5, -5, 0, 10, 10, 20);
    addBox(m, QStringLiteral("low"), x1, y1, 2, 1, 1, 1);
    addBox(m, QStringLiteral("high"), x2, y2, 16, 1, 1, 1);
    Node size = m.make(QStringLiteral("mesh/size"));
    size.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("low"), QStringLiteral("high")}}});
    size.props.insert(QStringLiteral("hmax"), QStringLiteral("0.2"));
    m.add(m.mesh().tag, size);
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *ps);
    if (!g.ok()) return nullptr;
    return buildMesh3(m, *ps, g.topology).mesh;
}

QJsonObject ofSide(const QString& object, const QString& side)
{
    return QJsonObject{{QStringLiteral("of"), QJsonArray{object}}, {QStringLiteral("side"), side}};
}

void addCylinder(Model& m, const QString& label, double x, double y, double z, double r, double h)
{
    Node c = m.make(QStringLiteral("cylinder"));
    c.label = label;
    c.props.insert(QStringLiteral("center"), pairOf(x, y));
    c.props.insert(QStringLiteral("radius"), QString::number(r, 'g', 17));
    c.props.insert(QStringLiteral("z"), QString::number(z, 'g', 17));
    c.props.insert(QStringLiteral("height"), QString::number(h, 'g', 17));
    m.add(m.geometry().tag, c);
}

/// Two blocks in a box of air as bandedMesh() has them, as a model (its
/// Plan by band, or one plan for every layer) - \a round: in a cylinder of
/// radius 5, the model's own outline a circle.
Model blocksModel(bool byBand, bool round = false)
{
    Model m = Model::blank3d();
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("2"));
    if (byBand) m.mesh().props.insert(QStringLiteral("plan"), QStringLiteral("band"));
    if (round) addCylinder(m, QStringLiteral("air"), 0, 0, 0, 5, 20);
    else addBox(m, QStringLiteral("air"), -5, -5, 0, 10, 10, 20);
    addBox(m, QStringLiteral("low"), -4, -1, 2, 1, 1, 1);
    addBox(m, QStringLiteral("high"), 2, 1, 16, 1, 1, 1);
    Node size = m.make(QStringLiteral("mesh/size"));
    size.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("low"), QStringLiteral("high")}}});
    size.props.insert(QStringLiteral("hmax"), QStringLiteral("0.2"));
    m.add(m.mesh().tag, size);
    return m;
}

/// A physics of \a order on every domain, its domain feature's \a key the
/// user's \a value.
QString addPhysics(Model& m, const QString& type, int order, const QString& feature, const QString& key, const QString& value)
{
    Node p = m.make(type);
    p.props.insert(QStringLiteral("order"), QString::number(order));
    const QString tag = p.tag;
    m.add(m.component().tag, p);
    for (Node& c : m.find(tag)->children)
        if (c.type == feature) {
            c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            c.props.insert(key, value);
        }
    return tag;
}

void addFeature(Model& m, const QString& physics, const QString& type, const QJsonObject& selection, const QJsonObject& props = {})
{
    Node f = m.make(type);
    f.props.insert(QStringLiteral("selection"), selection);
    for (auto it = props.begin(); it != props.end(); ++it) f.props.insert(it.key(), it.value());
    m.add(physics, f);
}

struct Solved3 {
    std::shared_ptr<const Mesh3> mesh;
    StudyResult3 r;
};
Solved3 solveModel(const Model& m)
{
    Solved3 out;
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *ps);
    if (!g.ok()) return out;
    const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
    out.mesh = mb.mesh;
    if (mb.mesh) out.r = solveStudy3(m, ps, mb.mesh);
    else out.r.error = mb.error;
    return out;
}

/// \a object's elements asked to \a h.
void addSize(Model& m, const QString& object, double h)
{
    Node size = m.make(QStringLiteral("mesh/size"));
    size.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{object}}});
    size.props.insert(QStringLiteral("hmax"), QString::number(h, 'g', 17));
    m.add(m.mesh().tag, size);
}

/// A 3D model meshed to \a hmax, its Plan by band or one for every layer.
Model emptyModel(bool byBand, double hmax)
{
    Model m = Model::blank3d();
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QString::number(hmax, 'g', 17));
    if (byBand) m.mesh().props.insert(QStringLiteral("plan"), QStringLiteral("band"));
    return m;
}

/// A cylinder "low" of radius 5 and height 10 (mm), one "top" of radius
/// \a r on it with its axis at (\a x, \a y), their outlines crossing; a
/// block in each, meshed finely.
Model crossingModel(bool byBand, double x, double y, double r)
{
    Model m = emptyModel(byBand, 2);
    addCylinder(m, QStringLiteral("low"), 0, 0, 0, 5, 10);
    addCylinder(m, QStringLiteral("top"), x, y, 10, r, 10);
    addBox(m, QStringLiteral("b1"), -1, -1, 4, 1, 1, 1);
    addBox(m, QStringLiteral("b2"), 0, 0, 15, 1, 1, 1);
    addSize(m, QStringLiteral("b1"), 0.3);
    addSize(m, QStringLiteral("b2"), 0.35);
    return m;
}

/// What is torn in a mesh's plans (empty: nothing): each side of a triangle
/// shared by another or on the geometry's outline, each boundary's edge
/// between nodes there are, a triangle on both sides of it inside.
QString tornIn(const Mesh3& m)
{
    for (std::size_t b = 0; b < m.bands.size(); ++b) {
        const Mesh& plan = *m.bands[b].plan;
        std::map<std::pair<int, int>, int> sides;
        for (const std::array<int, 3>& v : plan.triangles)
            for (int k = 0; k < 3; ++k) ++sides[std::minmax(v[std::size_t(k)], v[std::size_t((k + 1) % 3)])];
        std::set<std::pair<int, int>> outline;
        for (const Mesh::Edge& e : plan.edges) {
            if (e.a < 0 || e.b < 0 || e.a >= int(plan.nodes.size()) || e.b >= int(plan.nodes.size()))
                return QStringLiteral("band %1: a boundary's edge from node %2 to %3").arg(b).arg(e.a).arg(e.b);
            if (plan.topology->boundaries[std::size_t(e.boundary)].exterior()) outline.insert(std::minmax(e.a, e.b));
            else if (e.left < 0 || e.right < 0)
                return QStringLiteral("band %1: no triangle beside an inner boundary's edge").arg(b);
        }
        for (const auto& [side, n] : sides)
            if (n != 2 && !(n == 1 && outline.count(side))) {
                const QPointF p = plan.nodes[std::size_t(side.first)];
                return QStringLiteral("band %1: a side of %2 triangles at (%3, %4)").arg(b).arg(n).arg(p.x(), 0, 'g', 12).arg(p.y(), 0, 'g', 12);
            }
    }
    return {};
}

/// How many plan domains whole in two bands that meet - none merged into
/// them - have other triangles in one than in the other.
int domainsNotShared(const Mesh3& m)
{
    const auto whole = [](const Mesh3::Band& b, int d) {
        if (b.merged.empty()) return true;
        return b.merged[std::size_t(d)] == d && std::count(b.merged.begin(), b.merged.end(), d) == 1;
    };
    const auto trianglesOf = [](const Mesh& plan, int d) {
        std::set<std::set<std::pair<double, double>>> out;
        for (std::size_t t = 0; t < plan.triangles.size(); ++t) {
            if (plan.domain[t] != d) continue;
            std::set<std::pair<double, double>> corners;
            for (int v : plan.triangles[t]) corners.insert({plan.nodes[std::size_t(v)].x(), plan.nodes[std::size_t(v)].y()});
            out.insert(corners);
        }
        return out;
    };
    int out = 0;
    for (std::size_t b = 0; b + 1 < m.bands.size(); ++b)
        for (int d = 0; d < int(m.bands[b].plan->topology->domains.size()); ++d)
            if (whole(m.bands[b], d) && whole(m.bands[b + 1], d) && trianglesOf(*m.bands[b].plan, d) != trianglesOf(*m.bands[b + 1].plan, d)) ++out;
    return out;
}

/// Each interface's height and its two bands (finer, coarser).
struct Side {
    int height, fine, coarse;
};
std::vector<Side> sides(const Mesh3& m)
{
    std::vector<Side> out;
    for (std::size_t i = 0; i + 1 < m.bands.size(); ++i) {
        const int f = m.interfaceFiner[i];
        out.push_back({m.bands[i].last, f, f == int(i) ? int(i) + 1 : int(i)});
    }
    return out;
}

/// Each constrained row's mismatch on \a v: |v_dof - Σ w v_master|, the
/// largest, against v's largest.
double mismatch(const Constraints3& c, const std::vector<double>& v)
{
    double worst = 0, scale = 1e-300;
    for (double x : v) scale = std::max(scale, std::abs(x));
    for (std::size_t k = 0; k < c.dofs.size(); ++k) {
        double s = 0;
        for (const auto& [d, w] : c.rows[k]) s += w * v[std::size_t(d)];
        worst = std::max(worst, std::abs(v[std::size_t(c.dofs[k])] - s));
    }
    return worst / scale;
}

/// The plan triangles of band \a band with a prism beside height \a height.
std::vector<int> trianglesBeside(const Mesh3& m, int band, int height)
{
    const int layer = height == m.bands[std::size_t(band)].first ? height : height - 1;
    std::vector<int> out;
    for (std::size_t e = 0; e < m.prisms.size(); ++e)
        if (m.prismBand[e] == band && m.prismLayer[e] == layer) out.push_back(m.prismTriangle[e]);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

} // namespace

class TestFem3Bands : public QObject
{
    Q_OBJECT

private slots:
    /// Every fine triangle beside an interface covered by the other band's
    /// triangles exactly (its overlay's pieces' areas its own, to rounding):
    /// on five meshes of blocks put at random.
    void overlayCovers()
    {
        std::mt19937 rng(7);
        std::uniform_real_distribution<double> at(-4.5, 3.5);
        for (int trial = 0; trial < 5; ++trial) {
            const auto mesh = bandedMesh(at(rng), at(rng), at(rng), at(rng));
            QVERIFY(mesh && mesh->byBand());
            int checked = 0;
            for (const Side& s : sides(*mesh)) {
                const PlanLocator coarse(*mesh->bands[std::size_t(s.coarse)].plan, mesh->unitScale);
                const PlanLocator fine(*mesh->bands[std::size_t(s.fine)].plan, mesh->unitScale);
                for (int t : trianglesBeside(*mesh, s.fine, s.height)) {
                    const Corners& c = fine.corners(t);
                    const double area = std::abs((c[1].x() - c[0].x()) * (c[2].y() - c[0].y()) - (c[1].y() - c[0].y()) * (c[2].x() - c[0].x())) / 2;
                    const double covered = overlayArea(coarse, c);
                    QVERIFY2(std::abs(covered - area) <= 1e-9 * area,
                             qPrintable(QStringLiteral("trial %1, a triangle of %2 m² covered %3").arg(trial).arg(area).arg(covered)));
                    ++checked;
                }
            }
            QVERIFY(checked > 100);
        }
    }

    /// The triangle nearest a point, of those taken: at points in the plan
    /// and off it, on a plan fine in places and coarse in others, as near as
    /// the nearest of them all, tried one by one - none where they are
    /// farther off than half their longest sides.
    void nearestTriangle()
    {
        const auto mesh = bandedMesh(-4, -1, 2, 1);
        QVERIFY(mesh && mesh->byBand());
        std::mt19937 rng(5);
        std::uniform_real_distribution<double> xy(-7e-3, 7e-3), u(0, 1);
        int found = 0, none = 0;
        // (A third of them taken, then the large ones' half and few of the
        // small.)
        for (std::size_t n = 0; n < 2 * mesh->bands.size(); ++n) {
            const PlanLocator at(*mesh->bands[n / 2].plan, mesh->unitScale);
            std::vector<char> among(std::size_t(at.triangles()), 0);
            for (int t = 0; t < at.triangles(); ++t) {
                const Corners& c = at.corners(t);
                const bool large = std::hypot(c[1].x() - c[0].x(), c[1].y() - c[0].y()) > 0.8e-3;
                among[std::size_t(t)] = u(rng) < (n % 2 == 0 ? 0.3 : large ? 0.5 : 0.02);
            }
            // (How far off triangle t a point is; -1: too far.)
            const auto off = [&at](int t, QPointF p) {
                const Corners& c = at.corners(t);
                double least = 1e300, longest = 0;
                int left = 0;
                for (int k = 0; k < 3; ++k) {
                    const QPointF a = c[std::size_t(k)], d = c[std::size_t((k + 1) % 3)] - a, r = p - a;
                    const double s = std::clamp(QPointF::dotProduct(r, d) / QPointF::dotProduct(d, d), 0.0, 1.0);
                    least = std::min(least, std::hypot(r.x() - s * d.x(), r.y() - s * d.y()));
                    longest = std::max(longest, std::hypot(d.x(), d.y()));
                    left += d.x() * r.y() - d.y() * r.x() >= 0 ? 1 : -1;
                }
                if (std::abs(left) == 3) least = 0;
                return least <= 0.5 * longest ? least : -1.0;
            };
            for (int k = 0; k < 3000; ++k) {
                const QPointF p(xy(rng), xy(rng));
                double want = 1e300, xi = 0, eta = 0;
                for (int t = 0; t < at.triangles(); ++t)
                    if (const double o = among[std::size_t(t)] ? off(t, p) : -1; o >= 0) want = std::min(want, o);
                const int t = at.nearest(p, among, &xi, &eta);
                QCOMPARE(t >= 0, want < 1e300);
                ++(t >= 0 ? found : none);
                if (t < 0) continue;
                QVERIFY(among[std::size_t(t)]);
                QVERIFY2(std::abs(off(t, p) - want) <= 1e-12, qPrintable(QStringLiteral("%1 m off, not %2").arg(off(t, p)).arg(want)));
                const Corners& c = at.corners(t);
                const QPointF q = c[0] + (c[1] - c[0]) * xi + (c[2] - c[0]) * eta;
                QVERIFY(std::hypot(q.x() - p.x(), q.y() - p.y()) < 1e-12);
            }
        }
        QVERIFY2(found > 500 && none > 100, qPrintable(QStringLiteral("%1 found, %2 not").arg(found).arg(none)));
    }

    /// A nodal space's constraints exact on what both bands hold: a linear
    /// function (order 1), a quadratic (order 2) - each band's interpolant
    /// at an interface, the finer's rows the coarser's combinations -
    /// interpolated, and with their integrals kept.
    void nodalExact()
    {
        const auto mesh = bandedMesh(-4, -1, 2, 1);
        QVERIFY(mesh && mesh->byBand());
        for (int order : {1, 2}) {
            const Space3 space(mesh, order);
            const auto f = [order](QPointF p) {
                const double x = p.x() * 1e3, y = p.y() * 1e3;
                return order == 1 ? 1 + 2 * x - 3 * y : 1 + 2 * x - 3 * y + 0.5 * x * x - 0.7 * x * y + 0.3 * y * y;
            };
            std::vector<double> v(std::size_t(space.size()), 0.0);
            for (const Side& s : sides(*mesh)) {
                interpolateNodes(space, s.coarse, s.height, f, v);
                interpolateNodes(space, s.fine, s.height, f, v);
            }
            for (const Constraints3& c : {nodalConstraints(space), fluxConstraints(space)}) {
                QVERIFY(!c.empty());
                const double off = mismatch(c, v);
                QVERIFY2(off < 1e-10, qPrintable(QStringLiteral("order %1: %2 constrained, off by %3").arg(order).arg(c.dofs.size()).arg(off)));
            }
        }
    }

    /// Where a side is round - the model's own outline, or a post's beside
    /// nothing, with a block in it so that its bands' triangles differ: each
    /// constrained value's weights add up to 1, and a linear function comes
    /// through exactly, its edges' middles on the arc (outside every straight
    /// triangle of the other band) among them.
    void roundSides()
    {
        for (const bool post : {false, true}) {
            Model m = blocksModel(true, !post);
            if (post) {
                m = Model::blank3d();
                m.mesh().props.insert(QStringLiteral("custom"), true);
                m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("2"));
                m.mesh().props.insert(QStringLiteral("plan"), QStringLiteral("band"));
                addBox(m, QStringLiteral("plate"), -8, -8, -4, 16, 16, 4);
                addCylinder(m, QStringLiteral("post"), 0, 0, 0, 5, 20);
                addBox(m, QStringLiteral("block"), 2, 1, 16, 1, 1, 1);
                Node size = m.make(QStringLiteral("mesh/size"));
                size.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("block")}}});
                size.props.insert(QStringLiteral("hmax"), QStringLiteral("0.2"));
                m.add(m.mesh().tag, size);
            }
            const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            const auto mesh = buildMesh3(m, *ps, g.topology).mesh;
            QVERIFY(mesh && mesh->byBand());
            for (int order : {1, 2}) {
                const Space3 space(mesh, order);
                const auto f = [](QPointF p) { return 1 + 2e3 * p.x() - 3e3 * p.y(); };
                std::vector<double> v(std::size_t(space.size()), 0.0);
                for (const Side& s : sides(*mesh)) {
                    interpolateNodes(space, s.coarse, s.height, f, v);
                    interpolateNodes(space, s.fine, s.height, f, v);
                }
                for (const Constraints3& c : {nodalConstraints(space), fluxConstraints(space)}) {
                    QVERIFY(!c.empty());
                    double worst = 0;
                    for (const auto& row : c.rows) {
                        double sum = 0;
                        for (const auto& [d, w] : row) sum += w;
                        worst = std::max(worst, std::abs(sum - 1));
                    }
                    const double off = mismatch(c, v);
                    QVERIFY2(worst < 1e-10 && off < 1e-10,
                             qPrintable(QStringLiteral("%1, order %2: %3 constrained, a row's weights add up to 1 within %4, a linear function within %5")
                                            .arg(post ? QStringLiteral("a post") : QStringLiteral("a cylinder")).arg(order).arg(c.dofs.size()).arg(worst).arg(off)));
                }
            }
        }
    }

    /// A round outline crossing another: cylinders one on the other, off
    /// its axis, with sigma 1e6 S/m and 1 V from top to bottom - solved, the
    /// resistance by band one plan's. A finer band's edge reaches past the
    /// other's outline there by a hair, where no triangle of its is.
    void outlinesCrossing_data()
    {
        QTest::addColumn<int>("order");
        QTest::newRow("order 1") << 1;
        QTest::newRow("order 2") << 2;
    }
    void outlinesCrossing()
    {
        QFETCH(int, order);
        // (A slow build's order 2: its rows alone, no solve.)
        if (order == 2 && slowBuild()) {
            const Model m = crossingModel(true, 1, 0.5, 5);
            const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            const auto mesh = buildMesh3(m, *ps, g.topology).mesh;
            QVERIFY(mesh && mesh->byBand());
            const Space3 space(mesh, order);
            QString why;
            QVERIFY2(constraintsWhole(fluxConstraints(space), space, &why), qPrintable(why));
            return;
        }
        double R[2] = {0, 0};
        for (const bool byBand : {false, true}) {
            Model m = crossingModel(byBand, 1, 0.5, 5);
            const QString ec = addPhysics(m, QStringLiteral("currents"), order, QStringLiteral("currents/conservation"), QStringLiteral("sigma"), QStringLiteral("1e6[S/m]"));
            addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("top"), QStringLiteral("top")), QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
            addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("low"), QStringLiteral("bottom")));
            const Solved3 sv = solveModel(m);
            QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
            QCOMPARE(sv.mesh && sv.mesh->byBand(), byBand);
            R[byBand] = sv.r.solution->global(QStringLiteral("ec.R")).value_or(std::nan(""));
        }
        QVERIFY2(std::abs(R[1] / R[0] - 1) < (order == 1 ? 5e-3 : 5e-4),
                 qPrintable(QStringLiteral("R %1 uohm by band, %2 on one plan").arg(R[1] * 1e6, 0, 'g', 8).arg(R[0] * 1e6, 0, 'g', 8)));
    }

    /// Each band's plan whole where round outlines cross or a circle's arcs
    /// end: a triangle on both sides of every edge inside - a whole domain's
    /// triangles copied from another band's plan meet its neighbours at the
    /// same nodes, or are not copied (the first model's, whose bands split an
    /// arc a hair apart).
    void plansNotTorn_data()
    {
        QTest::addColumn<int>("model");
        QTest::addColumn<bool>("shared");
        QTest::newRow("cylinders, (1, 0.5) apart") << 0 << false;
        QTest::newRow("cylinders, (2, 0) apart") << 1 << true;
        QTest::newRow("a ring far from the origin") << 2 << true;
        QTest::newRow("a cylinder on a hexagon in its circle") << 3 << false;
    }
    void plansNotTorn()
    {
        QFETCH(int, model);
        QFETCH(bool, shared);
        Model m = model == 0 ? crossingModel(true, 1, 0.5, 5) : model == 1 ? crossingModel(true, 2, 0, 5) : emptyModel(true, 3);
        if (model == 2) {
            Node ring = m.make(QStringLiteral("extrude"));
            ring.label = QStringLiteral("ring");
            ring.props.insert(QStringLiteral("z"), QStringLiteral("0"));
            ring.props.insert(QStringLiteral("height"), QStringLiteral("20"));
            const auto circle = [&m](const QString& label, double x, double y, double r) {
                Node c = m.make(QStringLiteral("circle"));
                c.label = label;
                c.props.insert(QStringLiteral("center"), pairOf(x, y));
                c.props.insert(QStringLiteral("radius"), QString::number(r, 'g', 17));
                return c;
            };
            ring.children.push_back(circle(QStringLiteral("outer"), 10000, -10000, 3.4881468396633863));
            ring.children.push_back(circle(QStringLiteral("inner"), 9999.9905069817796, -10000, 1.9774245784152298));
            Node less = m.make(QStringLiteral("difference"));
            less.label = QStringLiteral("rest");
            less.props.insert(QStringLiteral("input"), QJsonArray{QStringLiteral("outer")});
            less.props.insert(QStringLiteral("tools"), QJsonArray{QStringLiteral("inner")});
            ring.children.push_back(less);
            m.add(m.geometry().tag, ring);
            addCylinder(m, QStringLiteral("b0"), 9999.3491952666591, -9999.7666846241427, 1.7316056091804057, 0.40347708715630493, 1.28454896628391);
            addCylinder(m, QStringLiteral("b1"), 9999.4727415042416, -10000.582177191285, 17.246775950305164, 0.34523308025902755, 0.2547511481912807);
            addBox(m, QStringLiteral("b2"), 10000.053727638842, -10001.512545678306, 15.497324455529451, 0.86160327718477014, 0.86160327718477014, 1.268957037711516);
            addSize(m, QStringLiteral("b0"), 0.190662);
            addSize(m, QStringLiteral("b1"), 0.0715531);
            addSize(m, QStringLiteral("b2"), 0.157914);
        }
        if (model == 3) {
            // (Two rims of one domain, the nodes of one all among the
            // other's, which has more: each band keeps its own triangles.)
            m = emptyModel(true, 2);
            Node low = m.make(QStringLiteral("extrude"));
            low.label = QStringLiteral("low");
            low.props.insert(QStringLiteral("z"), QStringLiteral("0"));
            low.props.insert(QStringLiteral("height"), QStringLiteral("10"));
            Node hexagon = m.make(QStringLiteral("polygon"));
            hexagon.label = QStringLiteral("hexagon");
            QJsonArray corners;
            for (int k = 0; k < 6; ++k) corners.append(pairOf(5 * std::cos(0.3 + k * M_PI / 3), 5 * std::sin(0.3 + k * M_PI / 3)));
            hexagon.props.insert(QStringLiteral("points"), corners);
            low.children.push_back(hexagon);
            m.add(m.geometry().tag, low);
            addCylinder(m, QStringLiteral("top"), 0, 0, 10, 5, 10);
            addBox(m, QStringLiteral("b1"), -1, -1, 4, 1, 1, 1);
            addBox(m, QStringLiteral("b2"), 0.2, 0.1, 15, 1, 1, 1);
            addSize(m, QStringLiteral("b1"), 0.3);
            addSize(m, QStringLiteral("b2"), 0.35);
        }
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY2(mb.mesh && mb.mesh->byBand(), qPrintable(mb.error));
        // (The hexagon's corners on the circle leave gaps on one plan too.)
        const QString torn = model == 3 ? QString() : tornIn(*mb.mesh);
        QVERIFY2(torn.isEmpty(), qPrintable(torn));
        const int apart = domainsNotShared(*mb.mesh);
        if (shared) QCOMPARE(apart, 0);
        if (model == 3) QVERIFY(apart > 0);
    }

    /// Round outlines that cross, at both orders: each row whole - its
    /// weights adding up to 1, a linear function met -, also where a piece of
    /// an edge reaches past the other band's outline (the first), and beside
    /// arcs' nodes left off their arcs (the cylinder that touches the box's
    /// side, the one near the other's). A slow build takes the first alone.
    void rowsWhole()
    {
        for (int k = 0; k < (slowBuild() ? 1 : 4); ++k) {
            Model m = k == 0 ? crossingModel(true, 0.7, 0.6, 4.5) : k == 1 ? crossingModel(true, 0.5, 0, 4.5) : emptyModel(true, 2);
            if (k >= 2) {
                addBox(m, QStringLiteral("low"), -5, -5, 0, 10, 10, 10);
                if (k == 2) addCylinder(m, QStringLiteral("top"), 1, 0, 10, 4, 10);
                else addCylinder(m, QStringLiteral("top"), 2, 1, 10, 4, 10);
                addBox(m, QStringLiteral("b1"), -1, -1, 4, 1, 1, 1);
                addBox(m, QStringLiteral("b2"), 0, 0, 15, 1, 1, 1);
                addSize(m, QStringLiteral("b1"), 0.3);
                addSize(m, QStringLiteral("b2"), 0.35);
            }
            const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            const auto mesh = buildMesh3(m, *ps, g.topology).mesh;
            QVERIFY(mesh && mesh->byBand());
            for (int order : {1, 2}) {
                const Space3 space(mesh, order);
                const Constraints3 c = fluxConstraints(space);
                QString why;
                QVERIFY2(!c.empty() && constraintsWhole(c, space, &why), qPrintable(QStringLiteral("model %1, order %2: %3").arg(k).arg(order).arg(why)));
                std::vector<double> v(std::size_t(space.size()), 0.0);
                const auto f = [](QPointF p) { return 1 + 2e3 * p.x() - 3e3 * p.y(); };
                for (const Side& s : sides(*mesh)) {
                    interpolateNodes(space, s.coarse, s.height, f, v);
                    interpolateNodes(space, s.fine, s.height, f, v);
                }
                const double off = mismatch(c, v);
                QVERIFY2(off < 1e-9, qPrintable(QStringLiteral("model %1, order %2: a linear function off by %3").arg(k).arg(order).arg(off)));
            }
        }
    }

    /// A temperature linear in x, y and z, held on the outside of a box and
    /// of a cylinder on it that touches its side, at order 2: exact on one
    /// plan - no element folded over where the arc's nodes are left off it -,
    /// by band within a thousandth of its range (an interface's integrals
    /// take the round side straight).
    void aLinearTemperatureBesideAnArc()
    {
        if (slowBuild()) QSKIP("a Release build's");
        for (const bool byBand : {false, true}) {
            Model m = emptyModel(byBand, 2);
            addBox(m, QStringLiteral("low"), -5, -5, 0, 10, 10, 10);
            addCylinder(m, QStringLiteral("top"), 1, 0, 10, 4, 10);
            addBox(m, QStringLiteral("b1"), -1, -1, 4, 1, 1, 1);
            addBox(m, QStringLiteral("b2"), 0, 0, 15, 1, 1, 1);
            addSize(m, QStringLiteral("b1"), 0.5);
            addSize(m, QStringLiteral("b2"), 0.35);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("heat/solid"), QStringLiteral("k"), QStringLiteral("1"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), QJsonObject{{QStringLiteral("exterior"), true}},
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 4e3[K/m]*x - 3e3[K/m]*y + 2.5e3[K/m]*z")}});
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study"))
                    for (Node& step : st.children) step.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
            const Solved3 sv = solveModel(m);
            QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
            QCOMPARE(sv.mesh && sv.mesh->byBand(), byBand);
            const Solution3& s = *sv.r.solution;
            PointEvaluator3 ev(s);
            const Expression T = Expression::compile(QStringLiteral("ht.T"), s.pointScope());
            double worst = 0;
            int read = 0;
            for (const Vec3& p : sv.mesh->nodes) {
                if (!ev.at(p * 1e-3)) continue;
                ++read;
                worst = std::max(worst, std::abs(ev.eval(T) - (300 + 4 * p.x - 3 * p.y + 2.5 * p.z)));
            }
            QVERIFY2(read > int(sv.mesh->nodes.size()) / 2 && worst < (byBand ? 0.12 : 1e-8),
                     qPrintable(QStringLiteral("%1: %2 of %3 nodes read, T off by %4 K").arg(byBand ? "by band" : "one plan").arg(read).arg(sv.mesh->nodes.size()).arg(worst)));
        }
    }

    /// A constrained value not wholly its masters' - a weight of its row
    /// lost, the row empty, or its weights adding up to 1 but moved from one
    /// master to another - refused, its place said; those made are whole.
    void aRowNotWholeRefused()
    {
        const auto mesh = bandedMesh(-4, -1, 2, 1);
        QVERIFY(mesh && mesh->byBand());
        for (int order : {1, 2}) {
            const Space3 space(mesh, order);
            const Constraints3 made = fluxConstraints(space);
            QString why;
            QVERIFY2(constraintsWhole(made, space, &why) && why.isEmpty(), qPrintable(why));
            const std::size_t k = made.dofs.size() / 2;
            const Vec3 at = space.point(made.dofs[k]) / mesh->unitScale;
            const QString place = QStringLiteral("(%1, %2, %3)").arg(at.x).arg(at.y).arg(at.z);
            Constraints3 lost = made, less = made, moved = made;
            lost.rows[k].clear();
            less.rows[k].front().second += 1e-3;
            QVERIFY(made.rows[k].size() > 1);
            moved.rows[k].front().second += 1e-3;
            moved.rows[k].back().second -= 1e-3;
            for (const Constraints3& c : {lost, less, moved}) {
                why.clear();
                QVERIFY(!constraintsWhole(c, space, &why));
                QVERIFY2(why.contains(place), qPrintable(why));
            }
        }
    }

    /// A mesh whose bands do not meet - the coarser's prisms at an interface
    /// taken away about (1, 1), farther about than a triangle near could stand
    /// in for -: not solved, refused, the place said one in the hole.
    void aHoleRefused()
    {
        Model m = blocksModel(true);
        const QString ec = addPhysics(m, QStringLiteral("currents"), 2, QStringLiteral("currents/conservation"), QStringLiteral("sigma"), QStringLiteral("1e3[S/m]"));
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("air"), QStringLiteral("top")), QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
        addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("air"), QStringLiteral("bottom")));
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const auto mesh = buildMesh3(m, *ps, g.topology).mesh;
        QVERIFY(mesh && mesh->byBand());
        const Side s = sides(*mesh).front();
        const int layer = s.height == mesh->bands[std::size_t(s.coarse)].first ? s.height : s.height - 1;
        const double reach = 2;
        auto holed = std::make_shared<Mesh3>(*mesh);
        std::size_t kept = 0;
        for (std::size_t e = 0; e < mesh->prisms.size(); ++e) {
            const Mesh& plan = *mesh->bands[std::size_t(mesh->prismBand[e])].plan;
            const std::array<int, 3>& v = plan.triangles[std::size_t(mesh->prismTriangle[e])];
            const QPointF c = (plan.nodes[std::size_t(v[0])] + plan.nodes[std::size_t(v[1])] + plan.nodes[std::size_t(v[2])]) / 3;
            if (mesh->prismBand[e] == s.coarse && mesh->prismLayer[e] == layer && std::hypot(c.x() - 1, c.y() - 1) < reach) continue;
            holed->prisms[kept] = mesh->prisms[e];
            holed->domain[kept] = mesh->domain[e];
            holed->prismTriangle[kept] = mesh->prismTriangle[e];
            holed->prismLayer[kept] = mesh->prismLayer[e];
            holed->prismBand[kept] = mesh->prismBand[e];
            ++kept;
        }
        QVERIFY(kept < mesh->prisms.size());
        holed->prisms.resize(kept);
        for (std::vector<int>* v : {&holed->domain, &holed->prismTriangle, &holed->prismLayer, &holed->prismBand}) v->resize(kept);
        const StudyResult3 r = solveStudy3(m, ps, holed);
        const QRegularExpressionMatch at = QRegularExpression(QStringLiteral("does not join at \\(([^,]+), ([^,]+), ([^)]+)\\)")).match(r.error);
        QVERIFY2(at.hasMatch(), qPrintable(r.error));
        QVERIFY2(std::hypot(at.captured(1).toDouble() - 1, at.captured(2).toDouble() - 1) < reach, qPrintable(r.error));
        QVERIFY2(std::abs(at.captured(3).toDouble() - mesh->heights[std::size_t(s.height)]) < 1e-3, qPrintable(r.error));
        // (Interpolated, its row not whole: not one that keeping the
        // integrals spread the lost weight to.)
        const Space3 space(holed, 2);
        QString why;
        QVERIFY(!constraintsWhole(nodalConstraints(space), space, &why));
        QVERIFY2(r.error.contains(why), qPrintable(r.error + QStringLiteral(" / ") + why));
    }

    /// No constrained value by large weights of either sign, its masters'
    /// rounding and noise that many times over: the sizes of a row's weights
    /// add up to tens at most. On meshes where a held vertex's free
    /// neighbours lie almost on a line, whose shares would be in the hundreds
    /// - given farther out instead.
    void weightsBounded()
    {
        const std::vector<std::array<double, 4>> places = {{-1.1265163400968445, 0.54548969881283771, -1.4720515926061903, -4.328773332397831},
                                                           {-3.3602074863317344, -1.9662750577437125, 1.9858843925140786, 1.2884007100069983},
                                                           {-1.5905271320211263, 0.20337657373742246, 1.323687426225681, 2.4541504290733647},
                                                           {-0.65353036528937247, -1.0625693990182361, 2.3603020501753207, -2.1504523471677062}};
        for (std::size_t k = 0; k < (slowBuild() ? 2 : places.size()); ++k) {
            const auto& p = places[k];
            const auto mesh = bandedMesh(p[0], p[1], p[2], p[3]);
            QVERIFY(mesh && mesh->byBand());
            double worst = 0;
            for (const auto& row : fluxConstraints(Space3(mesh, 2)).rows) {
                double sum = 0;
                for (const auto& [d, w] : row) sum += std::abs(w);
                worst = std::max(worst, sum);
            }
            QVERIFY2(worst >= 1 && worst < 100, qPrintable(QStringLiteral("mesh %1: a row's weights %2 in all").arg(k).arg(worst)));
        }
    }

    /// The integrals kept: a coarse nodal function at random, its integral
    /// over each interface its fine one's, through fluxConstraints() -
    /// order 2, against x and y too; the same degrees of freedom
    /// constrained as by interpolation, whose integrals differ. On five
    /// meshes of blocks put at random.
    void integralsKept()
    {
        std::mt19937 rng(13);
        std::uniform_real_distribution<double> at(-4.5, 3.5), u(-1, 1);
        for (int trial = 0; trial < (slowBuild() ? 2 : 5); ++trial) {
            const auto mesh = bandedMesh(at(rng), at(rng), at(rng), at(rng));
            QVERIFY(mesh && mesh->byBand());
            for (int order : {1, 2}) {
                const Space3 space(mesh, order);
                const Constraints3 kept = fluxConstraints(space), interpolated = nodalConstraints(space);
                QCOMPARE(kept.dofs, interpolated.dofs);
                QVERIFY(constraintsUnchained(kept, space.size(), nullptr));
                // A side's integrals against 1, x and y (mm).
                const auto integrals = [&](const std::vector<double>& v, int band, int height) {
                    std::array<double, 3> sum{0, 0, 0};
                    const Space& plan = space.plan(band);
                    for (int t : trianglesBeside(*mesh, band, height))
                        for (const auto& q : triangleRule(4).points) {
                            const Space::Map map = plan.map(t, q[0], q[1]);
                            Shape sh;
                            shapeAt(order, q[0], q[1], sh);
                            double value = 0;
                            for (int k = 0; k < sh.count; ++k)
                                value += sh.n[k] * v[std::size_t(space.dofAt(band, plan.dofs(t)[k], order == 2 ? 2 * height : height))];
                            const double w = q[2] * std::abs(map.det) * 1e6 * value;
                            sum[0] += w;
                            sum[1] += w * map.x.x() * 1e3;
                            sum[2] += w * map.x.y() * 1e3;
                        }
                    return sum;
                };
                double worst = 0, before = 0;
                for (const Constraints3* c : {&kept, &interpolated}) {
                    std::vector<double> v(std::size_t(space.size()));
                    for (double& x : v) x = u(rng);
                    for (std::size_t k = 0; k < c->dofs.size(); ++k) {
                        double sum = 0;
                        for (const auto& [d, w] : c->rows[k]) sum += w * v[std::size_t(d)];
                        v[std::size_t(c->dofs[k])] = sum;
                    }
                    for (const Side& s : sides(*mesh)) {
                        const std::array<double, 3> a = integrals(v, s.coarse, s.height), b = integrals(v, s.fine, s.height);
                        for (int k = 0; k < (order == 2 ? 3 : 1); ++k) (c == &kept ? worst : before) = std::max(c == &kept ? worst : before, std::abs(a[std::size_t(k)] - b[std::size_t(k)]));
                    }
                }
                // (Of 100 mm², by 5 mm at most.)
                QVERIFY2(worst < 1e-9 && before > 1e-3, qPrintable(QStringLiteral("trial %1, order %2: an integral off by %3; interpolated, %4").arg(trial).arg(order).arg(worst).arg(before)));
            }
        }
    }

    /// An edge space's constraints exact on what both bands hold: the
    /// potential of a uniform B across the interface, A = ½ B × r, and a
    /// constant (order 1, Whitney's); any linear field (order 2).
    void edgeExact()
    {
        const auto mesh = bandedMesh(-4, -1, 2, 1);
        QVERIFY(mesh && mesh->byBand());
        for (int order : {1, 2}) {
            const EdgeSpace3 space(mesh, order);
            const Constraints3 c = edgeConstraints(space);
            QVERIFY(!c.empty());
            const auto field = [order](QPointF p, double out[2]) {
                const double x = p.x() * 1e3, y = p.y() * 1e3, B = 1.7;
                out[0] = 0.3 - 0.5 * B * y;
                out[1] = -0.2 + 0.5 * B * x;
                if (order == 2) {
                    out[0] += 0.4 * x + 0.9 * y;
                    out[1] += -0.6 * x + 0.25 * y;
                }
            };
            std::vector<double> v(std::size_t(space.size()), 0.0);
            for (const Side& s : sides(*mesh)) {
                interpolateEdges(space, s.coarse, s.height, field, v);
                interpolateEdges(space, s.fine, s.height, field, v);
            }
            const double off = mismatch(c, v);
            QVERIFY2(off < 1e-10, qPrintable(QStringLiteral("order %1: %2 constrained, off by %3").arg(order).arg(c.dofs.size()).arg(off)));
        }
    }

    /// The gradients kept: a coarse nodal function at random, its gradient's
    /// edge coefficients through the edge constraints the fine side's
    /// gradient of the nodal constraints' function - orders 1 and 2.
    void commuting()
    {
        const auto mesh = bandedMesh(-4, -1, 2, 1);
        QVERIFY(mesh && mesh->byBand());
        std::mt19937 rng(11);
        std::uniform_real_distribution<double> u(-1, 1);
        for (int order : {1, 2}) {
            const Space3 nodes(mesh, order);
            const EdgeSpace3 edges(mesh, order);
            const Constraints3 cn = nodalConstraints(nodes), ce = edgeConstraints(edges);
            std::vector<double> phi(std::size_t(nodes.size()));
            for (double& x : phi) x = u(rng);
            // (The fine side's values the constraints' of the coarse ones.)
            for (std::size_t k = 0; k < cn.dofs.size(); ++k) {
                double s = 0;
                for (const auto& [d, w] : cn.rows[k]) s += w * phi[std::size_t(d)];
                phi[std::size_t(cn.dofs[k])] = s;
            }
            // A band's nodal function's gradient at a point of its plan.
            std::vector<PlanLocator> locators;
            for (const Mesh3::Band& b : mesh->bands) locators.emplace_back(*b.plan, mesh->unitScale);
            const auto gradientOf = [&](int band, int height) {
                return [&, band, height](QPointF p, double out[2]) {
                    const PlanLocator& at = locators[std::size_t(band)];
                    double xi = 0, eta = 0;
                    const int t = at.locate(p, &xi, &eta);
                    out[0] = out[1] = 0;
                    if (t < 0) return;
                    const Space& plan = nodes.plan(band);
                    const Space::Map m = plan.map(t, xi, eta);
                    Shape sh;
                    shapeAt(order, xi, eta, sh);
                    const int* d2 = plan.dofs(t);
                    for (int k = 0; k < sh.count; ++k) {
                        const int dof = nodes.dofAt(band, d2[k], order == 2 ? 2 * height : height);
                        if (dof < 0) continue;
                        out[0] += phi[std::size_t(dof)] * (m.invT[0][0] * sh.dxi[k] + m.invT[0][1] * sh.deta[k]);
                        out[1] += phi[std::size_t(dof)] * (m.invT[1][0] * sh.dxi[k] + m.invT[1][1] * sh.deta[k]);
                    }
                };
            };
            std::vector<double> coarse(std::size_t(edges.size()), 0.0), fine(std::size_t(edges.size()), 0.0);
            for (const Side& s : sides(*mesh)) {
                interpolateEdges(edges, s.coarse, s.height, gradientOf(s.coarse, s.height), coarse);
                interpolateEdges(edges, s.fine, s.height, gradientOf(s.fine, s.height), fine);
            }
            double worst = 0, scale = 1e-300;
            for (std::size_t k = 0; k < ce.dofs.size(); ++k) {
                double s = 0;
                for (const auto& [d, w] : ce.rows[k]) s += w * coarse[std::size_t(d)];
                worst = std::max(worst, std::abs(fine[std::size_t(ce.dofs[k])] - s));
                scale = std::max(scale, std::abs(fine[std::size_t(ce.dofs[k])]));
            }
            QVERIFY2(worst <= 1e-9 * scale, qPrintable(QStringLiteral("order %1: the gradients off by %2 of %3").arg(order).arg(worst).arg(scale)));
        }
    }

    /// A cylinder through every band - whole in each, the same triangles -:
    /// there the constrained side's trace the other's exactly (C the
    /// identity, up to each entity's basis: two plans orient an edge each its
    /// own way), for a field at random - orders 1 and 2.
    void sharedIdentity()
    {
        Model m = Model::blank3d();
        m.mesh().props.insert(QStringLiteral("custom"), true);
        m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("2"));
        m.mesh().props.insert(QStringLiteral("plan"), QStringLiteral("band"));
        addBox(m, QStringLiteral("air"), -5, -5, 0, 10, 10, 20);
        addBox(m, QStringLiteral("low"), -4, -1, 2, 1, 1, 1);
        Node c = m.make(QStringLiteral("cylinder"));
        c.label = QStringLiteral("pillar");
        c.props.insert(QStringLiteral("center"), pairOf(2, 2));
        c.props.insert(QStringLiteral("radius"), QStringLiteral("1.5"));
        c.props.insert(QStringLiteral("z"), QStringLiteral("0"));
        c.props.insert(QStringLiteral("height"), QStringLiteral("20"));
        m.add(m.geometry().tag, c);
        Node size = m.make(QStringLiteral("mesh/size"));
        size.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("low")}}});
        size.props.insert(QStringLiteral("hmax"), QStringLiteral("0.2"));
        m.add(m.mesh().tag, size);
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const auto mesh = buildMesh3(m, *ps, g.topology).mesh;
        QVERIFY(mesh && mesh->byBand());
        int pillar = -1;
        const int owner = int(g.topology->objectNames.indexOf(QStringLiteral("pillar")));
        for (std::size_t pd = 0; pd < g.topology->plan->domains.size(); ++pd)
            if (g.topology->cell(int(pd), 0) >= 0 && g.topology->domains[std::size_t(g.topology->cell(int(pd), 0))].owner == owner) pillar = int(pd);
        QVERIFY(pillar >= 0);
        std::mt19937 rng(5);
        std::uniform_real_distribution<double> u(-1, 1);
        std::vector<PlanLocator> at;
        for (const Mesh3::Band& b : mesh->bands) at.emplace_back(*b.plan, mesh->unitScale);
        for (int order : {1, 2}) {
            const EdgeSpace3 edges(mesh, order);
            const Space3 nodes(mesh, order);
            for (const Constraints3& cn : {nodalConstraints(nodes), fluxConstraints(nodes)}) {
                const Constraints3 ce = edgeConstraints(edges);
                // A field at random, the constrained ones the constraints'.
                std::vector<double> ve(std::size_t(edges.size())), vn(std::size_t(nodes.size()));
                for (double& x : ve) x = u(rng);
                for (double& x : vn) x = u(rng);
                for (std::size_t k = 0; k < ce.dofs.size(); ++k) {
                    double s = 0;
                    for (const auto& [d, w] : ce.rows[k]) s += w * ve[std::size_t(d)];
                    ve[std::size_t(ce.dofs[k])] = s;
                }
                for (std::size_t k = 0; k < cn.dofs.size(); ++k) {
                    double s = 0;
                    for (const auto& [d, w] : cn.rows[k]) s += w * vn[std::size_t(d)];
                    vn[std::size_t(cn.dofs[k])] = s;
                }
                // A band's traces at a point (E across z, and the nodal one).
                const auto edgeTrace = [&](int band, int height, QPointF p, double out[2]) {
                    double xi = 0, eta = 0;
                    const int t = at[std::size_t(band)].locate(p, &xi, &eta);
                    out[0] = out[1] = 0;
                    QVERIFY(t >= 0);
                    const AffineMap am = affineMap(edges.planNodes(band), t);
                    EdgeSpace::Basis b;
                    edges.planEdges(band).basis(t, am, xi, eta, b);
                    const int* ed = edges.planEdges(band).dofs(t);
                    for (int k = 0; k < b.count; ++k) {
                        const int dof = edges.acrossDof(band, ed[k], edges.levelOfHeight(height));
                        if (dof < 0) continue;
                        out[0] += ve[std::size_t(dof)] * b.vx[k];
                        out[1] += ve[std::size_t(dof)] * b.vy[k];
                    }
                };
                const auto nodalTrace = [&](int band, int height, QPointF p) {
                    double xi = 0, eta = 0;
                    const int t = at[std::size_t(band)].locate(p, &xi, &eta);
                    if (t < 0) return std::nan("");
                    Shape sh;
                    shapeAt(order, xi, eta, sh);
                    const int* d2 = nodes.plan(band).dofs(t);
                    double v = 0;
                    for (int k = 0; k < sh.count; ++k) v += vn[std::size_t(nodes.dofAt(band, d2[k], order == 2 ? 2 * height : height))] * sh.n[k];
                    return v;
                };
                int checked = 0;
                double worst = 0;
                for (const Side& s : sides(*mesh)) {
                    const PlanLocator& fine = at[std::size_t(s.fine)];
                    const Mesh& plan = *mesh->bands[std::size_t(s.fine)].plan;
                    for (int t : trianglesBeside(*mesh, s.fine, s.height)) {
                        if (plan.domain[std::size_t(t)] != pillar) continue;
                        const Corners& c = fine.corners(t);
                        for (const auto& q : triangleRule(4).points) {
                            // (Inside, off the sides: a point of the rule.)
                            const QPointF p = c[0] + (c[1] - c[0]) * q[0] + (c[2] - c[0]) * q[1];
                            double ef[2], ec[2];
                            edgeTrace(s.fine, s.height, p, ef);
                            edgeTrace(s.coarse, s.height, p, ec);
                            worst = std::max({worst, std::abs(ef[0] - ec[0]), std::abs(ef[1] - ec[1])});
                            if (order == 1)   // (a straight triangle: order 2's maps on the arc curved)
                                worst = std::max(worst, std::abs(nodalTrace(s.fine, s.height, p) - nodalTrace(s.coarse, s.height, p)));
                            ++checked;
                        }
                    }
                }
                QVERIFY(checked > 10);
                QVERIFY2(worst < 1e-8, qPrintable(QStringLiteral("order %1: in the pillar the two sides' traces differ by %2").arg(order).arg(worst)));
            }
        }
    }

    /// The patch test through the constraints: electrostatics in air held at
    /// 0 V on the box's wall at x = -5 and at 1 V on its wall at x = 5 - V =
    /// (x + 5)/10, which each band's space holds - solved by band to
    /// rounding at every degree of freedom (the constrained ones too) and at
    /// points at random, orders 1 and 2.
    void aLinearPotentialByBand()
    {
        for (int order : {1, 2}) {
            Model m = blocksModel(true);
            const QString es = addPhysics(m, QStringLiteral("electrostatics"), order, QStringLiteral("electrostatics/charge"), QStringLiteral("epsilonr"),
                                          QStringLiteral("1"));
            addFeature(m, es, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("air"), QStringLiteral("left")));
            addFeature(m, es, QStringLiteral("electrostatics/potential"), ofSide(QStringLiteral("air"), QStringLiteral("right")));
            // (The direct solver: to rounding, not an iterative one's 1e-9.)
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study"))
                    for (Node& step : st.children) step.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
            const Solved3 sv = solveModel(m);
            QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
            QVERIFY(sv.mesh && sv.mesh->byBand());
            const Solution3& s = *sv.r.solution;
            const Field3& f = s.fields().front();
            double worst = 0;
            for (int dof = 0; dof < f.space->size(); ++dof) {
                const double x = f.space->point(dof).x * 1e3;
                worst = std::max(worst, std::abs(f.values[std::size_t(dof)] - (x + 5) / 10));
            }
            QVERIFY2(worst < 1e-9, qPrintable(QStringLiteral("order %1: V off (x + 5)/10 by %2 at a degree of freedom").arg(order).arg(worst)));
            PointEvaluator3 ev(s);
            const Expression V = Expression::compile(QStringLiteral("es.V"), s.pointScope());
            std::mt19937 rng(3);
            std::uniform_real_distribution<double> xy(-4.9, 4.9), z(0.1, 19.9);
            for (int k = 0; k < 200; ++k) {
                const Vec3 p{xy(rng) * 1e-3, xy(rng) * 1e-3, z(rng) * 1e-3};
                QVERIFY(ev.at(p));
                const double v = ev.eval(V);
                QVERIFY2(std::abs(v - (p.x * 1e3 + 5) / 10) < 1e-9, qPrintable(QStringLiteral("order %1: V %2 at x %3 mm").arg(order).arg(v).arg(p.x * 1e3)));
            }
        }
    }

    /// A plane through an interface's nodes, by +z and by -z: the box's
    /// cross-section once (100 mm², no triangle twice), from the band on
    /// the normal's side alone - the two bands' plans differ, so their
    /// faces in the plane share few nodes. A slice() there: the band above.
    void slicesThroughTheInterfaces()
    {
        Model m = blocksModel(true);
        const QString es = addPhysics(m, QStringLiteral("electrostatics"), 1, QStringLiteral("electrostatics/charge"), QStringLiteral("epsilonr"),
                                      QStringLiteral("1"));
        addFeature(m, es, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("air"), QStringLiteral("left")));
        addFeature(m, es, QStringLiteral("electrostatics/potential"), ofSide(QStringLiteral("air"), QStringLiteral("right")));
        const Solved3 sv = solveModel(m);
        QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
        QVERIFY(sv.mesh && sv.mesh->byBand());
        const Mesh3& mesh = *sv.mesh;
        const Solution3& s = *sv.r.solution;
        const Expression V = Expression::compile(QStringLiteral("es.V"), s.pointScope());
        const std::vector<Side> interfaces = sides(mesh);
        QVERIFY(!interfaces.empty());
        for (const Side& side : interfaces) {
            const int h = side.height;
            // (The plane through the interface's nodes exactly: the bottom
            // corners' height of a prism of the layer above.)
            double z = std::nan("");
            for (std::size_t p = 0; p < mesh.prisms.size(); ++p)
                if (mesh.prismLayer[p] == h) {
                    z = mesh.nodes[std::size_t(mesh.prisms[p][0])].z;
                    break;
                }
            QVERIFY(std::isfinite(z));
            for (std::size_t p = 0; p < mesh.prisms.size(); ++p)
                if (mesh.prismLayer[p] == h || mesh.prismLayer[p] == h - 1)
                    for (int k = 0; k < 3; ++k) QCOMPARE(mesh.nodes[std::size_t(mesh.prisms[p][std::size_t(mesh.prismLayer[p] == h ? k : k + 3)])].z, z);
            const auto check = [&](const std::vector<SliceTriangle>& tris, int layer, const QString& what) {
                double area = 0;
                std::set<std::array<long long, 2>> centres;
                for (const SliceTriangle& t : tris) {
                    QVERIFY2(mesh.prismLayer[std::size_t(t.prism)] == layer,
                             qPrintable(QStringLiteral("%1 at z %2 mm: a triangle from layer %3, not %4").arg(what).arg(z).arg(mesh.prismLayer[std::size_t(t.prism)]).arg(layer)));
                    for (const Vec3& c : t.p) QCOMPARE(c.z, z);
                    area += (t.p[1] - t.p[0]).cross(t.p[2] - t.p[0]).norm() / 2;   // (the mesh in mm)
                    const Vec3 c = (t.p[0] + t.p[1] + t.p[2]) / 3.0;
                    QVERIFY2(centres.insert({std::llround(c.x * 1e6), std::llround(c.y * 1e6)}).second,
                             qPrintable(QStringLiteral("%1 at z %2 mm: a triangle twice").arg(what).arg(z)));
                }
                QVERIFY2(std::abs(area - 100) < 1e-6,
                         qPrintable(QStringLiteral("%1 at z %2 mm: area %3 mm², not 100").arg(what).arg(z).arg(area, 0, 'g', 12)));
            };
            check(slicePlane(s, V, Vec3{0, 0, z}, Vec3{0, 0, 1}), h, QStringLiteral("slicePlane by +z"));
            check(slicePlane(s, V, Vec3{0, 0, z}, Vec3{0, 0, -1}), h - 1, QStringLiteral("slicePlane by -z"));
            check(slice(s, V, 2, z), h, QStringLiteral("slice()"));
            if (QTest::currentTestFailed()) return;
        }
    }

    /// A uniform field across the interfaces: the box as a parallel-plate
    /// capacitor, its blocks of the box's air - 1 V at its top, its floor
    /// grounded: 50 V/m everywhere -, as a conductor, and as a slab of heat
    /// held linear in z on its whole outside, solid or a fluid that carries
    /// off what is made in it; the box in two halves of other permittivities,
    /// whose charges differ; with a thin strip and with a pillar of another.
    /// The same in a cylinder: the model's own outline round, its heat held
    /// at the ends alone. Exact at every point, orders 1 and 2 - but for a
    /// curved side at order 2, whose bulge the interfaces' overlay takes
    /// straight: within 1e-3 beside it.
    void aUniformFieldAcrossBands_data()
    {
        QTest::addColumn<QString>("what");
        QTest::addColumn<int>("order");
        for (const char* what : {"capacitor", "conductor", "heat", "carried", "halves", "strip", "pillar", "round capacitor", "round conductor", "round heat"})
            for (int order : {1, 2}) {
                // (A slow build's: one of each kind of element and outline.)
                const QByteArray row = QByteArray(what) + (order == 1 ? ", order 1" : ", order 2");
                if (slowBuild() && row != "halves, order 1" && row != "carried, order 1" && row != "pillar, order 2" && row != "round capacitor, order 2") continue;
                QTest::newRow(row.constData()) << QString::fromLatin1(what) << order;
            }
    }
    void aUniformFieldAcrossBands()
    {
        QFETCH(QString, what);
        QFETCH(int, order);
        const bool round = what.startsWith(QLatin1String("round"));
        Model m = blocksModel(true, round);
        const bool halves = what == QLatin1String("halves"), strip = what == QLatin1String("strip"), pillar = what == QLatin1String("pillar");
        if (halves) addBox(m, QStringLiteral("other"), 0.3, -5, 0, 4.7, 10, 20);
        if (strip) addBox(m, QStringLiteral("other"), 0.3, -5, 0, 0.5, 10, 20);
        if (pillar) addCylinder(m, QStringLiteral("other"), 0, -2, 0, 1.5, 20);
        QString tag, variable, number;
        double want = 0, exact = 0;
        const QJsonObject top{{QStringLiteral("z"), QStringLiteral("20")}};
        if (what == QLatin1String("round heat")) {
            tag = addPhysics(m, QStringLiteral("heat"), order, QStringLiteral("heat/solid"), QStringLiteral("k"), QStringLiteral("150"));
            for (const char* side : {"top", "bottom"})
                addFeature(m, tag, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("air"), QString::fromLatin1(side)),
                           QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*z")}});
            variable = QStringLiteral("ht.qz");
            want = -1.5e6;
        } else if (what == QLatin1String("heat")) {
            tag = addPhysics(m, QStringLiteral("heat"), order, QStringLiteral("heat/solid"), QStringLiteral("k"), QStringLiteral("150"));
            addFeature(m, tag, QStringLiteral("heat/temperature"), QJsonObject{{QStringLiteral("exterior"), true}},
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*z")}});
            variable = QStringLiteral("ht.qz");
            want = -1.5e6;
        } else if (what == QLatin1String("carried")) {
            // (ρ Cp u dT/dz, what the fluid carries off, made everywhere: a
            // load on every element, a matrix not symmetric.)
            tag = addPhysics(m, QStringLiteral("heat"), order, QStringLiteral("heat/solid"), QStringLiteral("k"), QStringLiteral("150"));
            addFeature(m, tag, QStringLiteral("heat/fluid"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("air"), QStringLiteral("low"), QStringLiteral("high")}}},
                       QJsonObject{{QStringLiteral("source"), QStringLiteral("user")}, {QStringLiteral("k"), QStringLiteral("150")},
                                   {QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]")}, {QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]")},
                                   {QStringLiteral("velocity"), QStringLiteral("user")}, {QStringLiteral("uz"), QStringLiteral("0.01[m/s]")}});
            addFeature(m, tag, QStringLiteral("heat/source"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("air"), QStringLiteral("low"), QStringLiteral("high")}}},
                       QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e8[W/m^3]")}});
            addFeature(m, tag, QStringLiteral("heat/temperature"), QJsonObject{{QStringLiteral("exterior"), true}},
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*z")}});
            variable = QStringLiteral("ht.qz");
            want = -1.5e6;
        } else if (what.endsWith(QLatin1String("conductor"))) {
            tag = addPhysics(m, QStringLiteral("currents"), order, QStringLiteral("currents/conservation"), QStringLiteral("sigma"), QStringLiteral("1e3[S/m]"));
            addFeature(m, tag, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("air"), QStringLiteral("top")),
                       QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
            addFeature(m, tag, QStringLiteral("currents/ground"), ofSide(QStringLiteral("air"), QStringLiteral("bottom")));
            variable = QStringLiteral("ec.Ez");
            want = -50;
            number = QStringLiteral("ec.R");
            exact = 20e-3 / (1e3 * (round ? M_PI * 25e-6 : 1e-4));
        } else {
            tag = addPhysics(m, QStringLiteral("electrostatics"), order, QStringLiteral("electrostatics/charge"), QStringLiteral("epsilonr"), QStringLiteral("1"));
            const bool two = halves || strip || pillar;
            // (One of the blocks is in the second half: of its permittivity.)
            if (two)
                addFeature(m, tag, QStringLiteral("electrostatics/charge"), QJsonObject{{QStringLiteral("only"), halves ? QJsonArray{QStringLiteral("other"), QStringLiteral("high")} : QJsonArray{QStringLiteral("other")}}},
                           QJsonObject{{QStringLiteral("source"), QStringLiteral("user")}, {QStringLiteral("epsilonr"), QStringLiteral("11.7")}});
            const QJsonArray objects = two ? QJsonArray{QStringLiteral("air"), QStringLiteral("other")} : QJsonArray{QStringLiteral("air")};
            addFeature(m, tag, QStringLiteral("electrostatics/terminal"), QJsonObject{{QStringLiteral("of"), objects}, {QStringLiteral("side"), QStringLiteral("top")}},
                       QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
            addFeature(m, tag, QStringLiteral("electrostatics/ground"), QJsonObject{{QStringLiteral("of"), objects}, {QStringLiteral("side"), QStringLiteral("bottom")}});
            variable = QStringLiteral("es.Ez");
            want = -50;
            if (!pillar) {
                number = QStringLiteral("es.Q_1");
                exact = 8.8541878128e-12 / 20e-3 * (round ? M_PI * 25 : halves ? 53 + 11.7 * 47 : strip ? 95 + 11.7 * 5 : 100.0) * 1e-6;
            }
        }
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study"))
                for (Node& step : st.children) step.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
        const Solved3 sv = solveModel(m);
        QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
        QVERIFY(sv.mesh && sv.mesh->byBand());
        const Solution3& s = *sv.r.solution;
        PointEvaluator3 ev(s);
        const Expression e = Expression::compile(variable, s.pointScope());
        QVERIFY2(e.isValid(), qPrintable(variable));
        std::mt19937 rng(3);
        std::uniform_real_distribution<double> xy(-4.99, 4.99), z(0.01, 19.99);
        double worst = 0, sum = 0;
        const int points = 5000;
        for (int k = 0; k < points; ++k) {
            double x = xy(rng), y = xy(rng);
            // (In the cylinder, short of its polygon's chords.)
            while (round && std::hypot(x, y) > 4.85) x = xy(rng), y = xy(rng);
            QVERIFY(ev.at(Vec3{x * 1e-3, y * 1e-3, z(rng) * 1e-3}));
            const double off = std::abs(ev.eval(e) - want) / std::abs(want);
            QVERIFY(std::isfinite(off));
            worst = std::max(worst, off);
            sum += off * off;
        }
        const double got = number.isEmpty() ? 0 : s.global(number).value_or(std::nan(""));
        const QString said = QStringLiteral("%1 off by %2 rms, %3 at most; %4 %5 of %6, off by %7")
                                 .arg(variable).arg(std::sqrt(sum / points)).arg(worst).arg(number).arg(got).arg(exact).arg(exact != 0 ? got / exact - 1 : 0);
        QVERIFY2(worst < ((pillar || round) && order == 2 ? 1e-3 : 1e-8), qPrintable(said));
        if (!number.isEmpty()) QVERIFY2(std::abs(got / exact - 1) < (round ? 1e-2 : 1e-8), qPrintable(said));   // (its polygon's area)
    }

    /// Terminals on two walls that cross every interface, one at 0.5 V and
    /// one fed 0.4 A, a current made everywhere between them: both walls'
    /// potentials and currents, and the resistance between, as on paper
    /// (V quadratic across, which order 1 does not hold - a wall's potential
    /// and current it does). A constrained value's masters lie on the held
    /// wall and on the fed one, whose potential they share.
    void terminalsAcrossBands_data()
    {
        QTest::addColumn<int>("order");
        QTest::newRow("order 1") << 1;
        QTest::newRow("order 2") << 2;
    }
    void terminalsAcrossBands()
    {
        QFETCH(int, order);
        Model m = blocksModel(true);
        const QString ec = addPhysics(m, QStringLiteral("currents"), order, QStringLiteral("currents/conservation"), QStringLiteral("sigma"), QStringLiteral("1e3[S/m]"));
        addFeature(m, ec, QStringLiteral("currents/source"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("air"), QStringLiteral("low"), QStringLiteral("high")}}},
                   QJsonObject{{QStringLiteral("Qj"), QStringLiteral("1e5[A/m^3]")}});
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("air"), QStringLiteral("right")),
                   QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}, {QStringLiteral("drive"), QStringLiteral("current")}, {QStringLiteral("I0"), QStringLiteral("0.4[A]")}});
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("air"), QStringLiteral("left")),
                   QJsonObject{{QStringLiteral("name"), QStringLiteral("2")}, {QStringLiteral("V0"), QStringLiteral("0.5[V]")}});
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study"))
                for (Node& step : st.children) step.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
        const Solved3 sv = solveModel(m);
        QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
        QVERIFY(sv.mesh && sv.mesh->byBand());
        // R = 10 mm / (1e3 S/m · 200 mm²); 0.2 A made, half of it through R.
        const double R = 0.05, made = 0.2;
        const std::pair<const char*, double> want[] = {{"ec.V_1", 0.5 + R * (0.4 + made / 2)}, {"ec.V_2", 0.5}, {"ec.I_1", 0.4}, {"ec.I_2", -(0.4 + made)}, {"ec.G11", 1 / R}, {"ec.G12", -1 / R}, {"ec.G22", 1 / R}};
        for (const auto& [name, exact] : want) {
            const double got = sv.r.solution->global(QString::fromLatin1(name)).value_or(std::nan(""));
            QVERIFY2(std::abs(got / exact - 1) < 1e-8, qPrintable(QStringLiteral("%1 %2, not %3").arg(QString::fromLatin1(name)).arg(got, 0, 'g', 10).arg(exact)));
        }
    }

    /// A flux that changes along the interfaces: T = 300 + x z + z² - y²
    /// (mm, K), which order 2 holds, held on the box's whole outside - by
    /// band to rounding: its flux across linear in x, which the integrals
    /// against linear functions keep.
    void aLinearFluxAcrossBands()
    {
        Model m = blocksModel(true);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("heat/solid"), QStringLiteral("k"), QStringLiteral("1"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), QJsonObject{{QStringLiteral("exterior"), true}},
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e6[K/m^2]*(x*z + z^2 - y^2)")}});
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study"))
                for (Node& step : st.children) step.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
        const Solved3 sv = solveModel(m);
        QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
        QVERIFY(sv.mesh && sv.mesh->byBand());
        const Solution3& s = *sv.r.solution;
        PointEvaluator3 ev(s);
        const Expression T = Expression::compile(QStringLiteral("ht.T"), s.pointScope()), qz = Expression::compile(QStringLiteral("ht.qz"), s.pointScope());
        std::mt19937 rng(3);
        std::uniform_real_distribution<double> xy(-4.99, 4.99), height(0.01, 19.99);
        double worstT = 0, worstQ = 0;
        for (int k = 0; k < 5000; ++k) {
            const double x = xy(rng), y = xy(rng), z = height(rng);
            QVERIFY(ev.at(Vec3{x * 1e-3, y * 1e-3, z * 1e-3}));
            worstT = std::max(worstT, std::abs(ev.eval(T) - (300 + x * z + z * z - y * y)));
            worstQ = std::max(worstQ, std::abs(ev.eval(qz) + (x + 2 * z) * 1e3));
        }
        // (Of 500 K and 45 kW/m².)
        QVERIFY2(worstT < 1e-7 && worstQ < 1e-3, qPrintable(QStringLiteral("T off by %1 K, qz by %2 W/m²").arg(worstT).arg(worstQ)));
    }

    /// A conductivity of the temperature's own, by Newton's method, the
    /// box's top held 20 K over its floor, so that it changes across the
    /// interfaces: the temperature at a heater and near the top, over the
    /// floor's, by band within 0.5 % of one plan's, in as many steps,
    /// the last one's change far under the tolerance, as a quadratic
    /// convergence's is (its derivatives' matrix taken to the masters as the
    /// other is).
    void aNonlinearHeaterByBand()
    {
        double rise[2][2] = {{0, 0}, {0, 0}};
        qsizetype steps[2] = {0, 0};
        // (A slow build's: by band alone, its steps.)
        for (int banded = slowBuild() ? 1 : 0; banded < 2; ++banded) {
            Model m = blocksModel(banded == 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("heat/solid"), QStringLiteral("k"),
                                          QStringLiteral("150[W/(m*K)]*exp(-(ht.T - 293.15[K])/8[K])"));
            addFeature(m, ht, QStringLiteral("heat/source"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("low")}}},
                       QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9[W/m^3]")}});
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("air"), QStringLiteral("bottom")),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("293.15[K]")}});
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("air"), QStringLiteral("top")),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("313.15[K]")}});
            const Solved3 sv = solveModel(m);
            QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
            QCOMPARE(sv.mesh->byBand(), banded == 1);
            const QStringList said = sv.r.solution->log.filter(QStringLiteral("Newton's step"));
            steps[banded] = said.size();
            QVERIFY(!said.isEmpty());
            bool read = false;
            const double last = said.last().section(QLatin1Char(' '), -1).toDouble(&read);
            QVERIFY2(read && last < 1e-7, qPrintable(said.last()));   // (9.9e-7 with those left out)
            const Solution3& s = *sv.r.solution;
            PointEvaluator3 ev(s);
            const Expression T = Expression::compile(QStringLiteral("ht.T"), s.pointScope());
            QVERIFY(ev.at(Vec3{-3.5e-3, -0.5e-3, 2.5e-3}));
            rise[banded][0] = ev.eval(T) - 293.15;
            QVERIFY(ev.at(Vec3{0, 0, 18e-3}));
            rise[banded][1] = ev.eval(T) - 293.15;
        }
        if (slowBuild()) return;
        const QString said = QStringLiteral("%1 and %2 K by band, %3 and %4 K on one plan").arg(rise[1][0]).arg(rise[1][1]).arg(rise[0][0]).arg(rise[0][1]);
        for (int k = 0; k < 2; ++k) QVERIFY2(rise[0][k] > 0 && std::abs(rise[1][k] - rise[0][k]) < 5e-3 * rise[0][k], qPrintable(said));
        QVERIFY2(steps[0] > 2, qPrintable(QString::number(steps[0])));
        QCOMPARE(steps[1], steps[0]);
    }

    /// A heater, a block of 1 mm³ making 1 W, near the floor of a box held
    /// at 20 °C there (k 150 W/(m K)): its rise above 20 °C by band within 0.1
    /// % of one plan's, at the heater and near the top.
    void aHeaterByBand()
    {
        if (slowBuild()) QSKIP("a Release build's");
        double rise[2][2] = {{0, 0}, {0, 0}};
        for (int banded = 0; banded < 2; ++banded) {
            Model m = blocksModel(banded == 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("heat/solid"), QStringLiteral("k"), QStringLiteral("150"));
            addFeature(m, ht, QStringLiteral("heat/source"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("low")}}},
                       QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9[W/m^3]")}});
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("air"), QStringLiteral("bottom")),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("293.15[K]")}});
            const Solved3 sv = solveModel(m);
            QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
            QCOMPARE(sv.mesh->byBand(), banded == 1);
            const Solution3& s = *sv.r.solution;
            PointEvaluator3 ev(s);
            const Expression T = Expression::compile(QStringLiteral("ht.T"), s.pointScope());
            QVERIFY(ev.at(Vec3{-3.5e-3, -0.5e-3, 2.5e-3}));
            rise[banded][0] = ev.eval(T) - 293.15;
            QVERIFY(ev.at(Vec3{0, 0, 18e-3}));
            rise[banded][1] = ev.eval(T) - 293.15;
        }
        const QString said = QStringLiteral("a heater's rise: %1 and %2 K by band, %3 and %4 K on one plan").arg(rise[1][0]).arg(rise[1][1]).arg(rise[0][0]).arg(rise[0][1]);
        qInfo("%s", qPrintable(said));
        for (int k = 0; k < 2; ++k) QVERIFY2(rise[0][k] > 0 && std::abs(rise[1][k] - rise[0][k]) < 1e-3 * rise[0][k], qPrintable(said));
    }

    /// A conductor through every band - a bar 1 × 1 mm the box's height,
    /// σ 1e6 S/m, held at 1 V at its top and grounded at its floor: a uniform
    /// current through the interfaces (its triangles the same in every band),
    /// its resistance L/(σA) = 20 mΩ to 1e-9.
    void aConductorThroughBands()
    {
        Model m = blocksModel(true);
        addBox(m, QStringLiteral("bar"), -0.5, -0.5, 0, 1, 1, 20);
        Node ec = m.make(QStringLiteral("currents"));
        ec.props.insert(QStringLiteral("order"), QStringLiteral("2"));
        ec.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("bar")}}});
        const QString tag = ec.tag;
        m.add(m.component().tag, ec);
        for (Node& c : m.find(tag)->children)
            if (c.type == QLatin1String("currents/conservation")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("sigma"), QStringLiteral("1e6[S/m]"));
            }
        addFeature(m, tag, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("bar"), QStringLiteral("top")), QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
        addFeature(m, tag, QStringLiteral("currents/ground"), ofSide(QStringLiteral("bar"), QStringLiteral("bottom")));
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study"))
                for (Node& step : st.children) step.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
        const Solved3 sv = solveModel(m);
        QVERIFY2(sv.r.error.isEmpty(), qPrintable(sv.r.error));
        QVERIFY(sv.mesh && sv.mesh->byBand());
        const double R = sv.r.solution->global(QStringLiteral("ec.R")).value_or(std::nan(""));
        QVERIFY2(std::abs(R - 0.02) < 1e-9 * 0.02 * 1e3, qPrintable(QStringLiteral("R %1 Ohm against 0.02").arg(R, 0, 'g', 12)));
    }

    /// A physics not joined by band yet (Magnetic Fields): refused, said.
    void othersRefusedByBand()
    {
        Model m = blocksModel(true);
        Node p = m.make(QStringLiteral("magnetic"));
        m.add(m.component().tag, p);
        const Solved3 sv = solveModel(m);
        QVERIFY2(sv.r.error.contains(QStringLiteral("not solved on a mesh by band")), qPrintable(sv.r.error));
    }

    /// The reduction: as many columns as degrees of freedom not constrained;
    /// no master constrained; a constrained one's row its constraint's.
    void reduction()
    {
        const auto mesh = bandedMesh(-4, -1, 2, 1);
        QVERIFY(mesh);
        const EdgeSpace3 space(mesh, 2);
        const Constraints3 c = edgeConstraints(space);
        std::vector<int> reduced;
        const Eigen::SparseMatrix<double> C = reductionMatrix(space.size(), c, &reduced);
        QCOMPARE(int(C.rows()), space.size());
        QCOMPARE(int(C.cols()), space.size() - int(c.dofs.size()));
        for (std::size_t k = 0; k < c.dofs.size(); ++k) {
            QCOMPARE(reduced[std::size_t(c.dofs[k])], -1);
            for (const auto& [d, w] : c.rows[k]) {
                QVERIFY2(reduced[std::size_t(d)] >= 0, "a master constrained");
                // (The finer band of an interface constrained, the coarser
                // its masters.)
                const int fine = space.band(c.dofs[k]), coarse = space.band(d);
                QVERIFY(std::abs(fine - coarse) == 1);
                QVERIFY2(mesh->interfaceFiner[std::size_t(std::min(fine, coarse))] == fine, "the coarser side constrained");
            }
        }
        // (Chained - a master constrained itself -: refused, said, not its
        // weight dropped.)
        Constraints3 chained;
        chained.dofs = {1, 2};
        chained.rows = {{{2, 1.0}}, {{3, 1.0}}};
        QString why;
        QVERIFY(reductionMatrix(5, chained, &reduced, &why).size() == 0);
        QVERIFY2(why.contains(QStringLiteral("chain")), qPrintable(why));
    }
};

QTEST_GUILESS_MAIN(TestFem3Bands)
#include "test_fem3_bands.moc"
