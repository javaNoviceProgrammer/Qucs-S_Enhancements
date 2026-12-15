/*
 * test_fem3_solve.cpp - heat, electrostatics and electric currents solved in
 *                       3D (multiphysics/fem3_solver.h): patch tests (a
 *                       linear field order 1's, a quadratic order 2's,
 *                       exactly), the error's rate as the mesh is refined, a
 *                       model uniform in z the 2D model of its plan times its
 *                       thickness to rounding (fields, capacitance and
 *                       conductance matrices, power), a TSV's oxide liner the
 *                       coaxial capacitance, terminals, Joule heating, a
 *                       film and radiation, a crystal's tensor in a 3D
 *                       model's axes, multigrid against a direct solve, and
 *                       what is refused
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_estimate.h"
#include "fem_amg.h"
#include "fem3_export.h"
#include "fem3_problem.h"
#include "fem3_results.h"
#include "fem3_solver.h"
#include "fem3_wave.h"

#include <QJsonDocument>
#include <QLocale>
#include <QRegularExpression>
#include <QXmlStreamReader>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <set>

using namespace qucs_s::fem;

namespace {

constexpr double Eps0 = 8.8541878188e-12;

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject rule(const char* json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

/// A box of six numbers (the geometry's unit) as a selection.
QJsonObject boxRule(double x0, double y0, double z0, double x1, double y1, double z1)
{
    QJsonArray b;
    for (double v : {x0, y0, z0, x1, y1, z1}) b.append(v);
    return QJsonObject{{QStringLiteral("box"), b}};
}

QJsonObject boxRule2(double x0, double y0, double x1, double y1)
{
    QJsonArray b;
    for (double v : {x0, y0, x1, y1}) b.append(v);
    return QJsonObject{{QStringLiteral("box"), b}};
}

QJsonObject ofSide(const QString& object, const QString& side)
{
    QJsonArray of;
    of.append(object);
    return QJsonObject{{QStringLiteral("of"), of}, {QStringLiteral("side"), side}};
}

QJsonObject objects(const QString& object)
{
    QJsonArray of;
    of.append(object);
    return QJsonObject{{QStringLiteral("objects"), of}};
}

/// A sanitized build (CI's Linux, build-asan): its solves some 30 to 200
/// times slower - a test's mesh coarser there.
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

Model model3d(double hmax)
{
    Model m = Model::blank3d();
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QString::number(hmax, 'g', 17));
    return m;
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

void addCylinder(Model& m, const QString& label, double r, double h)
{
    Node n = m.make(QStringLiteral("cylinder"));
    n.label = label;
    n.props.insert(QStringLiteral("center"), pairOf(0, 0));
    n.props.insert(QStringLiteral("radius"), QString::number(r, 'g', 17));
    n.props.insert(QStringLiteral("z"), QStringLiteral("0"));
    n.props.insert(QStringLiteral("height"), QString::number(h, 'g', 17));
    m.add(m.geometry().tag, n);
}

/// A physics of \a order; its domain feature user's \a value (k, εr, σ) where
/// given.
QString addPhysics(Model& m, const QString& type, int order, const QString& value = {})
{
    Node p = m.make(type);
    p.props.insert(QStringLiteral("order"), QString::number(order));
    const QString tag = p.tag;
    m.add(m.component().tag, p);
    if (!value.isEmpty()) {
        Node* n = m.find(tag);
        const QString feature = type == QLatin1String("heat") ? QStringLiteral("heat/solid")
                                : type == QLatin1String("electrostatics") ? QStringLiteral("electrostatics/charge")
                                                                          : QStringLiteral("currents/conservation");
        const QString key = type == QLatin1String("heat") ? QStringLiteral("k") : type == QLatin1String("electrostatics") ? QStringLiteral("epsilonr") : QStringLiteral("sigma");
        for (Node& c : n->children)
            if (c.type == feature) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(key, value);
            }
    }
    return tag;
}

void addFeature(Model& m, const QString& physics, const QString& type, const QJsonObject& selection, const QJsonObject& props = {})
{
    Node f = m.make(type);
    f.props.insert(QStringLiteral("selection"), selection);
    for (auto it = props.begin(); it != props.end(); ++it) f.props.insert(it.key(), it.value());
    QString why;
    QVERIFY2(m.add(physics, f, -1, &why) != nullptr, qPrintable(why));
}

void addMaterial(Model& m, const QString& label, const QJsonObject& props, const QJsonObject& selection)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    for (auto it = props.begin(); it != props.end(); ++it) mat.props.insert(it.key(), it.value());
    mat.props.insert(QStringLiteral("selection"), selection);
    m.add(m.materials().tag, mat);
}

/// The first study's Stationary step.
Node& stationary(Model& m)
{
    for (Node& c : m.root.children)
        if (c.type == QLatin1String("study"))
            for (Node& s : c.children)
                if (s.type == QLatin1String("stationary")) return s;
    static Node none;
    return none;
}

/// The first study's steps one Time Dependent step of \a props.
Node& inTime(Model& m, const QJsonObject& props)
{
    for (Node& c : m.root.children)
        if (c.type == QLatin1String("study")) {
            c.children.clear();
            Node t = m.make(QStringLiteral("transient"));
            for (auto it = props.begin(); it != props.end(); ++it) t.props.insert(it.key(), it.value());
            c.children.push_back(t);
            return c.children.back();
        }
    static Node none;
    return none;
}

struct Solved {
    std::shared_ptr<const Mesh3> mesh;
    StudyResult3 r;
    QString error;
    Solution3& s() const { return *r.solution; }
};

Solved solve(const Model& m)
{
    Solved out;
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *ps);
    if (!g.ok()) {
        out.error = QStringLiteral("geometry: ") + g.errors.value(g.failedAt);
        return out;
    }
    const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
    if (!mb.mesh) {
        out.error = QStringLiteral("mesh: ") + mb.error;
        return out;
    }
    out.mesh = mb.mesh;
    out.r = solveStudy3(m, ps, mb.mesh);
    out.error = out.r.error;
    return out;
}

/// \a text's value at point \a x (mm) of a solution.
double valueAt(const Solution3& s, const QString& text, double x, double y, double z)
{
    PointEvaluator3 ev(s);
    const double k = s.mesh().unitScale;
    if (!ev.at(Vec3{x * k, y * k, z * k})) return std::nan("");
    return ev.eval(Expression::compile(text, s.pointScope()));
}

double global(const Solution3& s, const QString& name)
{
    return s.global(name).value_or(std::nan(""));
}

/// ∫ \a text dV over the solution's prisms (its first field's), SI.
double integral(const Solution3& s, const QString& text)
{
    const Expression e = Expression::compile(text, s.scope());
    const Space3& sp = *s.fields().front().space;
    PointEvaluator3 ev(s);
    double sum = 0;
    for (int el = 0; el < sp.elements(); ++el)
        for (const auto& q : prismRule(4, 3).points) {
            const Space3::Map m = sp.map(el, q[0], q[1], q[2]);
            ev.at(el, q[0], q[1], q[2], m.x);
            sum += q[3] * std::abs(m.det) * ev.eval(e);
        }
    return sum;
}

/// The L2 norm of \a text less \a exact (of x, y, z in m) over the solution.
double l2Error(const Solution3& s, const QString& text, const std::function<double(double, double, double)>& exact)
{
    const Expression e = Expression::compile(text, s.pointScope());
    const Space3& sp = *s.fields().front().space;
    PointEvaluator3 ev(s);
    double sum = 0;
    for (int el = 0; el < sp.elements(); ++el)
        for (const auto& q : prismRule(5, 3).points) {
            const Space3::Map m = sp.map(el, q[0], q[1], q[2]);
            ev.at(el, q[0], q[1], q[2], m.x);
            const double d = ev.eval(e) - exact(m.x.x, m.x.y, m.x.z);
            sum += q[3] * std::abs(m.det) * d * d;
        }
    return std::sqrt(sum);
}

} // namespace

class TestFem3Solve : public QObject
{
    Q_OBJECT

private slots:
    // A linear temperature held on the faces is order 1's exactly, through
    // two boxes and the face between them; a quadratic one with its source
    // order 2's - at every degree of freedom, edges' and layers' middles too.
    void patchTests()
    {
        for (int order : {1, 2}) {
            Model m = model3d(0.4);
            addBox(m, QStringLiteral("left"), 0, 0, 0, 1, 1, 1);
            addBox(m, QStringLiteral("right"), 1, 0, 0, 1, 1, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), order, QStringLiteral("2[W/(m*K)]"));
            const QString exact = order == 1 ? QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)") : QStringLiteral("300[K] + 1e7[K/m^2]*x^2 + 2e6[K/m^2]*y*z");
            addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"), QJsonObject{{QStringLiteral("T0"), exact}});
            // (-k ΔT = -2·1e7·2 for the quadratic: its source.)
            if (order == 2) addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("-4e7[W/m^3]")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Field3& f = sv.s().fields().front();
            double worst = 0;
            for (int dof = 0; dof < f.space->size(); ++dof) {
                const Vec3 x = f.space->point(dof);
                const double want = 300 + (order == 1 ? 1e4 * (x.x + 2 * x.y + 3 * x.z) : 1e7 * x.x * x.x + 2e6 * x.y * x.z);
                worst = std::max(worst, std::abs(f.values[std::size_t(dof)] - want));
            }
            QVERIFY2(worst < 1e-7, qPrintable(QStringLiteral("order %1: %2 K off").arg(order).arg(worst)));
        }
    }

    // sin·sin·sin in a cube, held at its faces: the L2 error falls as h² with
    // order 1 and as h³ with order 2.
    void convergence()
    {
        const auto exact = [](double x, double y, double z) {
            const double k = M_PI / 1e-3;
            return 300 + 100 * std::sin(k * x) * std::sin(k * y) * std::sin(k * z);
        };
        for (int order : {1, 2}) {
            double errors[2];
            // (Order 1 past its coarsest meshes, where its rate is still on
            // its way to 2: 1.78 from 0.2 to 0.1 mm.)
            const double sizes[2] = {order == 1 ? 0.1 : 0.4, order == 1 ? 0.05 : 0.2};
            for (int i = 0; i < 2; ++i) {
                Model m = model3d(sizes[i]);
                addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
                const QString ht = addPhysics(m, QStringLiteral("heat"), order, QStringLiteral("2[W/(m*K)]"));
                addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
                addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"),
                           QJsonObject{{QStringLiteral("Q0"), QStringLiteral("3*(pi/1[mm])^2*2[W/(m*K)]*100[K]*sin(pi*x/1[mm])*sin(pi*y/1[mm])*sin(pi*z/1[mm])")}});
                const Solved sv = solve(m);
                QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
                errors[i] = l2Error(sv.s(), QStringLiteral("ht.T"), exact);
            }
            const double rate = std::log2(errors[0] / errors[1]);
            QVERIFY2(rate > (order == 1 ? 1.8 : 2.7), qPrintable(QStringLiteral("order %1: errors %2, %3 - rate %4").arg(order).arg(errors[0]).arg(errors[1]).arg(rate)));
        }
    }

    // A model uniform in z - two materials side by side, a source, a held
    // wall and a film on the other, top and bottom insulated - is its plan's
    // 2D model times its thickness: the same temperature at each degree of
    // freedom, the same capacitance and conductance matrices, resistance,
    // energy and power, to rounding - order 1 and 2, on the 3D model's own
    // plan mesh.
    void invariantInZ()
    {
        for (int order : {1, 2}) {
            Model m3 = model3d(0.3);
            addBox(m3, QStringLiteral("blk1"), 0, 0, 0, 1, 1, 0.5);
            addBox(m3, QStringLiteral("blk2"), 1, 0, 0, 1, 1, 0.5);
            stationary(m3).props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
            Model m2 = Model::blank();
            m2.component().props.insert(QStringLiteral("thickness"), QStringLiteral("0.5[mm]"));
            for (Node& c : m2.root.children)
                if (c.type == QLatin1String("study"))
                    for (Node& st : c.children) st.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
            const QJsonObject propsA{{QStringLiteral("k"), QStringLiteral("1[W/(m*K)]")},
                                     {QStringLiteral("epsilonr"), QStringLiteral("2")},
                                     {QStringLiteral("sigma"), QStringLiteral("1e3[S/m]")}};
            const QJsonObject propsB{{QStringLiteral("k"), QStringLiteral("3[W/(m*K)]")},
                                     {QStringLiteral("epsilonr"), QStringLiteral("5")},
                                     {QStringLiteral("sigma"), QStringLiteral("4e3[S/m]")}};
            addMaterial(m3, QStringLiteral("A"), propsA, objects(QStringLiteral("blk1")));
            addMaterial(m3, QStringLiteral("B"), propsB, objects(QStringLiteral("blk2")));
            addMaterial(m2, QStringLiteral("A"), propsA, boxRule2(-0.01, -0.01, 1.01, 1.01));
            addMaterial(m2, QStringLiteral("B"), propsB, boxRule2(0.99, -0.01, 2.01, 1.01));
            const QJsonObject left3 = ofSide(QStringLiteral("blk1"), QStringLiteral("left")), right3 = ofSide(QStringLiteral("blk2"), QStringLiteral("right"));
            const QJsonObject back3 = boxRule(-0.01, 0.99, -0.01, 2.01, 1.01, 0.51);
            const QJsonObject left2 = boxRule2(-0.01, -0.01, 0.01, 1.01), right2 = boxRule2(1.99, -0.01, 2.01, 1.01);
            const QJsonObject back2 = boxRule2(-0.01, 0.99, 2.01, 1.01);
            for (Model* m : {&m3, &m2}) {
                const bool three = m == &m3;
                const QString ht = addPhysics(*m, QStringLiteral("heat"), order);
                addFeature(*m, ht, QStringLiteral("heat/temperature"), three ? left3 : left2, QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
                addFeature(*m, ht, QStringLiteral("heat/flux"), three ? right3 : right2,
                           QJsonObject{{QStringLiteral("kind"), QStringLiteral("convective")}, {QStringLiteral("h"), QStringLiteral("5e4[W/(m^2*K)]")}, {QStringLiteral("Text"), QStringLiteral("310[K]")}});
                addFeature(*m, ht, QStringLiteral("heat/source"), three ? objects(QStringLiteral("blk1")) : boxRule2(-0.01, -0.01, 1.01, 1.01),
                           QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9[W/m^3]")}});
                for (const QString type : {QStringLiteral("electrostatics"), QStringLiteral("currents")}) {
                    const QString p = addPhysics(*m, type, order);
                    addFeature(*m, p, type + QStringLiteral("/terminal"), three ? left3 : left2, QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
                    addFeature(*m, p, type + QStringLiteral("/terminal"), three ? right3 : right2,
                               QJsonObject{{QStringLiteral("name"), QStringLiteral("2")}, {QStringLiteral("V0"), QStringLiteral("0.5[V]")}});
                    addFeature(*m, p, type + QStringLiteral("/ground"), three ? back3 : back2);
                }
            }
            const Solved s3 = solve(m3);
            QVERIFY2(s3.error.isEmpty(), qPrintable(s3.error));
            const StudyResult r2 = solveStudy(m2, evaluateParameters(m2), s3.mesh->plan, QString());
            QVERIFY2(r2.error.isEmpty() && r2.solution, qPrintable(r2.error));
            const Solution& two = *r2.solution;
            for (const Field3& f3 : s3.s().fields()) {
                const int fi = two.fieldIndex(f3.tag);
                QVERIFY(fi >= 0);
                const Field& f2 = two.fields()[std::size_t(fi)];
                QCOMPARE(f2.space->size(), f3.space->plan().size());
                double worst = 0, scale = 0;
                for (int dof = 0; dof < f3.space->size(); ++dof) {
                    const double v2 = f2.values[std::size_t(f3.space->origin(dof).first)];
                    worst = std::max(worst, std::abs(f3.values[std::size_t(dof)] - v2));
                    scale = std::max(scale, std::abs(v2));
                }
                QVERIFY2(worst <= 1e-9 * scale, qPrintable(QStringLiteral("%1, order %2: %3 off").arg(f3.tag).arg(order).arg(worst)));
            }
            for (const QString name : {QStringLiteral("ht.Tmax"), QStringLiteral("ht.P"), QStringLiteral("es.C11"), QStringLiteral("es.C12"),
                                       QStringLiteral("es.C22"), QStringLiteral("es.Q_1"), QStringLiteral("es.W"), QStringLiteral("ec.G11"),
                                       QStringLiteral("ec.G12"), QStringLiteral("ec.R"), QStringLiteral("ec.I_2"), QStringLiteral("ec.P")}) {
                const double a = global(s3.s(), name), b = two.global(name).value_or(std::nan(""));
                QVERIFY2(std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= 1e-9 * std::abs(b),
                         qPrintable(QStringLiteral("%1, order %2: 3D %3, 2D %4").arg(name).arg(order).arg(a, 0, 'g', 12).arg(b, 0, 'g', 12)));
            }
        }
    }

    // A TSV's oxide liner - a coaxial shell between the copper and the
    // silicon - holds 2π ε0 εr h / ln(b/a) (G. Katti, M. Stucchi, K. De Meyer
    // and W. Dehaene, IEEE Trans. Electron Devices 57, 256-262, 2010, its
    // oxide capacitance): order 2 on its arcs within 0.1 %, order 1's polygon
    // short of them.
    void coaxialLiner()
    {
        const double a = 0.1, b = 0.3, h = 0.5, er = 3.9;
        const double exact = 2 * M_PI * Eps0 * er * h * 1e-3 / std::log(b / a);
        double c[3] = {0, 0, 0};
        for (int order : {1, 2}) {
            Model m = model3d(0.05);
            addCylinder(m, QStringLiteral("shell"), b, h);
            addCylinder(m, QStringLiteral("via"), a, h);
            Node d = m.make(QStringLiteral("difference"));
            d.label = QStringLiteral("liner");
            d.props.insert(QStringLiteral("input"), QJsonArray{QStringLiteral("shell")});
            d.props.insert(QStringLiteral("tools"), QJsonArray{QStringLiteral("via")});
            m.add(m.geometry().tag, d);
            const QString es = addPhysics(m, QStringLiteral("electrostatics"), order, QString::number(er));
            // Every face grounded, then the via's wall - wholly inside its
            // radius - its terminal, and the top and bottom zero charge: each
            // later feature wins where they meet.
            QJsonArray nz, nz2;
            for (double v : {0.0, 0.0, 1.0}) nz.append(v);
            for (double v : {0.0, 0.0, -1.0}) nz2.append(v);
            addFeature(m, es, QStringLiteral("electrostatics/ground"), boxRule(-b - 0.01, -b - 0.01, -0.01, b + 0.01, b + 0.01, h + 0.01));
            addFeature(m, es, QStringLiteral("electrostatics/terminal"), boxRule(-a - 0.01, -a - 0.01, -0.01, a + 0.01, a + 0.01, h + 0.01));
            addFeature(m, es, QStringLiteral("electrostatics/zerocharge"), QJsonObject{{QStringLiteral("normal"), nz}});
            addFeature(m, es, QStringLiteral("electrostatics/zerocharge"), QJsonObject{{QStringLiteral("normal"), nz2}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            c[order] = global(sv.s(), QStringLiteral("es.C11"));
        }
        QVERIFY2(std::abs(c[2] - exact) < 1e-3 * exact, qPrintable(QStringLiteral("order 2: %1 F, the formula %2 F").arg(c[2]).arg(exact)));
        QVERIFY2(std::abs(c[1] - exact) < 5e-2 * exact && std::abs(c[1] - exact) > std::abs(c[2] - exact),
                 qPrintable(QStringLiteral("order 1: %1 F").arg(c[1])));
    }

    // A bar's resistance L/(σA); three terminals' capacitance matrix
    // symmetric, its diagonal positive and the rest negative; a floating
    // conductor between two at a potential between theirs.
    void terminals()
    {
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 4, 1, 1);
        const QString ec = addPhysics(m, QStringLiteral("currents"), 1, QStringLiteral("1e6[S/m]"));
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("bar"), QStringLiteral("left")), QJsonObject{{QStringLiteral("name"), QStringLiteral("a")}});
        addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("bar"), QStringLiteral("right")));
        Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double R = 4e-3 / (1e6 * 1e-6);
        QVERIFY2(std::abs(global(sv.s(), QStringLiteral("ec.R")) - R) < 1e-7 * R, qPrintable(sv.s().globalText(QStringLiteral("ec.R"))));
        QVERIFY(std::abs(global(sv.s(), QStringLiteral("ec.I_a")) - 1 / R) < 1e-7 / R);
        // E = -∇V, from the terminal (1 V) to the ground: along +x; J = σ E.
        const double Ex = valueAt(sv.s(), QStringLiteral("ec.Ex"), 2, 0.5, 0.5);
        QVERIFY2(std::abs(Ex - 1 / 4e-3) < 1e-6 / 4e-3, qPrintable(QString::number(Ex)));
        QVERIFY(std::abs(valueAt(sv.s(), QStringLiteral("ec.Jx"), 2, 0.5, 0.5) - 1e6 * Ex) < 1e-6 * 1e6 * Ex);
        QVERIFY(std::abs(valueAt(sv.s(), QStringLiteral("ec.Ey"), 2, 0.5, 0.5)) < 1e-6 * Ex);

        Model e = model3d(0.4);
        addBox(e, QStringLiteral("box"), 0, 0, 0, 3, 1, 1);
        const QString es = addPhysics(e, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
        addFeature(e, es, QStringLiteral("electrostatics/terminal"), ofSide(QStringLiteral("box"), QStringLiteral("left")), QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
        addFeature(e, es, QStringLiteral("electrostatics/terminal"), ofSide(QStringLiteral("box"), QStringLiteral("right")), QJsonObject{{QStringLiteral("name"), QStringLiteral("2")}});
        addFeature(e, es, QStringLiteral("electrostatics/terminal"), ofSide(QStringLiteral("box"), QStringLiteral("top")), QJsonObject{{QStringLiteral("name"), QStringLiteral("3")}});
        addFeature(e, es, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("box"), QStringLiteral("bottom")));
        sv = solve(e);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const auto C = [&sv](int i, int j) { return global(sv.s(), QStringLiteral("es.C%1%2").arg(i).arg(j)); };
        for (int i = 1; i <= 3; ++i) {
            QVERIFY(C(i, i) > 0);
            for (int j = 1; j <= 3; ++j)
                if (i != j) {
                    QVERIFY(C(i, j) < 0);
                    QVERIFY2(std::abs(C(i, j) - C(j, i)) < 1e-6 * std::abs(C(i, j)), qPrintable(QStringLiteral("C%1%2 %3, C%2%1 %4").arg(i).arg(j).arg(C(i, j)).arg(C(j, i))));
                }
        }
        // A space charge in a box whose every face is one terminal at 0 V:
        // the terminal holds its opposite, -ρV, Gauss's law in discrete form.
        Model q = model3d(0.4);
        addBox(q, QStringLiteral("box"), 0, 0, 0, 3, 1, 1);
        const QString qs = addPhysics(q, QStringLiteral("electrostatics"), 1, QStringLiteral("2"));
        addFeature(q, qs, QStringLiteral("electrostatics/terminal"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}, {QStringLiteral("V0"), QStringLiteral("0[V]")}});
        addFeature(q, qs, QStringLiteral("electrostatics/spacecharge"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("rho"), QStringLiteral("1e-3[C/m^3]")}});
        stationary(q).props.insert(QStringLiteral("sweep"), false);
        sv = solve(q);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double Q = global(sv.s(), QStringLiteral("es.Q_1")), want = -1e-3 * 3e-9;
        QVERIFY2(std::abs(Q - want) < 1e-9 * std::abs(want), qPrintable(QStringLiteral("%1 C, -ρV %2 C").arg(Q).arg(want)));
        // A floating conductor (no charge) in the middle: between 0 and 1 V.
        Model f = model3d(0.4);
        addBox(f, QStringLiteral("a"), 0, 0, 0, 1, 1, 1);
        addBox(f, QStringLiteral("b"), 1, 0, 0, 1, 1, 1);
        const QString fs = addPhysics(f, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
        addFeature(f, fs, QStringLiteral("electrostatics/terminal"), ofSide(QStringLiteral("a"), QStringLiteral("left")), QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
        addFeature(f, fs, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("b"), QStringLiteral("right")));
        addFeature(f, fs, QStringLiteral("electrostatics/floating"), boxRule(0.99, -0.01, -0.01, 1.01, 1.01, 1.01));
        stationary(f).props.insert(QStringLiteral("sweep"), false);
        sv = solve(f);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Field3& field = sv.s().fields().front();
        QCOMPARE(int(field.terminals.size()), 2);
        const double vf = field.terminals[1].potential;
        // (Series capacitors of one width: the middle at half the volt.)
        QVERIFY2(std::abs(vf - 0.5) < 1e-6, qPrintable(QString::number(vf)));
    }

    // A bar's Joule heat, its ends held cold and its sides insulated: T rises
    // by σ(V/L)² L²/(8k) in the middle - order 2's exactly, ec solved once and
    // then ht, which reads it (ec reads nothing of ht's: no iterations); its
    // conductivity a function of T, the two in turn till they agree.
    void jouleHeating()
    {
        Model m = model3d(0.4);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 2, 0.5, 0.5);
        const QString ec = addPhysics(m, QStringLiteral("currents"), 2, QStringLiteral("5e7[S/m]"));
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("bar"), QStringLiteral("left")),
                   QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}, {QStringLiteral("V0"), QStringLiteral("0.1[V]")}});
        addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("bar"), QStringLiteral("right")));
        const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("400[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("bar"), QStringLiteral("left")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("bar"), QStringLiteral("right")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("ec.Qrh")}});
        stationary(m).props.insert(QStringLiteral("tolerance"), QStringLiteral("1e-10"));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double E = 0.1 / 2e-3, Q = 5e7 * E * E, rise = Q * 4e-6 / (8 * 400);
        QVERIFY2(std::abs(global(sv.s(), QStringLiteral("ht.Tmax")) - (300 + rise)) < 1e-6 * rise, qPrintable(sv.s().globalText(QStringLiteral("ht.Tmax"))));
        QVERIFY(std::abs(valueAt(sv.s(), QStringLiteral("ht.T"), 0.5, 0.25, 0.25) - (300 + Q * 0.5e-3 * 1.5e-3 / 800)) < 1e-6 * rise);
        QVERIFY(std::abs(global(sv.s(), QStringLiteral("ht.P")) - Q * 2e-3 * 0.5e-3 * 0.5e-3) < 1e-6 * Q * 5e-10);
        // (One way: each solved once, in the order of what it reads.)
        const QString log = sv.s().log.join(QLatin1Char('\n'));
        QVERIFY2(!log.contains(QStringLiteral(", iteration 1:")), qPrintable(log));
        // A conductivity of T (a cycle; nought times T, the answer the same):
        // the two in turn till they agree.
        for (Node& c : m.find(ec)->children)
            if (c.type == QLatin1String("currents/conservation")) c.props.insert(QStringLiteral("sigma"), QStringLiteral("5e7[S/m]*(1 + 0*ht.T/1[K])"));
        const Solved cycle = solve(m);
        QVERIFY2(cycle.error.isEmpty(), qPrintable(cycle.error));
        QVERIFY2(std::abs(global(cycle.s(), QStringLiteral("ht.Tmax")) - (300 + rise)) < 1e-6 * rise, qPrintable(cycle.s().globalText(QStringLiteral("ht.Tmax"))));
        QVERIFY2(cycle.s().log.join(QLatin1Char('\n')).contains(QStringLiteral("iteration 2")), qPrintable(cycle.s().log.join(QLatin1Char('\n'))));
    }

    // The order physics are solved in, by what they read: each after what it
    // reads; a cycle a group, solved in turn; the rest in their own order.
    void solveOrder()
    {
        const auto order = [](const std::vector<int>& subset, const std::vector<std::pair<int, int>>& edges) {
            const auto reads = [&edges](int i, int j) { return std::find(edges.begin(), edges.end(), std::make_pair(i, j)) != edges.end(); };
            QStringList out;
            for (const std::vector<int>& g : solveOrder3(subset, reads)) {
                QStringList members;
                for (int k : g) members << QString::number(k);
                out << members.join(QLatin1Char(','));
            }
            return out.join(QLatin1Char(' '));
        };
        QCOMPARE(order({0, 1, 2}, {}), QStringLiteral("0 1 2"));
        // (0 waits for 2; 1, free, keeps its place before them.)
        QCOMPARE(order({0, 1, 2}, {{0, 2}}), QStringLiteral("1 2 0"));
        // (A coil's field, 0, reads the currents, 1: the currents first.)
        QCOMPARE(order({0, 1}, {{0, 1}}), QStringLiteral("1 0"));
        // (Heat, 2, reads the currents, 1, whose conductivity reads heat: a
        // cycle; the field, 0, reads the currents - after the cycle.)
        QCOMPARE(order({0, 1, 2}, {{0, 1}, {1, 2}, {2, 1}}), QStringLiteral("1,2 0"));
        // (A chain read backwards; a physics that reads its own field is no
        // cycle of the step's.)
        QCOMPARE(order({4, 7, 9}, {{4, 7}, {7, 9}, {9, 9}}), QStringLiteral("9 7 4"));
    }

    // A slab held at its bottom, its top a film to 290 K: the 1D solution, a
    // parabola, order 2's exactly; the same top radiating, Picard's
    // iterations to the 1D solution of its quartic.
    void filmAndRadiation()
    {
        const double L = 0.2e-3, k = 1, Q = 1e9, h = 1e4, Text = 290;
        // T = 300 + a z - Q z²/(2k); -k T'(L) = h (T(L) - Text).
        const double a = (Q * L - h * (300 - Q * L * L / (2 * k) - Text)) / (k + h * L);
        const double top = 300 + a * L - Q * L * L / (2 * k);
        for (bool radiation : {false, true}) {
            Model m = model3d(0.25);
            addBox(m, QStringLiteral("slab"), 0, 0, 0, 1, 1, 0.2);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("1[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("slab"), QStringLiteral("bottom")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
            addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9[W/m^3]")}});
            if (!radiation)
                addFeature(m, ht, QStringLiteral("heat/flux"), ofSide(QStringLiteral("slab"), QStringLiteral("top")),
                           QJsonObject{{QStringLiteral("kind"), QStringLiteral("convective")}, {QStringLiteral("h"), QStringLiteral("1e4[W/(m^2*K)]")}, {QStringLiteral("Text"), QStringLiteral("290[K]")}});
            else
                addFeature(m, ht, QStringLiteral("heat/radiation"), ofSide(QStringLiteral("slab"), QStringLiteral("top")),
                           QJsonObject{{QStringLiteral("epsilon"), QStringLiteral("0.8")}, {QStringLiteral("Tamb"), QStringLiteral("290[K]")}});
            stationary(m).props.insert(QStringLiteral("tolerance"), QStringLiteral("1e-12"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const double got = valueAt(sv.s(), QStringLiteral("ht.T"), 0.5, 0.5, 0.2);
            if (!radiation) {
                QVERIFY2(std::abs(got - top) < 1e-8 * top, qPrintable(QStringLiteral("%1 K, the parabola's %2 K").arg(got, 0, 'g', 12).arg(top, 0, 'g', 12)));
                continue;
            }
            // The quartic's: -k T'(L) = εσ(T(L)⁴ - Tamb⁴), by bisection on a.
            const double sigma = 5.670374419e-8;
            double lo = -1e8, hi = 1e8;
            for (int i = 0; i < 200; ++i) {
                const double mid = 0.5 * (lo + hi), t = 300 + mid * L - Q * L * L / (2 * k);
                const double f = -k * (mid - Q * L / k) - 0.8 * sigma * (std::pow(t, 4) - std::pow(Text, 4));
                (f > 0 ? lo : hi) = mid;
            }
            const double want = 300 + lo * L - Q * L * L / (2 * k);
            QVERIFY2(std::abs(got - want) < 1e-7 * want, qPrintable(QStringLiteral("%1 K, the quartic's %2 K").arg(got, 0, 'g', 12).arg(want, 0, 'g', 12)));
            // By Newton's method (its film's derivative in T), in fewer steps
            // than Picard's iterations take to the same temperature.
            const QString newtonLog = sv.s().log.join(QLatin1Char('\n'));
            QVERIFY2(newtonLog.contains(QStringLiteral("Newton's step")) && !newtonLog.contains(QStringLiteral("Picard")), qPrintable(newtonLog));
            stationary(m).props.insert(QStringLiteral("nonlinear"), QStringLiteral("picard"));
            const Solved picard = solve(m);
            QVERIFY2(picard.error.isEmpty(), qPrintable(picard.error));
            QVERIFY(std::abs(valueAt(picard.s(), QStringLiteral("ht.T"), 0.5, 0.5, 0.2) - got) < 1e-7 * got);
            const int steps = int(newtonLog.count(QStringLiteral("Newton's step"))), rounds = int(picard.s().log.join(QLatin1Char('\n')).count(QStringLiteral("Picard's iteration")));
            QVERIFY2(steps >= 2 && steps < rounds, qPrintable(QStringLiteral("Newton %1 steps, Picard %2").arg(steps).arg(rounds)));
        }
    }

    // A crystal's k along its axes (1; 2; 3) with no orientation: in a 3D
    // model its x2 - the plane's up, a wafer's normal - is z, its x3 - the
    // plane's along - y: the flux through a cube each way says so.
    void crystalTensor()
    {
        const char* axes[3] = {"x", "y", "z"};
        const char* low[3] = {"left", "front", "bottom"};
        const char* high[3] = {"right", "back", "top"};
        const double want[3] = {1, 3, 2};
        for (int a = 0; a < 3; ++a) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
            addMaterial(m, QStringLiteral("Xtal"), QJsonObject{{QStringLiteral("k"), QStringLiteral("1; 2; 3")}}, rule(R"({"all": true})"));
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1);
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QString::fromLatin1(low[a])), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QString::fromLatin1(high[a])), QJsonObject{{QStringLiteral("T0"), QStringLiteral("310[K]")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const double q = valueAt(sv.s(), QStringLiteral("ht.q") + QString::fromLatin1(axes[a]), 0.5, 0.5, 0.5);
            QVERIFY2(std::abs(q + want[a] * 10 / 1e-3) < 1e-6 * want[a] * 1e4, qPrintable(QStringLiteral("q%1 = %2").arg(QString::fromLatin1(axes[a])).arg(q)));
        }
    }

    // Conjugate gradients with multigrid and a direct factorization agree;
    // each says what it was.
    void iterativeAndDirect()
    {
        std::vector<double> values[2];
        QString logs[2];
        int i = 0;
        for (const QString solver : {QStringLiteral("iterative"), QStringLiteral("direct")}) {
            Model m = model3d(0.25);
            addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("2[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QStringLiteral("bottom")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
            addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9[W/m^3]*x/1[mm]")}});
            stationary(m).props.insert(QStringLiteral("solver"), solver);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            values[i] = sv.s().fields().front().values;
            logs[i] = sv.s().log.join(QLatin1Char('\n'));
            ++i;
        }
        QVERIFY2(logs[0].contains(QStringLiteral("algebraic multigrid")), qPrintable(logs[0]));
        QVERIFY2(logs[1].contains(QStringLiteral("Cholesky")), qPrintable(logs[1]));
        QCOMPARE(values[0].size(), values[1].size());
        double worst = 0;
        for (std::size_t k = 0; k < values[0].size(); ++k) worst = std::max(worst, std::abs(values[0][k] - values[1][k]));
        QVERIFY2(worst < 1e-6, qPrintable(QString::number(worst)));
    }

    // A thin film heated from above in its middle, its back held: no degree
    // of freedom colder than its back - its prisms far wider than tall (a
    // linear prism's terms lumped; consistent, they undershoot), order 1.
    void thinLayersStayWithinBounds()
    {
        Model m = model3d(0.2);
        addBox(m, QStringLiteral("film"), 0, 0, 0, 2, 2, 0.02);
        addBox(m, QStringLiteral("pad"), 0.8, 0.8, 0.02, 0.4, 0.4, 0.002);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1.4[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("film"), QStringLiteral("bottom")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/source"), objects(QStringLiteral("pad")),
                   QJsonObject{{QStringLiteral("kind"), QStringLiteral("power")}, {QStringLiteral("P0"), QStringLiteral("100[mW]")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        QVERIFY(sv.mesh->maxStretch > 5);
        const std::vector<double>& v = sv.s().fields().front().values;
        const double low = *std::min_element(v.begin(), v.end());
        QVERIFY2(low >= 300 - 1e-9, qPrintable(QStringLiteral("%1 K, under the 300 K held").arg(low, 0, 'g', 12)));
        QVERIFY(global(sv.s(), QStringLiteral("ht.Tmax")) > 301);
        // (Its power spread through the pad: all of it made.)
        QVERIFY(std::abs(global(sv.s(), QStringLiteral("ht.P")) - 0.1) < 1e-12);
    }

    // A tall slab of one layer - its prisms far taller than wide -, its
    // bottom held at 300 K but for a patch at 400 K, its top insulated: every
    // temperature between the two (a linear prism's in-plane term lumped along
    // z; consistent, a plan node's two levels couple the wrong way, and its
    // top - free, over a bottom that varies - leaves the bounds), order 1.
    void tallPrismsStayWithinBounds()
    {
        Model m = model3d(0.08);
        addBox(m, QStringLiteral("slab"), 0, 0, 0, 1, 1, 3);
        addBox(m, QStringLiteral("pad"), 0.35, 0.35, -0.01, 0.3, 0.3, 0.01);
        Node z = m.make(QStringLiteral("mesh/zdistribution"));
        z.props.insert(QStringLiteral("selection"), objects(QStringLiteral("slab")));
        z.props.insert(QStringLiteral("count"), 1);
        m.add(m.mesh().tag, z);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        QJsonObject cold = ofSide(QStringLiteral("slab"), QStringLiteral("bottom"));
        QJsonArray pad;
        pad.append(QStringLiteral("pad"));
        cold.insert(QStringLiteral("except"), QJsonObject{{QStringLiteral("of"), pad}});
        addFeature(m, ht, QStringLiteral("heat/temperature"), cold, QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("pad"), QStringLiteral("bottom")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("400[K]")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        QVERIFY2(sv.mesh->maxStretch > 10, qPrintable(QString::number(sv.mesh->maxStretch)));
        const std::vector<double>& v = sv.s().fields().front().values;
        const auto [low, high] = std::minmax_element(v.begin(), v.end());
        QVERIFY2(*low >= 300 - 1e-9 && *high <= 400 + 1e-9, qPrintable(QStringLiteral("%1 to %2 K").arg(*low, 0, 'g', 12).arg(*high, 0, 'g', 12)));
    }

    // A slice across x, y or z of a linear field: each cut's corners where
    // the plane is, each value the field's there; across z the plane's
    // layer's triangles, across x and y quadrilaterals as two.
    void slices()
    {
        Model m = model3d(0.4);
        addBox(m, QStringLiteral("left"), 0, 0, 0, 1, 1, 1);
        addBox(m, QStringLiteral("right"), 1, 0, 0, 1, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("2[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Expression e = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
        const double at[3] = {1.37, 0.41, 0.73};
        for (int axis = 0; axis < 3; ++axis) {
            const std::vector<SliceTriangle> cut = slice(sv.s(), e, axis, at[axis]);
            QVERIFY(cut.size() > 4);
            double area = 0;
            for (const SliceTriangle& t : cut) {
                for (int k = 0; k < 3; ++k) {
                    const Vec3& p = t.p[std::size_t(k)];
                    QVERIFY(std::abs((axis == 0 ? p.x : axis == 1 ? p.y : p.z) - at[axis]) < 1e-12);
                    const double want = 300 + 1e4 * 1e-3 * (p.x + 2 * p.y + 3 * p.z);
                    QVERIFY2(std::abs(t.value[std::size_t(k)] - want) < 1e-7, qPrintable(QStringLiteral("axis %1: %2, the field %3").arg(axis).arg(t.value[std::size_t(k)]).arg(want)));
                }
                area += 0.5 * (t.p[1] - t.p[0]).cross(t.p[2] - t.p[0]).norm();
            }
            // (The plane's section: 2 x 1 across z, 1 x 1 across x, 2 x 1
            // across y.)
            const double section = axis == 0 ? 1 : 2;
            QVERIFY2(std::abs(area - section) < 1e-9, qPrintable(QStringLiteral("axis %1: %2").arg(axis).arg(area)));
        }
        // The nodes' values: a field's own, its values.
        const std::vector<double> nodal = nodalValues(sv.s(), e);
        QCOMPARE(nodal.size(), sv.mesh->nodes.size());
        for (std::size_t n = 0; n < nodal.size(); ++n) QCOMPARE(nodal[n], sv.s().fields().front().values[n]);
        const std::vector<double> twice = nodalValues(sv.s(), Expression::compile(QStringLiteral("2*ht.T"), sv.s().pointScope()));
        for (std::size_t n = 0; n < nodal.size(); ++n) QVERIFY(std::abs(twice[n] - 2 * nodal[n]) < 1e-9);
    }

    // What cannot be solved is said: a field held nowhere, a domain without
    // its material, a user's tensor of the plane, a step in time, a physics
    // of the plane's alone.
    // A model uniform in z in time, as at rest: at every output time every
    // degree of freedom is the 2D model's of its plan - its ρ Cp lumped at
    // order 1, in the plane as the triangles' are and along z, consistent at 2 - and
    // so is ht.Tmax: orders 1 and 2, BDF2's fixed steps, a source of t, a
    // held face, a film.
    void heatInTimeInvariantInZ()
    {
        for (int order : {1, 2}) {
            Model m3 = model3d(0.3);
            addBox(m3, QStringLiteral("blk1"), 0, 0, 0, 1, 1, 0.5);
            addBox(m3, QStringLiteral("blk2"), 1, 0, 0, 1, 1, 0.5);
            Model m2 = Model::blank();
            m2.component().props.insert(QStringLiteral("thickness"), QStringLiteral("0.5[mm]"));
            const QJsonObject propsA{{QStringLiteral("k"), QStringLiteral("1[W/(m*K)]")},
                                     {QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]")},
                                     {QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]")}};
            const QJsonObject propsB{{QStringLiteral("k"), QStringLiteral("3[W/(m*K)]")},
                                     {QStringLiteral("rho"), QStringLiteral("2000[kg/m^3]")},
                                     {QStringLiteral("Cp"), QStringLiteral("700[J/(kg*K)]")}};
            addMaterial(m3, QStringLiteral("A"), propsA, objects(QStringLiteral("blk1")));
            addMaterial(m3, QStringLiteral("B"), propsB, objects(QStringLiteral("blk2")));
            addMaterial(m2, QStringLiteral("A"), propsA, boxRule2(-0.01, -0.01, 1.01, 1.01));
            addMaterial(m2, QStringLiteral("B"), propsB, boxRule2(0.99, -0.01, 2.01, 1.01));
            const QJsonObject left3 = ofSide(QStringLiteral("blk1"), QStringLiteral("left")), right3 = ofSide(QStringLiteral("blk2"), QStringLiteral("right"));
            const QJsonObject left2 = boxRule2(-0.01, -0.01, 0.01, 1.01), right2 = boxRule2(1.99, -0.01, 2.01, 1.01);
            const QJsonObject step{{QStringLiteral("times"), QStringLiteral("range(0, 0.1[s], 0.6[s])")},
                                   {QStringLiteral("stepping"), QStringLiteral("fixed")},
                                   {QStringLiteral("dt"), QStringLiteral("0.025[s]")},
                                   {QStringLiteral("solver"), QStringLiteral("direct")}};
            for (Model* m : {&m3, &m2}) {
                const bool three = m == &m3;
                const QString ht = addPhysics(*m, QStringLiteral("heat"), order);
                addFeature(*m, ht, QStringLiteral("heat/temperature"), three ? left3 : left2, QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
                addFeature(*m, ht, QStringLiteral("heat/flux"), three ? right3 : right2,
                           QJsonObject{{QStringLiteral("kind"), QStringLiteral("convective")}, {QStringLiteral("h"), QStringLiteral("5e3[W/(m^2*K)]")}, {QStringLiteral("Text"), QStringLiteral("320[K]")}});
                addFeature(*m, ht, QStringLiteral("heat/source"), three ? objects(QStringLiteral("blk1")) : boxRule2(-0.01, -0.01, 1.01, 1.01),
                           QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e8[W/m^3]*t/1[s]")}});
                inTime(*m, step);
            }
            const Solved s3 = solve(m3);
            QVERIFY2(s3.error.isEmpty(), qPrintable(s3.error));
            const StudyResult r2 = solveStudy(m2, evaluateParameters(m2), s3.mesh->plan, QString());
            QVERIFY2(r2.error.isEmpty() && r2.solution, qPrintable(r2.error));
            Solution& two = *r2.solution;
            Solution3& three = s3.s();
            QVERIFY(three.timeDependent);
            QCOMPARE(three.snapshotCount(), 7);
            QCOMPARE(two.snapshotCount(), 7);
            for (int i = 0; i < 7; ++i) {
                two.select(i);
                three.select(i);
                QCOMPARE(three.time(), two.time());
                const Field3& f3 = three.fields().front();
                const Field& f2 = two.fields().front();
                double worst = 0, scale = 0;
                for (int dof = 0; dof < f3.space->size(); ++dof) {
                    const double v2 = f2.values[std::size_t(f3.space->origin(dof).first)];
                    worst = std::max(worst, std::abs(f3.values[std::size_t(dof)] - v2));
                    scale = std::max(scale, std::abs(v2));
                }
                QVERIFY2(worst <= 1e-9 * scale, qPrintable(QStringLiteral("order %1, t = %2 s: %3 K off").arg(order).arg(three.time()).arg(worst)));
                const double a = global(three, QStringLiteral("ht.Tmax")), b = two.global(QStringLiteral("ht.Tmax")).value_or(std::nan(""));
                QVERIFY2(std::abs(a - b) <= 1e-9 * b, qPrintable(QStringLiteral("order %1, t = %2 s: ht.Tmax 3D %3, 2D %4").arg(order).arg(three.time()).arg(a, 0, 'g', 12).arg(b, 0, 'g', 12)));
            }
            // (The series of a global, as a graph over time reads it.)
            Dim dim;
            QString why;
            const std::vector<double> tmax = three.globalSeries(QStringLiteral("ht.Tmax"), &dim, &why);
            QVERIFY2(tmax.size() == 7 && dim == Dim::temperature(), qPrintable(why));
            QVERIFY(tmax.back() > tmax.front());
        }
    }

    // An insulated block heated by 2 mW from t = 0: its heat ∫ ρ Cp (T - T0)
    // dV is P t at every output time to rounding - backward Euler and BDF2
    // on adaptive steps and the implicit midpoint rule on fixed ones each
    // hold a straight line exactly -, at order 1 and 2; ht.P the 2 mW.
    void energyInTime()
    {
        struct Method {
            const char* method;
            const char* stepping;
        };
        for (const Method& how : {Method{"euler", "adaptive"}, Method{"bdf2", "adaptive"}, Method{"midpoint", "fixed"}})
            for (int order : {1, 2}) {
                Model m = model3d(0.4);
                addBox(m, QStringLiteral("heater"), 0, 0, 0, 1, 1, 1);
                addBox(m, QStringLiteral("body"), 1, 0, 0, 1, 1, 1);
                addMaterial(m, QStringLiteral("A"),
                            QJsonObject{{QStringLiteral("k"), QStringLiteral("2[W/(m*K)]")},
                                        {QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]")},
                                        {QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]")}},
                            rule(R"({"all": true})"));
                const QString ht = addPhysics(m, QStringLiteral("heat"), order);
                addFeature(m, ht, QStringLiteral("heat/source"), objects(QStringLiteral("heater")),
                           QJsonObject{{QStringLiteral("kind"), QStringLiteral("power")}, {QStringLiteral("P0"), QStringLiteral("2[mW]")}});
                QJsonObject step{{QStringLiteral("times"), QStringLiteral("range(0, 0.25[s], 1[s])")},
                                 {QStringLiteral("method"), QString::fromLatin1(how.method)},
                                 {QStringLiteral("stepping"), QString::fromLatin1(how.stepping)},
                                 {QStringLiteral("solver"), QStringLiteral("direct")}};
                if (QLatin1String(how.stepping) == QLatin1String("fixed")) step.insert(QStringLiteral("dt"), QStringLiteral("0.05[s]"));
                inTime(m, step);
                const Solved sv = solve(m);
                QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
                Solution3& s = sv.s();
                QCOMPARE(s.snapshotCount(), 5);
                // (At the start too, before a step: what its source makes.)
                s.select(0);
                QVERIFY2(std::abs(global(s, QStringLiteral("ht.P")) - 2e-3) < 1e-12, qPrintable(s.globalText(QStringLiteral("ht.P"))));
                for (int i = 1; i < s.snapshotCount(); ++i) {
                    s.select(i);
                    const double heat = integral(s, QStringLiteral("1e6[J/(m^3*K)]*(ht.T - 293.15[K])")), made = 2e-3 * s.time();
                    QVERIFY2(std::abs(heat - made) <= 1e-9 * made,
                             qPrintable(QStringLiteral("%1, order %2, t = %3 s: %4 J, P t %5 J").arg(how.method).arg(order).arg(s.time()).arg(heat, 0, 'g', 12).arg(made, 0, 'g', 12)));
                    QVERIFY2(std::abs(global(s, QStringLiteral("ht.P")) - 2e-3) < 1e-12, qPrintable(s.globalText(QStringLiteral("ht.P"))));
                }
            }
    }

    // A slab 1 mm thick, its top held at 310 K from t = 0, insulated
    // elsewhere, from 300 K: its bottom's temperature is the series T1 + (T0 -
    // T1) Σ 4(-1)^n/((2n+1)π) exp(-(2n+1)² π² α t / 4L²) (Carslaw and
    // Jaeger's slab), adaptive BDF2 at order 2 within 0.005 K of its 10 K, order
    // 1 within 0.05 K.
    void slabInTime()
    {
        const double L = 1e-3, alpha = 1e-6, T0 = 300, T1 = 310;
        auto exact = [&](double t) {
            double sum = 0;
            for (int n = 0; n < 60; ++n) sum += 4 * (n % 2 ? -1 : 1) / ((2 * n + 1) * M_PI) * std::exp(-std::pow((2 * n + 1) * M_PI, 2) * alpha * t / (4 * L * L));
            return T1 + (T0 - T1) * sum;
        };
        for (int order : {1, 2}) {
            Model m = model3d(0.1);
            addBox(m, QStringLiteral("slab"), 0, 0, 0, 0.3, 0.3, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), order, QStringLiteral("1[W/(m*K)]"));
            for (Node& c : m.find(ht)->children)
                if (c.type == QLatin1String("heat/solid")) {
                    c.props.insert(QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]"));
                    c.props.insert(QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]"));
                } else if (c.type == QLatin1String("heat/init")) {
                    c.props.insert(QStringLiteral("T0"), QStringLiteral("300[K]"));
                }
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("slab"), QStringLiteral("top")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("310[K]")}});
            inTime(m, QJsonObject{{QStringLiteral("times"), QStringLiteral("0, 0.05[s], 0.1[s], 0.2[s], 0.4[s]")},
                                  {QStringLiteral("rtol"), QStringLiteral("1e-4")},
                                  {QStringLiteral("solver"), QStringLiteral("direct")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            Solution3& s = sv.s();
            QCOMPARE(s.snapshotCount(), 5);
            double worst = 0;
            QString said;
            for (int i = 1; i < s.snapshotCount(); ++i) {
                s.select(i);
                const double t = s.time(), got = valueAt(s, QStringLiteral("ht.T"), 0.15, 0.15, 0), want = exact(t);
                said += QStringLiteral(" t = %1 s: %2 K, the series %3 K;").arg(t).arg(got, 0, 'f', 5).arg(want, 0, 'f', 5);
                worst = std::max(worst, std::abs(got - want));
            }
            QVERIFY2(worst < (order == 2 ? 0.005 : 0.05), qPrintable(QStringLiteral("order %1:%2").arg(order).arg(said)));
        }
    }

    // A slab of one layer of tall prisms, its top held 10 K above where it
    // starts, its steps short (1 ms against its 4 s): no temperature under its
    // start's or over the top's, at order 1 - the capacity's factor along z
    // lumped. (Consistent, the bottom's row couples the two levels the wrong
    // way, m/h - k/hz > 0: the bottom falls some 5 K at the first step.)
    void tallPrismsInTime()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("slab"), 0, 0, 0, 0.5, 0.5, 2);
        Node zd = m.make(QStringLiteral("mesh/zdistribution"));
        zd.props.insert(QStringLiteral("selection"), rule(R"({"all": true})"));
        zd.props.insert(QStringLiteral("count"), 1);
        m.add(m.mesh().tag, zd);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        for (Node& c : m.find(ht)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]"));
                c.props.insert(QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]"));
            } else if (c.type == QLatin1String("heat/init")) {
                c.props.insert(QStringLiteral("T0"), QStringLiteral("300[K]"));
            }
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("slab"), QStringLiteral("top")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("310[K]")}});
        inTime(m, QJsonObject{{QStringLiteral("times"), QStringLiteral("0, 1[ms], 2[ms]")},
                              {QStringLiteral("stepping"), QStringLiteral("fixed")},
                              {QStringLiteral("dt"), QStringLiteral("1[ms]")},
                              {QStringLiteral("solver"), QStringLiteral("direct")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        QCOMPARE(int(sv.mesh->heights.size()), 2);
        Solution3& s = sv.s();
        for (int i = 1; i < s.snapshotCount(); ++i) {
            s.select(i);
            const Field3& f = s.fields().front();
            const auto [lo, hi] = std::minmax_element(f.values.begin(), f.values.end());
            QVERIFY2(*lo >= 300 - 1e-9 && *hi <= 310 + 1e-9, qPrintable(QStringLiteral("t = %1 s: %2 to %3 K").arg(s.time()).arg(*lo, 0, 'f', 6).arg(*hi, 0, 'f', 6)));
        }
    }

    // A slab heated over a strip of its width from t = 0, its bottom held at
    // its start's 300 K, its steps short (1 µs against an element's 50 µs of
    // diffusion): no temperature under its start's anywhere, at order 1 - the
    // capacity lumped in the plane as along z. (Consistent in the plane, the
    // strip's neighbours fell 0.26 K under 300 K at the first step as the
    // strip rose 1 K: the chip heater's 0.85 K at 2 µs.)
    void aStepSourceInTime()
    {
        Model m = model3d(0.1);
        addBox(m, QStringLiteral("slab"), 0, 0, 0, 1, 1, 0.5);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        for (Node& c : m.find(ht)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]"));
                c.props.insert(QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]"));
            } else if (c.type == QLatin1String("heat/init")) {
                c.props.insert(QStringLiteral("T0"), QStringLiteral("300[K]"));
            }
        addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"),
                   QJsonObject{{QStringLiteral("Q0"), QStringLiteral("if(x < 0.25[mm], 1e12[W/m^3], 0[W/m^3])")}});
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("slab"), QStringLiteral("bottom")),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        inTime(m, QJsonObject{{QStringLiteral("times"), QStringLiteral("0, 1[us], 2[us], 10[us]")},
                              {QStringLiteral("stepping"), QStringLiteral("fixed")},
                              {QStringLiteral("dt"), QStringLiteral("1[us]")},
                              {QStringLiteral("method"), QStringLiteral("euler")},
                              {QStringLiteral("solver"), QStringLiteral("direct")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        Solution3& s = sv.s();
        QCOMPARE(s.snapshotCount(), 4);
        for (int i = 1; i < s.snapshotCount(); ++i) {
            s.select(i);
            const Field3& f = s.fields().front();
            const auto [lo, hi] = std::minmax_element(f.values.begin(), f.values.end());
            qInfo("t = %g s: %.6f to %.6f K", s.time(), *lo, *hi);
            QVERIFY2(*lo >= 300 - 1e-9, qPrintable(QStringLiteral("t = %1 s: %2 K at least").arg(s.time()).arg(*lo, 0, 'f', 6)));
            QVERIFY(*hi > 300);
        }
    }

    // A bar's terminal driven in time, V0 = 1 mV t/s, its current a step's at
    // rest at each output time: ec.I_a V/R and ec.P V²/R exactly; its Joule
    // heat warming it in turn, ∫ ρ Cp (T - T0) dV is ∫ V²/R dt = V'² t³ / 3R
    // within 0.1 % on BDF2's fixed steps of 2.5 ms (0.35 % at 10 ms: its error, as h²).
    void terminalInTime()
    {
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 4, 1, 1);
        addMaterial(m, QStringLiteral("metal"),
                    QJsonObject{{QStringLiteral("sigma"), QStringLiteral("1e6[S/m]")},
                                {QStringLiteral("k"), QStringLiteral("100[W/(m*K)]")},
                                {QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]")},
                                {QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]")}},
                    rule(R"({"all": true})"));
        const QString ec = addPhysics(m, QStringLiteral("currents"), 1);
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("bar"), QStringLiteral("left")),
                   QJsonObject{{QStringLiteral("name"), QStringLiteral("a")}, {QStringLiteral("V0"), QStringLiteral("1[mV]*t/1[s]")}});
        addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("bar"), QStringLiteral("right")));
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1);
        addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("ec.Qrh")}});
        inTime(m, QJsonObject{{QStringLiteral("times"), QStringLiteral("range(0, 0.25[s], 1[s])")},
                              {QStringLiteral("stepping"), QStringLiteral("fixed")},
                              {QStringLiteral("dt"), QStringLiteral("2.5[ms]")},
                              {QStringLiteral("solver"), QStringLiteral("direct")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        Solution3& s = sv.s();
        QCOMPARE(s.snapshotCount(), 5);
        const double R = 4e-3 / (1e6 * 1e-6);
        for (int i = 1; i < s.snapshotCount(); ++i) {
            s.select(i);
            const double t = s.time(), V = 1e-3 * t;
            QVERIFY2(std::abs(global(s, QStringLiteral("ec.V_a")) - V) <= 1e-12, qPrintable(s.globalText(QStringLiteral("ec.V_a"))));
            QVERIFY2(std::abs(std::abs(global(s, QStringLiteral("ec.I_a"))) - V / R) <= 1e-6 * V / R, qPrintable(s.globalText(QStringLiteral("ec.I_a"))));
            QVERIFY2(std::abs(global(s, QStringLiteral("ec.P")) - V * V / R) <= 1e-6 * V * V / R, qPrintable(s.globalText(QStringLiteral("ec.P"))));
            const double heat = integral(s, QStringLiteral("1e6[J/(m^3*K)]*(ht.T - 293.15[K])")), made = 1e-6 * t * t * t / (3 * R);
            QVERIFY2(std::abs(heat - made) <= 1e-3 * made, qPrintable(QStringLiteral("t = %1 s: %2 J, ∫ V²/R dt %3 J").arg(t).arg(heat, 0, 'g', 8).arg(made, 0, 'g', 8)));
        }
    }

    // A Parametric Sweep: a bar's length L swept, each point's geometry and
    // mesh its own, ec.R L/(σA) at each (order 1's linear field, exactly);
    // its conductivity swept, one mesh for all; a point refused after the
    // first stops the sweep there, the point before kept and where said.
    void aSweep()
    {
        auto bar = [](const QString& sweepOf, const QString& values, const QString& unit) {
            Model m = model3d(0.5);
            QList<Model::Parameter> ps = m.parameters();
            ps << Model::Parameter{QStringLiteral("L"), QStringLiteral("4[mm]"), QString()}
               << Model::Parameter{QStringLiteral("s"), QStringLiteral("1e6[S/m]"), QString()};
            m.setParameters(ps);
            Node n = m.make(QStringLiteral("box"));
            n.label = QStringLiteral("bar");
            n.props.insert(QStringLiteral("position"), pairOf(0, 0));
            n.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("L"), QStringLiteral("1")});
            n.props.insert(QStringLiteral("z"), QStringLiteral("0"));
            n.props.insert(QStringLiteral("height"), QStringLiteral("1"));
            m.add(m.geometry().tag, n);
            const QString ec = addPhysics(m, QStringLiteral("currents"), 1, QStringLiteral("s"));
            addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("bar"), QStringLiteral("left")), QJsonObject{{QStringLiteral("name"), QStringLiteral("a")}});
            addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("bar"), QStringLiteral("right")));
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    Node sw = m.make(QStringLiteral("sweep"));
                    QJsonArray rows;
                    rows.append(QJsonArray{sweepOf, values, unit});
                    sw.props.insert(QStringLiteral("parameters"), rows);
                    c.children.push_back(sw);
                }
            return m;
        };
        // The length: a mesh each.
        Model m = bar(QStringLiteral("L"), QStringLiteral("2, 4, 6"), QStringLiteral("mm"));
        StudyRun3 run = runStudy3(m, evaluateParameters(m), nullptr, nullptr);
        QVERIFY2(run.ok(), qPrintable(run.error));
        QCOMPARE(run.swept, QStringList{QStringLiteral("L")});
        QCOMPARE(int(run.solutions.size()), 3);
        for (int k = 0; k < 3; ++k) {
            const Solution3& s = *run.solutions[std::size_t(k)];
            const double L = 2e-3 * (k + 1), want = L / (1e6 * 1e-6);
            QVERIFY2(std::abs(global(s, QStringLiteral("ec.R")) - want) <= 1e-9 * want, qPrintable(s.label + QStringLiteral(": ") + s.globalText(QStringLiteral("ec.R"))));
            QCOMPARE(s.label, QStringLiteral("L = %1 mm").arg(2 * (k + 1)));
            QCOMPARE(s.sweptValues.value(QStringLiteral("L")), L);
        }
        QVERIFY(run.solutions[0]->meshPtr() != run.solutions[1]->meshPtr());
        // The conductivity: one mesh.
        m = bar(QStringLiteral("s"), QStringLiteral("1e6, 2e6"), QStringLiteral("S/m"));
        run = runStudy3(m, evaluateParameters(m), nullptr, nullptr);
        QVERIFY2(run.ok(), qPrintable(run.error));
        QCOMPARE(int(run.solutions.size()), 2);
        QVERIFY(run.solutions[0]->meshPtr() == run.solutions[1]->meshPtr());
        QVERIFY(std::abs(global(*run.solutions[1], QStringLiteral("ec.R")) - 2e-3) <= 1e-12);
        // A point refused: the sweep stopped there.
        m = bar(QStringLiteral("s"), QStringLiteral("1e6, 0"), QStringLiteral("S/m"));
        run = runStudy3(m, evaluateParameters(m), nullptr, nullptr);
        QVERIFY2(run.ok() && run.solutions.size() == 1, qPrintable(run.error));
        QVERIFY2(run.stopped.contains(QStringLiteral("point 2 of 2")) && run.stopped.contains(QStringLiteral("its point before kept")), qPrintable(run.stopped));
        // A row whose values have no unit, its parameter a length: said as
        // the sweep is written (sweepProblems, which fem_model and fem_edit
        // report), not first when it is solved ("len is in m").
        QVERIFY(sweepProblems(bar(QStringLiteral("L"), QStringLiteral("2, 4"), QStringLiteral("mm"))).isEmpty());
        QVERIFY(sweepProblems(bar(QStringLiteral("L"), QStringLiteral("2[mm], 4[mm]"), QString())).isEmpty());
        const QStringList bare = sweepProblems(bar(QStringLiteral("L"), QStringLiteral("2, 4"), QString()));
        QVERIFY2(bare.size() == 1 && bare.front().contains(QStringLiteral("give its values a unit")), qPrintable(bare.join(QLatin1Char('\n'))));
        QVERIFY2(sweepProblems(bar(QStringLiteral("Lx"), QStringLiteral("2"), QStringLiteral("mm"))).join(QString()).contains(QStringLiteral("no parameter Lx")),
                 "a parameter not there");
    }

    // Derived values of a 3D solution, on a linear temperature held on two
    // boxes' faces (order 1's exactly): over a domain ∫ 1 its volume, ∫ x its
    // centroid's x times it, the average of T T at its centroid; T's maximum
    // and minimum over both its corners' (ht.Tmax, ht.Tmin); T at a point; over
    // a face ∫ 1 its area, T's average its middle's; over an edge ∫ 1 its
    // length, T's average its middle's; a global of two named. Then a
    // cylinder's surface 2πr(r + h) on order 2's arcs within 1e-4, a bar's
    // ∫ ec.Qrh dV its ec.P, and an insulated block's average T over its
    // output times T0 + P t/(ρ Cp V) - each instance, its label.
    void derivedValues()
    {
        auto value = [](const DerivedResult& r) {
            return r.values.isEmpty() || !r.error.isEmpty() ? std::nan("") : r.values.front().value;
        };
        auto node = [](Model& m, const QString& type, const QJsonObject& props) {
            Node n = m.make(type);
            for (auto it = props.begin(); it != props.end(); ++it) n.props.insert(it.key(), it.value());
            return n;
        };
        Model m = model3d(0.4);
        addBox(m, QStringLiteral("left"), 0, 0, 0, 1, 1, 1);
        addBox(m, QStringLiteral("right"), 1, 0, 0, 1, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("2[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& s = sv.s();
        const QJsonObject left = objects(QStringLiteral("left")), all = rule(R"({"all": true})");
        struct Case {
            const char* what;
            QString type;
            QJsonObject props;
            double want;
            double tolerance;
        };
        const QJsonObject edgeX = boxRule(-0.01, -0.01, -0.01, 2.01, 0.01, 0.01);
        const QList<Case> cases = {
            {"the left box's volume", QStringLiteral("integral"), {{QStringLiteral("selection"), left}, {QStringLiteral("expression"), QStringLiteral("1")}}, 1e-9, 1e-12},
            {"∫ x dV over both", QStringLiteral("integral"), {{QStringLiteral("selection"), all}, {QStringLiteral("expression"), QStringLiteral("x")}}, 2e-12, 1e-10},
            {"T's average over the left box", QStringLiteral("average"), {{QStringLiteral("selection"), left}, {QStringLiteral("expression"), QStringLiteral("ht.T")}}, 330, 1e-10},
            {"T's maximum", QStringLiteral("maximum"), {{QStringLiteral("selection"), all}, {QStringLiteral("expression"), QStringLiteral("ht.T")}}, 370, 1e-10},
            {"T's minimum", QStringLiteral("minimum"), {{QStringLiteral("selection"), all}, {QStringLiteral("expression"), QStringLiteral("ht.T")}}, 300, 1e-10},
            {"the left box's top's area", QStringLiteral("integral"),
             {{QStringLiteral("level"), QStringLiteral("boundary")}, {QStringLiteral("selection"), ofSide(QStringLiteral("left"), QStringLiteral("top"))}, {QStringLiteral("expression"), QStringLiteral("1")}}, 1e-6, 1e-12},
            {"T's average over the right face", QStringLiteral("average"),
             {{QStringLiteral("level"), QStringLiteral("boundary")}, {QStringLiteral("selection"), ofSide(QStringLiteral("right"), QStringLiteral("right"))}, {QStringLiteral("expression"), QStringLiteral("ht.T")}}, 345, 1e-10},
            {"the edge along x's length", QStringLiteral("integral"),
             {{QStringLiteral("level"), QStringLiteral("edge")}, {QStringLiteral("selection"), edgeX}, {QStringLiteral("expression"), QStringLiteral("1")}}, 2e-3, 1e-12},
            {"T's average along it", QStringLiteral("average"),
             {{QStringLiteral("level"), QStringLiteral("edge")}, {QStringLiteral("selection"), edgeX}, {QStringLiteral("expression"), QStringLiteral("ht.T")}}, 310, 1e-10},
        };
        for (const Case& c : cases) {
            Model mm = m;
            const DerivedResult r = evaluateDerived3(s, node(mm, c.type, c.props));
            const double got = value(r);
            QVERIFY2(std::abs(got - c.want) <= c.tolerance * std::abs(c.want),
                     qPrintable(QStringLiteral("%1: %2, not %3 (%4)").arg(QString::fromUtf8(c.what)).arg(got, 0, 'g', 15).arg(c.want).arg(r.error)));
        }
        QCOMPARE(value(evaluateDerived3(s, node(m, QStringLiteral("maximum"), {{QStringLiteral("selection"), all}, {QStringLiteral("expression"), QStringLiteral("ht.T")}}))),
                 global(s, QStringLiteral("ht.Tmax")));
        // At a point; at points of the geometry (its corners, its T's).
        QJsonArray at;
        // (A coordinate with a unit: 250 µm is 0.25 of the geometry's mm.)
        at.append(QJsonArray{QStringLiteral("250[um]"), QStringLiteral("0.5"), QStringLiteral("0.75")});
        at.append(QJsonArray{QStringLiteral("5"), QStringLiteral("5"), QStringLiteral("5")});
        DerivedResult r = evaluateDerived3(s, node(m, QStringLiteral("pointeval"), {{QStringLiteral("where"), QStringLiteral("coordinates")}, {QStringLiteral("coordinates3"), at}, {QStringLiteral("expression"), QStringLiteral("ht.T")}, {QStringLiteral("unit"), QStringLiteral("degC")}}));
        QVERIFY2(r.values.size() == 1 && std::abs(r.values.front().value - 335) < 1e-9, qPrintable(r.error));
        QVERIFY2(r.values.front().name == QStringLiteral("ht.T at (0.25, 0.5, 0.75)") && r.values.front().text.endsWith(QStringLiteral("degC")),
                 qPrintable(r.values.front().name + QStringLiteral(" = ") + r.values.front().text));
        QVERIFY2(r.error.contains(QStringLiteral("(5, 5, 5)")), qPrintable(r.error));
        r = evaluateDerived3(s, node(m, QStringLiteral("global"), {{QStringLiteral("expression"), QStringLiteral("dT = ht.Tmax - ht.Tmin; ht.Tmax")}}));
        QVERIFY2(r.values.size() == 2 && r.values[0].name == QStringLiteral("dT") && std::abs(r.values[0].value - 70) < 1e-9, qPrintable(r.error));
        r = evaluateDerived3(s, node(m, QStringLiteral("global"), {{QStringLiteral("expression"), QStringLiteral("ht.T")}}));
        QVERIFY2(r.error.contains(QStringLiteral("varies over the model")), qPrintable(r.error));
        // A cylinder's surface on order 2's arcs.
        {
            Model c = model3d(0.1);
            addCylinder(c, QStringLiteral("cyl"), 0.3, 0.5);
            const QString h2 = addPhysics(c, QStringLiteral("heat"), 2, QStringLiteral("1[W/(m*K)]"));
            addFeature(c, h2, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"));
            const Solved cv = solve(c);
            QVERIFY2(cv.error.isEmpty(), qPrintable(cv.error));
            const double area = value(evaluateDerived3(cv.s(), node(c, QStringLiteral("integral"),
                {{QStringLiteral("level"), QStringLiteral("boundary")}, {QStringLiteral("selection"), rule(R"({"exterior": true})")}, {QStringLiteral("expression"), QStringLiteral("1")}})));
            const double want = 2 * M_PI * 0.3e-3 * (0.3e-3 + 0.5e-3);
            QVERIFY2(std::abs(area - want) < 1e-4 * want, qPrintable(QStringLiteral("%1 m², 2πr(r + h) %2 m²").arg(area).arg(want)));
        }
        // A bar's Joule heat.
        {
            Model b = model3d(0.5);
            addBox(b, QStringLiteral("bar"), 0, 0, 0, 4, 1, 1);
            const QString ec = addPhysics(b, QStringLiteral("currents"), 1, QStringLiteral("1e6[S/m]"));
            addFeature(b, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("bar"), QStringLiteral("left")),
                       QJsonObject{{QStringLiteral("name"), QStringLiteral("a")}, {QStringLiteral("V0"), QStringLiteral("1[mV]")}});
            addFeature(b, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("bar"), QStringLiteral("right")));
            const Solved bv = solve(b);
            QVERIFY2(bv.error.isEmpty(), qPrintable(bv.error));
            const double joule = value(evaluateDerived3(bv.s(), node(b, QStringLiteral("integral"), {{QStringLiteral("selection"), rule(R"({"all": true})")}, {QStringLiteral("expression"), QStringLiteral("ec.Qrh")}})));
            QVERIFY2(std::abs(joule - global(bv.s(), QStringLiteral("ec.P"))) <= 1e-9 * joule, qPrintable(QStringLiteral("%1 W, ec.P %2 W").arg(joule).arg(global(bv.s(), QStringLiteral("ec.P")))));
        }
        // An insulated block's average temperature at each output time.
        {
            Model t = model3d(0.5);
            addBox(t, QStringLiteral("block"), 0, 0, 0, 2, 1, 1);
            addMaterial(t, QStringLiteral("A"),
                        QJsonObject{{QStringLiteral("k"), QStringLiteral("2[W/(m*K)]")}, {QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]")}, {QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]")}},
                        rule(R"({"all": true})"));
            const QString h = addPhysics(t, QStringLiteral("heat"), 1);
            addFeature(t, h, QStringLiteral("heat/source"), rule(R"({"all": true})"),
                       QJsonObject{{QStringLiteral("kind"), QStringLiteral("power")}, {QStringLiteral("P0"), QStringLiteral("2[mW]")}});
            inTime(t, QJsonObject{{QStringLiteral("times"), QStringLiteral("range(0, 0.5[s], 1[s])")}, {QStringLiteral("solver"), QStringLiteral("direct")}});
            const Solved tv = solve(t);
            QVERIFY2(tv.error.isEmpty(), qPrintable(tv.error));
            const Solutions3 set{tv.r.solution};
            const std::vector<Instance3> each = instances3(set, true);
            QCOMPARE(int(each.size()), 3);
            const Node avg = node(t, QStringLiteral("average"), {{QStringLiteral("selection"), rule(R"({"all": true})")}, {QStringLiteral("expression"), QStringLiteral("ht.T")}});
            for (const Instance3& in : each) {
                Solution3* at = select3(set, in);
                QVERIFY(at);
                const double want = 293.15 + 2e-3 * in.time / (1e6 * 2e-9);
                const double got = value(evaluateDerived3(*at, avg));
                QVERIFY2(std::abs(got - want) < 1e-9, qPrintable(QStringLiteral("%1: %2 K, not %3 K").arg(in.label).arg(got, 0, 'g', 12).arg(want, 0, 'g', 12)));
            }
            QCOMPARE(each[1].label, QStringLiteral("t = 500 ms"));
            const std::vector<Instance3> asked = instances3(set, false, 0, QStringLiteral("0.4[s]"));
            QVERIFY(asked.size() == 1 && asked.front().snapshot == 1 && asked.front().label.isEmpty());
        }
    }

    // Isosurfaces and slices of linear temperatures held on a box's faces
    // (order 1's exactly): T of z alone at 304 K is the plane z = 0.4 mm - in a
    // layer, its tetrahedra cut across, not on their floors -, its area the
    // box's 2 mm²; an oblique field's isosurface has the level at
    // each corner; a sphere's (the distance from the box's middle at 0.3 mm)
    // is closed - every edge two triangles' -, as the prisms beside each
    // other split their walls alike; a slice through the middle of normal
    // (1, 2, 3) has each corner on its plane, the field's value there; a
    // uniform field's arrows each its vector, one in each cell.
    void isosurfacesAndSlices()
    {
        auto heated = [](const QString& T0) {
            Model m = model3d(0.25);
            addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 1, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"), QJsonObject{{QStringLiteral("T0"), T0}});
            return m;
        };
        auto area = [](const std::array<Vec3, 3>& p) {
            const Vec3 a{p[1].x - p[0].x, p[1].y - p[0].y, p[1].z - p[0].z}, b{p[2].x - p[0].x, p[2].y - p[0].y, p[2].z - p[0].z};
            const Vec3 c{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
            return 0.5 * std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
        };
        {
            const Solved sv = solve(heated(QStringLiteral("300[K] + 1e4[K/m]*z")));
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const std::vector<double> nodal = nodalValues(sv.s(), Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope()));
            const std::vector<IsoTriangle> iso = isosurfaces(sv.s(), nodal, {304});
            QVERIFY(!iso.empty());
            double sum = 0, worst = 0;
            for (const IsoTriangle& t : iso) {
                sum += area(t.p);
                for (const Vec3& v : t.p) worst = std::max(worst, std::abs(v.z - 0.4));
            }
            QVERIFY2(worst < 1e-9 && std::abs(sum - 2) < 1e-9, qPrintable(QStringLiteral("%1 mm off the plane, %2 mm²").arg(worst).arg(sum, 0, 'g', 12)));
            // (A level past the field's: none.)
            QVERIFY(isosurfaces(sv.s(), nodal, {400}).empty());
        }
        {
            auto T = [](const Vec3& v) { return 300 + 10 * (v.x + 2 * v.y + 3 * v.z); };   // v in mm
            const Solved sv = solve(heated(QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)")));
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Expression e = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
            const std::vector<double> nodal = nodalValues(sv.s(), e);
            const std::vector<IsoTriangle> iso = isosurfaces(sv.s(), nodal, {320, 340});
            QVERIFY(!iso.empty());
            double worst = 0;
            for (const IsoTriangle& t : iso)
                for (const Vec3& v : t.p) worst = std::max(worst, std::abs(T(v) - (t.level == 0 ? 320 : 340)));
            QVERIFY2(worst < 1e-9, qPrintable(QStringLiteral("%1 K off its level").arg(worst)));
            // A slice through the middle of normal (1, 2, 3).
            const Vec3 o{1, 0.5, 0.5}, n{1, 2, 3};
            const std::vector<SliceTriangle> cut = slicePlane(sv.s(), e, o, n);
            QVERIFY(!cut.empty());
            double off = 0, wrong = 0;
            for (const SliceTriangle& st : cut)
                for (int k = 0; k < 3; ++k) {
                    const Vec3& v = st.p[std::size_t(k)];
                    off = std::max(off, std::abs((v.x - o.x) * n.x + (v.y - o.y) * n.y + (v.z - o.z) * n.z) / std::sqrt(14.0));
                    wrong = std::max(wrong, std::abs(st.value[std::size_t(k)] - T(v)));
                }
            QVERIFY2(off < 1e-9 && wrong < 1e-9, qPrintable(QStringLiteral("%1 mm off the plane, %2 K off").arg(off).arg(wrong)));
        }
        {
            const Solved sv = solve(heated(QStringLiteral("300[K] + 1e6[K/m]*sqrt((x - 1[mm])^2 + (y - 0.5[mm])^2 + (z - 0.5[mm])^2)")));
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            // (The distance itself at the nodes: what is held on the faces,
            // the field inside not.)
            const Expression r = Expression::compile(QStringLiteral("sqrt((x - 1[mm])^2 + (y - 0.5[mm])^2 + (z - 0.5[mm])^2)"), sv.s().pointScope());
            const std::vector<IsoTriangle> sphere = isosurfaces(sv.s(), nodalValues(sv.s(), r), {0.3e-3});
            QVERIFY(sphere.size() > 50);
            // Each edge, by its two corners rounded, counted.
            std::map<std::pair<std::array<long long, 3>, std::array<long long, 3>>, int> edges;
            auto key = [](const Vec3& v) { return std::array<long long, 3>{std::llround(v.x * 1e9), std::llround(v.y * 1e9), std::llround(v.z * 1e9)}; };
            for (const IsoTriangle& t : sphere)
                for (int k = 0; k < 3; ++k) {
                    auto a = key(t.p[std::size_t(k)]), b = key(t.p[std::size_t((k + 1) % 3)]);
                    if (b < a) std::swap(a, b);
                    if (a != b) ++edges[{a, b}];
                }
            int open = 0;
            for (const auto& [e, n] : edges) open += n != 2 ? 1 : 0;
            QVERIFY2(open == 0, qPrintable(QStringLiteral("%1 of %2 edges not two triangles'").arg(open).arg(edges.size())));
        }
        {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 1, 1);
            const QString es = addPhysics(m, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
            addFeature(m, es, QStringLiteral("electrostatics/potential"), rule(R"({"exterior": true})"), QJsonObject{{QStringLiteral("V0"), QStringLiteral("1e3[V/m]*x")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Scope& sc = sv.s().scope();
            const std::vector<Arrow3> arrows = arrows3(sv.s(), {Expression::compile(QStringLiteral("es.Ex"), sc), Expression::compile(QStringLiteral("es.Ey"), sc),
                                                                Expression::compile(QStringLiteral("es.Ez"), sc)},
                                                       sv.s().topology().bounds, 4, 2, 2);
            QCOMPARE(int(arrows.size()), 16);
            for (const Arrow3& a : arrows)
                QVERIFY2(std::abs(a.v.x + 1e3) < 1e-6 && std::abs(a.v.y) < 1e-6 && std::abs(a.v.z) < 1e-6, qPrintable(QStringLiteral("%1, %2, %3").arg(a.v.x).arg(a.v.y).arg(a.v.z)));
            QCOMPARE(arrows.front().at.x, 0.25);
        }
    }

    // Streamlines: in a uniform field from a line of seeds, straight lines
    // along it to the box's wall (y and z as they started, within 1e-9 mm),
    // both ways from wall to wall, coloured by |E|; seeds spread over a
    // face, on it, each line through the box; a field round an axis, a
    // circle closed on itself - its radius within 0.5 % all the way round,
    // stopped well before its steps run out; a seed outside the model, none.
    void streamlinesTraced()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 1, 1);
        const QString es = addPhysics(m, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
        addFeature(m, es, QStringLiteral("electrostatics/potential"), rule(R"({"exterior": true})"), QJsonObject{{QStringLiteral("V0"), QStringLiteral("1e3[V/m]*x")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Scope& sc = sv.s().scope();
        const std::array<Expression, 3> E{Expression::compile(QStringLiteral("es.Ex"), sc), Expression::compile(QStringLiteral("es.Ey"), sc),
                                          Expression::compile(QStringLiteral("es.Ez"), sc)};
        const Expression none;
        // Forward, along E (-x): from x = 1.9 to the wall at 0.
        std::vector<Streamline3> lines = streamlines3(sv.s(), E, seedsOnLine(Vec3{1.9, 0.1, 0.5}, Vec3{1.9, 0.9, 0.5}, 4), 1, none);
        QCOMPARE(int(lines.size()), 4);
        for (const Streamline3& l : lines) {
            QCOMPARE(l.points.front().x, 1.9);
            QVERIFY2(l.points.back().x < 0.02, qPrintable(QString::number(l.points.back().x)));
            for (const Vec3& p : l.points)
                QVERIFY2(std::abs(p.y - l.points.front().y) < 1e-9 && std::abs(p.z - 0.5) < 1e-9, qPrintable(QStringLiteral("%1, %2").arg(p.y).arg(p.z)));
            for (double v : l.value) QVERIFY2(std::abs(v - 1e3) < 1e-6, qPrintable(QString::number(v)));
            QCOMPARE(l.points.size(), l.prism.size());
        }
        // Both ways: wall to wall, against E first.
        lines = streamlines3(sv.s(), E, seedsOnLine(Vec3{1, 0.2, 0.3}, Vec3{1, 0.2, 0.3}, 1), 0, none);
        QCOMPARE(int(lines.size()), 1);
        QVERIFY2(lines[0].points.front().x > 1.98 && lines[0].points.back().x < 0.02,
                 qPrintable(QStringLiteral("%1 to %2").arg(lines[0].points.front().x).arg(lines[0].points.back().x)));
        // Over the face at x = 2: on it, each line across.
        const Mesh3& mesh = sv.s().mesh();
        QVector<int> right;
        for (const Mesh3::Face& f : mesh.faces) {
            bool all = true;
            for (int i = 0; i < (f.quad ? 4 : 3); ++i) all = all && std::abs(mesh.nodes[std::size_t(f.nodes[std::size_t(i)])].x - 2) < 1e-12;
            if (all && !right.contains(f.face)) right << f.face;
        }
        QCOMPARE(right.size(), 1);
        const std::vector<Seed3> seeds = seedsOnFaces(mesh, right, 10);
        QCOMPARE(int(seeds.size()), 10);
        for (const Seed3& sd : seeds) QVERIFY(std::abs(sd.at.x - 2) < 1e-12 && sd.at.y >= 0 && sd.at.y <= 1 && sd.at.z >= 0 && sd.at.z <= 1);
        lines = streamlines3(sv.s(), E, seeds, 0, none);
        QCOMPARE(int(lines.size()), 10);
        for (const Streamline3& l : lines) QVERIFY(l.points.front().x > 1.99 && l.points.back().x < 0.02);
        // Round an axis along z through (1, 0.5): a circle of 0.3 mm.
        const Scope& point = sv.s().pointScope();
        const std::array<Expression, 3> round{Expression::compile(QStringLiteral("-(y - 0.5[mm])/1[m]"), point),
                                              Expression::compile(QStringLiteral("(x - 1[mm])/1[m]"), point), Expression::compile(QStringLiteral("0"), point)};
        lines = streamlines3(sv.s(), round, seedsOnLine(Vec3{1.3, 0.5, 0.5}, Vec3{1.3, 0.5, 0.5}, 1), 1, none);
        QCOMPARE(int(lines.size()), 1);
        const Streamline3& circle = lines[0];
        double worst = 0;
        for (const Vec3& p : circle.points) worst = std::max(worst, std::abs(std::hypot(p.x - 1, p.y - 0.5) - 0.3) / 0.3);
        qInfo("a circle: %zu points, its radius within %.2e", circle.points.size(), worst);
        QVERIFY(worst < 0.005);
        QVERIFY(circle.points.size() < 1000);
        QVERIFY(std::abs(circle.points.back().x - 1.3) < 1e-12 && std::abs(circle.points.back().y - 0.5) < 1e-12);
        // Both ways: closed against the field, once round - not twice.
        const std::size_t forward = circle.points.size();   // (circle is lines[0]: kept before lines is made again)
        lines = streamlines3(sv.s(), round, seedsOnLine(Vec3{1.3, 0.5, 0.5}, Vec3{1.3, 0.5, 0.5}, 1), 0, none);
        QCOMPARE(int(lines.size()), 1);
        QVERIFY2(lines[0].points.size() <= forward + 1, qPrintable(QStringLiteral("%1 against %2").arg(lines[0].points.size()).arg(forward)));
        // Outside: none.
        QVERIFY(streamlines3(sv.s(), E, seedsOnLine(Vec3{5, 5, 5}, Vec3{5, 5, 5}, 1), 0, none).empty());
        // A seed a hair outside its face: tried a hair to either side of
        // it, inside; without its face's normal, none.
        const double outside = 2 + 1e-5;
        QCOMPARE(int(streamlines3(sv.s(), E, {Seed3{Vec3{outside, 0.5, 0.5}, Vec3{1, 0, 0}}}, 0, none).size()), 1);
        QVERIFY(streamlines3(sv.s(), E, {Seed3{Vec3{outside, 0.5, 0.5}, Vec3{}}}, 0, none).empty());
        // Seeds by area: a face of two triangles, one nine times the
        // other's, holds nine times its seeds (90 and 10 of 100, within one).
        Mesh3 two;
        two.nodes = {Vec3{0, 0, 0}, Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{10, 0, 0}, Vec3{13, 0, 0}, Vec3{10, 3, 0}};
        Mesh3::Face small, big;
        small.nodes = {0, 1, 2, -1};
        big.nodes = {3, 4, 5, -1};
        small.face = big.face = 0;
        two.faces = {small, big};
        int inSmall = 0;
        for (const Seed3& sd : seedsOnFaces(two, {0}, 100)) inSmall += sd.at.x < 5 ? 1 : 0;
        QVERIFY2(std::abs(inSmall - 10) <= 1, qPrintable(QString::number(inSmall)));
    }

    // A field of order 1 that turns followed smoothly: V = x y on the
    // walls, E = -(y, x) 1e6 V/m² within each prism a constant, its lines
    // the hyperbolas x² - y² = c. Blended from the nodes, a line keeps to
    // its hyperbola within 0.025 mm² (0.017 measured); read in each prism as
    // it is, it turns at each face and wanders (0.041).
    void streamlinesFollowAnOrder1FieldSmoothly()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 2, 1);
        const QString es = addPhysics(m, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
        addFeature(m, es, QStringLiteral("electrostatics/potential"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("V0"), QStringLiteral("1e6[V/m^2]*x*y")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Scope& sc = sv.s().scope();
        const std::array<Expression, 3> E{Expression::compile(QStringLiteral("es.Ex"), sc), Expression::compile(QStringLiteral("es.Ey"), sc),
                                          Expression::compile(QStringLiteral("es.Ez"), sc)};
        double worst = 0;
        int points = 0;
        for (const Vec3& seed : {Vec3{1.6, 0.6, 0.5}, Vec3{0.7, 1.5, 0.5}, Vec3{1.2, 0.3, 0.5}}) {
            const std::vector<Streamline3> lines = streamlines3(sv.s(), E, seedsOnLine(seed, seed, 1), 0, Expression());
            QCOMPARE(int(lines.size()), 1);
            const double c = seed.x * seed.x - seed.y * seed.y;
            for (const Vec3& p : lines[0].points) {
                if (p.x < 0.25 || p.y < 0.25 || p.x > 1.75 || p.y > 1.75) continue;   // (the walls' cells aside)
                worst = std::max(worst, std::abs(p.x * p.x - p.y * p.y - c));
                ++points;
            }
        }
        qInfo("%d points off their hyperbolas by %.3g mm² at most", points, worst);
        QVERIFY(points > 50);
        QVERIFY(worst < 0.025);
    }

    // Slices on the mesh's own faces, of two blocks side by side (0 to 1 and
    // 1 to 2 by 1, 0.5 mm high) and a lid on the first (0.5 mm): each part
    // of the plane drawn once, from the part past it where there is one -
    // across z on the blocks' top the lid and the second block's, across x
    // along the border the second block's, on the model's sides the side
    // there; a plane given by its normal alike either way round.
    void slicesOnTheMeshsFaces()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("a"), 0, 0, 0, 1, 1, 0.5);
        addBox(m, QStringLiteral("b"), 1, 0, 0, 1, 1, 0.5);
        addBox(m, QStringLiteral("lid"), 0, 0, 0.5, 1, 1, 0.5);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Mesh3& mesh = sv.s().mesh();
        const Expression T = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
        // (Each part's domain, by a prism's centre in it.)
        const auto domainAt = [&mesh](double x, double y, double z) {
            for (int p = 0; p < int(mesh.prisms.size()); ++p) {
                Vec3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
                for (int n : mesh.prisms[std::size_t(p)]) {
                    const Vec3& v = mesh.nodes[std::size_t(n)];
                    lo = Vec3{std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
                    hi = Vec3{std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
                }
                if (x > lo.x && x < hi.x && y > lo.y && y < hi.y && z > lo.z && z < hi.z) return mesh.domain[std::size_t(p)];
            }
            return -1;
        };
        const int a = domainAt(0.37, 0.41, 0.13), b = domainAt(1.37, 0.41, 0.13), lid = domainAt(0.37, 0.41, 0.63);
        QVERIFY2(a >= 0 && b >= 0 && lid >= 0 && a != b && b != lid && a != lid, qPrintable(QStringLiteral("%1 %2 %3").arg(a).arg(b).arg(lid)));
        // (Its area, none drawn twice, each triangle's domain as \a want
        // says by its centre, and its values the field's: 1e4 K/m, in mm.)
        const auto check = [&](const std::vector<SliceTriangle>& cut, double area, const std::function<int(const Vec3&)>& want) {
            double sum = 0, worst = 0;
            std::vector<Vec3> centres;
            for (const SliceTriangle& t : cut) {
                sum += (t.p[1] - t.p[0]).cross(t.p[2] - t.p[0]).norm() / 2;
                const Vec3 c = (t.p[0] + t.p[1] + t.p[2]) / 3.0;
                for (const Vec3& o : centres)
                    if ((o - c).norm() < 1e-9) return QStringLiteral("a triangle at %1, %2, %3 twice").arg(c.x).arg(c.y).arg(c.z);
                centres.push_back(c);
                if (t.domain != want(c)) return QStringLiteral("at %1, %2, %3 domain %4, not %5").arg(c.x).arg(c.y).arg(c.z).arg(t.domain).arg(want(c));
                for (int k = 0; k < 3; ++k) {
                    const Vec3& p = t.p[std::size_t(k)];
                    worst = std::max(worst, std::abs(t.value[std::size_t(k)] - (300 + 10 * (p.x + 2 * p.y + 3 * p.z))));
                }
            }
            if (std::abs(sum - area) > 1e-9) return QStringLiteral("area %1, not %2").arg(sum, 0, 'g', 12).arg(area);
            if (worst > 1e-6) return QStringLiteral("a value %1 K off").arg(worst);
            return QString();
        };
        const auto byX = [&](const Vec3& c) { return c.z > 0.5 ? lid : c.x < 1 ? a : b; };
        QString why;
        // Across z on the blocks' top: the lid's over the first, the second
        // block's top beside it.
        // (By a normal, from the side it points to: down, the first
        // block's top.)
        const auto lidOver = [&](const Vec3& c) { return c.x < 1 ? lid : b; };
        QVERIFY2((why = check(slice(sv.s(), T, 2, 0.5), 2, lidOver)).isEmpty(), qPrintable(QStringLiteral("z 0.5: ") + why));
        QVERIFY2((why = check(slicePlane(sv.s(), T, Vec3{0, 0, 0.5}, Vec3{0, 0, 1}), 2, lidOver)).isEmpty(), qPrintable(QStringLiteral("normal +z: ") + why));
        QVERIFY2((why = check(slicePlane(sv.s(), T, Vec3{0, 0, 0.5}, Vec3{0, 0, -1}), 2, [&](const Vec3& c) { return c.x < 1 ? a : b; })).isEmpty(),
                 qPrintable(QStringLiteral("normal -z: ") + why));
        // Across x along the border: the second block's below, the lid's
        // side above; on the model's sides, its side.
        const auto onBorder = [&](const Vec3& c) { return c.z > 0.5 ? lid : b; };
        QVERIFY2((why = check(slice(sv.s(), T, 0, 1), 1, onBorder)).isEmpty(), qPrintable(QStringLiteral("x 1: ") + why));
        QVERIFY2((why = check(slice(sv.s(), T, 0, 0), 1, byX)).isEmpty(), qPrintable(QStringLiteral("x 0: ") + why));
        QVERIFY2((why = check(slice(sv.s(), T, 0, 2), 0.5, byX)).isEmpty(), qPrintable(QStringLiteral("x 2: ") + why));
        // Across y on the sides: both blocks' and the lid's.
        for (double y : {0.0, 1.0}) QVERIFY2((why = check(slice(sv.s(), T, 1, y), 1.5, byX)).isEmpty(), qPrintable(QStringLiteral("y %1: ").arg(y) + why));
        // By a normal, either way round: the same parts (along the border,
        // from the side the normal points to, else the other).
        for (double nx : {1.0, -1.0}) {
            const auto atBorder = [&](const Vec3& c) { return c.z > 0.5 ? lid : nx > 0 ? b : a; };
            QVERIFY2((why = check(slicePlane(sv.s(), T, Vec3{1, 0, 0}, Vec3{nx, 0, 0}), 1, atBorder)).isEmpty(), qPrintable(QStringLiteral("x 1, normal %1: ").arg(nx) + why));
            QVERIFY2((why = check(slicePlane(sv.s(), T, Vec3{0, 0, 0}, Vec3{nx, 0, 0}), 1, byX)).isEmpty(), qPrintable(QStringLiteral("x 0, normal %1: ").arg(nx) + why));
            QVERIFY2((why = check(slicePlane(sv.s(), T, Vec3{2, 0, 0}, Vec3{nx, 0, 0}), 0.5, byX)).isEmpty(), qPrintable(QStringLiteral("x 2, normal %1: ").arg(nx) + why));
        }
    }

    // Cuts asked at a wall's place as one reads it, the wall a rounding off
    // it - a block from -2.3 by 4.1 ends at 1.7999999999999998, one from
    // 0.1 by 0.2 at 0.30000000000000004 -: the wall drawn whole, once, on
    // either side of the number, by slice() and by a normal either way; past
    // the rounding, none. A slanted plane too: through two of the block's
    // edges, and along the walls of the block turned. And far from the
    // origin, where the rounding is a hundred thousand times larger.
    void aCutAtAWallToRounding()
    {
        // The block of 4.1 by 0.2 by 0.2 mm from \a from, turned by
        // \a degrees, its T linear from there.
        const auto block = [](const Vec3& from, double degrees) {
            Model m = model3d(1);
            addBox(m, QStringLiteral("block"), from.x, from.y, from.z, 4.1, 0.2, 0.2);
            for (Node& n : m.geometry().children)
                if (n.label == QLatin1String("block")) n.props.insert(QStringLiteral("rotation"), QStringLiteral("%1[deg]").arg(degrees));
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*((x - (%1)*1[mm]) + 2*(y - (%2)*1[mm]) + 3*(z - (%3)*1[mm]))")
                                                              .arg(from.x, 0, 'g', 17)
                                                              .arg(from.y, 0, 'g', 17)
                                                              .arg(from.z, 0, 'g', 17)}});
            return solve(m);
        };
        // What is wrong with \a cut, of \a area: nothing, or said.
        const auto said = [](const std::vector<SliceTriangle>& cut, double area, const Vec3& from) {
            double sum = 0, worst = 0;
            for (std::size_t i = 0; i < cut.size(); ++i) {
                const SliceTriangle& t = cut[i];
                sum += (t.p[1] - t.p[0]).cross(t.p[2] - t.p[0]).norm() / 2;
                for (std::size_t j = 0; j < i; ++j)
                    if (((cut[j].p[0] + cut[j].p[1] + cut[j].p[2]) - (t.p[0] + t.p[1] + t.p[2])).norm() < 1e-9) return QStringLiteral("a triangle twice");
                for (int k = 0; k < 3; ++k) {
                    const Vec3 d = t.p[std::size_t(k)] - from;
                    worst = std::max(worst, std::abs(t.value[std::size_t(k)] - (300 + 10 * (d.x + 2 * d.y + 3 * d.z))));
                }
            }
            if (std::abs(sum - area) > 1e-9) return QStringLiteral("area %1, not %2").arg(sum, 0, 'g', 12).arg(area);
            return worst > 1e-6 ? QStringLiteral("a value %1 K off").arg(worst) : QString();
        };
        const auto along = [](int axis, double c) { return Vec3{axis == 0 ? c : 0, axis == 1 ? c : 0, axis == 2 ? c : 0}; };
        const double areas[3] = {0.04, 0.82, 0.82};
        // (The mesh's ends along \a n.)
        const auto endsAlong = [](const Solved& sv, const Vec3& n) {
            std::array<double, 2> ends{1e300, -1e300};
            for (const Vec3& x : sv.s().mesh().nodes) ends = {std::min(ends[0], x.dot(n)), std::max(ends[1], x.dot(n))};
            return ends;
        };
        QString why;
        {
            const Vec3 from{-2.3, 0.1, 0.1};
            const Solved sv = block(from, 0);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Expression T = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
            // (The wall a rounding inside 1.8, or this tests nothing.)
            const double right = endsAlong(sv, Vec3{1, 0, 0})[1];
            QVERIFY2(right < 1.8 && 1.8 - right < 1e-15, qPrintable(QString::number(right, 'g', 17)));
            for (int axis = 0; axis < 3; ++axis)
                for (int end = 0; end < 2; ++end)
                    for (double off : {0.0, 5e-16, -5e-16, 1e-9, -1e-9}) {
                        const double at = endsAlong(sv, along(axis, 1))[std::size_t(end)] + off;
                        // (Past the rounding and outside the block: nothing.)
                        const double area = std::abs(off) > 1e-12 && (off > 0) == (end == 1) ? 0 : areas[axis];
                        const QString what = QStringLiteral("axis %1 at %2: ").arg(axis).arg(at, 0, 'g', 17);
                        QVERIFY2((why = said(slice(sv.s(), T, axis, at), area, from)).isEmpty(), qPrintable(what + why));
                        for (double way : {1.0, -1.0})
                            QVERIFY2((why = said(slicePlane(sv.s(), T, along(axis, at), along(axis, way)), area, from)).isEmpty(),
                                     qPrintable(what + QStringLiteral("normal %1: ").arg(way) + why));
                    }
            // As typed.
            QVERIFY2((why = said(slice(sv.s(), T, 0, 1.8), 0.04, from)).isEmpty(), qPrintable(QStringLiteral("x 1.8: ") + why));
            QVERIFY2((why = said(slicePlane(sv.s(), T, Vec3{1.8, 0, 0}, Vec3{1, 0, 0}), 0.04, from)).isEmpty(),
                     qPrintable(QStringLiteral("normal +x at 1.8: ") + why));
            // Through two opposite edges along x: 4.1 by the diagonal.
            for (double way : {1.0, -1.0})
                QVERIFY2((why = said(slicePlane(sv.s(), T, Vec3{0, 0.3, 0.3}, Vec3{0, way, -way}), 4.1 * 0.2 * std::sqrt(2.0), from)).isEmpty(),
                         qPrintable(QStringLiteral("slanted: ") + why));
        }
        {
            // Turned by 30 degrees: along its four upright walls, whose
            // corners' distances round each its own way.
            const Vec3 from{-2.3, 0.1, 0.1};
            const Solved sv = block(from, 30);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Expression T = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
            const double c = std::cos(M_PI / 6), s = std::sin(M_PI / 6);
            const Vec3 normals[2] = {Vec3{c, s, 0}, Vec3{-s, c, 0}};
            for (int wall = 0; wall < 2; ++wall)
                for (double at : endsAlong(sv, normals[wall]))
                    for (double way : {1.0, -1.0})
                        QVERIFY2((why = said(slicePlane(sv.s(), T, normals[wall] * at, normals[wall] * way), areas[wall], from)).isEmpty(),
                                 qPrintable(QStringLiteral("turned, wall %1 at %2, normal %3: ").arg(wall).arg(at, 0, 'g', 17).arg(way) + why));
        }
        {
            // At -100000: one double outside each of its walls, some 1.5e-11.
            const Vec3 from{-100002.3, -99999.9, -99999.9};
            const Solved sv = block(from, 0);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Expression T = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
            for (int axis = 0; axis < 3; ++axis)
                for (int end = 0; end < 2; ++end) {
                    const double at = std::nextafter(endsAlong(sv, along(axis, 1))[std::size_t(end)], end == 1 ? 1e300 : -1e300);
                    const QString what = QStringLiteral("far, axis %1 at %2: ").arg(axis).arg(at, 0, 'g', 17);
                    QVERIFY2((why = said(slice(sv.s(), T, axis, at), areas[axis], from)).isEmpty(), qPrintable(what + why));
                    QVERIFY2((why = said(slicePlane(sv.s(), T, along(axis, at), along(axis, 1)), areas[axis], from)).isEmpty(),
                             qPrintable(what + QStringLiteral("by a normal: ") + why));
                }
        }
    }

    // A point at a block's top or floor as one reads it, far up, where the
    // rounding is past 1e-12: a block from 20000.1 by 0.1 ends at
    // 20000.199999999997, a taller one beside it so that the layers above
    // and below it are there, without it. Read there as inside it, and a few
    // roundings past either end; a micrometre past, nothing. So too at the
    // ends of stacks from -20000 to 0 and from 0 to 20000.
    void aPointAtATopFarUp()
    {
        const auto solved = [](Model& m, double z0) {
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*(z - (%1)*1[mm])").arg(z0, 0, 'g', 17)}});
            return solve(m);
        };
        {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("low"), 0, 0, 20000.1, 1, 1, 0.1);
            addBox(m, QStringLiteral("tall"), 1, 0, 20000, 1, 1, 0.3);
            const Solved sv = solved(m, 20000);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Expression T = Expression::compile(QStringLiteral("ht.T"), sv.s().pointScope());
            // (The top a rounding below 20000.2, more than 1e-12, or this
            // tests nothing.)
            double top = -1e300;
            for (const Vec3& x : sv.s().mesh().nodes)
                if (x.x < 0.5) top = std::max(top, x.z);
            QVERIFY2(20000.2 - top > 1e-12 && 20000.2 - top < 1e-11, qPrintable(QString::number(top, 'g', 17)));
            PointEvaluator3 ev(sv.s());
            for (double z : {20000.1, 20000.15, 20000.2, 20000.1 - 1.5e-11, 20000.2 + 1.5e-11}) {
                QVERIFY2(ev.at(Vec3{0.4e-3, 0.4e-3, z * 1e-3}), qPrintable(QStringLiteral("none at z %1").arg(z, 0, 'g', 17)));
                const double v = ev.eval(T);
                QVERIFY2(std::abs(v - (300 + 10 * (z - 20000))) < 1e-6, qPrintable(QStringLiteral("%1 K at z %2").arg(v, 0, 'g', 12).arg(z, 0, 'g', 17)));
            }
            for (double z : {20000.1 - 1e-3, 20000.2 + 1e-3}) QVERIFY2(!ev.at(Vec3{0.4e-3, 0.4e-3, z * 1e-3}), qPrintable(QStringLiteral("one at z %1").arg(z, 0, 'g', 17)));
            // (The taller one's own ends, the stack's.)
            for (double z : {20000.0, 20000.3, 20000 - 1.5e-11, 20000.3 + 1.5e-11})
                QVERIFY2(ev.at(Vec3{1.4e-3, 0.4e-3, z * 1e-3}), qPrintable(QStringLiteral("none at z %1 in the taller").arg(z, 0, 'g', 17)));
        }
        // (Stacks with one end at 0: the rounding that of the other.)
        for (double floor : {-20000.0, 0.0}) {
            Model m = model3d(5000);
            addBox(m, QStringLiteral("deep"), 0, 0, floor, 5000, 5000, 20000);
            const Solved sv = solved(m, floor);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            PointEvaluator3 ev(sv.s());
            for (double z : {floor, floor - 1.5e-11, floor + 20000, floor + 20000 + 1.5e-11})
                QVERIFY2(ev.at(Vec3{2, 2, z * 1e-3}), qPrintable(QStringLiteral("none at z %1, the floor at %2").arg(z, 0, 'g', 17).arg(floor)));
            for (double z : {floor - 1e-3, floor + 20000 + 1e-3})
                QVERIFY2(!ev.at(Vec3{2, 2, z * 1e-3}), qPrintable(QStringLiteral("one at z %1, the floor at %2").arg(z, 0, 'g', 17).arg(floor)));
        }
    }

    // Plots drawn deformed: a displacement linear in x, y and z, read at the
    // nodes, moves each node by itself times the scale (in the geometry's
    // unit), and a slice's, an isosurface's and an arrow's points - inside
    // their prisms - exactly as the formula does (the linear prism holds a
    // linear field). Automatic, the largest moves a tenth of the model's
    // largest side; none read refused, said.
    void deformedPlots()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Scope& sc = sv.s().pointScope();
        const std::array<Expression, 3> u{Expression::compile(QStringLiteral("0.1*x + 0.05*y"), sc), Expression::compile(QStringLiteral("0.2*z"), sc),
                                          Expression::compile(QStringLiteral("-0.1*x + 0.3*y - 0.1*z"), sc)};
        // (x, y, z in mm, the displacement in mm by the scale 2.)
        auto expected = [](const Vec3& p) {
            return Vec3{p.x + 2 * (0.1 * p.x + 0.05 * p.y), p.y + 2 * (0.2 * p.z), p.z + 2 * (-0.1 * p.x + 0.3 * p.y - 0.1 * p.z)};
        };
        auto off = [](const Vec3& a, const Vec3& b) { return std::max({std::abs(a.x - b.x), std::abs(a.y - b.y), std::abs(a.z - b.z)}); };
        const Deformation3 d = deformation3(sv.s(), u, 2);
        QVERIFY2(d.error.isEmpty() && d.used == 2, qPrintable(d.error));
        const Mesh3& mesh = sv.s().mesh();
        double worst = 0;
        for (int n = 0; n < int(mesh.nodes.size()); ++n) worst = std::max(worst, off(d.node(mesh, n), expected(mesh.nodes[std::size_t(n)])));
        QVERIFY2(worst < 1e-12, qPrintable(QStringLiteral("a node %1 mm off").arg(worst)));
        const Expression T = Expression::compile(QStringLiteral("ht.T"), sc);
        int corners = 0;
        for (const std::vector<SliceTriangle>& cut :
             {slice(sv.s(), T, 0, 0.6), slice(sv.s(), T, 1, 0.3), slice(sv.s(), T, 2, 0.45), slicePlane(sv.s(), T, Vec3{1, 0.5, 0.5}, Vec3{1, 2, 3})}) {
            QVERIFY(!cut.empty());
            for (const SliceTriangle& st : cut)
                for (int k = 0; k < 3; ++k, ++corners)
                    worst = std::max(worst, off(d.at(mesh, st.prism, st.ref[std::size_t(k)], st.p[std::size_t(k)]), expected(st.p[std::size_t(k)])));
        }
        for (const IsoTriangle& it : isosurfaces(sv.s(), nodalValues(sv.s(), T), {320, 340}))
            for (int k = 0; k < 3; ++k, ++corners)
                worst = std::max(worst, off(d.at(mesh, it.prism, it.ref[std::size_t(k)], it.p[std::size_t(k)]), expected(it.p[std::size_t(k)])));
        const Scope& global = sv.s().scope();
        for (const Arrow3& a : arrows3(sv.s(), {Expression::compile(QStringLiteral("ht.qx"), global), Expression::compile(QStringLiteral("ht.qy"), global),
                                                Expression::compile(QStringLiteral("ht.qz"), global)},
                                       sv.s().topology().bounds, 4, 3, 3)) {
            worst = std::max(worst, off(d.at(mesh, a.prism, a.ref, a.at), expected(a.at)));
            ++corners;
        }
        QVERIFY2(corners > 1000 && worst < 1e-12, qPrintable(QStringLiteral("%1 points, one %2 mm off").arg(corners).arg(worst)));
        // Automatic: the largest a tenth of 2 mm.
        const Deformation3 a = deformation3(sv.s(), u, std::nullopt);
        QVERIFY2(a.largest > 0 && std::abs(a.used * a.largest - 0.2e-3) < 1e-15, qPrintable(QStringLiteral("%1 by %2").arg(a.largest).arg(a.used)));
        // None moving: nothing moved; one that does not read, said.
        const Deformation3 still = deformation3(sv.s(), {Expression::compile(QStringLiteral("0"), sc), Expression::compile(QStringLiteral("0"), sc),
                                                         Expression::compile(QStringLiteral("0"), sc)}, std::nullopt);
        QVERIFY(still.used == 0 && off(still.node(mesh, 5), mesh.nodes[5]) == 0);
        // A scale of 0 asked: at rest; less than 0, the other way.
        const Deformation3 rest = deformation3(sv.s(), u, 0.0), back = deformation3(sv.s(), u, -2.0);
        QVERIFY(rest.used == 0 && off(rest.node(mesh, 5), mesh.nodes[5]) == 0);
        const Vec3 x5 = mesh.nodes[5], e5 = expected(x5);
        QVERIFY(off(back.node(mesh, 5), Vec3{2 * x5.x - e5.x, 2 * x5.y - e5.y, 2 * x5.z - e5.z}) < 1e-12);
        const Deformation3 bad = deformation3(sv.s(), {Expression::compile(QStringLiteral("solid.u"), sc), u[1], u[2]}, std::nullopt);
        QVERIFY(!bad.error.isEmpty() && bad.used == 0);
    }

    // A 3D model's exports, read back. A VTU of a linear field (order 1): its
    // points the mesh's nodes, ht.T at each the field's there, each cell a
    // wedge whose floor's normal points away from its top (VTK's), its
    // domain from 1. Of an order 2 field quadratic wedges: each edge's middle
    // where its corners' middle is, the quadratic field's value there. A
    // series in time a PVD of its output times, a VTU each. Field on a Grid in
    // 3D: a CSV of every grid point, the linear field at each and nan beyond
    // the model; a NumPy grid of shape (1, nz, ny, nx), its points' x, y, z
    // beside it; columns with a blank line after each row of x.
    void exports()
    {
        // A VTU's arrays by name (its points' "", none named), as numbers.
        auto arrays = [](const QByteArray& xml) {
            QHash<QString, std::vector<double>> out;
            QXmlStreamReader r(xml);
            while (!r.atEnd()) {
                r.readNext();
                if (!r.isStartElement() || r.name() != QLatin1String("DataArray")) continue;
                const QString name = r.attributes().value(QStringLiteral("Name")).toString();
                const QString text = r.readElementText();
                std::vector<double>& v = out[name];
                for (const QString& t : text.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts))
                    v.push_back(t == QLatin1String("nan") ? std::nan("") : t.toDouble());
            }
            return out;
        };
        auto node = [](Model& m, const QString& type, const QJsonObject& props) {
            Node n = m.make(type);
            for (auto it = props.begin(); it != props.end(); ++it) n.props.insert(it.key(), it.value());
            return n;
        };
        auto T = [](double x, double y, double z) { return 300 + 10 * (x + 2 * y + 3 * z); };   // mm
        {
            Model m = model3d(0.4);
            addBox(m, QStringLiteral("left"), 0, 0, 0, 1, 1, 1);
            addBox(m, QStringLiteral("right"), 1, 0, 0, 1, 1, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("2[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*(x + 2*y + 3*z)")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solutions3 set{sv.r.solution};
            const Export3 vtu = export3(set, node(m, QStringLiteral("vtu"), {{QStringLiteral("expressions"), QStringLiteral("ht.T")}}), QStringLiteral("box"));
            QVERIFY2(vtu.main.error.isEmpty() && vtu.main.suffix == QLatin1String("vtu") && vtu.parts.empty(), qPrintable(vtu.main.error));
            const auto a = arrays(vtu.main.data);
            const std::vector<double>& points = a.value(QString()), &t = a.value(QStringLiteral("ht.T"));
            const std::vector<double>& cells = a.value(QStringLiteral("connectivity")), &types = a.value(QStringLiteral("types"));
            const Mesh3& mesh = sv.s().mesh();
            QCOMPARE(points.size(), 3 * mesh.nodes.size());
            QCOMPARE(t.size(), mesh.nodes.size());
            QCOMPARE(cells.size(), 6 * mesh.prisms.size());
            QVERIFY(std::all_of(types.begin(), types.end(), [](double v) { return v == 13; }));
            QCOMPARE(a.value(QStringLiteral("dom")).size(), mesh.prisms.size());
            double worst = 0;
            for (std::size_t i = 0; i < t.size(); ++i) worst = std::max(worst, std::abs(t[i] - T(points[3 * i], points[3 * i + 1], points[3 * i + 2])));
            QVERIFY2(worst < 1e-8, qPrintable(QStringLiteral("%1 K off").arg(worst)));
            int inward = 0;
            for (std::size_t c = 0; c < mesh.prisms.size(); ++c) {
                auto at = [&](int k) {
                    const std::size_t p = std::size_t(cells[6 * c + std::size_t(k)]);
                    return Vec3{points[3 * p], points[3 * p + 1], points[3 * p + 2]};
                };
                const Vec3 p0 = at(0), p1 = at(1), p2 = at(2), p3 = at(3), p4 = at(4), p5 = at(5);
                const Vec3 u{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z}, v{p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
                const Vec3 n{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
                const Vec3 up{(p3.x + p4.x + p5.x - p0.x - p1.x - p2.x) / 3, (p3.y + p4.y + p5.y - p0.y - p1.y - p2.y) / 3, (p3.z + p4.z + p5.z - p0.z - p1.z - p2.z) / 3};
                inward += n.x * up.x + n.y * up.y + n.z * up.z < 0 ? 0 : 1;
            }
            QVERIFY2(inward == 0, qPrintable(QStringLiteral("%1 wedges with their floor's normal toward their top").arg(inward)));
            // Field on a Grid: a CSV over and beyond the model.
            const QJsonObject grid{{QStringLiteral("expressions"), QStringLiteral("ht.T")},
                                   {QStringLiteral("from"), QJsonArray{QStringLiteral("-0.5"), QStringLiteral("-0.5")}},
                                   {QStringLiteral("to"), QJsonArray{QStringLiteral("2.5"), QStringLiteral("1.5")}},
                                   {QStringLiteral("zrange"), QJsonArray{QStringLiteral("0.25"), QStringLiteral("750[um]")}},
                                   {QStringLiteral("nx"), 7}, {QStringLiteral("ny"), 5}, {QStringLiteral("nz"), 3}};
            QJsonObject csvProps = grid;
            csvProps.insert(QStringLiteral("format"), QStringLiteral("csv"));
            const Export3 csv = export3(set, node(m, QStringLiteral("fieldexport"), csvProps), QStringLiteral("box"));
            QVERIFY2(csv.main.error.isEmpty() && csv.main.suffix == QLatin1String("csv"), qPrintable(csv.main.error));
            const QStringList lines = csv.main.text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            QCOMPARE(lines.size(), 1 + 7 * 5 * 3);
            QCOMPARE(lines.front(), QStringLiteral("x (mm),y (mm),z (mm),ht.T (K)"));
            int inside = 0, beyond = 0;
            std::set<double> zs;
            for (int i = 1; i < lines.size(); ++i) {
                const QStringList c = lines[i].split(QLatin1Char(','));
                const double x = c[0].toDouble(), y = c[1].toDouble(), z = c[2].toDouble();
                zs.insert(z);
                const bool in = x >= 0 && x <= 2 && y >= 0 && y <= 1;
                if (in) {
                    ++inside;
                    QVERIFY2(std::abs(c[3].toDouble() - T(x, y, z)) < 1e-8, qPrintable(lines[i]));
                } else {
                    ++beyond;
                    QCOMPARE(c[3], QStringLiteral("nan"));
                }
            }
            QVERIFY(inside > 0 && beyond > 0);
            // (Its z from 0.25 to 750 µm, as given: the model's own is 0 to 1.)
            QVERIFY2(zs == (std::set<double>{0.25, 0.5, 0.75}), qPrintable(lines[1]));
            QJsonObject npyProps = grid;
            npyProps.insert(QStringLiteral("format"), QStringLiteral("npy"));
            const Export3 np = export3(set, node(m, QStringLiteral("fieldexport"), npyProps), QStringLiteral("box"));
            QVERIFY2(np.main.error.isEmpty() && np.main.suffix == QLatin1String("npy"), qPrintable(np.main.error));
            QVERIFY2(np.main.data.contains("'shape': (1, 3, 5, 7)") && np.main.coordinates.contains("'shape': (3, 3, 5, 7)"), np.main.data.left(120).constData());
            QCOMPARE(np.main.data.size() - np.main.data.indexOf('\n') - 1, qsizetype(8 * 105));
            QJsonObject datProps = grid;
            datProps.insert(QStringLiteral("format"), QStringLiteral("dat"));
            const Export3 dat = export3(set, node(m, QStringLiteral("fieldexport"), datProps), QStringLiteral("box"));
            QVERIFY2(dat.main.error.isEmpty() && dat.main.text.count(QStringLiteral("\n\n\n")) == 3 && dat.main.text.startsWith(QStringLiteral("# x (mm) y (mm) z (mm)")),
                     qPrintable(dat.main.text.left(200)));
        }
        {
            // Order 2: quadratic wedges.
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("box"), 0, 0, 0, 1, 1, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("2[W/(m*K)]"));
            addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e7[K/m^2]*x^2 + 2e6[K/m^2]*y*z")}});
            addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("-4e7[W/m^3]")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Export3 vtu = export3(Solutions3{sv.r.solution}, node(m, QStringLiteral("vtu"), {{QStringLiteral("expressions"), QStringLiteral("T = ht.T")}}), QStringLiteral("q"));
            QVERIFY2(vtu.main.error.isEmpty(), qPrintable(vtu.main.error));
            const auto a = arrays(vtu.main.data);
            const std::vector<double>& points = a.value(QString()), &t = a.value(QStringLiteral("T")), &cells = a.value(QStringLiteral("connectivity"));
            QCOMPARE(cells.size(), 15 * sv.s().mesh().prisms.size());
            QVERIFY(a.value(QStringLiteral("types")).front() == 26);
            double worst = 0, off = 0;
            static const int edge[9][2] = {{0, 1}, {1, 2}, {2, 0}, {3, 4}, {4, 5}, {5, 3}, {0, 3}, {1, 4}, {2, 5}};
            for (std::size_t c = 0; c < sv.s().mesh().prisms.size(); ++c)
                for (int k = 0; k < 9; ++k) {
                    const std::size_t m0 = std::size_t(cells[15 * c + std::size_t(6 + k)]), a0 = std::size_t(cells[15 * c + std::size_t(edge[k][0])]),
                                      b0 = std::size_t(cells[15 * c + std::size_t(edge[k][1])]);
                    for (int d = 0; d < 3; ++d) off = std::max(off, std::abs(points[3 * m0 + std::size_t(d)] - 0.5 * (points[3 * a0 + std::size_t(d)] + points[3 * b0 + std::size_t(d)])));
                    const double x = points[3 * m0], y = points[3 * m0 + 1], z = points[3 * m0 + 2];
                    worst = std::max(worst, std::abs(t[m0] - (300 + 10 * x * x + 2 * y * z)));
                }
            QVERIFY2(off < 1e-12 && worst < 1e-7, qPrintable(QStringLiteral("middles %1 mm off, %2 K off").arg(off).arg(worst)));
        }
        {
            // A series in time: a PVD of its three output times.
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("block"), 0, 0, 0, 2, 1, 1);
            addMaterial(m, QStringLiteral("A"),
                        QJsonObject{{QStringLiteral("k"), QStringLiteral("2[W/(m*K)]")}, {QStringLiteral("rho"), QStringLiteral("1000[kg/m^3]")}, {QStringLiteral("Cp"), QStringLiteral("1000[J/(kg*K)]")}},
                        rule(R"({"all": true})"));
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1);
            addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"),
                       QJsonObject{{QStringLiteral("kind"), QStringLiteral("power")}, {QStringLiteral("P0"), QStringLiteral("2[mW]")}});
            inTime(m, QJsonObject{{QStringLiteral("times"), QStringLiteral("range(0, 0.5[s], 1[s])")}, {QStringLiteral("solver"), QStringLiteral("direct")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Export3 pvd = export3(Solutions3{sv.r.solution},
                                        node(m, QStringLiteral("vtu"), {{QStringLiteral("expressions"), QStringLiteral("ht.T")}, {QStringLiteral("solutions"), QStringLiteral("all")}}),
                                        QStringLiteral("block_vtu1"));
            QVERIFY2(pvd.main.error.isEmpty() && pvd.main.suffix == QLatin1String("pvd") && pvd.parts.size() == 3, qPrintable(pvd.main.error));
            QVERIFY2(pvd.main.data.contains("timestep=\"0.5\"") && pvd.main.data.contains("file=\"block_vtu1_0002.vtu\""), pvd.main.data.constData());
            QCOMPARE(pvd.parts[2].first, QStringLiteral("_0002.vtu"));
            const std::vector<double> last = arrays(pvd.parts[2].second).value(QStringLiteral("ht.T"));
            QVERIFY(!last.empty() && std::abs(last.front() - (293.15 + 1.0)) < 1e-6);
        }
    }

    // A function of three arguments by its table - f(x, y, z) = x + 2y + 3z on
    // a 2 x 3 x 2 grid - trilinear, so exact for it: at a point inside, and
    // constant beyond the grid; a heat source of it, ht.P its integral; a
    // table that is not a whole grid refused, said.
    void interpolationOfThree()
    {
        auto withTable = [](bool whole) {
            Model m = model3d(0.5);
            Node f = m.make(QStringLiteral("interpolation"));
            f.props.insert(QStringLiteral("name"), QStringLiteral("f3"));
            f.props.insert(QStringLiteral("dimension"), QStringLiteral("3"));
            f.props.insert(QStringLiteral("argunit"), QStringLiteral("mm, mm, mm"));
            f.props.insert(QStringLiteral("unit"), QStringLiteral("W/m^3"));
            QJsonArray rows;
            for (double x : {0.0, 2.0})
                for (double y : {0.0, 0.5, 1.0})
                    for (double z : {0.0, 1.0}) {
                        if (!whole && x == 2.0 && y == 1.0 && z == 1.0) continue;
                        rows.append(QJsonArray{x, y, z, x + 2 * y + 3 * z});
                    }
            f.props.insert(QStringLiteral("grid3"), rows);
            m.add(m.root.child(QStringLiteral("definitions"))->tag, f);
            return m;
        };
        Model m = withTable(true);
        bool added = false;
        for (const Node& d : m.root.child(QStringLiteral("definitions"))->children) added = added || d.type == QLatin1String("interpolation");
        QVERIFY(added);
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        QVERIFY2(ps->errors.isEmpty(), qPrintable(ps->errors.values().join(QStringLiteral("; "))));
        const Expression inside = Expression::compile(QStringLiteral("f3(0.5[mm], 0.8[mm], 0.25[mm])"), ps->scope);
        QVERIFY2(inside.isValid() && inside.isConstant(), qPrintable(inside.error()));
        QVERIFY2(std::abs(inside.constant() - (0.5 + 1.6 + 0.75)) < 1e-12, qPrintable(QString::number(inside.constant(), 'g', 17)));
        const Expression beyond = Expression::compile(QStringLiteral("f3(10[mm], 0.8[mm], -3[mm])"), ps->scope);
        QVERIFY(beyond.isConstant() && std::abs(beyond.constant() - (2 + 1.6 + 0)) < 1e-12);
        QVERIFY(!Expression::compile(QStringLiteral("f3(1[mm], 2[mm])"), ps->scope).isValid());
        // A heat source of it, read at each point: ht.P its integral, V (x̄ + 2ȳ + 3z̄).
        addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"));
        addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"), QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9*f3(x, y, z)")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double want = 1e9 * 2e-9 * (1 + 2 * 0.5 + 3 * 0.5);
        QVERIFY2(std::abs(global(sv.s(), QStringLiteral("ht.P")) - want) < 1e-9 * want, qPrintable(sv.s().globalText(QStringLiteral("ht.P"))));
        // Not a whole grid: refused.
        const std::shared_ptr<ParameterScope> broken = evaluateParameters(withTable(false));
        QVERIFY2(broken->errors.value(QStringLiteral("f3")).contains(QStringLiteral("not a grid of every x with every y and every z")),
                 qPrintable(broken->errors.values().join(QStringLiteral("; "))));
    }

    /// A user's tensor in 3D, in the model's axes: diagonal - a cube held
    /// 10 K apart across each axis in turn, its flux that axis' k times the
    /// gradient, exactly on order 1 -, and symmetric: T = 300 K + 1e4 K/m x
    /// held on every face, the flux -K ∇T at each point, its xy, xz terms the
    /// cross flows.
    void usersTensor()
    {
        const char* sides[3][2] = {{"left", "right"}, {"front", "back"}, {"bottom", "top"}};
        const char* fluxes[3] = {"ht.qx", "ht.qy", "ht.qz"};
        const double k[3] = {2, 5, 7};
        for (int a = 0; a < 3; ++a) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
            const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
            for (Node& c : m.find(ht)->children)
                if (c.type == QLatin1String("heat/solid")) {
                    c.props.insert(QStringLiteral("anisotropy"), QStringLiteral("diagonal"));
                    c.props.insert(QStringLiteral("kxx"), QStringLiteral("2[W/(m*K)]"));
                    c.props.insert(QStringLiteral("kyy"), QStringLiteral("5[W/(m*K)]"));
                    c.props.insert(QStringLiteral("kzz"), QStringLiteral("7[W/(m*K)]"));
                    // (A symmetric tensor's left over: not read by a diagonal one.)
                    c.props.insert(QStringLiteral("kxy"), QStringLiteral("1[W/(m*K)]"));
                    c.props.insert(QStringLiteral("kxz"), QStringLiteral("1[W/(m*K)]"));
                    c.props.insert(QStringLiteral("kyz"), QStringLiteral("1[W/(m*K)]"));
                }
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QString::fromLatin1(sides[a][0])),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
            addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QString::fromLatin1(sides[a][1])),
                       QJsonObject{{QStringLiteral("T0"), QStringLiteral("310[K]")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            for (int b = 0; b < 3; ++b) {
                const double q = integral(sv.s(), QString::fromLatin1(fluxes[b])) / 1e-9, want = b == a ? -k[a] * 10 / 1e-3 : 0;
                QVERIFY2(std::abs(q - want) < 1e-6 * k[a] * 1e4, qPrintable(QStringLiteral("across %1: %2 = %3, not %4").arg(a).arg(fluxes[b]).arg(q).arg(want)));
            }
        }
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        const QJsonObject tensor{{QStringLiteral("anisotropy"), QStringLiteral("symmetric")}, {QStringLiteral("kxx"), QStringLiteral("3[W/(m*K)]")},
                                 {QStringLiteral("kyy"), QStringLiteral("4[W/(m*K)]")},       {QStringLiteral("kzz"), QStringLiteral("5[W/(m*K)]")},
                                 {QStringLiteral("kxy"), QStringLiteral("1[W/(m*K)]")},       {QStringLiteral("kxz"), QStringLiteral("0.5[W/(m*K)]")},
                                 {QStringLiteral("kyz"), QStringLiteral("0.25[W/(m*K)]")}};
        for (Node& c : m.find(ht)->children)
            if (c.type == QLatin1String("heat/solid"))
                for (auto it = tensor.begin(); it != tensor.end(); ++it) c.props.insert(it.key(), it.value());
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K] + 1e4[K/m]*x")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double want[3] = {-3e4, -1e4, -5e3};
        for (int b = 0; b < 3; ++b) {
            const double q = valueAt(sv.s(), QString::fromLatin1(fluxes[b]), 0.4, 0.6, 0.3);
            QVERIFY2(std::abs(q - want[b]) < 1e-6 * 3e4, qPrintable(QStringLiteral("%1 = %2, not %3").arg(fluxes[b]).arg(q).arg(want[b])));
        }
    }

    /// Newton's method in 3D: k(T) = 1 W/(m K) (1 + 0.01 (T - 300 K)) along a
    /// bar held at 300 and 400 K - Kirchhoff's θ = (T - 300) + 0.005 (T -
    /// 300)² linear along it, T at its middle 358.11388 K, its flux -1.5e5
    /// W/m² throughout -: in a few steps, where Picard's iterations take
    /// more to the same field; its matrix not symmetric, by BiCGStab with
    /// multigrid and by an LU alike.
    void newtonsMethod()
    {
        // (Multigrid's solve of a matrix not symmetric: 1D convection and
        // diffusion, read by its rows - by its columns it is its transpose.)
        {
            const int n = 5000;
            std::vector<Eigen::Triplet<double>> ts;
            for (int i = 0; i < n; ++i) {
                ts.emplace_back(i, i, 2.0);
                if (i > 0) ts.emplace_back(i, i - 1, -1.4);
                if (i + 1 < n) ts.emplace_back(i, i + 1, -0.6);
            }
            Eigen::SparseMatrix<double> a(n, n);
            a.setFromTriplets(ts.begin(), ts.end());
            Eigen::VectorXd b(n), x = Eigen::VectorXd::Zero(n);
            for (int i = 0; i < n; ++i) b(i) = std::sin(0.01 * i) + 1;
            AmgSolver amg;
            amg.setNonsymmetric(true);
            QString why;
            QVERIFY2(amg.compute(a, &why), qPrintable(why));
            IterativeReport report;
            QVERIFY2(amg.solve(b, x, &report, &why), qPrintable(why));
            const double residual = (a * x - b).norm() / b.norm();
            QVERIFY2(residual < 1e-8 && !report.fallback, qPrintable(QStringLiteral("%1 after %2 iterations").arg(residual).arg(report.iterations)));
        }
        // (A sanitized build: a coarser bar, and three of the six ways - 192 s
        // under ASan here, past CI's Linux's 300 s, at 0.05 mm.)
        const bool slow = slowBuild();
        Model m = model3d(slow ? 0.1 : 0.05);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 1, 0.2, 0.2);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("1[W/(m*K)]*(1 + 0.01[1/K]*(T - 300[K]))"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("bar"), QStringLiteral("left")),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("bar"), QStringLiteral("right")),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("400[K]")}});
        stationary(m).props.insert(QStringLiteral("tolerance"), QStringLiteral("1e-10"));
        const double middle = 300 + (std::sqrt(1 + 2 * 0.01 * 75) - 1) / 0.01;
        QStringList seen;
        double first = 0;
        for (const char* method : {"newton", "auto", "picard"})
            for (const char* solver : {"iterative", "direct"}) {
                if (slow && QLatin1String(method) != QLatin1String("newton") && QLatin1String(solver) == QLatin1String("direct")) continue;
                stationary(m).props.insert(QStringLiteral("nonlinear"), QString::fromLatin1(method));
                stationary(m).props.insert(QStringLiteral("solver"), QString::fromLatin1(solver));
                const Solved sv = solve(m);
                QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
                const double t = valueAt(sv.s(), QStringLiteral("ht.T"), 0.5, 0.1, 0.1);
                QVERIFY2(std::abs(t - middle) < (slow ? 2e-2 : 2e-3), qPrintable(QStringLiteral("%1, %2: %3 K, Kirchhoff's %4 K").arg(method, solver).arg(t, 0, 'g', 10).arg(middle, 0, 'g', 10)));
                const double q = integral(sv.s(), QStringLiteral("ht.qx")) / (1e-3 * 0.2e-3 * 0.2e-3);
                QVERIFY2(std::abs(q + 1.5e5) < 1e-3 * 1.5e5, qPrintable(QStringLiteral("%1, %2: q %3").arg(method, solver).arg(q)));
                if (first == 0) first = t;
                QVERIFY2(std::abs(t - first) < 1e-7 * t, qPrintable(QStringLiteral("%1, %2: %3 K, the first %4 K").arg(method, solver).arg(t, 0, 'g', 12).arg(first, 0, 'g', 12)));
                const QString log = sv.s().log.join(QLatin1Char('\n'));
                const bool newton = QLatin1String(method) != QLatin1String("picard");
                const int steps = int(log.count(newton ? QStringLiteral("Newton's step") : QStringLiteral("Picard's iteration")));
                seen << QStringLiteral("%1 %2: %3").arg(method, solver).arg(steps);
                if (newton) {
                    QVERIFY2(steps >= 2 && steps <= 6, qPrintable(log));
                    QVERIFY2(log.contains(QLatin1String(solver) == QLatin1String("direct") ? QStringLiteral("LU (Newton's matrix)")
                                                                                         : QStringLiteral("BiCGStab with algebraic multigrid (Newton's matrix)")),
                             qPrintable(log));
                } else {
                    QVERIFY2(steps > 6, qPrintable(log));
                }
            }
        qInfo("%s", qPrintable(seen.join(QStringLiteral("; "))));
    }

    /// The elements assembled in parts on threads, joined in their order: a
    /// field, its globals and Newton's steps the same, bit for bit, in one
    /// part, in 13 and as the size has them.
    void parallelAssembly()
    {
        // (A sanitized build: 7,319 prisms, 50 s under ASan here at 15,776 -
        // and not fewer: under some 3,000 unknowns multigrid's coarsest level
        // is the whole matrix, AMGCL's own LU, slower than a finer mesh's
        // levels - 4,836 prisms took 1.2 s in Release, 7,319 0.15.)
        Model m = model3d(slowBuild() ? 0.08 : 0.06);
        addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]*(1 + 0.002[1/K]*(T - 300[K]))"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QStringLiteral("bottom")),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/source"), rule(R"({"all": true})"),
                   QJsonObject{{QStringLiteral("Q0"), QStringLiteral("1e9[W/m^3]*(1 + sin(7*x/1[mm])*cos(5*y/1[mm]))")}});
        std::vector<double> values[3];
        double tmax[3] = {0, 0, 0};
        int prisms = 0;
        for (int i = 0; i < 3; ++i) {
            setAssemblyParts(i == 0 ? 1 : i == 1 ? 13 : 0);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            values[i] = sv.s().fields().front().values;
            tmax[i] = global(sv.s(), QStringLiteral("ht.Tmax"));
            prisms = int(sv.mesh->prisms.size());
        }
        setAssemblyParts(0);
        // (Parts by the size: one for each 2,000 prisms - more than one here.)
        QVERIFY2(prisms > 4000, qPrintable(QString::number(prisms)));
        QVERIFY(values[0] == values[1] && values[0] == values[2]);
        QVERIFY(tmax[0] == tmax[1] && tmax[0] == tmax[2]);
    }

    /// What a solve will hold and take, said before it begins: each
    /// physics' unknowns and its matrix's nonzeros - counted, as a brute
    /// count of the pairs that share a prism has them, at orders 1 and 2 -,
    /// the fits within their stated share of each solve measured in phase C,
    /// a mesh's estimate the solve's, said first in its log; a study past the
    /// limit not solved and what would bring it under said, forced solved; a
    /// solver for this solve alone.
    void estimates()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("cube"), QStringLiteral("bottom")),
                   QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        for (int order : {1, 2}) {
            const Space3 sp(mb.mesh, order);
            std::set<std::pair<int, int>> pairs;
            for (int e = 0; e < sp.elements(); ++e)
                for (int i = 0; i < sp.perElement(); ++i)
                    for (int j = 0; j < sp.perElement(); ++j)
                        if (sp.dofs(e)[i] >= 0 && sp.dofs(e)[j] >= 0) pairs.insert({sp.dofs(e)[i], sp.dofs(e)[j]});
            QCOMPARE(patternNonzeros(sp), qint64(pairs.size()));
            // (Its rows in chunks on threads, as a large space's are: the same.)
            QCOMPARE(patternNonzeros(sp, 7), qint64(pairs.size()));
        }
        // The fits, against what was measured (M2 Ultra): the app's own solves
        // of boxes of order 1 and 2 and order-1 Laplacians - the solver's own
        // part of each peak,
        // its matrix and vectors aside; multigrid's within 7 %, the
        // Cholesky's within 17 % and its time within a factor of two.
        const double MB = 1048576;
        const struct {
            double n, nonzeros, cholMB, cholS;
        } direct[] = {{15162, 296460, 49, 0.57},        {44070, 881496, 162, 0.39},        {119187, 2415765, 562, 1.24},
                      {309852, 6342570, 1853, 4.03},    {14637, 619245, 75, 0.69},         {46531, 2029291, 309, 0.71},
                      {114431, 5052341, 884, 2.00},     {28830, 410248, 94, 0.176},        {67240, 969398, 281, 0.473},
                      {130050, 1889748, 634, 1.013},    {270400, 3956414, 1779, 2.984},    {524880, 7717998, 4168, 9.224},
                      {1020100, 15059498, 7920, 31.678}};
        for (const auto& r : direct) {
            const double bytes = directSolverBytes(r.n, r.nonzeros) / (r.cholMB * MB), seconds = directSolverSeconds(r.n, r.nonzeros) / r.cholS;
            QVERIFY2(std::abs(bytes - 1) < 0.18 && seconds > 0.45 && seconds < 2.1,
                     qPrintable(QStringLiteral("%1 unknowns: memory %2, time %3 of the measured").arg(r.n).arg(bytes).arg(seconds)));
        }
        const struct {
            double nonzeros, amgMB, amgS;
        } iterative[] = {{881496, 72.5, 0.176}, {2415765, 201.6, 0.53}, {6342570, 528.2, 1.593}, {2029291, 155.4, 0.333}, {5052341, 400.6, 0.91}};
        for (const auto& r : iterative)
            QVERIFY2(std::abs(iterativeSolverBytes(r.nonzeros) / (r.amgMB * MB) - 1) < 0.07
                         && std::abs((iterativeSolverSeconds(r.nonzeros) + assemblySeconds(0)) / r.amgS - 1) < 0.5,
                     qPrintable(QString::number(r.nonzeros)));
        // A mesh's estimate, and the solve's, said first in its log.
        const std::vector<Estimate3> before = estimate3(m, mb.mesh);
        QCOMPARE(int(before.size()), 1);
        SolveAsked3 asked;
        StudyResult3 r = solveStudy3(m, ps, mb.mesh, {}, {}, asked);
        QVERIFY2(r.solution, qPrintable(r.error));
        QCOMPARE(int(r.estimates.size()), 1);
        // (A copy: r is solved again below.)
        const Estimate3 e = r.estimates.front();
        QCOMPARE(e.physics, ht);
        QCOMPARE(e.unknowns, qint64(r.solution->fields().front().space->size()));
        QCOMPARE(e.nonzeros, before.front().nonzeros);
        QCOMPARE(e.bytes(), before.front().bytes());
        QVERIFY(e.nonzeros > 10 * e.unknowns && e.bytes() > 0 && e.seconds() > 0);
        QVERIFY2(r.log.first().startsWith(QStringLiteral("Estimated: %1 (order 1): %2 unknowns").arg(ht, QLocale().toString(e.unknowns))),
                 qPrintable(r.log.first()));
        // Past a limit: not solved, what would bring it under said; forced,
        // solved and said.
        asked.limit = e.bytes() / 2;
        r = solveStudy3(m, ps, mb.mesh, {}, {}, asked);
        QVERIFY(!r.solution);
        // (Refused from the mesh alone, before its solution and their spaces
        // were made - nothing of it logged; after them, an 8-million-node
        // mesh's took 2.4 GB more to be refused.)
        QVERIFY2(r.log.isEmpty() && int(r.estimates.size()) == 1, qPrintable(r.log.join(QLatin1Char('\n'))));
        QVERIFY2(r.error.contains(QStringLiteral("past the limit of %1").arg(bytesText(asked.limit))) && r.error.contains(QStringLiteral("a coarser mesh"))
                     && r.error.contains(QStringLiteral("force")),
                 qPrintable(r.error));
        asked.force = true;
        r = solveStudy3(m, ps, mb.mesh, {}, {}, asked);
        QVERIFY2(r.solution && r.log.join(QLatin1Char('\n')).contains(QStringLiteral("Solved past the limit, as asked (force)")), qPrintable(r.error));
        // A direct solve asked, a Cholesky; an iterative one, multigrid.
        asked = SolveAsked3();
        asked.solver = QStringLiteral("direct");
        r = solveStudy3(m, ps, mb.mesh, {}, {}, asked);
        QVERIFY2(r.solution && r.log.join(QLatin1Char('\n')).contains(QStringLiteral("Cholesky (METIS order)")), qPrintable(r.log.join(QLatin1Char('\n'))));
        QCOMPARE(r.estimates.front().method, QStringLiteral("direct"));
        asked.solver = QStringLiteral("iterative");
        r = solveStudy3(m, ps, mb.mesh, {}, {}, asked);
        QVERIFY2(r.solution && r.log.join(QLatin1Char('\n')).contains(QStringLiteral("conjugate gradients with algebraic multigrid")),
                 qPrintable(r.log.join(QLatin1Char('\n'))));
        // A direct solve past the limit where multigrid fits: the iterative
        // solver offered, with its own estimate.
        Estimate3 big = e;
        big.method = QStringLiteral("direct");
        big.directBytes = 10.0 * 1073741824.0;
        big.iterativeBytes = 1.0 * 1073741824.0;
        const QString past = pastTheLimit({big}, 2.0 * 1073741824.0);
        QVERIFY2(past.contains(QStringLiteral("some 10 GB, past the limit of 2.0 GB")) && past.contains(QStringLiteral("the iterative solver (some 1.0 GB")),
                 qPrintable(past));
        QVERIFY(pastTheLimit({big}, 0).isEmpty() && pastTheLimit({big}, 20.0 * 1073741824.0).isEmpty());
        // Solved by a direct solve alone, asking the iterative solver
        // leaves it so: not offered, a coarser mesh still.
        big.directAlone = true;
        const QString alone = pastTheLimit({big}, 2.0 * 1073741824.0);
        QVERIFY2(!alone.contains(QStringLiteral("iterative")) && alone.contains(QStringLiteral("a coarser mesh")), qPrintable(alone));
        // A study's peak its largest physics' (each lets go of its system):
        // an order-2 physics beside it on its own space.
        const QString ec = addPhysics(m, QStringLiteral("currents"), 2, QStringLiteral("1[S/m]"));
        const std::vector<Estimate3> two = estimate3(m, mb.mesh);
        QCOMPARE(int(two.size()), 2);
        QCOMPARE(two[1].physics, ec);
        QCOMPARE(two[1].order, 2);
        QCOMPARE(two[1].unknowns, qint64(Space3(mb.mesh, 2).size()));
        QCOMPARE(two[0].nonzeros, e.nonzeros);
        QVERIFY(two[1].nonzeros > two[0].nonzeros);
        QCOMPARE(peakBytes(two), std::max(two[0].bytes(), two[1].bytes()));
        QVERIFY(physicalMemory() > 1e9);
    }

    // A physics on one of two boxes: its estimate the unknowns its equations
    // number - its own domains' degrees of freedom - and their pairs, not
    // the whole mesh's; before a solve and in the solver's. A magnetic
    // field's alike: the edges and nodes of its domains' prisms.
    void estimatesOfTheirOwnDomains()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("a"), 0, 0, 0, 1, 1, 1);
        addBox(m, QStringLiteral("b"), 1, 0, 0, 2, 1, 1);
        const QString ht = addPhysics(m, QStringLiteral("heat"), 2, QStringLiteral("1[W/(m*K)]"));
        m.find(ht)->props.insert(QStringLiteral("selection"), objects(QStringLiteral("a")));
        addFeature(m, ht, QStringLiteral("heat/temperature"), ofSide(QStringLiteral("a"), QStringLiteral("left")), QJsonObject{{QStringLiteral("T0"), QStringLiteral("300[K]")}});
        addFeature(m, ht, QStringLiteral("heat/flux"), ofSide(QStringLiteral("a"), QStringLiteral("right")), QJsonObject{{QStringLiteral("q0"), QStringLiteral("1[W/m^2]")}});
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        const StudyResult3 r = solveStudy3(m, ps, mb.mesh, {}, {}, SolveAsked3());
        QVERIFY2(r.solution, qPrintable(r.error));
        const Field3& f = r.solution->fields().front();
        const Space3& sp = *f.space;
        const Mesh3& mesh = *mb.mesh;
        const auto mine = [&](int e) {
            const int d = mesh.domain[std::size_t(e)];
            return d >= 0 && f.domains[std::size_t(d)];
        };
        std::set<int> dofs;
        std::set<std::pair<int, int>> pairs;
        qint64 prisms = 0;
        for (int e = 0; e < sp.elements(); ++e) {
            if (!mine(e)) continue;
            ++prisms;
            for (int i = 0; i < sp.perElement(); ++i) {
                dofs.insert(sp.dofs(e)[i]);
                for (int j = 0; j < sp.perElement(); ++j) pairs.insert({sp.dofs(e)[i], sp.dofs(e)[j]});
            }
        }
        QVERIFY2(qint64(dofs.size()) < sp.size() && prisms < sp.elements(), qPrintable(QStringLiteral("%1 of %2").arg(dofs.size()).arg(sp.size())));
        for (const Estimate3& e : {r.estimates.front(), estimate3(m, mb.mesh).front()}) {
            QCOMPARE(e.physics, ht);
            QCOMPARE(e.unknowns, qint64(dofs.size()));
            QCOMPARE(e.nonzeros, qint64(pairs.size()));
            QCOMPARE(e.elements, prisms);
        }
        const Pattern3 own = patternOn(sp, f.domains, 5);
        QVERIFY(own.dofs == qint64(dofs.size()) && own.nonzeros == qint64(pairs.size()) && own.elements == prisms);
        QCOMPARE(domainsOf(m, mesh, *m.find(ht)), f.domains);
        // Another of the same order on the other box: its own counted, not
        // the first's.
        const QString ec = addPhysics(m, QStringLiteral("currents"), 2, QStringLiteral("1[S/m]"));
        m.find(ec)->props.insert(QStringLiteral("selection"), objects(QStringLiteral("b")));
        std::vector<char> other(f.domains.size(), 0);
        for (std::size_t d = 0; d < other.size(); ++d) other[d] = f.domains[d] ? 0 : 1;
        std::set<int> theirs;
        for (int e = 0; e < sp.elements(); ++e)
            if (!mine(e))
                for (int i = 0; i < sp.perElement(); ++i) theirs.insert(sp.dofs(e)[i]);
        const std::vector<Estimate3> two = estimate3(m, mb.mesh);
        QVERIFY(two.size() == 2 && two[1].physics == ec);
        QCOMPARE(two[0].unknowns, qint64(dofs.size()));
        QCOMPARE(two[1].unknowns, qint64(theirs.size()));
        QCOMPARE(two[1].nonzeros, patternOn(sp, other).nonzeros);
        // (Every domain: the whole space's.)
        const Pattern3 all = patternOn(sp, std::vector<char>(f.domains.size(), 1));
        QVERIFY(all.dofs == sp.size() && all.nonzeros == patternNonzeros(sp) && all.elements == sp.elements());
        // A magnetic field on its domains: their edges and nodes.
        for (int order : {1, 2}) {
            const EdgeSpace3 es(mb.mesh, order);
            const Space3 ns(mb.mesh, order);
            std::set<int> edges, nodes;
            for (int e = 0; e < es.elements(); ++e) {
                if (!mine(e)) continue;
                for (int i = 0; i < es.perElement(); ++i)
                    if (es.dofs(e)[i] >= 0) edges.insert(es.dofs(e)[i]);
                for (int i = 0; i < ns.perElement(); ++i) nodes.insert(ns.dofs(e)[i]);
            }
            const Estimate3 em = estimateMagnetic3(mb.mesh, order, 0, QString(), 0, f.domains);
            QCOMPARE(em.unknowns, qint64(edges.size() + nodes.size()));
            QCOMPARE(em.elements, prisms);
            const Estimate3 whole = estimateMagnetic3(mb.mesh, order), every = estimateMagnetic3(mb.mesh, order, 0, QString(), 0, std::vector<char>(f.domains.size(), 1));
            QVERIFY(whole.unknowns == qint64(es.size()) + ns.size() && every.unknowns == whole.unknowns && whole.elements == es.elements() && em.unknowns < whole.unknowns);
            // Said solved by a direct solve alone at rest, whatever is asked
            // (no iterative solve there); at a frequency
            // as asked - direct, iterating, or nothing said with nothing
            // asked (it may iterate).
            const auto ending = [&](int frequencies, const QString& solver) {
                const QString t = estimateText(estimateMagnetic3(mb.mesh, order, frequencies, solver));
                return t.endsWith(QStringLiteral(" (direct asked)")) ? 1 : t.endsWith(QStringLiteral(" (by a direct solve alone)")) ? 2 : t.endsWith(QLatin1Char(')')) ? 3 : 0;
            };
            QVERIFY(ending(0, QString()) == 2 && ending(0, QStringLiteral("direct")) == 2 && ending(0, QStringLiteral("iterative")) == 2);
            QVERIFY(ending(3, QStringLiteral("direct")) == 1 && ending(3, QString()) == 0 && ending(3, QStringLiteral("iterative")) == 0);
            // Iterating offered past a limit its iterative estimate would
            // fit at a frequency, never at rest (no iterative solve there).
            for (const int frequencies : {3, 0}) {
                Estimate3 held = estimateMagnetic3(mb.mesh, order, frequencies);
                held.iterativeBytes = 0.5 * held.directBytes;
                QCOMPARE(pastTheLimit({held}, held.iterativeBytes).contains(QStringLiteral("the iterative solver")), frequencies > 0);
            }
            // Its own in a study: before a solve, and the solver's (forced
            // past a limit of a byte, to have its estimate whatever it
            // solves), on box a alone.
            Model mm = model3d(0.25);
            addBox(mm, QStringLiteral("a"), 0, 0, 0, 1, 1, 1);
            addBox(mm, QStringLiteral("b"), 1, 0, 0, 2, 1, 1);
            Node mf = mm.make(QStringLiteral("magnetic"));
            mf.props.insert(QStringLiteral("order"), QString::number(order));
            mf.props.insert(QStringLiteral("selection"), objects(QStringLiteral("a")));
            const QString tag = mf.tag;
            QVERIFY(mm.add(mm.component().tag, mf));
            QCOMPARE(domainsOf(mm, mesh, *mm.find(tag)), f.domains);
            const std::shared_ptr<ParameterScope> mps = evaluateParameters(mm);
            const auto mine3 = [&](const std::vector<Estimate3>& estimates, const char* which) {
                const Estimate3* e = nullptr;
                for (const Estimate3& x : estimates)
                    if (x.physics == tag) e = &x;
                QVERIFY2(e, which);
                QVERIFY2(e->unknowns == em.unknowns && e->elements == prisms,
                         qPrintable(QStringLiteral("%1, order %2: %3 unknowns, %4 prisms").arg(QLatin1String(which)).arg(order).arg(e->unknowns).arg(e->elements)));
            };
            mine3(estimate3(mm, mb.mesh), "before a solve");
            SolveAsked3 refused;
            refused.limit = 1;
            const StudyResult3 r1 = solveStudy3(mm, mps, mb.mesh, {}, {}, refused);
            QVERIFY(!r1.error.isEmpty());
            mine3(r1.estimates, "refused at the limit");
            SolveAsked3 forced = refused;
            forced.force = true;
            mine3(solveStudy3(mm, mps, mb.mesh, {}, {}, forced).estimates, "the solver's");
        }
        // A full wave's (no domains of its own: edge elements everywhere),
        // each as the solver estimates it; an eigenmode expansion none (its
        // cuts' own, no field on the mesh).
        {
            Model mw = model3d(0.25);
            addBox(mw, QStringLiteral("a"), 0, 0, 0, 1, 1, 1);
            addBox(mw, QStringLiteral("b"), 1, 0, 0, 2, 1, 1);
            QStringList tags;
            for (const char* type : {"waves3", "waves3t", "rf3", "eme"}) {
                Node p = mw.make(QString::fromLatin1(type));
                // (The first of order 1, the others of 2.)
                p.props.insert(QStringLiteral("order"), tags.isEmpty() ? QStringLiteral("1") : QStringLiteral("2"));
                tags << p.tag;
                QVERIFY2(mw.add(mw.component().tag, p), type);
            }
            // (A Wavelength Domain step of the frequency domain's alone.)
            Node other = mw.make(QStringLiteral("wavelength"));
            other.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1300[nm]"));
            other.props.insert(QStringLiteral("physics"), tags[0]);
            QVERIFY(mw.add(mw.studies().front()->tag, other));
            Node own = mw.make(QStringLiteral("wavelength"));
            own.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1520[nm], 1580[nm]"));
            own.props.insert(QStringLiteral("physics"), tags[1]);
            QVERIFY(mw.add(mw.studies().front()->tag, own));
            const std::vector<Estimate3> e = estimate3(mw, mb.mesh);
            QCOMPARE(int(e.size()), 3);
            // (The time domain's by its band and transit: its own step's
            // wavelengths, not the other's; twice across the longer side of
            // the plan, in vacuum.)
            const Wave3TimeAsk ask = wave3TimeAsk(mw, evaluateParameters(mw)->scope, *mb.mesh->topology, *mw.find(tags[1]));
            QCOMPARE(ask.fLo, 299792458.0 / 1.58e-6);
            QCOMPARE(ask.fHi, 299792458.0 / 1.52e-6);
            const Box3& bounds = mb.mesh->topology->bounds;
            QCOMPARE(ask.transit, 2 * std::max(bounds.x1 - bounds.x0, bounds.y1 - bounds.y0) * mb.mesh->topology->unitScale / 299792458.0);
            const Estimate3 wants[3] = {estimateWave3(mb.mesh, 1), estimateWave3Time(mb.mesh, 2, ask), estimateWave3(mb.mesh, 2)};
            for (int i = 0; i < 3; ++i) {
                QCOMPARE(e[std::size_t(i)].physics, tags[i]);
                QCOMPARE(e[std::size_t(i)].unknowns, qint64(EdgeSpace3(mb.mesh, i == 0 ? 1 : 2).size()));
                QVERIFY2(e[std::size_t(i)].directBytes == wants[i].directBytes && e[std::size_t(i)].directSeconds == wants[i].directSeconds, qPrintable(tags[i]));
                // (Said solved by a direct solve alone; the time domain's
                // steps after it.)
                const QString said = estimateText(e[std::size_t(i)]);
                QVERIFY2(i == 1 ? said.contains(QStringLiteral(" (by a direct solve alone) - its step "))
                                : said.endsWith(QStringLiteral(" (by a direct solve alone)")),
                         qPrintable(said));
            }
            QVERIFY(e[1].directBytes != e[2].directBytes);
        }
    }

    void refusals()
    {
        auto base = [] {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
            return m;
        };
        const auto refused = [](const Model& m, const QString& said) {
            const QString error = solve(m).error;
            return error.contains(said) ? QString() : error.isEmpty() ? QStringLiteral("(solved)") : error;
        };
        Model m = base();
        addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        QString why = refused(m, QStringLiteral("holds the temperature nowhere"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        m = base();
        addPhysics(m, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
        why = refused(m, QStringLiteral("holds the potential nowhere"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        m = base();
        const QString ht = addPhysics(m, QStringLiteral("heat"), 1);
        addFeature(m, ht, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"));
        why = refused(m, QStringLiteral("has no material"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        m = base();
        const QString ht3 = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht3, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"));
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                Node t = m.make(QStringLiteral("frequency"));
                c.children.push_back(t);
            }
        // (A Frequency Domain step in 3D a semiconductor's small signal: a
        // heat model's refused, said.)
        why = refused(m, QStringLiteral("a semiconductor's small signal"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        // A step in time where a domain has no ρ and Cp.
        m = base();
        const QString ht4 = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht4, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"));
        for (Node& c : m.find(ht4)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("rho"), QString());
                c.props.insert(QStringLiteral("Cp"), QString());
            }
        inTime(m, QJsonObject{{QStringLiteral("times"), QStringLiteral("0, 1[s]")}});
        why = refused(m, QStringLiteral("has no density and heat capacity"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        // A terminal of x.
        m = base();
        const QString ec = addPhysics(m, QStringLiteral("currents"), 1, QStringLiteral("1[S/m]"));
        addFeature(m, ec, QStringLiteral("currents/terminal"), ofSide(QStringLiteral("cube"), QStringLiteral("left")),
                   QJsonObject{{QStringLiteral("name"), QStringLiteral("a")}, {QStringLiteral("V0"), QStringLiteral("1[V/m]*x")}});
        addFeature(m, ec, QStringLiteral("currents/ground"), ofSide(QStringLiteral("cube"), QStringLiteral("right")));
        why = refused(m, QStringLiteral("must be a constant, or of t alone"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        m = base();
        Node pde = m.make(QStringLiteral("pde"));
        m.component().children.push_back(pde);   // (as a file could have it: add() refuses it)
        why = refused(m, QStringLiteral("not solved in 3D yet"));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        // A step of a kind not solved in 3D after a Stationary one: refused
        // before that one solves, not once it has.
        m = base();
        const QString ht5 = addPhysics(m, QStringLiteral("heat"), 1, QStringLiteral("1[W/(m*K)]"));
        addFeature(m, ht5, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"));
        const QString first = stationary(m).name();
        QVERIFY(!first.isEmpty());
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) c.children.push_back(m.make(QStringLiteral("mode")));
        {
            const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
            QVERIFY(mb.mesh);
            QStringList told;
            const StudyResult3 r = solveStudy3(m, ps, mb.mesh, {}, [&told](double, const QString& what) {
                told << what;
                return true;
            });
            QVERIFY2(r.error.contains(QStringLiteral("Mode Analysis steps are not solved in 3D yet")) && !told.contains(first),
                     qPrintable(r.error + QStringLiteral(" | told: ") + told.join(QStringLiteral(", "))));
        }
        // (That step off: solved - a disabled step's kind not refused.)
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study"))
                for (Node& step : c.children)
                    if (step.type == QLatin1String("mode")) step.enabled = false;
        why = solve(m).error;
        QVERIFY2(why.isEmpty(), qPrintable(why));
    }

    // Two thin plates in a grounded box, both at 1 V: the field's energy is
    // what its terminals' charges say, es.W = ½ Σ Q V = ½ (C11 + C22 + 2 C12),
    // at order 1 as at order 2; and order 1's C11 on the finer mesh within 3 %
    // of order 2's. Order 1's stiffness was lumped - in the plane along z and
    // along z in the plane, for heat's thin layers -, a matrix no longer the
    // energy's: W 4 % under ½ Q V, C11 5.6 % over order 2's here, and on an
    // exported flip chip 14 % over on every mesh.
    void anElectrostaticsHoldsTheEnergyItsChargesSay()
    {
        double c11[3] = {0, 0, 0};
        int k = 0;
        for (const auto& [order, h] : {std::pair{1, 0.25}, std::pair{1, 0.125}, std::pair{2, 0.125}}) {
            Model e = model3d(h);
            addBox(e, QStringLiteral("air"), 0, 0, 0, 4, 2, 1);
            addBox(e, QStringLiteral("a"), 0.5, 0.5, 0.4, 1, 1, 0.02);
            addBox(e, QStringLiteral("b"), 2.5, 0.5, 0.4, 1, 1, 0.02);
            const QString es = addPhysics(e, QStringLiteral("electrostatics"), order, QStringLiteral("1"));
            addFeature(e, es, QStringLiteral("electrostatics/ground"), rule(R"({"exterior": true})"));
            addFeature(e, es, QStringLiteral("electrostatics/terminal"), boxRule(0.49, 0.49, 0.39, 1.51, 1.51, 0.43), QJsonObject{{QStringLiteral("name"), QStringLiteral("1")}});
            addFeature(e, es, QStringLiteral("electrostatics/terminal"), boxRule(2.49, 0.49, 0.39, 3.51, 1.51, 0.43), QJsonObject{{QStringLiteral("name"), QStringLiteral("2")}});
            const Solved sv = solve(e);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const auto g = [&sv](const char* name) { return global(sv.s(), QString::fromLatin1(name)); };
            const double w = g("es.W"), qv = 0.5 * (g("es.Q_1") + g("es.Q_2")), sum = 0.5 * (g("es.C11") + g("es.C22") + 2 * g("es.C12"));
            QVERIFY2(std::abs(w - qv) < 1e-6 * qv && std::abs(sum - qv) < 1e-6 * qv,
                     qPrintable(QStringLiteral("order %1 at %2 mm: W %3 J, ½ Q V %4 J, ½ ΣC %5 J").arg(order).arg(h).arg(w).arg(qv).arg(sum)));
            c11[k++] = g("es.C11");
        }
        QVERIFY2(c11[1] < c11[0] && c11[1] > c11[2] && c11[1] - c11[2] < 0.03 * c11[2],
                 qPrintable(QStringLiteral("C11 at order 1 %1 and %2 F, order 2 %3 F").arg(c11[0]).arg(c11[1]).arg(c11[2])));
    }

    // A physics' iterative solve stops when its study is stopped (Options3::
    // cancelled, asked inside the iterations), said "cancelled": Stop was
    // honoured only between solves, and a 6.4 M-unknown electrostatics went
    // on for its hour in multigrid's conjugate gradients after it. (A
    // tolerance it never reaches: unasked, multigrid's 500 iterations and the
    // incomplete Cholesky's 5000 ran to "did not converge".)
    void anIterativeSolveStopsWhenAsked()
    {
        // (A 3D grid's seven-point Laplacian, held at its sides: one along a
        // line, multigrid's residual fell to nought.)
        const int k = 30, n = k * k * k;
        std::vector<Eigen::Triplet<double>> ts;
        for (int z = 0; z < k; ++z)
            for (int y = 0; y < k; ++y)
                for (int x = 0; x < k; ++x) {
                    const int i = (z * k + y) * k + x;
                    ts.emplace_back(i, i, 6.0);
                    if (x > 0) ts.emplace_back(i, i - 1, -1.0);
                    if (x + 1 < k) ts.emplace_back(i, i + 1, -1.0);
                    if (y > 0) ts.emplace_back(i, i - k, -1.0);
                    if (y + 1 < k) ts.emplace_back(i, i + k, -1.0);
                    if (z > 0) ts.emplace_back(i, i - k * k, -1.0);
                    if (z + 1 < k) ts.emplace_back(i, i + k * k, -1.0);
                }
        Eigen::SparseMatrix<double> a(n, n);
        a.setFromTriplets(ts.begin(), ts.end());
        const Eigen::VectorXd b = Eigen::VectorXd::Ones(n);
        for (const bool symmetric : {true, false}) {
            detail3::System3 sys;
            int asked = 0;
            sys.setStop([&asked] {
                ++asked;
                return true;
            });
            QString why;
            QStringList log;
            QVERIFY2(sys.factorize(a, QStringLiteral("iterative"), 1, 1e-300, QStringLiteral("es"), &log, &why, symmetric), qPrintable(why));
            Eigen::VectorXd x = Eigen::VectorXd::Zero(n);
            QVERIFY(!sys.solve(b, x, QStringLiteral("es"), &log, &why));
            QVERIFY2(why == QLatin1String("cancelled") && asked == 1, qPrintable(QStringLiteral("%1 (asked %2)").arg(why).arg(asked)));
            QVERIFY2(log.last().contains(QStringLiteral("stopped inside its iterative solve")), qPrintable(log.join(QLatin1Char('\n'))));
        }
        // And through a study's electrostatics: its stop handed to the
        // system it solves with. (Not handed, the solve ran to its end and
        // was not stopped at all.) Told on through the checks before it -
        // the step's start, the study's before each physics, its "solving"
        // and the physics' own before it assembles -, then stop: what asks
        // after them is the solve. (208,000 unknowns, a potential on its
        // sides the mesh cannot hold, x²: a solve asks first 50 ms in, and a
        // smaller or a linear one ended before - nothing asked.)
        Model m = model3d(0.025);
        addBox(m, QStringLiteral("box"), 0, 0, 0, 2, 1, 1);
        const QString es = addPhysics(m, QStringLiteral("electrostatics"), 1, QStringLiteral("1"));
        addFeature(m, es, QStringLiteral("electrostatics/potential"), rule(R"({"exterior": true})"), QJsonObject{{QStringLiteral("V0"), QStringLiteral("1e6[V/m^2]*x^2")}});
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        SolveAsked3 asked;
        asked.solver = QStringLiteral("iterative");
        int told = 0, solving = 0;
        const StudyResult3 r = solveStudy3(m, ps, mb.mesh, {},
                                           [&told, &solving](double, const QString& what) {
                                               ++told;
                                               if (what.endsWith(QLatin1String(": solving"))) ++solving;
                                               return solving < 3;
                                           },
                                           asked);
        const QString log = r.log.join(QLatin1Char('\n'));
        QVERIFY2(!r.solution && r.error == QLatin1String("cancelled") && solving == 3 && log.contains(QStringLiteral("stopped inside its iterative solve")),
                 qPrintable(QStringLiteral("%1 (told %2, %3 of them solving)\n%4").arg(r.error).arg(told).arg(solving).arg(log)));
    }
};

QTEST_GUILESS_MAIN(TestFem3Solve)
#include "test_fem3_solve.moc"
