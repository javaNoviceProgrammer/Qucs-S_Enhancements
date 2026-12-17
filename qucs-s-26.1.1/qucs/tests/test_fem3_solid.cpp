/*
 * test_fem3_solid.cpp - solid mechanics solved in 3D (multiphysics/
 *                       fem3_solid.cpp): patch tests (a uniform strain order
 *                       1's, a quadratic displacement with its body load
 *                       order 2's, exactly), a cantilever's deflection
 *                       against Timoshenko's beam, Lamé's thick-walled
 *                       cylinder, a free bar's thermal expansion and its
 *                       weight's reaction, a bimetal strip heated (heat and
 *                       solid coupled) against Timoshenko's curvature,
 *                       silicon's Young's modulus along [100] and [110],
 *                       multigrid with rigid-body modes against a direct
 *                       solve, and what is refused
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_estimate.h"
#include "fem3_results.h"
#include "fem3_solver.h"
#include "fem_results.h"
#include "fem_solver.h"

#include <QJsonDocument>
#include <QRegularExpression>
#include <QtTest>

#include <cmath>
#include <complex>
#include <functional>

using namespace qucs_s::fem;

namespace {

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject rule(const char* json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

QJsonObject boxRule(double x0, double y0, double z0, double x1, double y1, double z1)
{
    QJsonArray b;
    for (double v : {x0, y0, z0, x1, y1, z1}) b.append(v);
    return QJsonObject{{QStringLiteral("box"), b}};
}

QJsonObject ofSide(const QString& object, const QString& side)
{
    return QJsonObject{{QStringLiteral("of"), QJsonArray{object}}, {QStringLiteral("side"), side}};
}

QJsonObject objects(const QString& object)
{
    return QJsonObject{{QStringLiteral("objects"), QJsonArray{object}}};
}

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

/// Divisions along z of an object's layers.
void zDivisions(Model& m, const QString& object, int count)
{
    Node z = m.make(QStringLiteral("mesh/zdistribution"));
    z.props.insert(QStringLiteral("selection"), objects(object));
    z.props.insert(QStringLiteral("count"), count);
    m.add(m.mesh().tag, z);
}

/// A solid of \a order, its default Linear Elastic Material the user's
/// \a props (E, nu, alpha...) where given.
QString addSolid(Model& m, int order, const QJsonObject& props = {})
{
    Node p = m.make(QStringLiteral("solid"));
    p.props.insert(QStringLiteral("order"), QString::number(order));
    const QString tag = p.tag;
    m.add(m.component().tag, p);
    Node* n = m.find(tag);
    for (Node& c : n->children)
        if (c.type == QLatin1String("solid/elastic") && !props.isEmpty()) {
            c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            for (auto it = props.begin(); it != props.end(); ++it) c.props.insert(it.key(), it.value());
        }
    return tag;
}

/// The physics' default Linear Elastic Material node.
Node* elastic(Model& m, const QString& physics)
{
    for (Node& c : m.find(physics)->children)
        if (c.type == QLatin1String("solid/elastic")) return &c;
    return nullptr;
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

Node& stationary(Model& m)
{
    for (Node& c : m.root.children)
        if (c.type == QLatin1String("study"))
            for (Node& s : c.children)
                if (s.type == QLatin1String("stationary")) return s;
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

QString why(const Solved& sv)
{
    return sv.error + QLatin1Char('\n') + sv.r.log.join(QLatin1Char('\n'));
}

/// A measurement, in the test's log.
void info(const QString& what)
{
    qInfo("%s", qPrintable(what));
}

} // namespace

class TestFem3Solid : public QObject
{
    Q_OBJECT

private slots:
    // QUCS_TEST_PART 1 those before largeDeformation, 2 it and those after
    // (large deformation, hyperelasticity, plasticity, contact, Hertz's) -
    // by their place here, so that one added lands in a part -, unset all.
    // Together past 900 s under ASan once contact and plasticity came.
    void init()
    {
        const QByteArray part = qgetenv("QUCS_TEST_PART");
        if (part.isEmpty()) return;
        const QMetaObject* mo = metaObject();
        int second = -1, here = -1;
        for (int k = mo->methodOffset(); k < mo->methodCount(); ++k) {
            const QByteArray name = mo->method(k).name();
            if (name == "largeDeformation") second = k;
            if (name == QTest::currentTestFunction()) here = k;
        }
        if (second < 0 || here < 0) return;
        if (part != QByteArray::number(here >= second ? 2 : 1)) QSKIP("in the test's other part (QUCS_TEST_PART)");
    }

    // A uniform strain held on every face - u, v, w linear in x, y, z - is
    // order 1's at every degree of freedom, its stress C ε everywhere; a
    // quadratic displacement u = a x² held, with the body load that balances
    // it, -(λ + 2µ) 2a, order 2's.
    void patchTests()
    {
        const double E = 200e9, nu = 0.3;
        const double lambda = E * nu / ((1 + nu) * (1 - 2 * nu)), mu = E / (2 * (1 + nu));
        for (int order : {1, 2}) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("left"), 0, 0, 0, 1, 1, 1);
            addBox(m, QStringLiteral("right"), 1, 0, 0, 1, 1, 1);
            const QString solid = addSolid(m, order, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
            const double a = 1e3;   // 1/m: u = a x² (order 2)
            QJsonObject held;
            if (order == 1) {
                held = {{QStringLiteral("u0"), QStringLiteral("1e-3*x + 2e-4*y")},
                        {QStringLiteral("v0"), QStringLiteral("-3e-4*y + 1e-4*z")},
                        {QStringLiteral("w0"), QStringLiteral("5e-4*z + 3e-4*x")}};
            } else {
                held = {{QStringLiteral("u0"), QStringLiteral("1e3[1/m]*x^2")}, {QStringLiteral("v0"), QStringLiteral("0[m]")}, {QStringLiteral("w0"), QStringLiteral("0[m]")}};
                addFeature(m, solid, QStringLiteral("solid/bodyload"), rule(R"({"all": true})"),
                           {{QStringLiteral("fx"), QString::number(-(lambda + 2 * mu) * 2 * a, 'g', 17) + QStringLiteral("[N/m^3]")}});
            }
            addFeature(m, solid, QStringLiteral("solid/displacement"), rule(R"({"exterior": true})"), held);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Field3& f = sv.s().fields().front();
            const int n = f.space->size();
            double worst = 0, scale = 0;
            for (int dof = 0; dof < n; ++dof) {
                const Vec3 x = f.space->point(dof);
                double want[3];
                if (order == 1) {
                    want[0] = 1e-3 * x.x + 2e-4 * x.y;
                    want[1] = -3e-4 * x.y + 1e-4 * x.z;
                    want[2] = 5e-4 * x.z + 3e-4 * x.x;
                } else {
                    want[0] = a * x.x * x.x;
                    want[1] = want[2] = 0;
                }
                for (int c = 0; c < 3; ++c) {
                    worst = std::max(worst, std::abs(f.values[std::size_t(c * n + dof)] - want[c]));
                    scale = std::max(scale, std::abs(want[c]));
                }
            }
            QVERIFY2(worst < 1e-9 * scale, qPrintable(QStringLiteral("order %1: %2 m off, of %3").arg(order).arg(worst).arg(scale)));
            if (order == 1) {
                // σ = C ε: εxx 1e-3, εyy -3e-4, εzz 5e-4, γxy 2e-4, γyz 1e-4, γxz 3e-4.
                const double tr = 1e-3 - 3e-4 + 5e-4;
                const double sx = valueAt(sv.s(), QStringLiteral("solid.sx"), 0.7, 0.3, 0.6);
                const double sxy = valueAt(sv.s(), QStringLiteral("solid.sxy"), 1.4, 0.8, 0.2);
                const double syz = valueAt(sv.s(), QStringLiteral("solid.syz"), 0.2, 0.5, 0.9);
                QVERIFY2(std::abs(sx - (lambda * tr + 2 * mu * 1e-3)) < 1e-6 * std::abs(sx), qPrintable(QString::number(sx)));
                QVERIFY2(std::abs(sxy - mu * 2e-4) < 1e-6 * std::abs(sxy), qPrintable(QString::number(sxy)));
                QVERIFY2(std::abs(syz - mu * 1e-4) < 1e-6 * std::abs(syz), qPrintable(QString::number(syz)));
                const double exy = valueAt(sv.s(), QStringLiteral("solid.exy"), 1.4, 0.8, 0.2);
                QVERIFY2(std::abs(exy - 1e-4) < 1e-12, qPrintable(QString::number(exy)));
            }
        }
    }

    // A cantilever 10 mm long, 1 mm square, its root fixed and its tip's face
    // pushed down by P: its tip's deflection Timoshenko's, P L³/(3 E I) +
    // P L/(κ G A), κ 5/6, within 1 % at order 2 (ν 0: no anticlastic bending
    // at the root); its reaction P. A linear prism locks: far too stiff.
    void cantilever()
    {
        const double L = 10e-3, b = 1e-3, E = 200e9, P = 10;
        const double I = b * b * b * b / 12, A = b * b, G = E / 2;
        const double exact = P * L * L * L / (3 * E * I) + P * L / (5.0 / 6.0 * G * A);
        double tip[3] = {0, 0, 0};
        for (int order : {1, 2}) {
            Model m = model3d(slowBuild() ? 0.5 : 0.25);
            addBox(m, QStringLiteral("beam"), 0, 0, 0, 10, 1, 1);
            zDivisions(m, QStringLiteral("beam"), slowBuild() ? 2 : 4);
            const QString solid = addSolid(m, order, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("beam"), QStringLiteral("right")),
                       {{QStringLiteral("Fz"), QString::number(-P / A, 'g', 17) + QStringLiteral("[N/m^2]")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            tip[order] = -valueAt(sv.s(), QStringLiteral("solid.w"), 10, 0.5, 0.5);
            const double rz = global(sv.s(), QStringLiteral("solid.Rz"));
            QVERIFY2(std::abs(rz - P) < 1e-6 * P, qPrintable(QStringLiteral("order %1: reaction %2 N").arg(order).arg(rz)));
            QVERIFY2(std::abs(global(sv.s(), QStringLiteral("solid.Rx"))) < 1e-6 * P, qPrintable(QString::number(global(sv.s(), QStringLiteral("solid.Rx")))));
            if (order == 2) {
                // Its strain energy the work of the load, P δ / 2.
                const double W = global(sv.s(), QStringLiteral("solid.W"));
                QVERIFY2(std::abs(W - 0.5 * P * tip[2]) < 2e-2 * W, qPrintable(QStringLiteral("W %1 J, P δ/2 %2 J").arg(W).arg(0.5 * P * tip[2])));
                // The root's bending stress M c / I at the top, away from the
                // corner: σx = P L (b/2) / I.
                const double sx = valueAt(sv.s(), QStringLiteral("solid.sx"), 2, 0.5, 1);
                const double want = P * (L - 2e-3) * (b / 2) / I;
                QVERIFY2(std::abs(sx - want) < 3e-2 * want, qPrintable(QStringLiteral("σx %1 Pa, M c/I %2 Pa").arg(sx).arg(want)));
            }
        }
        info(QStringLiteral("cantilever: order 1 %1 m, order 2 %2 m, Timoshenko %3 m").arg(tip[1]).arg(tip[2]).arg(exact));
        QVERIFY2(std::abs(tip[2] - exact) < 1e-2 * exact, qPrintable(QStringLiteral("order 2: %1 m, Timoshenko %2 m").arg(tip[2]).arg(exact)));
        // (Order 1 stiffer, as a linear prism is in bending.)
        QVERIFY2(tip[1] < tip[2], qPrintable(QStringLiteral("order 1: %1 m, order 2 %2 m").arg(tip[1]).arg(tip[2])));
    }

    // Lamé's thick-walled cylinder, a 1 mm to 2 mm, pressed inside by p, in
    // plane strain (its top and bottom on rollers): u_r = p a² / (E (b² -
    // a²)) ((1 + ν)(1 - 2ν) r + (1 + ν) b²/r), σθ = p a²/(b² - a²) (1 +
    // b²/r²), σr = p a²/(b² - a²) (1 - b²/r²) - order 2 on its arcs within
    // 0.5 %.
    void lameCylinder()
    {
        const double a = 1e-3, b = 2e-3, E = 100e9, nu = 0.3, p = 1e8;
        // (0.15 mm in every build: at the 0.25 a sanitized build had, σr
        // came out 2.5 % off on any platform - -2.53e7 Pa, CI's Linux job's
        // failure since 6ef972f4, here too with QUCS_TEST_SLOW -, past its
        // 1 %; 0.15 is 0.5 % off and some 2 s more in Release.)
        Model m = model3d(0.15);
        addCylinder(m, QStringLiteral("shell"), 2, 0.3);
        addCylinder(m, QStringLiteral("hole"), 1, 0.3);
        Node d = m.make(QStringLiteral("difference"));
        d.label = QStringLiteral("tube");
        d.props.insert(QStringLiteral("input"), QJsonArray{QStringLiteral("shell")});
        d.props.insert(QStringLiteral("tools"), QJsonArray{QStringLiteral("hole")});
        m.add(m.geometry().tag, d);
        // A quarter of it, on rollers across its planes of symmetry.
        addBox(m, QStringLiteral("quadrant"), 0, 0, 0, 3, 3, 0.3);
        Node q = m.make(QStringLiteral("intersection"));
        q.label = QStringLiteral("quarter");
        q.props.insert(QStringLiteral("input"), QJsonArray{QStringLiteral("tube"), QStringLiteral("quadrant")});
        m.add(m.geometry().tag, q);
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("100[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
        for (const auto& n : {QJsonArray{0.0, 0.0, 1.0}, QJsonArray{0.0, 0.0, -1.0}, QJsonArray{-1.0, 0.0, 0.0}, QJsonArray{0.0, -1.0, 0.0}})
            addFeature(m, solid, QStringLiteral("solid/roller"), QJsonObject{{QStringLiteral("normal"), n}});
        addFeature(m, solid, QStringLiteral("solid/load"), boxRule(-0.01, -0.01, -0.01, 1.01, 1.01, 0.31),
                   {{QStringLiteral("kind"), QStringLiteral("pressure")}, {QStringLiteral("p"), QStringLiteral("100[MPa]")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const auto ur = [&](double r) { return p * a * a / (E * (b * b - a * a)) * ((1 + nu) * (1 - 2 * nu) * r + (1 + nu) * b * b / r); };
        const double k = p * a * a / (b * b - a * a);
        const double c = std::cos(0.3), s = std::sin(0.3);
        // (Just inside its arcs: a point's prism found by its plan's
        // straight triangles.)
        for (double rmm : {1.02, 1.5, 1.98}) {
            const double r = rmm * 1e-3;
            const double got = valueAt(sv.s(), QStringLiteral("solid.u*x/sqrt(x^2+y^2) + solid.v*y/sqrt(x^2+y^2)"), rmm * c, rmm * s, 0.15);
            info(QStringLiteral("Lamé: u_r(%1 mm) %2 m, exact %3 m").arg(rmm).arg(got).arg(ur(r)));
            QVERIFY2(std::abs(got - ur(r)) < 5e-3 * ur(r), qPrintable(QStringLiteral("r %1 mm: u_r %2 m, Lamé %3 m").arg(rmm).arg(got).arg(ur(r))));
        }
        // The hoop and radial stresses at r = 1.5 mm, 0.3 rad round: the
        // stress turned into r and θ there.
        const QString sr = QStringLiteral("solid.sx*%1 + solid.sy*%2 + 2*solid.sxy*%3").arg(c * c).arg(s * s).arg(s * c);
        const QString st = QStringLiteral("solid.sx*%1 + solid.sy*%2 - 2*solid.sxy*%3").arg(s * s).arg(c * c).arg(s * c);
        const double hoop = valueAt(sv.s(), st, 1.5 * c, 1.5 * s, 0.15);
        info(QStringLiteral("Lamé: σθ %1 Pa, σr %2 Pa").arg(hoop).arg(valueAt(sv.s(), sr, 1.5 * c, 1.5 * s, 0.15)));
        const double want = k * (1 + b * b / (1.5e-3 * 1.5e-3));
        QVERIFY2(std::abs(hoop - want) < 5e-3 * want, qPrintable(QStringLiteral("σθ %1 Pa, Lamé %2 Pa").arg(hoop).arg(want)));
        const double radial = valueAt(sv.s(), sr, 1.5 * c, 1.5 * s, 0.15);
        const double wantR = k * (1 - b * b / (1.5e-3 * 1.5e-3));
        QVERIFY2(std::abs(radial - wantR) < 1e-2 * std::abs(wantR), qPrintable(QStringLiteral("σr %1 Pa, Lamé %2 Pa").arg(radial).arg(wantR)));
        // Plane strain: σz = ν (σr + σθ).
        const double sz = valueAt(sv.s(), QStringLiteral("solid.sz"), 1.5 * c, 1.5 * s, 0.15);
        QVERIFY2(std::abs(sz - nu * (want + wantR)) < 1e-2 * std::abs(nu * (want + wantR)), qPrintable(QString::number(sz)));
    }

    // A solid cylinder pressed all round (a quarter, on rollers), and a cube
    // pressed on three faces: plane strain's u_r = -p (1 + ν)(1 - 2ν) r / E
    // on the arc and -p (1 - 2ν)/E each way in the cube - each face's
    // outward normal, on whichever of its triangle's edges a wall lies.
    void pressureOnEveryWall()
    {
        const double E = 100e9, nu = 0.3, p = 1e8;
        Model m = model3d(0.12);
        addCylinder(m, QStringLiteral("rod"), 1, 0.3);
        addBox(m, QStringLiteral("quadrant"), 0, 0, 0, 2, 2, 0.3);
        Node q = m.make(QStringLiteral("intersection"));
        q.label = QStringLiteral("quarter");
        q.props.insert(QStringLiteral("input"), QJsonArray{QStringLiteral("rod"), QStringLiteral("quadrant")});
        m.add(m.geometry().tag, q);
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("100[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
        // (Pressed first everywhere, the planes then rollers over it.)
        addFeature(m, solid, QStringLiteral("solid/load"), rule(R"({"exterior": true})"),
                   {{QStringLiteral("kind"), QStringLiteral("pressure")}, {QStringLiteral("p"), QStringLiteral("100[MPa]")}});
        for (const auto& n : {QJsonArray{0.0, 0.0, 1.0}, QJsonArray{0.0, 0.0, -1.0}, QJsonArray{-1.0, 0.0, 0.0}, QJsonArray{0.0, -1.0, 0.0}})
            addFeature(m, solid, QStringLiteral("solid/roller"), QJsonObject{{QStringLiteral("normal"), n}});
        Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        for (double a : {0.1, 0.5, 0.8, 1.2, 1.5}) {
            const double r = 0.97, x = r * std::cos(a), y = r * std::sin(a);
            const double got = valueAt(sv.s(), QStringLiteral("solid.u*x/sqrt(x^2+y^2) + solid.v*y/sqrt(x^2+y^2)"), x, y, 0.15);
            const double want = -p * (1 + nu) * (1 - 2 * nu) * r * 1e-3 / E;
            QVERIFY2(std::abs(got - want) < 2e-3 * std::abs(want), qPrintable(QStringLiteral("θ %1: u_r %2 m, %3 m").arg(a).arg(got).arg(want)));
        }
        Model c = model3d(0.3);
        addBox(c, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        const QString s2 = addSolid(c, 1, {{QStringLiteral("E"), QStringLiteral("100[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
        for (const char* side : {"right", "back", "top"})
            addFeature(c, s2, QStringLiteral("solid/load"), ofSide(QStringLiteral("cube"), QString::fromLatin1(side)),
                       {{QStringLiteral("kind"), QStringLiteral("pressure")}, {QStringLiteral("p"), QStringLiteral("100[MPa]")}});
        for (const char* side : {"left", "front", "bottom"})
            addFeature(c, s2, QStringLiteral("solid/roller"), ofSide(QStringLiteral("cube"), QString::fromLatin1(side)));
        sv = solve(c);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const double strain = -p * (1 - 2 * nu) / E;
        for (const char* v : {"solid.ex", "solid.ey", "solid.ez"}) {
            const double got = valueAt(sv.s(), QString::fromLatin1(v), 0.3, 0.6, 0.4);
            QVERIFY2(std::abs(got - strain) < 1e-9 * std::abs(strain), qPrintable(QStringLiteral("%1 %2, %3").arg(QString::fromLatin1(v)).arg(got).arg(strain)));
        }
    }

    // What cannot be applied is refused, and why: a load reading a field not
    // solved on the solid's side of its face (a push by the field in an air
    // gap: it was passed over, the solid left unbent without a word), or
    // inside it; a value no finite number; a feature of the plane's alone
    // (an Electrostatic Force: the same). Whichever way it is solved.
    void aLoadNotAppliedIsSaid()
    {
        // A beam over a gap, 5 V between its underside and the plate 2 mm
        // below: es solved in the gap, or in both.
        const auto model = [](const QString& in, const QString& type, const QJsonObject& props) {
            Model m = model3d(2);
            addBox(m, QStringLiteral("gap"), 0, 0, 0, 10, 2, 2);
            addBox(m, QStringLiteral("beam"), 0, 0, 2, 10, 2, 1);
            addMaterial(m, QStringLiteral("stuff"), {{QStringLiteral("epsilonr"), QStringLiteral("1")}}, rule(R"({"all": true})"));
            Node es = m.make(QStringLiteral("electrostatics"));
            es.props.insert(QStringLiteral("selection"), in.isEmpty() ? rule(R"({"all": true})") : objects(in));
            const QString e = es.tag;
            m.add(m.component().tag, es);
            addFeature(m, e, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("gap"), QStringLiteral("bottom")));
            addFeature(m, e, QStringLiteral("electrostatics/potential"), in.isEmpty() ? ofSide(QStringLiteral("beam"), QStringLiteral("top"))
                                                                                      : ofSide(QStringLiteral("gap"), QStringLiteral("top")),
                       {{QStringLiteral("V0"), QStringLiteral("5[V]")}});
            const QString solid = addSolid(m, 1, {{QStringLiteral("E"), QStringLiteral("160[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.2")},
                                                  {QStringLiteral("rho"), QStringLiteral("2330[kg/m^3]")}});
            m.find(solid)->props.insert(QStringLiteral("selection"), objects(QStringLiteral("beam")));
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            if (type == QLatin1String("solid/bodyload")) addFeature(m, solid, type, rule(R"({"all": true})"), props);
            else if (!type.isEmpty()) addFeature(m, solid, type, ofSide(QStringLiteral("beam"), QStringLiteral("bottom")), props);
            return m;
        };
        const auto has = [](const QString& text, const QStringList& parts) {
            return std::all_of(parts.begin(), parts.end(), [&text](const QString& p) { return text.contains(p); });
        };
        const QString load = QStringLiteral("solid/load"), body = QStringLiteral("solid/bodyload"), gap = QStringLiteral("gap");
        const QJsonObject pull{{QStringLiteral("Fz"), QStringLiteral("-eps0/2*es.normE^2")}};
        const QJsonObject press{{QStringLiteral("kind"), QStringLiteral("pressure")}, {QStringLiteral("p"), QStringLiteral("-eps0/2*es.normE^2")}};
        // At rest: by its force, its pressure, inside it.
        Solved sv = solve(model(gap, load, pull));
        QVERIFY2(has(sv.error, {QStringLiteral("Boundary Load cannot be applied"), QStringLiteral("es.normE"), QStringLiteral("2 (beam)"),
                                QStringLiteral("where es is not solved")}),
                 qPrintable(why(sv)));
        sv = solve(model(gap, load, press));
        QVERIFY2(has(sv.error, {QStringLiteral("Boundary Load cannot be applied"), QStringLiteral("es.normE")}), qPrintable(why(sv)));
        sv = solve(model(gap, body, {{QStringLiteral("fy"), QStringLiteral("eps0*es.normE^2/1[m]")}}));
        QVERIFY2(has(sv.error, {QStringLiteral("Body Load cannot be applied"), QStringLiteral("es.normE in domain 2 (beam), where es is not solved")}),
                 qPrintable(why(sv)));
        // No finite number: the root of less than nought over half the face.
        sv = solve(model(gap, load, {{QStringLiteral("Fx"), QStringLiteral("1[Pa]*sqrt((x - 5[mm])/1[mm])")}}));
        QVERIFY2(has(sv.error, {QStringLiteral("Boundary Load cannot be applied: it is no finite number on face")}), qPrintable(why(sv)));
        sv = solve(model(gap, body, {{QStringLiteral("fx"), QStringLiteral("1[N/m^3]*sqrt((x - 5[mm])/1[mm])")}}));
        QVERIFY2(has(sv.error, {QStringLiteral("Body Load cannot be applied: it is no finite number in domain 2 (beam)")}), qPrintable(why(sv)));
        // Large deformation, plasticity and a frequency the same.
        Model large = model(gap, load, pull);
        for (Node& c : large.component().children)
            if (c.type == QLatin1String("solid")) c.props.insert(QStringLiteral("large"), true);
        sv = solve(large);
        QVERIFY2(sv.error.contains(QLatin1String("cannot be applied")), qPrintable(why(sv)));
        Model plastic = model(gap, load, pull);
        for (Node& c : plastic.component().children)
            if (c.type == QLatin1String("solid"))
                for (Node& f : c.children)
                    if (f.type == QLatin1String("solid/elastic")) f.props.insert(QStringLiteral("plastic"), true);
        sv = solve(plastic);
        QVERIFY2(sv.error.contains(QLatin1String("cannot be applied")), qPrintable(why(sv)));
        Model harmonic = model(gap, load, pull);
        for (Node& c : harmonic.root.children)
            if (c.type == QLatin1String("study")) {
                Node fr = harmonic.make(QStringLiteral("frequency"));
                fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("100[Hz]"));
                c.children.push_back(fr);
                break;
            }
        stationary(harmonic).props.insert(QStringLiteral("physics"), QJsonArray{QStringLiteral("es")});
        sv = solve(harmonic);
        QVERIFY2(sv.error.contains(QLatin1String("cannot be applied")), qPrintable(why(sv)));
        // Read where it is solved, it is applied: uniform through both, E is
        // 5 V over 3 mm, the pull ε0 E²/2 over 20 mm².
        sv = solve(model(QString(), load, pull));
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const double want = 8.8541878188e-12 / 2 * std::pow(5 / 3e-3, 2) * 20e-6;
        const double got = global(sv.s(), QStringLiteral("solid.Rz"));
        QVERIFY2(std::abs(got - want) < 1e-6 * want, qPrintable(QStringLiteral("%1 N, %2 N").arg(got).arg(want)));
        // A field solved there, but the root of less than nought over half
        // the face: no finite number - not blamed on the field.
        sv = solve(model(QString(), load, {{QStringLiteral("Fx"), QStringLiteral("1[Pa]*sqrt(es.V/1[V]*(x - 5[mm])/1[mm])")}}));
        QVERIFY2(sv.error.contains(QLatin1String("Boundary Load cannot be applied: it is no finite number on face")) && !sv.error.contains(QLatin1String("not solved")),
                 qPrintable(why(sv)));
        // An Electrostatic Force, as a file may have it: refused - let off
        // where it is disabled.
        Model force = model(gap, QString(), {});
        for (Node& c : force.component().children)
            if (c.type == QLatin1String("solid")) {
                Node f = force.make(QStringLiteral("solid/esforce"));
                f.props.insert(QStringLiteral("selection"), ofSide(QStringLiteral("beam"), QStringLiteral("bottom")));
                c.children.push_back(f);
            }
        sv = solve(force);
        QVERIFY2(has(sv.error, {QStringLiteral("Electrostatic Force is a 2D model's, not solved in 3D")}), qPrintable(why(sv)));
        for (Node& c : force.component().children)
            for (Node& f : c.children)
                if (f.type == QLatin1String("solid/esforce")) f.enabled = false;
        sv = solve(force);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    }

    // A free bar warmed 100 K, held only on three planes of symmetry by
    // rollers: its far corner moves α ΔT (L, W, H), exactly at order 1, with
    // no stress. Its weight on a fixed base: the base's reaction ρ g V.
    void thermalExpansionAndWeight()
    {
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 4, 1, 1);
        const QString solid = addSolid(m, 1, {{QStringLiteral("E"), QStringLiteral("70[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.33")},
                                              {QStringLiteral("thermal"), true}, {QStringLiteral("alpha"), QStringLiteral("2.3e-5[1/K]")},
                                              {QStringLiteral("T"), QStringLiteral("400[K]")}, {QStringLiteral("Tref"), QStringLiteral("300[K]")}});
        for (const char* side : {"left", "front", "bottom"})
            addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("bar"), QString::fromLatin1(side)));
        Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const double strain = 2.3e-5 * 100;
        const double u = valueAt(sv.s(), QStringLiteral("solid.u"), 4, 1, 1), v = valueAt(sv.s(), QStringLiteral("solid.v"), 4, 1, 1),
                     w = valueAt(sv.s(), QStringLiteral("solid.w"), 4, 1, 1);
        QVERIFY2(std::abs(u - strain * 4e-3) < 1e-12 && std::abs(v - strain * 1e-3) < 1e-12 && std::abs(w - strain * 1e-3) < 1e-12,
                 qPrintable(QStringLiteral("%1, %2, %3 m").arg(u).arg(v).arg(w)));
        // (Its nodes' values of each component, as the view colours them.)
        const std::vector<double> nu = nodalValues(sv.s(), Expression::compile(QStringLiteral("solid.u"), sv.s().scope()));
        const std::vector<double> nv = nodalValues(sv.s(), Expression::compile(QStringLiteral("solid.v"), sv.s().scope()));
        QVERIFY2(std::abs(*std::max_element(nu.begin(), nu.end()) - strain * 4e-3) < 1e-12, "nodal u");
        QVERIFY2(std::abs(*std::max_element(nv.begin(), nv.end()) - strain * 1e-3) < 1e-12, "nodal v");
        const double mises = valueAt(sv.s(), QStringLiteral("solid.mises"), 2.2, 0.4, 0.7);
        QVERIFY2(std::abs(mises) < 1e-6 * 70e9 * strain, qPrintable(QString::number(mises)));
        QVERIFY2(std::abs(global(sv.s(), QStringLiteral("solid.dmax")) - strain * std::sqrt(18.0) * 1e-3) < 1e-12, qPrintable(QString::number(global(sv.s(), QStringLiteral("solid.dmax")))));

        // Its weight: ρ g along -z, the base fixed - the reaction ρ g V up.
        Model w8 = model3d(0.5);
        addBox(w8, QStringLiteral("block"), 0, 0, 0, 2, 1, 1);
        const QString s2 = addSolid(w8, 2, {{QStringLiteral("E"), QStringLiteral("70[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.33")}});
        addFeature(w8, s2, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("block"), QStringLiteral("bottom")));
        addFeature(w8, s2, QStringLiteral("solid/bodyload"), rule(R"({"all": true})"), {{QStringLiteral("fz"), QStringLiteral("-2700[kg/m^3]*g_const")}});
        sv = solve(w8);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const double weight = 2700 * 9.80665 * 2e-9;
        QVERIFY2(std::abs(global(sv.s(), QStringLiteral("solid.Rz")) - weight) < 1e-9 * weight,
                 qPrintable(QStringLiteral("%1 N, ρ g V %2 N").arg(global(sv.s(), QStringLiteral("solid.Rz"))).arg(weight)));
    }

    // A bimetal strip - two layers 0.5 mm thick alike in E, α 1e-5 and
    // 2e-5 per K - warmed 50 K by a heat physics, clamped at one end: its
    // curvature Timoshenko's (1925), 1.5 Δα ΔT / h for equal layers, its tip
    // κ L²/2 - heat and solid solved in turn, the solid reading ht.T.
    void bimetalStrip()
    {
        const double L = 20e-3, h = 1e-3, dAlpha = 1e-5, dT = 50;
        const double kappa = 1.5 * dAlpha * dT / h;
        Model m = model3d(slowBuild() ? 1.0 : 0.5);
        addBox(m, QStringLiteral("low"), 0, 0, 0, 20, 1, 0.5);
        addBox(m, QStringLiteral("high"), 0, 0, 0.5, 20, 1, 0.5);
        zDivisions(m, QStringLiteral("low"), 2);
        zDivisions(m, QStringLiteral("high"), 2);
        Node ht = m.make(QStringLiteral("heat"));
        ht.props.insert(QStringLiteral("order"), QStringLiteral("1"));
        const QString heat = ht.tag;
        m.add(m.component().tag, ht);
        for (Node& c : m.find(heat)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("k"), QStringLiteral("100[W/(m*K)]"));
            }
        addFeature(m, heat, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"), {{QStringLiteral("T0"), QStringLiteral("343.15[K]")}});
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("100[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                              {QStringLiteral("thermal"), true}, {QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]")},
                                              {QStringLiteral("T"), QStringLiteral("ht.T")}, {QStringLiteral("Tref"), QStringLiteral("293.15[K]")}});
        elastic(m, solid)->props.insert(QStringLiteral("selection"), objects(QStringLiteral("low")));
        Node top = m.make(QStringLiteral("solid/elastic"));
        top.props = elastic(m, solid)->props;
        top.props.insert(QStringLiteral("alpha"), QStringLiteral("2e-5[1/K]"));
        top.props.insert(QStringLiteral("selection"), objects(QStringLiteral("high")));
        m.add(solid, top);
        addFeature(m, solid, QStringLiteral("solid/fixed"), boxRule(-0.01, -0.01, -0.01, 0.01, 1.01, 1.01));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        // (Warming it bends it down: the upper layer grows more.)
        const double tip = valueAt(sv.s(), QStringLiteral("solid.w"), 20, 0.5, 0.5);
        const double want = -kappa * L * L / 2;
        info(QStringLiteral("bimetal: tip %1 m, Timoshenko %2 m").arg(tip).arg(want));
        QVERIFY2(std::abs(tip - want) < 2e-2 * std::abs(want), qPrintable(QStringLiteral("tip %1 m, Timoshenko %2 m").arg(tip).arg(want)));
    }

    // Silicon's stiffness - C11 165.7, C12 63.9, C44 79.6 GPa, from its
    // material, cube along the axes - pulled along x: its strain σ / E with
    // E 1/S11, 130.1 GPa along [100]; the crystal turned 45° about the
    // wafer's normal (z), E 169.1 GPa along [110].
    void siliconAnisotropy()
    {
        const double C11 = 165.7e9, C12 = 63.9e9, C44 = 79.6e9;
        const double det = (C11 - C12) * (C11 + 2 * C12);
        const double S11 = (C11 + C12) / det, S12 = -C12 / det, S44 = 1 / C44;
        const double E100 = 1 / S11, E110 = 1 / (S11 - 0.5 * (S11 - S12 - S44 / 2));
        for (int turned : {0, 1}) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
            QJsonObject mat = {{QStringLiteral("C"), QStringLiteral("C11=165.7[GPa]; C12=63.9[GPa]; C44=79.6[GPa]; C22=165.7[GPa]; C33=165.7[GPa]; "
                                                                  "C13=63.9[GPa]; C23=63.9[GPa]; C55=79.6[GPa]; C66=79.6[GPa]")}};
            if (turned) {
                // (The wafer's normal is the plane's y: a turn about it,
                // Euler's z-x-z as 90°, 45°, -90°.)
                mat.insert(QStringLiteral("orientation"), QStringLiteral("euler"));
                mat.insert(QStringLiteral("euler_phi"), QStringLiteral("90"));
                mat.insert(QStringLiteral("euler_theta"), QStringLiteral("45"));
                mat.insert(QStringLiteral("euler_psi"), QStringLiteral("-90"));
            }
            addMaterial(m, QStringLiteral("Si"), mat, rule(R"({"all": true})"));
            const QString solid = addSolid(m, 1);
            for (const char* side : {"left", "front", "bottom"})
                addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("cube"), QString::fromLatin1(side)));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("cube"), QStringLiteral("right")), {{QStringLiteral("Fx"), QStringLiteral("100[MPa]")}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const double ex = valueAt(sv.s(), QStringLiteral("solid.ex"), 0.5, 0.5, 0.5);
            const double want = 1e8 / (turned ? E110 : E100);
            QVERIFY2(std::abs(ex - want) < 1e-6 * want, qPrintable(QStringLiteral("turned %1: εx %2, σ/E %3 (E %4 GPa)").arg(turned).arg(ex).arg(want).arg(1e-9 * 1e8 / ex)));
            // (Pulled along a direction of two-fold symmetry: no shear.)
            QVERIFY2(std::abs(valueAt(sv.s(), QStringLiteral("solid.exy"), 0.5, 0.5, 0.5)) < 1e-9 * want, "shear strain");
            // Its sides: along [001] (the wafer's normal, z) S12 σ, and along
            // [1-10] (y, turned) S12 + (S11 - S12 - S44/2)/2 - a crystal
            // turned about another axis than z has them otherwise.
            const double ey = valueAt(sv.s(), QStringLiteral("solid.ey"), 0.5, 0.5, 0.5), ez = valueAt(sv.s(), QStringLiteral("solid.ez"), 0.5, 0.5, 0.5);
            const double wantY = 1e8 * (turned ? S12 + 0.5 * (S11 - S12 - S44 / 2) : S12), wantZ = 1e8 * S12;
            QVERIFY2(std::abs(ey - wantY) < 1e-6 * std::abs(wantY) && std::abs(ez - wantZ) < 1e-6 * std::abs(wantZ),
                     qPrintable(QStringLiteral("turned %1: εy %2 (%3), εz %4 (%5)").arg(turned).arg(ey).arg(wantY).arg(ez).arg(wantZ)));
        }
    }

    // Multigrid's conjugate gradients, the six rigid-body modes its near
    // null space, give a direct solve's field to its tolerance on a
    // cantilever, in under 150 iterations (94 here: a thin beam is hard on
    // aggregation).
    void iterativeAndDirect()
    {
        std::vector<double> fields[2];
        for (int direct : {0, 1}) {
            Model m = model3d(0.25);
            addBox(m, QStringLiteral("beam"), 0, 0, 0, 6, 1, 1);
            zDivisions(m, QStringLiteral("beam"), 4);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("beam"), QStringLiteral("top")), {{QStringLiteral("Fz"), QStringLiteral("-1[MPa]")}});
            stationary(m).props.insert(QStringLiteral("solver"), direct ? QStringLiteral("direct") : QStringLiteral("iterative"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            fields[direct] = sv.s().fields().front().values;
            if (!direct) {
                const QString log = sv.s().log.join(QLatin1Char('\n'));
                info(log);
                const QRegularExpressionMatch it = QRegularExpression(QStringLiteral("multigrid: (\\d+) iterations")).match(log);
                QVERIFY2(it.hasMatch() && it.captured(1).toInt() < 150, qPrintable(log));
                QVERIFY2(!log.contains(QStringLiteral("incomplete Cholesky")), qPrintable(log));
            }
        }
        double num = 0, den = 0;
        for (std::size_t i = 0; i < fields[0].size(); ++i) {
            num += (fields[0][i] - fields[1][i]) * (fields[0][i] - fields[1][i]);
            den += fields[1][i] * fields[1][i];
        }
        QVERIFY2(std::sqrt(num / den) < 1e-6, qPrintable(QString::number(std::sqrt(num / den))));
    }

    // Uniform in z - two materials side by side, its left face fixed, its
    // right pulled and sheared, warmed along x, its top and bottom on
    // rollers -: the 2D model in plane strain on the 3D model's own plan
    // mesh, at every degree of freedom (w nought), and its strain energy and
    // reactions, to 1e-9 - at order 1 and 2.
    void planeStrainInZ()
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
            const QJsonObject propsA{{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}, {QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]")}};
            const QJsonObject propsB{{QStringLiteral("E"), QStringLiteral("70[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.33")}, {QStringLiteral("alpha"), QStringLiteral("2.3e-5[1/K]")}};
            addMaterial(m3, QStringLiteral("A"), propsA, objects(QStringLiteral("blk1")));
            addMaterial(m3, QStringLiteral("B"), propsB, objects(QStringLiteral("blk2")));
            const auto box2 = [](double x0, double y0, double x1, double y1) {
                return QJsonObject{{QStringLiteral("box"), QJsonArray{x0, y0, x1, y1}}};
            };
            addMaterial(m2, QStringLiteral("A"), propsA, box2(-0.01, -0.01, 1.01, 1.01));
            addMaterial(m2, QStringLiteral("B"), propsB, box2(0.99, -0.01, 2.01, 1.01));
            for (Model* m : {&m3, &m2}) {
                const bool three = m == &m3;
                Node p = m->make(QStringLiteral("solid"));
                p.props.insert(QStringLiteral("order"), QString::number(order));
                const QString solid = p.tag;
                m->add(m->component().tag, p);
                for (Node& c : m->find(solid)->children)
                    if (c.type == QLatin1String("solid/elastic")) {
                        c.props.insert(QStringLiteral("thermal"), true);
                        c.props.insert(QStringLiteral("T"), QStringLiteral("293.15[K] + 2e4[K/m]*x"));
                    }
                addFeature(*m, solid, QStringLiteral("solid/fixed"), three ? ofSide(QStringLiteral("blk1"), QStringLiteral("left")) : box2(-0.01, -0.01, 0.01, 1.01));
                addFeature(*m, solid, QStringLiteral("solid/load"), three ? ofSide(QStringLiteral("blk2"), QStringLiteral("right")) : box2(1.99, -0.01, 2.01, 1.01),
                           {{QStringLiteral("Fx"), QStringLiteral("50[MPa]")}, {QStringLiteral("Fy"), QStringLiteral("10[MPa]*y/1[mm]")}});
                if (three) {
                    addFeature(*m, solid, QStringLiteral("solid/roller"), QJsonObject{{QStringLiteral("normal"), QJsonArray{0.0, 0.0, 1.0}}});
                    addFeature(*m, solid, QStringLiteral("solid/roller"), QJsonObject{{QStringLiteral("normal"), QJsonArray{0.0, 0.0, -1.0}}});
                }
            }
            const Solved s3 = solve(m3);
            QVERIFY2(s3.error.isEmpty(), qPrintable(why(s3)));
            const StudyResult r2 = solveStudy(m2, evaluateParameters(m2), s3.mesh->plan, QString());
            QVERIFY2(r2.error.isEmpty() && r2.solution, qPrintable(r2.error));
            const Solution& two = *r2.solution;
            const Field3& f3 = s3.s().fields().front();
            const Field& f2 = two.fields().front();
            const int n3 = f3.space->size(), n2 = f2.space->size();
            QCOMPARE(n2, f3.space->plan().size());
            double worst = 0, scale = 0, wmax = 0;
            for (int dof = 0; dof < n3; ++dof) {
                const int pd = f3.space->origin(dof).first;
                for (int c = 0; c < 2; ++c) {
                    const double v2 = f2.values[std::size_t(c * n2 + pd)];
                    worst = std::max(worst, std::abs(f3.values[std::size_t(c * n3 + dof)] - v2));
                    scale = std::max(scale, std::abs(v2));
                }
                wmax = std::max(wmax, std::abs(f3.values[std::size_t(2 * n3 + dof)]));
            }
            QVERIFY2(worst <= 1e-9 * scale && wmax <= 1e-12 * scale, qPrintable(QStringLiteral("order %1: %2 off of %3, w %4").arg(order).arg(worst).arg(scale).arg(wmax)));
            for (const QString name : {QStringLiteral("solid.W"), QStringLiteral("solid.Rx"), QStringLiteral("solid.Ry"), QStringLiteral("solid.dmax")}) {
                const double a = global(s3.s(), name), b = two.global(name).value_or(std::nan(""));
                QVERIFY2(std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= 1e-9 * std::abs(b),
                         qPrintable(QStringLiteral("%1, order %2: 3D %3, 2D %4").arg(name).arg(order).arg(a, 0, 'g', 12).arg(b, 0, 'g', 12)));
            }
            // σz = ν (σx + σy) - E α ΔT of plane strain at a point.
            const double a = valueAt(s3.s(), QStringLiteral("solid.sz"), 0.4, 0.6, 0.25);
            PointEvaluator e2(two);
            int t = -1;
            double xi = 0, eta = 0;
            QVERIFY(Locator(*s3.mesh->plan).locate(QPointF(0.4, 0.6), &t, &xi, &eta));
            e2.moveTo(t, xi, eta);
            const double b = e2.eval(Expression::compile(QStringLiteral("solid.sz"), two.pointScope()));
            QVERIFY2(std::abs(a - b) <= 1e-6 * std::abs(b), qPrintable(QStringLiteral("σz 3D %1, 2D %2").arg(a).arg(b)));
        }
    }

    // A cantilever's natural frequencies, 10 mm by 1 mm square, steel (ν 0):
    // its first two - bending each way - Euler and Bernoulli's 1.8751² /(2π
    // L²) √(E I / (ρ A)) within 1.5 %; its next two 4.6941²'s within 5 %
    // (Timoshenko's shear and rotary inertia lower them more); then its
    // torsion, √(G J / (ρ Ip)) / (4 L), J 0.1406 a⁴ (Saint-Venant's square)
    // within 3 %, and its axial c/(4 L) within 1.5 % - each a snapshot of its
    // frequency, solid.freq.
    void cantileverModes()
    {
        const double L = 10e-3, a = 1e-3, E = 200e9, rho = 7850;
        const double I = a * a * a * a / 12, A = a * a, G = E / 2;
        const double f1 = 1.8751 * 1.8751 / (2 * M_PI * L * L) * std::sqrt(E * I / (rho * A));
        const double f2 = 4.6941 * 4.6941 / (2 * M_PI * L * L) * std::sqrt(E * I / (rho * A));
        const double ft = std::sqrt(G * 0.1406 * a * a * a * a / (rho * a * a * a * a / 6)) / (4 * L);
        const double fa = std::sqrt(E / rho) / (4 * L);
        Model m = model3d(slowBuild() ? 0.5 : 0.25);
        addBox(m, QStringLiteral("beam"), 0, 0, 0, 10, 1, 1);
        zDivisions(m, QStringLiteral("beam"), slowBuild() ? 2 : 4);
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                              {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
        addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                Node e = m.make(QStringLiteral("eigenfrequency"));
                e.props.insert(QStringLiteral("count"), 6);
                c.children.push_back(e);
            }
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        QVERIFY(s.eigen);
        QCOMPARE(s.snapshotCount(), 6);
        std::vector<double> f;
        for (int k = 0; k < 6; ++k) f.push_back(s.snapshotFrequency(k));
        const QString all = QStringLiteral("%1, %2, %3, %4, %5, %6 Hz; f1 %7, f2 %8, torsion %9, axial %10")
                                .arg(f[0]).arg(f[1]).arg(f[2]).arg(f[3]).arg(f[4]).arg(f[5]).arg(f1).arg(f2).arg(ft).arg(fa);
        QVERIFY2(std::abs(f[0] - f1) < 1.5e-2 * f1 && std::abs(f[1] - f1) < 1.5e-2 * f1, qPrintable(all));
        QVERIFY2(std::abs(f[2] - f2) < 5e-2 * f2 && std::abs(f[3] - f2) < 5e-2 * f2, qPrintable(all));
        QVERIFY2(std::abs(f[4] - ft) < 3e-2 * ft, qPrintable(all));
        QVERIFY2(std::abs(f[5] - fa) < 1.5e-2 * fa, qPrintable(all));
        // Its snapshots: the lowest selected, its globals of each.
        QCOMPARE(s.selected(), 0);
        QVERIFY(std::abs(global(s, QStringLiteral("solid.freq")) - f[0]) < 1e-9 * f[0]);
        s.select(5);
        QVERIFY(std::abs(global(s, QStringLiteral("solid.freq")) - f[5]) < 1e-9 * f[5]);
        // (The axial mode: its tip moves along x, scaled to 1.)
        QVERIFY2(std::abs(std::abs(valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5)) - 1) < 2e-2, qPrintable(QString::number(valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5))));
        info(all);
    }

    // A bar's harmonic response (a Frequency Domain step): 10 mm along x,
    // 1 mm square, E 200 GPa, ν 0 (one-dimensional exactly), ρ 7850 kg/m³ -
    // its first axial resonance c/4L at 126 kHz. Its left end fixed, 1 MPa
    // pulling its right: u(x) = σ0 sin kx / (E k cos kL), k = ω √(ρ/E), its
    // reaction -σ0 A / cos kL - below the resonance and above it, at 0 Hz
    // the static one. With a loss factor η, E (1 + jη) in both; with
    // Rayleigh's αdM and βdK, ρ (1 - jα/ω) and E (1 + jωβ). Its left end
    // shaken instead (a prescribed u0, the rest free): u0 cos k(L - x) /
    // cos kL - the held dofs' mass in the load. A domain with no density,
    // and a loss factor that is not a constant, refused.
    void harmonicResponse()
    {
        using cd = std::complex<double>;
        const double L = 10e-3, E = 200e9, rho = 7850, s0 = 1e6, A = 1e-6;
        const std::vector<double> fs = {0, 30e3, 100e3, 200e3};
        enum Drive { Pulled, Shaken };
        struct Case {
            Drive drive;
            QString damping;   // "", "loss", "rayleigh"
        };
        const double eta = 0.02, alpha = 3000, beta = 2e-8;
        auto exact = [&](const Case& c, double f, double x) {
            const double w = 2 * M_PI * f;
            cd Es = E, rs = rho;
            if (c.damping == QLatin1String("loss")) Es = E * cd(1, eta);
            if (c.damping == QLatin1String("rayleigh")) {
                Es = E * cd(1, w * beta);
                rs = rho * cd(1, -alpha / w);
            }
            const cd k = w * std::sqrt(rs / Es);
            if (c.drive == Pulled) return f == 0 ? cd(s0 * x / E) : s0 * std::sin(k * x) / (Es * k * std::cos(k * L));
            return 1e-6 * std::cos(k * (L - x)) / std::cos(k * L);
        };
        auto model = [&](const Case& c, const std::vector<double>& freqs, bool density = true) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
            zDivisions(m, QStringLiteral("bar"), 2);
            QJsonObject props{{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")}};
            props.insert(QStringLiteral("rho"), density ? QStringLiteral("7850[kg/m^3]") : QString());
            const QString solid = addSolid(m, 2, props);
            if (c.drive == Pulled) {
                addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
                addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("bar"), QStringLiteral("right")),
                           {{QStringLiteral("Fx"), QStringLiteral("1[MPa]")}});
            } else {
                addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("bar"), QStringLiteral("left")),
                           {{QStringLiteral("x"), true}, {QStringLiteral("u0"), QStringLiteral("1[um]")}});
            }
            if (c.damping == QLatin1String("loss"))
                addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("bar")),
                           {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
            else if (c.damping == QLatin1String("rayleigh"))
                addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("bar")),
                           {{QStringLiteral("kind"), QStringLiteral("rayleigh")}, {QStringLiteral("alphadM"), QStringLiteral("3000[1/s]")},
                            {QStringLiteral("betadK"), QStringLiteral("2e-8[s]")}});
            QStringList texts;
            for (double f : freqs) texts << QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& step : st.children) step.enabled = false;
                    Node fr = m.make(QStringLiteral("frequency"));
                    fr.props.insert(QStringLiteral("frequencies"), texts.join(QLatin1String(", ")));
                    st.children.push_back(fr);
                }
            return m;
        };
        for (const Case& c : {Case{Pulled, QString()}, Case{Pulled, QStringLiteral("loss")}, Case{Pulled, QStringLiteral("rayleigh")},
                              Case{Shaken, QString()}}) {
            std::vector<double> freqs = fs;
            if (c.drive == Shaken || c.damping == QLatin1String("rayleigh")) freqs.erase(freqs.begin());   // (free, or α/ω: f > 0)
            const Solved sv = solve(model(c, freqs));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            Solution3& s = sv.s();
            QCOMPARE(s.snapshotCount(), int(freqs.size()));
            for (int k = 0; k < int(freqs.size()); ++k) {
                s.select(k);
                const double f = freqs[std::size_t(k)];
                QString all;
                double worst = 0, scale = 0;
                for (double x : {2.5, 5.0, 10.0}) {
                    const cd want = exact(c, f, x * 1e-3);
                    const cd got(valueAt(s, QStringLiteral("solid.u"), x, 0.5, 0.5), valueAt(s, QStringLiteral("solid.u_im"), x, 0.5, 0.5));
                    worst = std::max(worst, std::abs(got - want));
                    scale = std::max(scale, std::abs(want));
                    all += QStringLiteral(" x %1: %2%3j against %4%5j;").arg(x).arg(got.real()).arg(QString::asprintf("%+.6g", got.imag())).arg(want.real()).arg(QString::asprintf("%+.6g", want.imag()));
                }
                const QString said = QStringLiteral("case %1/%2 at %3 Hz:%4").arg(int(c.drive)).arg(c.damping).arg(f).arg(all);
                QVERIFY2(worst < 3e-5 * scale, qPrintable(QStringLiteral("%1 (%2 of the largest)").arg(said).arg(worst / scale)));
                // (Its amplitude, the norm of both parts.)
                const double amp = valueAt(s, QStringLiteral("solid.disp"), 10, 0.5, 0.5);
                QVERIFY2(std::abs(amp - std::abs(exact(c, f, L))) < 3e-5 * scale, qPrintable(said));
                if (c.drive == Pulled) {
                    const double w = 2 * M_PI * f;
                    cd Es = E, rs = rho;
                    if (c.damping == QLatin1String("loss")) Es = E * cd(1, eta);
                    if (c.damping == QLatin1String("rayleigh")) {
                        Es = E * cd(1, w * beta);
                        rs = rho * cd(1, -alpha / w);
                    }
                    const cd R = f == 0 ? cd(-s0 * A) : -s0 * A / std::cos(w * std::sqrt(rs / Es) * L);
                    const cd gotR(global(s, QStringLiteral("solid.Rx")), f == 0 ? 0.0 : global(s, QStringLiteral("solid.Rx_im")));
                    QVERIFY2(std::abs(gotR - R) < 3e-5 * std::abs(R),
                             qPrintable(QStringLiteral("%1 reaction %2%3j against %4%5j").arg(said).arg(gotR.real()).arg(gotR.imag()).arg(R.real()).arg(R.imag())));
                }
                if (f == 0) QCOMPARE(valueAt(s, QStringLiteral("solid.u_im"), 10, 0.5, 0.5), 0.0);
                if (k == int(freqs.size()) - 1) info(said);
            }
        }
        // Refused: no density; a loss factor not a constant.
        {
            const Solved sv = solve(model(Case{Pulled, QString()}, {1e3}, false));
            QVERIFY2(sv.error.contains(QStringLiteral("no density rho")), qPrintable(sv.error));
        }
        {
            Model m = model(Case{Pulled, QStringLiteral("loss")}, {1e3});
            for (Node& c : m.find(QStringLiteral("solid"))->children)
                if (c.type == QLatin1String("solid/damping")) c.props.insert(QStringLiteral("eta"), QStringLiteral("0.01*x[1/m]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("must be a constant")), qPrintable(sv.error));
        }
    }

    // At its resonance (c/4L, a loss factor 0.02) the bar's response is a
    // quarter cycle out of phase with its load: its real parts some 1 % of
    // what moves (the review of 6328b364). Its
    // amplitude solid.disp and the peak of its von Mises over a cycle
    // solid.misespeak are the exact |σ0 cos kx / cos kL| (5e-3, a stress's
    // order); read at the phase where it moves most (largestPhase()) its
    // tip's u is its amplitude and its von Mises the peak's; at φ = 90°
    // each part is minus its imaginary part at 0; at rest misespeak is von
    // Mises.
    void harmonicAtResonance()
    {
        using cd = std::complex<double>;
        const double L = 10e-3, E = 200e9, rho = 7850, s0 = 1e6, eta = 0.02;
        const double fa = std::sqrt(E / rho) / (4 * L);
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
        zDivisions(m, QStringLiteral("bar"), 2);
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                              {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
        addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
        addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("bar"), QStringLiteral("right")), {{QStringLiteral("Fx"), QStringLiteral("1[MPa]")}});
        addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("bar")),
                   {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study")) {
                for (Node& step : st.children) step.enabled = false;
                Node fr = m.make(QStringLiteral("frequency"));
                fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("0[Hz], %1[Hz], %2[Hz]").arg(fa, 0, 'g', 17).arg(0.99 * fa, 0, 'g', 17));
                st.children.push_back(fr);
            }
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        QCOMPARE(s.snapshotCount(), 3);
        // At rest: the peak von Mises itself.
        s.select(0);
        QCOMPARE(valueAt(s, QStringLiteral("solid.misespeak"), 5, 0.5, 0.5), valueAt(s, QStringLiteral("solid.mises"), 5, 0.5, 0.5));
        s.select(1);
        const cd Es = E * cd(1, eta), k = 2 * M_PI * fa * std::sqrt(rho / Es);
        const cd tip = s0 * std::sin(k * L) / (Es * k * std::cos(k * L));
        QString said;
        for (double x : {0.5, 5.0}) {
            const double want = std::abs(s0 * std::cos(k * x * 1e-3) / std::cos(k * L));
            const double peak = valueAt(s, QStringLiteral("solid.misespeak"), x, 0.5, 0.5), real = valueAt(s, QStringLiteral("solid.mises"), x, 0.5, 0.5);
            said += QStringLiteral(" x %1 mm: peak %2 MPa against %3, von Mises of the real parts %4;").arg(x).arg(peak / 1e6).arg(want / 1e6).arg(real / 1e6);
            QVERIFY2(std::abs(peak - want) < 5e-3 * want && real < 0.05 * want, qPrintable(said));
        }
        const double amp = valueAt(s, QStringLiteral("solid.disp"), 10, 0.5, 0.5);
        QVERIFY2(std::abs(amp - std::abs(tip)) < 1e-4 * std::abs(tip), qPrintable(said));
        // At the phase where it moves most.
        const int fi = s.fieldIndex(solid);
        const double phi = largestPhase(s, fi);
        s.setPhase(phi);
        const double u = valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5), vm = valueAt(s, QStringLiteral("solid.mises"), 0.5, 0.5, 0.5);
        const double want = std::abs(s0 * std::cos(k * 0.5e-3) / std::cos(k * L));
        said += QStringLiteral(" at φ %1°: tip u %2 m against %3, von Mises %4 MPa").arg(phi * 180 / M_PI).arg(u).arg(std::abs(tip)).arg(vm / 1e6);
        QVERIFY2(std::abs(std::abs(u) - std::abs(tip)) < 1e-3 * std::abs(tip) && std::abs(vm - want) < 1e-2 * want, qPrintable(said));
        // A quarter cycle on: each part minus the imaginary part at 0.
        s.setPhase(0);
        const double im0 = valueAt(s, QStringLiteral("solid.u_im"), 10, 0.5, 0.5), re0 = valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5);
        s.setPhase(M_PI / 2);
        QVERIFY(std::abs(valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5) + im0) < 1e-12 * std::abs(im0));
        QVERIFY(std::abs(valueAt(s, QStringLiteral("solid.u_im"), 10, 0.5, 0.5) - re0) < 1e-12 * std::abs(im0) + 1e-20);
        const std::vector<double> nodal = nodalValues(s, Expression::compile(QStringLiteral("solid.u"), s.pointScope()));
        double most = 0;
        for (double v : nodal)
            if (std::isfinite(v)) most = std::max(most, std::abs(v));
        // (The largest at the nodes, beside the tip's middle: its corners
        // move a millionth more.)
        QVERIFY2(std::abs(most - std::abs(im0)) < 1e-5 * std::abs(im0), qPrintable(QStringLiteral("%1 against %2").arg(most, 0, 'g', 12).arg(im0, 0, 'g', 12)));
        s.setPhase(0);
        // A hundredth below it, some way out of phase (45°): where it moves
        // most - all its nodes', not its tip's alone: 1e-4 -, its tip's u its
        // amplitude.
        s.select(2);
        const double re2 = valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5), im2 = valueAt(s, QStringLiteral("solid.u_im"), 10, 0.5, 0.5);
        const double phi2 = largestPhase(s, fi);
        s.setPhase(phi2);
        const double u2 = valueAt(s, QStringLiteral("solid.u"), 10, 0.5, 0.5);
        s.setPhase(0);
        said += QStringLiteral("; at 0.99 fa: û %1%2j, φ %3°, u there %4").arg(re2).arg(QString::asprintf("%+.6g", im2)).arg(phi2 * 180 / M_PI).arg(u2);
        QVERIFY2(std::abs(re2) > 0.2 * std::hypot(re2, im2) && std::abs(im2) > 0.2 * std::hypot(re2, im2)
                     && std::abs(std::abs(u2) - std::hypot(re2, im2)) < 1e-4 * std::hypot(re2, im2),
                 qPrintable(said));
        info(said);
    }

    // A damped part judged by the residual it leaves against its load,
    // |r|/|b|, as a 2D solve is - refused past 0.1. harmonicAtResonance's
    // bar at its first longitudinal eigenfrequency (its sixth mode, some
    // 126 kHz), its tip there -j A/η: with a loss factor of 1e-10 right -
    // against η 1e-6's, |tip| η to 1e-4 and its phase to 0.2° (0.05° by
    // Accelerate's LDLT) -; 1e-11 accepted (|r|/|b| some 0.02, its phase
    // 0.5° off by Accelerate's); 1e-12, 1e-13 and 1e-14 refused, its
    // damping too small to bound (|r|/|b| some 0.2, 1.7 and 3: they were
    // accepted 8 %, 67 % and 99 % off). The same bar as two halves, the
    // held one alone damped: its undamped half not left out (1e-13, |r|/|b|
    // 2.7). Two bars apart in one solid, the second driven a hundredth as
    // hard at its own resonance (14th mode, some 140 kHz) beside the
    // first's heavy damping: judged by its own residual and load (1.6 at
    // 1e-13), not the whole's (0.016); at 1e-10 right. By the default
    // solver and by Eigen's LU, which rounds the resonance nearer (1.9 %
    // off at 1e-14, its |r|/|b| 20).
    void aDampedResonanceJudgedByItsResidual()
    {
        using cd = std::complex<double>;
        struct Box {
            QString label;
            double x, y, length;
            bool fixed;
            QString load, eta;   // (none: not loaded; not damped)
        };
        auto model = [](const std::vector<Box>& boxes, const QString& step, int modes) {
            Model m = model3d(0.5);
            for (const Box& bx : boxes) {
                addBox(m, bx.label, bx.x, bx.y, 0, bx.length, 1, 1);
                zDivisions(m, bx.label, 2);
            }
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            for (const Box& bx : boxes) {
                if (bx.fixed) addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(bx.label, QStringLiteral("left")));
                if (!bx.load.isEmpty()) addFeature(m, solid, QStringLiteral("solid/load"), ofSide(bx.label, QStringLiteral("right")), {{QStringLiteral("Fx"), bx.load}});
                if (!bx.eta.isEmpty())
                    addFeature(m, solid, QStringLiteral("solid/damping"), objects(bx.label), {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), bx.eta}});
            }
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& c : st.children) c.enabled = false;
                    Node e = m.make(step.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
                    if (step.isEmpty()) e.props.insert(QStringLiteral("count"), modes);
                    else e.props.insert(QStringLiteral("frequencies"), step);
                    st.children.push_back(e);
                }
            return m;
        };
        // (Each case: its boxes with η where the one judged is damped, the
        // tip read, its eigenfrequency nearest c/4L of that length, among
        // how many modes, and the loss factors accepted - right within
        // 'right' of η 1e-6's tip η, or (0) accepted alone - and refused.)
        struct Case {
            QString what;
            std::function<std::vector<Box>(const QString& eta)> boxes;
            double tipX, tipY, length;
            int modes;
            std::vector<std::pair<double, double>> accepted;
            std::vector<double> refused;
        };
        const QString mpa = QStringLiteral("1[MPa]");
        const std::vector<Case> cases{
            {QStringLiteral("the bar"),
             [&](const QString& eta) { return std::vector<Box>{{QStringLiteral("bar"), 0, 0, 10, true, mpa, eta}}; },
             10, 0.5, 10e-3, 6, {{1e-10, 1e-4}, {1e-11, 0}}, {1e-12, 1e-13, 1e-14}},
            {QStringLiteral("the bar, its held half alone damped"),
             [&](const QString& eta) {
                 return std::vector<Box>{{QStringLiteral("held"), 0, 0, 5, true, QString(), eta}, {QStringLiteral("free"), 5, 0, 5, false, mpa, QString()}};
             },
             10, 0.5, 10e-3, 6, {{1e-10, 5e-3}}, {1e-13}},
            {QStringLiteral("a bar beside one driven harder"),
             [&](const QString& eta) {
                 return std::vector<Box>{{QStringLiteral("a"), 0, 0, 10, true, mpa, QStringLiteral("0.01")},
                                         {QStringLiteral("b"), 0, 3, 9, true, QStringLiteral("10[kPa]"), eta}};
             },
             9, 3.5, 9e-3, 14, {{1e-10, 5e-3}}, {1e-13}}};
        const QByteArray before = qgetenv("QUCS_FEM_SOLVER");
        const bool had = qEnvironmentVariableIsSet("QUCS_FEM_SOLVER");
        auto restore = [&] {
            if (had) qputenv("QUCS_FEM_SOLVER", before);
            else qunsetenv("QUCS_FEM_SOLVER");
        };
        for (const char* solver : {"", "eigen"}) {
            if (*solver) qputenv("QUCS_FEM_SOLVER", solver);
            else restore();
            for (const Case& c : cases) {
                const QString by = QStringLiteral("%1 %2").arg(c.what, *solver ? QStringLiteral("by Eigen's LU") : QStringLiteral("by the default solver"));
                // (Its eigenfrequency nearest c/4L, by the same solver.)
                const double fa = std::sqrt(200e9 / 7850) / (4 * c.length);
                const Solved modes = solve(model(c.boxes(QString()), QString(), c.modes));
                if (!modes.error.isEmpty()) restore();
                QVERIFY2(modes.error.isEmpty(), qPrintable(by + QStringLiteral(": ") + why(modes)));
                double f = 0;
                for (int k = 0; k < modes.s().snapshotCount(); ++k)
                    if (std::abs(modes.s().snapshotFrequency(k) - fa) < std::abs(f - fa)) f = modes.s().snapshotFrequency(k);
                const QString at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
                QString said = QStringLiteral("%1, at %2 Hz (c/4L %3):").arg(by).arg(f, 0, 'g', 12).arg(fa, 0, 'g', 6);
                auto tipTimes = [&](double eta, QString* error) {
                    const Solved sv = solve(model(c.boxes(QString::number(eta, 'g', 17)), at, 0));
                    *error = sv.error;
                    if (!sv.error.isEmpty()) return cd(0, 0);
                    Solution3& s = sv.s();
                    s.select(0);
                    return eta * cd(valueAt(s, QStringLiteral("solid.u"), c.tipX, c.tipY, 0.5), valueAt(s, QStringLiteral("solid.u_im"), c.tipX, c.tipY, 0.5));
                };
                QString error;
                const cd ref = tipTimes(1e-6, &error);
                if (!error.isEmpty() || !(std::abs(ref) > 0)) restore();
                QVERIFY2(error.isEmpty() && std::abs(ref) > 0, qPrintable(said + QStringLiteral(" η 1e-6: ") + error));
                said += QStringLiteral(" tip η at 1e-6 %1%2j m;").arg(ref.real(), 0, 'g', 6).arg(QString::asprintf("%+.6g", ref.imag()));
                for (const auto& [eta, right] : c.accepted) {
                    const cd got = tipTimes(eta, &error);
                    const cd ratio = error.isEmpty() ? got / ref : cd(0, 0);
                    said += QStringLiteral(" at %1 |tip| η off by %2, its phase by %3°;").arg(eta).arg(std::abs(ratio) - 1, 0, 'g', 3).arg(std::arg(ratio) * 180 / M_PI, 0, 'g', 3);
                    const bool ok = error.isEmpty() && (right == 0 || (std::abs(std::abs(ratio) - 1) < right && std::abs(std::arg(ratio)) < 0.2 * M_PI / 180));
                    if (!ok) restore();
                    QVERIFY2(ok, qPrintable(said + QStringLiteral(" ") + error));
                }
                for (double eta : c.refused) {
                    tipTimes(eta, &error);
                    const bool refused = error.contains(QStringLiteral("singular to rounding")) && error.contains(QStringLiteral("at a resonance its damping is too small to bound"));
                    if (!refused) restore();
                    QVERIFY2(refused, qPrintable(said + QStringLiteral(" η %1: %2").arg(eta).arg(error.isEmpty() ? QStringLiteral("(solved)") : error)));
                }
                info(said);
            }
        }
        restore();
    }

    // A lightly damped resonance is solved: a cantilever 10 mm by 1 mm by
    // 0.2 mm, steel (ν 0.3), its free end pushed along z, a loss factor
    // 0.01, at its first eigenfrequency. The solve's residual is rounding's
    // of |A| |x|, |x| large by design (some 1e-6 of |b| here): judged
    // against |b| alone it was refused as a resonance with no damping. Its
    // tip moves a quarter cycle behind the load, the static deflection over
    // η (the first mode's share of it, some 97 %); with no damping the same
    // frequency is refused, a Damping named.
    void harmonicAtALightlyDampedResonance()
    {
        const double eta = 0.01;
        auto model = [&](const QString& step, bool damped) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("beam"), 0, 0, 0, 10, 1, 0.2);
            zDivisions(m, QStringLiteral("beam"), 2);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("beam"), QStringLiteral("right")),
                       {{QStringLiteral("Fz"), QStringLiteral("1[MPa]")}});
            if (damped)
                addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("beam")),
                           {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& c : st.children) c.enabled = false;
                    Node e = m.make(step.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
                    if (step.isEmpty()) e.props.insert(QStringLiteral("count"), 1);
                    else e.props.insert(QStringLiteral("frequencies"), step);
                    st.children.push_back(e);
                }
            return m;
        };
        const Solved modes = solve(model(QString(), false));
        QVERIFY2(modes.error.isEmpty(), qPrintable(why(modes)));
        const double f1 = modes.s().snapshotFrequency(0);
        const QString at = QStringLiteral("0[Hz], %1[Hz]").arg(f1, 0, 'g', 17);
        const Solved sv = solve(model(at, true));
        QVERIFY2(sv.error.isEmpty(), qPrintable(QStringLiteral("at f1 %1 Hz: %2").arg(f1).arg(why(sv))));
        Solution3& s = sv.s();
        QCOMPARE(s.snapshotCount(), 2);
        s.select(0);
        const double w0 = valueAt(s, QStringLiteral("solid.w"), 10, 0.5, 0.1);
        s.select(1);
        const double re = valueAt(s, QStringLiteral("solid.w"), 10, 0.5, 0.1), im = valueAt(s, QStringLiteral("solid.w_im"), 10, 0.5, 0.1);
        const QString said = QStringLiteral("f1 %1 Hz: static tip w %2 m, at f1 %3%4j m, over static/η %5")
                                 .arg(f1).arg(w0).arg(re).arg(QString::asprintf("%+.6g", im)).arg(std::hypot(re, im) / (std::abs(w0) / eta));
        QVERIFY2(w0 > 0 && std::abs(re) < 0.02 * std::abs(im) && im < 0, qPrintable(said));
        QVERIFY2(std::abs(std::hypot(re, im) / (w0 / eta) - 0.97) < 0.03, qPrintable(said));
        info(said);
        const Solved bare = solve(model(QStringLiteral("%1[Hz]").arg(f1, 0, 'g', 17), false));
        QVERIFY2(bare.error.contains(QStringLiteral("a resonance with no damping (give a Damping)")), qPrintable(bare.error));
        // Damped in part: the cantilever two blocks of 5 mm, a damping on the
        // held one or the free one alone - its mode moves both, so either
        // holds it: solved, its tip's amplitude past the static deflection's
        // ten times over; neither damped, refused. (A domain with no damping
        // once refused each.)
        auto halves = [&](const QString& step, const QString& damped) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("held"), 0, 0, 0, 5, 1, 0.2);
            addBox(m, QStringLiteral("free"), 5, 0, 0, 5, 1, 0.2);
            for (const char* b : {"held", "free"}) zDivisions(m, QString::fromLatin1(b), 2);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("held"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("free"), QStringLiteral("right")),
                       {{QStringLiteral("Fz"), QStringLiteral("1[MPa]")}});
            if (!damped.isEmpty())
                addFeature(m, solid, QStringLiteral("solid/damping"), objects(damped),
                           {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& c : st.children) c.enabled = false;
                    Node e = m.make(step.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
                    if (step.isEmpty()) e.props.insert(QStringLiteral("count"), 1);
                    else e.props.insert(QStringLiteral("frequencies"), step);
                    st.children.push_back(e);
                }
            return m;
        };
        const Solved halfModes = solve(halves(QString(), QString()));
        QVERIFY2(halfModes.error.isEmpty(), qPrintable(why(halfModes)));
        const double h1 = halfModes.s().snapshotFrequency(0);
        const QString atH1 = QStringLiteral("%1[Hz]").arg(h1, 0, 'g', 17);
        QString part;
        for (const char* damped : {"held", "free"}) {
            const Solved one = solve(halves(atH1, QString::fromLatin1(damped)));
            QVERIFY2(one.error.isEmpty(), qPrintable(QStringLiteral("the %1 block damped, at %2 Hz: %3").arg(QString::fromLatin1(damped)).arg(h1).arg(why(one))));
            const double tip = valueAt(one.s(), QStringLiteral("solid.disp"), 10, 0.5, 0.1);
            part += QStringLiteral(" the %1 block damped: tip %2 m;").arg(QString::fromLatin1(damped)).arg(tip);
            QVERIFY2(std::isfinite(tip) && tip > 10 * w0, qPrintable(part));
        }
        const Solved neither = solve(halves(atH1, QString()));
        QVERIFY2(neither.error.contains(QStringLiteral("a resonance with no damping (give a Damping)")), qPrintable(neither.error));
        info(QStringLiteral("two blocks at %1 Hz:%2").arg(h1).arg(part));
        // Two cantilevers apart in one solid, each part judged by itself: a
        // (10 mm, damped) pushed by 1 MPa, b (9 mm, not damped) by 10 kPa. At
        // b's first eigenfrequency refused - b's resonance, though a's
        // damping, driven hard, is most of the whole response's (once solved,
        // b's tip 490 m, rounding's); at a's, solved.
        auto apart = [&](const QString& step, const QString& loadB = QStringLiteral("10[kPa]")) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("a"), 0, 0, 0, 10, 1, 0.2);
            addBox(m, QStringLiteral("b"), 0, 3, 0, 9, 1, 0.2);
            for (const char* bx : {"a", "b"}) zDivisions(m, QString::fromLatin1(bx), 2);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            for (const char* bx : {"a", "b"}) addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QString::fromLatin1(bx), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("a"), QStringLiteral("right")), {{QStringLiteral("Fz"), QStringLiteral("1[MPa]")}});
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("b"), QStringLiteral("right")), {{QStringLiteral("Fz"), loadB}});
            addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("a")),
                       {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& c : st.children) c.enabled = false;
                    Node e = m.make(step.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
                    if (step.isEmpty()) e.props.insert(QStringLiteral("count"), 2);
                    else e.props.insert(QStringLiteral("frequencies"), step);
                    st.children.push_back(e);
                }
            return m;
        };
        const Solved twoModes = solve(apart(QString()));
        QVERIFY2(twoModes.error.isEmpty(), qPrintable(why(twoModes)));
        const double fa1 = twoModes.s().snapshotFrequency(0), fb1 = twoModes.s().snapshotFrequency(1);
        const Solved atB = solve(apart(QStringLiteral("%1[Hz]").arg(fb1, 0, 'g', 17)));
        QVERIFY2(atB.error.contains(QStringLiteral("a resonance with no damping (give a Damping)")),
                 qPrintable(QStringLiteral("at b's %1 Hz: %2").arg(fb1).arg(atB.error.isEmpty() ? QStringLiteral("solved, b's tip %1 m").arg(valueAt(atB.s(), QStringLiteral("solid.disp"), 9, 3.5, 0.1)) : atB.error)));
        // (b loaded a thousand-millionth of a: its rows judged against its
        // own |b|, not the whole's, which its residual would sit under.)
        const Solved atBFaint = solve(apart(QStringLiteral("%1[Hz]").arg(fb1, 0, 'g', 17), QStringLiteral("1[mPa]")));
        QVERIFY2(atBFaint.error.contains(QStringLiteral("a resonance with no damping (give a Damping)")),
                 qPrintable(QStringLiteral("b at 1 mPa: %1").arg(atBFaint.error.isEmpty() ? QStringLiteral("solved, b's tip %1 m").arg(valueAt(atBFaint.s(), QStringLiteral("solid.disp"), 9, 3.5, 0.1)) : atBFaint.error)));
        const Solved atA = solve(apart(QStringLiteral("%1[Hz]").arg(fa1, 0, 'g', 17)));
        QVERIFY2(atA.error.isEmpty(), qPrintable(QStringLiteral("at a's %1 Hz: %2").arg(fa1).arg(why(atA))));
        const double tipA = valueAt(atA.s(), QStringLiteral("solid.disp"), 10, 0.5, 0.1);
        QVERIFY2(tipA > 10 * w0, qPrintable(QStringLiteral("a's tip %1 m").arg(tipA)));
        info(QStringLiteral("two cantilevers apart: a's f1 %1 Hz (its tip %2 m), b's %3 Hz refused").arg(fa1).arg(tipA).arg(fb1));
        // Two cantilevers meeting only at the face they are both fixed at
        // share no rows, each a part of its own: a (x 0-10 mm, damped) pushed
        // by 1 MPa at its free end, b (x 10-19 mm, not damped) by 10 kPa at
        // its. At b's first eigenfrequency refused, as apart; at a's, solved.
        // (Joined through the held face's nodes, the two were judged as one
        // damped part.)
        auto backToBack = [&](const QString& step) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("a"), 0, 0, 0, 10, 1, 0.2);
            addBox(m, QStringLiteral("b"), 10, 0, 0, 9, 1, 0.2);
            for (const char* bx : {"a", "b"}) zDivisions(m, QString::fromLatin1(bx), 2);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("a"), QStringLiteral("right")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("a"), QStringLiteral("left")), {{QStringLiteral("Fz"), QStringLiteral("1[MPa]")}});
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("b"), QStringLiteral("right")), {{QStringLiteral("Fz"), QStringLiteral("10[kPa]")}});
            addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("a")),
                       {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& c : st.children) c.enabled = false;
                    Node e = m.make(step.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
                    if (step.isEmpty()) e.props.insert(QStringLiteral("count"), 2);
                    else e.props.insert(QStringLiteral("frequencies"), step);
                    st.children.push_back(e);
                }
            return m;
        };
        const Solved backModes = solve(backToBack(QString()));
        QVERIFY2(backModes.error.isEmpty(), qPrintable(why(backModes)));
        const double ga1 = backModes.s().snapshotFrequency(0), gb1 = backModes.s().snapshotFrequency(1);
        QVERIFY2(std::abs(ga1 / fa1 - 1) < 0.02 && std::abs(gb1 / fb1 - 1) < 0.02,
                 qPrintable(QStringLiteral("back to back: %1 and %2 Hz, apart %3 and %4 Hz").arg(ga1).arg(gb1).arg(fa1).arg(fb1)));
        const Solved backAtB = solve(backToBack(QStringLiteral("%1[Hz]").arg(gb1, 0, 'g', 17)));
        QVERIFY2(backAtB.error.contains(QStringLiteral("a resonance with no damping (give a Damping)")),
                 qPrintable(QStringLiteral("back to back at b's %1 Hz: %2")
                                .arg(gb1)
                                .arg(backAtB.error.isEmpty() ? QStringLiteral("solved, b's tip %1 m").arg(valueAt(backAtB.s(), QStringLiteral("solid.disp"), 19, 0.5, 0.1))
                                                             : backAtB.error)));
        const Solved backAtA = solve(backToBack(QStringLiteral("%1[Hz]").arg(ga1, 0, 'g', 17)));
        QVERIFY2(backAtA.error.isEmpty(), qPrintable(QStringLiteral("back to back at a's %1 Hz: %2").arg(ga1).arg(why(backAtA))));
        // A plate one layer thick on its held floor: each prism's first node
        // is a corner of its bottom, held, so an element marks its part
        // undamped through a node it solves for. Sheared by 10 kPa along x
        // on its top, no damping: refused at its first eigenfrequency; with
        // a loss factor of 1e-3, solved. (Marked through its first node,
        // held or not, the plate was never undamped, judged against 10 %
        // and solved, its top's end 0.09 m.)
        auto plate = [&](const QString& step, bool damped) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("p"), 0, 0, 0, 10, 1, 0.2);
            zDivisions(m, QStringLiteral("p"), 1);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("p"), QStringLiteral("bottom")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("p"), QStringLiteral("top")), {{QStringLiteral("Fx"), QStringLiteral("10[kPa]")}});
            if (damped)
                addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("p")),
                           {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QStringLiteral("1e-3")}});
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study")) {
                    for (Node& c : st.children) c.enabled = false;
                    Node e = m.make(step.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
                    if (step.isEmpty()) e.props.insert(QStringLiteral("count"), 1);
                    else e.props.insert(QStringLiteral("frequencies"), step);
                    st.children.push_back(e);
                }
            return m;
        };
        const Solved plateModes = solve(plate(QString(), false));
        QVERIFY2(plateModes.error.isEmpty(), qPrintable(why(plateModes)));
        const double p1 = plateModes.s().snapshotFrequency(0);
        const QString atP1 = QStringLiteral("%1[Hz]").arg(p1, 0, 'g', 17);
        const Solved plateBare = solve(plate(atP1, false));
        QVERIFY2(plateBare.error.contains(QStringLiteral("a resonance with no damping (give a Damping)")),
                 qPrintable(QStringLiteral("the plate at %1 Hz: %2")
                                .arg(p1)
                                .arg(plateBare.error.isEmpty() ? QStringLiteral("solved, its top's end %1 m").arg(valueAt(plateBare.s(), QStringLiteral("solid.disp"), 10, 0.5, 0.2))
                                                               : plateBare.error)));
        const Solved plateDamped = solve(plate(atP1, true));
        QVERIFY2(plateDamped.error.isEmpty(), qPrintable(QStringLiteral("the plate damped at %1 Hz: %2").arg(p1).arg(why(plateDamped))));
        info(QStringLiteral("a plate one layer thick: refused at %1 Hz, solved damped").arg(p1));
    }

    // A response's stress leaves the thermal strain out: a bar 10 mm by 1
    // mm square, ν 0, warmed 100 K (α 1e-5) - static, no amplitude, so no
    // part of its load -, fixed at x = 0 and pulled by 1 MPa at its end, a
    // loss factor 0.02, at 5 kHz: σx the elastic stress E ε, σ0 cos kx /
    // cos kL over 1 + jη (the loss's jη E ε is not in a solid's stress), its
    // real part at the phase 0 and minus its imaginary part a quarter cycle
    // on; its pressure -σx/3. (The real part took the strain away: -199
    // MPa.)
    void harmonicStressWithoutTheThermalStrain()
    {
        using cd = std::complex<double>;
        const double L = 10e-3, E = 200e9, rho = 7850, s0 = 1e6, eta = 0.02, f = 5e3;
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
        zDivisions(m, QStringLiteral("bar"), 2);
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                              {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}, {QStringLiteral("thermal"), true},
                                              {QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]")}, {QStringLiteral("T"), QStringLiteral("393.15[K]")},
                                              {QStringLiteral("Tref"), QStringLiteral("293.15[K]")}});
        addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
        addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("bar"), QStringLiteral("right")), {{QStringLiteral("Fx"), QStringLiteral("1[MPa]")}});
        addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("bar")),
                   {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), QString::number(eta)}});
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study")) {
                for (Node& step : st.children) step.enabled = false;
                Node fr = m.make(QStringLiteral("frequency"));
                fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("5[kHz]"));
                st.children.push_back(fr);
            }
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        const cd Es = E * cd(1, eta), k = 2 * M_PI * f * std::sqrt(rho / Es);
        const cd want = s0 * std::cos(k * 5e-3) / std::cos(k * L) / cd(1, eta);
        const double sx = valueAt(s, QStringLiteral("solid.sx"), 5, 0.5, 0.5), p = valueAt(s, QStringLiteral("solid.p"), 5, 0.5, 0.5);
        s.setPhase(M_PI / 2);
        const double sx90 = valueAt(s, QStringLiteral("solid.sx"), 5, 0.5, 0.5), sy90 = valueAt(s, QStringLiteral("solid.sy"), 5, 0.5, 0.5);
        s.setPhase(0);
        const QString said = QStringLiteral("sx %1 Pa, p %2 Pa, at 90° sx %3 Pa and sy %4 Pa; σ0 cos kx / cos kL / (1 + jη) %5%6j Pa")
                                 .arg(sx).arg(p).arg(sx90).arg(sy90).arg(want.real()).arg(QString::asprintf("%+.6g", want.imag()));
        QVERIFY2(std::abs(sx - want.real()) < 1e-3 * std::abs(want) && std::abs(p + want.real() / 3) < 1e-3 * std::abs(want), qPrintable(said));
        QVERIFY2(std::abs(sx90 + want.imag()) < 1e-3 * std::abs(want) && std::abs(sy90) < 1e-3 * std::abs(want), qPrintable(said));
        info(said);
    }

    // A piezoelectric response's stress at its phase: the block of
    // piezoelectricBlock() given a density, at 1 kHz - far below its
    // resonance it grows as at rest, -e33 V / C33, and its stress is
    // nought at the phase 0 and a quarter cycle on (its piezoelectric
    // stress, the drive, turned with the displacement: taken whole from the
    // real part at every phase, it read -e33 V/h there).
    void harmonicPiezoelectricStressAtItsPhase()
    {
        const double e33 = 15, C33 = 100e9, V = 10, h = 1e-3;
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("pzt"), 0, 0, 0, 1, 1, 1);
        Node es = m.make(QStringLiteral("electrostatics"));
        es.props.insert(QStringLiteral("order"), QStringLiteral("1"));
        const QString et = es.tag;
        m.add(m.component().tag, es);
        for (Node& c : m.find(et)->children)
            if (c.type == QLatin1String("electrostatics/charge")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("epsilonr"), QStringLiteral("1000"));
            }
        addFeature(m, et, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("pzt"), QStringLiteral("bottom")));
        addFeature(m, et, QStringLiteral("electrostatics/terminal"), ofSide(QStringLiteral("pzt"), QStringLiteral("top")),
                   {{QStringLiteral("name"), QStringLiteral("top")}, {QStringLiteral("V0"), QStringLiteral("10[V]")}});
        const QString solid = addSolid(m, 1, {{QStringLiteral("E"), QStringLiteral("100[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                              {QStringLiteral("rho"), QStringLiteral("7500[kg/m^3]")}});
        for (const char* side : {"left", "front", "bottom"})
            addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("pzt"), QString::fromLatin1(side)));
        addFeature(m, solid, QStringLiteral("solid/piezo"), rule(R"({"all": true})"),
                   {{QStringLiteral("es"), QJsonArray{et}}, {QStringLiteral("source"), QStringLiteral("user")}, {QStringLiteral("e"), QStringLiteral("e33=15[C/m^2]")}});
        for (Node& st : m.root.children)
            if (st.type == QLatin1String("study")) {
                for (Node& step : st.children)
                    if (step.type != QLatin1String("stationary")) step.enabled = false;
                Node fr = m.make(QStringLiteral("frequency"));
                fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("1[kHz]"));
                st.children.push_back(fr);
            }
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        const double wantW = -e33 * V / C33, drive = e33 * V / h;
        const double w = valueAt(s, QStringLiteral("solid.w"), 0.5, 0.5, 1), sz = valueAt(s, QStringLiteral("solid.sz"), 0.5, 0.5, 0.5);
        s.setPhase(M_PI / 2);
        const double sz90 = valueAt(s, QStringLiteral("solid.sz"), 0.5, 0.5, 0.5), mises90 = valueAt(s, QStringLiteral("solid.mises"), 0.5, 0.5, 0.5);
        // (Its peak over a cycle reads both parts: at 90° and at 45° nought
        // too - the imaginary part's drive, SP sin φ, left out or turned
        // round, read half e33 V/h or all of it there.)
        const double peak90 = valueAt(s, QStringLiteral("solid.misespeak"), 0.5, 0.5, 0.5);
        s.setPhase(M_PI / 4);
        const double peak45 = valueAt(s, QStringLiteral("solid.misespeak"), 0.5, 0.5, 0.5);
        s.setPhase(0);
        const QString said = QStringLiteral("top w %1 m (-e33 V / C33 %2 m), sz %3 Pa, at 90° sz %4 Pa and von Mises %5 Pa, its peak %6 Pa, at 45° %7 Pa; e33 V/h %8 Pa")
                                 .arg(w).arg(wantW).arg(sz).arg(sz90).arg(mises90).arg(peak90).arg(peak45).arg(drive);
        QVERIFY2(std::abs(w - wantW) < 1e-4 * std::abs(wantW), qPrintable(said));
        QVERIFY2(std::abs(sz) < 1e-3 * drive && std::abs(sz90) < 1e-3 * drive && mises90 < 1e-3 * drive, qPrintable(said));
        QVERIFY2(peak90 < 1e-3 * drive && peak45 < 1e-3 * drive, qPrintable(said));
        info(said);
    }

    // A free block's modes, not prestressed: its six rigid motions at 0 Hz
    // (ω² a hair either side of nought, rounding's), its seventh elastic -
    // none said buckled (four were, ω² some -0.1 s⁻² against 1e11). A warmed
    // cantilever's mode: its stress C ε of the shape alone, as the same
    // cantilever's unwarmed (the static thermal strain is none of a mode's).
    void modesOfAFreeAndOfAWarmedSolid()
    {
        auto model = [](bool free, bool warmed, int count) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("block"), 0, 0, 0, 10, 1, 1);
            zDivisions(m, QStringLiteral("block"), 2);
            QJsonObject props{{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                              {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}};
            if (warmed) {
                props.insert(QStringLiteral("thermal"), true);
                props.insert(QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]"));
                props.insert(QStringLiteral("T"), QStringLiteral("393.15[K]"));
                props.insert(QStringLiteral("Tref"), QStringLiteral("293.15[K]"));
            }
            const QString solid = addSolid(m, 2, props);
            if (!free) addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("block"), QStringLiteral("left")));
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    Node e = m.make(QStringLiteral("eigenfrequency"));
                    e.props.insert(QStringLiteral("count"), count);
                    c.children.push_back(e);
                }
            return m;
        };
        {
            const Solved sv = solve(model(true, false, 8));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            Solution3& s = sv.s();
            QCOMPARE(s.snapshotCount(), 8);
            QString all;
            for (int k = 0; k < 8; ++k) all += QStringLiteral(" %1").arg(s.snapshotFrequency(k));
            const double f7 = s.snapshotFrequency(6);
            for (int k = 0; k < 6; ++k) QVERIFY2(s.snapshotFrequency(k) < 1e-4 * f7, qPrintable(all));
            QVERIFY2(f7 > 1e3, qPrintable(all));
            const QString said = sv.r.warnings.join(QLatin1Char(' '));
            QVERIFY2(!said.contains(QStringLiteral("buckled")), qPrintable(said));
            info(QStringLiteral("free block:%1 Hz").arg(all));
        }
        {
            const Solved cold = solve(model(false, false, 1)), warm = solve(model(false, true, 1));
            QVERIFY2(cold.error.isEmpty() && warm.error.isEmpty(), qPrintable(why(cold) + why(warm)));
            QString said;
            for (const char* name : {"solid.sx", "solid.sz", "solid.mises", "solid.p"}) {
                const double a = valueAt(cold.s(), QString::fromLatin1(name), 2, 0.5, 0.9), b = valueAt(warm.s(), QString::fromLatin1(name), 2, 0.5, 0.9);
                said += QStringLiteral(" %1 %2 against %3;").arg(QString::fromLatin1(name)).arg(b).arg(a);
                QVERIFY2(std::abs(a - b) <= 1e-9 * std::abs(valueAt(cold.s(), QStringLiteral("solid.mises"), 2, 0.5, 0.9)), qPrintable(said));
            }
            info(QStringLiteral("a warmed cantilever's mode:%1").arg(said));
        }
    }

    // A step after an Eigenfrequency step is not a mode's: a bar 10 mm by 1
    // mm square held at both ends, ν 0, warmed 100 K (α 1e-5). Its modes,
    // then at rest: σx -E α ΔT (-200 MPa) there, its mode's stress its
    // shape's again once that snapshot is selected. Its modes, then its
    // modes prestressed: the second's lowest that of a prestressed step
    // alone, below the unstressed (the thermal stress compressing it). A
    // study's flag that it had found modes once took both for modes' - no
    // thermal stress at rest, none in the prestress.
    void stepsAfterAnEigenfrequencyStep()
    {
        auto model = [](const QList<QPair<QString, bool>>& steps, bool warmed) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
            zDivisions(m, QStringLiteral("bar"), 2);
            QJsonObject props{{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                              {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}};
            if (warmed) {
                props.insert(QStringLiteral("thermal"), true);
                props.insert(QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]"));
                props.insert(QStringLiteral("T"), QStringLiteral("393.15[K]"));
                props.insert(QStringLiteral("Tref"), QStringLiteral("293.15[K]"));
            }
            const QString solid = addSolid(m, 2, props);
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("right")));
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    for (const auto& [type, prestress] : steps) {
                        Node e = m.make(type);
                        if (type == QLatin1String("eigenfrequency")) {
                            e.props.insert(QStringLiteral("count"), 1);
                            if (prestress) e.props.insert(QStringLiteral("prestress"), true);
                        }
                        c.children.push_back(e);
                    }
                }
            return m;
        };
        const QString eigen = QStringLiteral("eigenfrequency"), rest = QStringLiteral("stationary");
        {
            const Solved sv = solve(model({{eigen, false}, {rest, false}}, true));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            Solution3& s = sv.s();
            QCOMPARE(s.snapshotCount(), 2);
            // (Shown at the end: the step at rest's, the last; labelled a mode
            // only where it is one.)
            QCOMPARE(s.selected(), 1);
            const std::vector<Instance3> each = instances3(Solutions3{sv.r.solution}, true);
            QCOMPARE(int(each.size()), 2);
            QVERIFY2(each[0].label.contains(QStringLiteral("mode 1")) && !each[1].label.contains(QStringLiteral("mode")),
                     qPrintable(each[0].label + QStringLiteral(" | ") + each[1].label));
            const Solved alone = solve(model({{eigen, false}}, true));
            QVERIFY2(alone.error.isEmpty(), qPrintable(why(alone)));
            const double modeSx = valueAt(alone.s(), QStringLiteral("solid.sx"), 2, 0.5, 0.9);
            s.select(1);
            const double sx = valueAt(s, QStringLiteral("solid.sx"), 5, 0.5, 0.5), want = -200e9 * 1e-5 * 100;
            s.select(0);
            const double back = valueAt(s, QStringLiteral("solid.sx"), 2, 0.5, 0.9);
            const QString said = QStringLiteral("at rest after its modes σx %1 Pa (-E α ΔT %2); its mode's σx %3 Pa again, alone %4 Pa")
                                     .arg(sx).arg(want).arg(back).arg(modeSx);
            QVERIFY2(std::abs(sx - want) < 1e-6 * std::abs(want), qPrintable(said));
            QVERIFY2(std::abs(back - modeSx) <= 1e-9 * std::abs(modeSx), qPrintable(said));
            info(said);
        }
        {
            // Modes, at rest, modes again (two): shown at the end the last
            // step's lowest; each mode numbered among its own step's.
            Model m = model({{eigen, false}, {rest, false}, {eigen, false}}, true);
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) c.children.back().props.insert(QStringLiteral("count"), 2);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            QCOMPARE(sv.s().snapshotCount(), 4);
            QCOMPARE(sv.s().selected(), 2);
            const std::vector<Instance3> each = instances3(Solutions3{sv.r.solution}, true);
            QString labels;
            for (const Instance3& in : each) labels += in.label + QStringLiteral(" | ");
            QVERIFY2(each.size() == 4 && each[0].label.contains(QStringLiteral("mode 1")) && !each[1].label.contains(QStringLiteral("mode"))
                         && each[2].label.contains(QStringLiteral("mode 1")) && each[3].label.contains(QStringLiteral("mode 2")),
                     qPrintable(labels));
        }
        {
            const Solved twice = solve(model({{eigen, false}, {eigen, true}}, true)), once = solve(model({{eigen, true}}, true));
            QVERIFY2(twice.error.isEmpty() && once.error.isEmpty(), qPrintable(why(twice) + why(once)));
            QCOMPARE(twice.s().snapshotCount(), 2);
            const double plain = twice.s().snapshotFrequency(0), after = twice.s().snapshotFrequency(1), alone = once.s().snapshotFrequency(0);
            const QString said = QStringLiteral("f1 %1 Hz; prestressed after it %2 Hz, alone %3 Hz").arg(plain, 0, 'g', 9).arg(after, 0, 'g', 9).arg(alone, 0, 'g', 9);
            QVERIFY2(std::abs(after - alone) <= 1e-9 * alone && alone < (1 - 5e-3) * plain, qPrintable(said));
            info(said);
        }
    }

    // A mode and a response after a solve past yield are elastic, of their
    // own: plasticity()'s block (2 mm by 1 mm by 1 mm on rollers, pulled by
    // 375 MPa past its yield, a plastic strain of some 5.6e-3 kept) given a
    // density, then its first mode, or its response at 10 kHz - each's
    // stress that of the same alone, its epeq nought. (The plastic strain
    // the solve at rest left was taken from both: σx -490 MPa for 375 at 10
    // kHz.)
    void modesAndResponsesAfterYield()
    {
        auto model = [](bool first, const QString& then) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("blk"), 0, 0, 0, 2, 1, 1);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}, {QStringLiteral("plastic"), true},
                                                  {QStringLiteral("sigmay"), QStringLiteral("250[MPa]")}, {QStringLiteral("Et"), QStringLiteral("20[GPa]")}});
            for (const char* side : {"left", "front", "bottom"}) addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("blk"), QString::fromLatin1(side)));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("blk"), QStringLiteral("right")), {{QStringLiteral("Fx"), QStringLiteral("375[MPa]")}});
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    if (first) c.children.push_back(m.make(QStringLiteral("stationary")));
                    Node e = m.make(then);
                    if (then == QLatin1String("eigenfrequency")) e.props.insert(QStringLiteral("count"), 1);
                    else e.props.insert(QStringLiteral("frequencies"), QStringLiteral("10[kHz]"));
                    c.children.push_back(e);
                }
            return m;
        };
        QString said;
        for (const QString& then : {QStringLiteral("frequency"), QStringLiteral("eigenfrequency")}) {
            const Solved after = solve(model(true, then)), alone = solve(model(false, then));
            QVERIFY2(after.error.isEmpty() && alone.error.isEmpty(), qPrintable(why(after) + why(alone)));
            Solution3& a = after.s();
            Solution3& b = alone.s();
            a.select(a.snapshotCount() - 1);
            b.select(b.snapshotCount() - 1);
            const double scale = std::abs(valueAt(b, QStringLiteral("solid.mises"), 1, 0.5, 0.5));
            for (const char* name : {"solid.sx", "solid.sy", "solid.mises"}) {
                const double x = valueAt(a, QString::fromLatin1(name), 1, 0.5, 0.5), y = valueAt(b, QString::fromLatin1(name), 1, 0.5, 0.5);
                said += QStringLiteral(" %1 %2: %3 against %4 alone;").arg(then, QString::fromLatin1(name)).arg(x).arg(y);
                QVERIFY2(std::abs(x - y) <= 1e-6 * scale, qPrintable(said));
            }
            QVERIFY2(valueAt(a, QStringLiteral("solid.epeq"), 1, 0.5, 0.5) == 0, qPrintable(said + QStringLiteral(" epeq %1").arg(valueAt(a, QStringLiteral("solid.epeq"), 1, 0.5, 0.5))));
        }
        info(said);
    }

    // A snapshot is a mode where an Eigenfrequency step kept it, numbered
    // among that step's, whatever later steps solve: a bar held at x = 0,
    // warmed by a heat physics beside its solid. Its modes (two), then the
    // heat alone at rest: shown the step at rest's, labelled mode 1, mode
    // 2, none; its modes then the heat alone in time: no output time a
    // mode; modes, the heat at rest, modes: shown the last step's lowest,
    // labelled 1, 2, none, 1, 2; two Eigenfrequency steps in a row: each's
    // from 1, the last's lowest shown. (A field's mark, kept by a step that
    // left the solid out, labelled the heat's snapshots "mode 3 (0 Hz)".)
    void modeSnapshotsBesideAHeatPhysics()
    {
        struct Step {
            QString type;
            bool heatOnly = false;
        };
        auto model = [](const QList<Step>& steps) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
            zDivisions(m, QStringLiteral("bar"), 2);
            Node ht = m.make(QStringLiteral("heat"));
            ht.props.insert(QStringLiteral("order"), QStringLiteral("1"));
            const QString heat = ht.tag;
            m.add(m.component().tag, ht);
            for (Node& c : m.find(heat)->children)
                if (c.type == QLatin1String("heat/solid")) {
                    c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                    c.props.insert(QStringLiteral("k"), QStringLiteral("100[W/(m*K)]"));
                    c.props.insert(QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]"));
                    c.props.insert(QStringLiteral("Cp"), QStringLiteral("500[J/(kg*K)]"));
                }
            addFeature(m, heat, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"), {{QStringLiteral("T0"), QStringLiteral("343.15[K]")}});
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}, {QStringLiteral("thermal"), true},
                                                  {QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]")}, {QStringLiteral("T"), QStringLiteral("ht.T")},
                                                  {QStringLiteral("Tref"), QStringLiteral("293.15[K]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    for (const Step& st : steps) {
                        Node e = m.make(st.type);
                        if (st.type == QLatin1String("eigenfrequency")) e.props.insert(QStringLiteral("count"), 2);
                        if (st.type == QLatin1String("transient")) {
                            e.props.insert(QStringLiteral("times"), QStringLiteral("range(0, 0.5[s], 1[s])"));
                            e.props.insert(QStringLiteral("solver"), QStringLiteral("direct"));
                        }
                        if (st.heatOnly) e.props.insert(QStringLiteral("physics"), QJsonArray{heat});
                        c.children.push_back(e);
                    }
                }
            return m;
        };
        const QString E = QStringLiteral("eigenfrequency"), R = QStringLiteral("stationary"), T = QStringLiteral("transient");
        // The labels' mode numbers, 0 where not a mode.
        auto numbers = [](const Solved& sv) {
            QList<int> out;
            for (const Instance3& in : instances3(Solutions3{sv.r.solution}, true)) {
                const QRegularExpressionMatch m = QRegularExpression(QStringLiteral("mode (\\d+)")).match(in.label);
                out << (m.hasMatch() ? m.captured(1).toInt() : 0);
            }
            return out;
        };
        const struct {
            QList<Step> steps;
            QList<int> labels;   // (empty: none a mode, whatever their count)
            int shown;           // (-1: the last)
        } cases[] = {
            {{{E}, {R, true}}, {1, 2, 0}, 2},
            {{{E}, {T, true}}, {}, -1},
            {{{E}, {R, true}, {E}}, {1, 2, 0, 1, 2}, 3},
            {{{E}, {E}}, {1, 2, 1, 2}, 2},
        };
        int k = 0;
        for (const auto& c : cases) {
            const Solved sv = solve(model(c.steps));
            QVERIFY2(sv.error.isEmpty(), qPrintable(QStringLiteral("case %1: %2").arg(k).arg(why(sv))));
            const QList<int> got = numbers(sv);
            QString said = QStringLiteral("case %1: labels").arg(k);
            for (int g : got) said += QStringLiteral(" %1").arg(g);
            said += QStringLiteral(", shown %1 of %2").arg(sv.s().selected()).arg(sv.s().snapshotCount());
            if (c.labels.isEmpty()) {
                QVERIFY2(got.size() >= 3 && got.mid(2).count(0) == got.size() - 2, qPrintable(said));
                QCOMPARE(sv.s().selected(), sv.s().snapshotCount() - 1);
            } else {
                QVERIFY2(got == c.labels, qPrintable(said));
                QVERIFY2(sv.s().selected() == c.shown, qPrintable(said));
            }
            info(said);
            ++k;
        }
    }

    // At a phase a mode swings, and what is at rest beside it does not: a
    // bar 10 mm by 1 mm square held at x = 0, warmed by a heat physics (its
    // outline at 343.15 K), its first mode - at 60° its tip's w half its
    // own, ht.T 343.15 K still, at a point and at the nodes. (A study's flag
    // that it had found modes swung the temperature too: 171.575 K.)
    void aModeSwingsAndTheRestStays()
    {
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
        zDivisions(m, QStringLiteral("bar"), 2);
        Node ht = m.make(QStringLiteral("heat"));
        ht.props.insert(QStringLiteral("order"), QStringLiteral("1"));
        const QString heat = ht.tag;
        m.add(m.component().tag, ht);
        for (Node& c : m.find(heat)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("k"), QStringLiteral("100[W/(m*K)]"));
            }
        addFeature(m, heat, QStringLiteral("heat/temperature"), rule(R"({"exterior": true})"), {{QStringLiteral("T0"), QStringLiteral("343.15[K]")}});
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")},
                                              {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}, {QStringLiteral("thermal"), true},
                                              {QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]")}, {QStringLiteral("T"), QStringLiteral("ht.T")},
                                              {QStringLiteral("Tref"), QStringLiteral("293.15[K]")}});
        addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                Node e = m.make(QStringLiteral("eigenfrequency"));
                e.props.insert(QStringLiteral("count"), 1);
                c.children.push_back(e);
            }
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        const double w0 = valueAt(s, QStringLiteral("solid.w"), 10, 0.5, 0.5), v0 = valueAt(s, QStringLiteral("solid.v"), 10, 0.5, 0.5);
        const double tip0 = std::abs(w0) > std::abs(v0) ? w0 : v0;
        const QString which = std::abs(w0) > std::abs(v0) ? QStringLiteral("solid.w") : QStringLiteral("solid.v");
        s.setPhase(M_PI / 3);
        const double tip = valueAt(s, which, 10, 0.5, 0.5), T = valueAt(s, QStringLiteral("ht.T"), 5, 0.5, 0.5);
        const std::vector<double> nodal = nodalValues(s, Expression::compile(QStringLiteral("ht.T"), s.pointScope()));
        s.setPhase(0);
        double lo = 1e300, hi = -1e300;
        for (double v : nodal)
            if (std::isfinite(v)) {
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        const QString said = QStringLiteral("at 60°: tip %1 %2 m (%3 at 0), ht.T %4 K, at the nodes %5 to %6 K").arg(which).arg(tip).arg(tip0).arg(T).arg(lo).arg(hi);
        QVERIFY2(std::abs(tip - 0.5 * tip0) <= 1e-12 * std::abs(tip0), qPrintable(said));
        QVERIFY2(std::abs(T - 343.15) < 1e-9 && std::abs(lo - 343.15) < 1e-9 && std::abs(hi - 343.15) < 1e-9, qPrintable(said));
        info(said);
    }

    // Prestress in the eigenfrequencies: a beam 20 mm long, 1 mm square, E
    // 200 GPa, ν 0, clamped at both ends and its right end pulled (or pushed)
    // 2 µm - σ0 = ±20 MPa along it, a hundredth of its buckling stress. Its
    // first bending pair's ω² moves by σ0/ρ ∫φ'²/∫φ², φ the clamped beam's
    // first mode (Euler-Bernoulli): the half-difference of the tension's
    // and the compression's (its second order gone) to 1 % (0.27 % in
    // fact: the beam's shear), the tension's
    // up and the compression's down. Not prestressed, the same pull leaves
    // its frequencies as they are.
    void prestressedModes()
    {
        const double L = 20e-3, E = 200e9, rho = 7850, s0 = 20e6;
        // ∫φ'²/∫φ² of the clamped-clamped beam's first mode, by Simpson's rule.
        const double bL = 4.730040744862704, b = bL / L;
        const double sg = (std::cosh(bL) - std::cos(bL)) / (std::sinh(bL) - std::sin(bL));
        auto phi = [&](double x) { return std::cosh(b * x) - std::cos(b * x) - sg * (std::sinh(b * x) - std::sin(b * x)); };
        auto dphi = [&](double x) { return b * (std::sinh(b * x) + std::sin(b * x) - sg * (std::cosh(b * x) - std::cos(b * x))); };
        double i1 = 0, i0 = 0;
        const int N = 2000;
        for (int k = 0; k <= N; ++k) {
            const double x = L * k / N, w = (k == 0 || k == N) ? 1 : (k % 2 ? 4 : 2);
            i1 += w * dphi(x) * dphi(x);
            i0 += w * phi(x) * phi(x);
        }
        const double shift = s0 / rho * i1 / i0;   // Δω² of +σ0
        auto modes = [&](double u0, bool prestress) {
            Model m = model3d(slowBuild() ? 1.0 : 0.5);
            addBox(m, QStringLiteral("beam"), 0, 0, 0, 20, 1, 1);
            zDivisions(m, QStringLiteral("beam"), 2);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("beam"), QStringLiteral("right")),
                       {{QStringLiteral("x"), true}, {QStringLiteral("y"), true}, {QStringLiteral("z"), true},
                        {QStringLiteral("u0"), QStringLiteral("%1[um]").arg(u0 * 1e6)}});
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    Node e = m.make(QStringLiteral("eigenfrequency"));
                    e.props.insert(QStringLiteral("count"), 2);
                    e.props.insert(QStringLiteral("prestress"), prestress);
                    c.children.push_back(e);
                }
            const Solved sv = solve(m);
            std::vector<double> w2;
            if (!sv.error.isEmpty()) {
                qWarning("%s", qPrintable(why(sv)));
                return w2;
            }
            for (int k = 0; k < sv.s().snapshotCount(); ++k) w2.push_back(std::pow(2 * M_PI * sv.s().snapshotFrequency(k), 2));
            return w2;
        };
        const double u0 = s0 * L / E;
        const std::vector<double> rest = modes(0, true), pulled = modes(u0, true), pushed = modes(-u0, true), plain = modes(u0, false);
        QVERIFY(rest.size() == 2 && pulled.size() == 2 && pushed.size() == 2 && plain.size() == 2);
        for (int k = 0; k < 2; ++k) {
            const double up = pulled[std::size_t(k)] - rest[std::size_t(k)], down = pushed[std::size_t(k)] - rest[std::size_t(k)];
            const double first = 0.5 * (up - down);
            const QString said = QStringLiteral("mode %1: ω² %2 at rest, %3 pulled, %4 pushed; first order %5 against %6 (%7)")
                                     .arg(k + 1).arg(rest[std::size_t(k)]).arg(pulled[std::size_t(k)]).arg(pushed[std::size_t(k)]).arg(first).arg(shift)
                                     .arg(first / shift - 1);
            QVERIFY2(up > 0 && down < 0 && std::abs(first - shift) < 1e-2 * shift, qPrintable(said));
            QVERIFY2(std::abs(plain[std::size_t(k)] - rest[std::size_t(k)]) < 1e-8 * rest[std::size_t(k)], qPrintable(said));
            info(said);
        }
    }

    // Large deformation (Saint Venant-Kirchhoff, total Lagrangian; Newton's
    // method in load steps). A bar 10 mm long, 1 mm square, E 200 GPa, ν 0,
    // its left end held and 20 GPa (a dead load: the reference's area)
    // pulling its right: stretched λ, λ³ - λ = 2 P/E (its second
    // Piola-Kirchhoff stress E (λ² - 1)/2, the nominal λ times that) -
    // exact on any mesh, its Green-Lagrange strain (λ² - 1)/2, its Cauchy
    // stress (ν 0: J = λ) the load, its reaction -P A; small strain would
    // give 1.1. A block turned 60° about z by its face held so, the rest
    // free: turned whole, no stress (the strain's measure indifferent to
    // a rotation). A cantilever 20 mm long, 1 mm square, ν 0, a dead load
    // at its tip of P L²/EI = 2: its tip's elastica (Mattiasson's table)
    // down 0.49346 L and back 0.16064 L, to 1 % (0.2 and 0.4 % found: the
    // beam's shear). Refused with a thermal
    // strain.
    void largeDeformation()
    {
        auto steps = [](Model& m) {
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    c.children.push_back(m.make(QStringLiteral("stationary")));
                }
        };
        auto large = [](Model& m, const QString& solid) { m.find(solid)->props.insert(QStringLiteral("large"), true); };
        const QJsonObject steel{{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")}};
        {
            Model m = model3d(1);
            addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
            const QString solid = addSolid(m, 2, steel);
            large(m, solid);
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("bar"), QStringLiteral("right")),
                       {{QStringLiteral("Fx"), QStringLiteral("20[GPa]")}});
            steps(m);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            // λ³ - λ = 0.2 by Newton's.
            double l = 1.1;
            for (int k = 0; k < 50; ++k) l -= (l * l * l - l - 0.2) / (3 * l * l - 1);
            const Solution3& s = sv.s();
            const double tip = valueAt(s, QStringLiteral("solid.u"), 10, 0.3, 0.7);
            const double strain = valueAt(s, QStringLiteral("solid.ex"), 5, 0.5, 0.5), stress = valueAt(s, QStringLiteral("solid.sx"), 5, 0.5, 0.5);
            const QString said = QStringLiteral("λ %1: its tip %2 mm against %3, strain %4 against %5, stress %6 Pa, reaction %7 N")
                                     .arg(l, 0, 'g', 12).arg(tip * 1e3, 0, 'g', 12).arg((l - 1) * 10, 0, 'g', 12).arg(strain, 0, 'g', 12)
                                     .arg((l * l - 1) / 2, 0, 'g', 12).arg(stress, 0, 'g', 12).arg(global(s, QStringLiteral("solid.Rx")), 0, 'g', 12);
            QVERIFY2(std::abs(tip - (l - 1) * 10e-3) < 1e-9 * 10e-3 && std::abs(strain - (l * l - 1) / 2) < 1e-9 && std::abs(stress - 20e9) < 1e-6 * 20e9
                         && std::abs(global(s, QStringLiteral("solid.Rx")) + 20e9 * 1e-6) < 1e-6 * 20e3,
                     qPrintable(said));
            info(said);
        }
        {
            const double th = M_PI / 3, c = std::cos(th), sn = std::sin(th);
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("blk"), 0, 0, 0, 2, 1, 1);
            const QString solid = addSolid(m, 2, steel);
            large(m, solid);
            addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("blk"), QStringLiteral("left")),
                       {{QStringLiteral("x"), true}, {QStringLiteral("y"), true}, {QStringLiteral("z"), true},
                        {QStringLiteral("u0"), QStringLiteral("%1*x - %2*y").arg(c - 1, 0, 'g', 17).arg(sn, 0, 'g', 17)},
                        {QStringLiteral("v0"), QStringLiteral("%1*x + %2*y").arg(sn, 0, 'g', 17).arg(c - 1, 0, 'g', 17)},
                        {QStringLiteral("w0"), QStringLiteral("0[m]")}});
            steps(m);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            // Its far corner (2, 1, 1) mm turned.
            const double u = valueAt(s, QStringLiteral("solid.u"), 2, 1, 1), v = valueAt(s, QStringLiteral("solid.v"), 2, 1, 1),
                         w = valueAt(s, QStringLiteral("solid.w"), 2, 1, 1);
            const double wantU = ((c - 1) * 2 - sn * 1) * 1e-3, wantV = (sn * 2 + (c - 1) * 1) * 1e-3;
            const double mises = valueAt(s, QStringLiteral("solid.mises"), 1, 0.5, 0.5);
            const QString said = QStringLiteral("turned 60°: its corner (%1, %2, %3) mm against (%4, %5, 0), von Mises %6 Pa")
                                     .arg(u * 1e3).arg(v * 1e3).arg(w * 1e3).arg(wantU * 1e3).arg(wantV * 1e3).arg(mises);
            QVERIFY2(std::abs(u - wantU) < 1e-9 && std::abs(v - wantV) < 1e-9 && std::abs(w) < 1e-9 && mises < 1e-3 * 200e9 * 1e-6, qPrintable(said));
            info(said);
        }
        {
            const double L = 20e-3, EI = 200e9 * 1e-12 / 12, P = 2 * EI / (L * L);
            Model m = model3d(slowBuild() ? 1.0 : 0.5);
            addBox(m, QStringLiteral("beam"), 0, 0, 0, 20, 1, 1);
            zDivisions(m, QStringLiteral("beam"), 2);
            const QString solid = addSolid(m, 2, steel);
            large(m, solid);
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("beam"), QStringLiteral("right")),
                       {{QStringLiteral("Fz"), QStringLiteral("%1[Pa]").arg(-P / 1e-6, 0, 'g', 17)}});
            steps(m);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const double down = -valueAt(s, QStringLiteral("solid.w"), 20, 0.5, 0.5) / L, back = -valueAt(s, QStringLiteral("solid.u"), 20, 0.5, 0.5) / L;
            const QString said = QStringLiteral("elastica at PL²/EI 2: its tip down %1 L (0.49346), back %2 L (0.16064); %3")
                                     .arg(down).arg(back).arg(sv.r.log.filter(QStringLiteral("large deformation")).join(QLatin1Char(' ')));
            QVERIFY2(std::abs(down - 0.49346) < 1e-2 * 0.49346 && std::abs(back - 0.16064) < 1e-2 * 0.16064, qPrintable(said));
            info(said);
        }
        {
            Model m = model3d(1);
            addBox(m, QStringLiteral("bar"), 0, 0, 0, 4, 1, 1);
            const QString solid = addSolid(m, 2, steel);
            large(m, solid);
            elastic(m, solid)->props.insert(QStringLiteral("thermal"), true);
            elastic(m, solid)->props.insert(QStringLiteral("alpha"), QStringLiteral("1e-5[1/K]"));
            elastic(m, solid)->props.insert(QStringLiteral("T"), QStringLiteral("400[K]"));
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
            steps(m);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("large deformation takes no thermal strain")), qPrintable(sv.error));
        }
    }

    // The reviews of 2cc93286 and b7e80cc3. Pushed
    // past its buckling (-2 GPa, the clamped beam's Euler stress some 1.6
    // GPa) the beam's first modes have ω² below 0: shown at 0 Hz, said in
    // the warnings, solid.omega2 below 0. And prestressed after a large
    // deformation solve, its modes about where it was solved
    // (assembleLarge()'s tangent): a bar of ν 0 stretched by a dead 20 GPa
    // to λ 1.088 - its axial tangent modulus E (3λ² - 1)/2 - its first
    // axial mode √((3λ² - 1)/2) times the unstretched one's (1.1295; the
    // stiffness at rest with the Cauchy stress's would give √1.1, 1.0488).
    void buckledAndLargePrestressed()
    {
        {
            Model m = model3d(slowBuild() ? 1.0 : 0.5);
            addBox(m, QStringLiteral("beam"), 0, 0, 0, 20, 1, 1);
            zDivisions(m, QStringLiteral("beam"), 2);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("beam"), QStringLiteral("left")));
            addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("beam"), QStringLiteral("right")),
                       {{QStringLiteral("x"), true}, {QStringLiteral("y"), true}, {QStringLiteral("z"), true}, {QStringLiteral("u0"), QStringLiteral("-200[um]")}});
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    Node e = m.make(QStringLiteral("eigenfrequency"));
                    e.props.insert(QStringLiteral("count"), 3);
                    e.props.insert(QStringLiteral("prestress"), true);
                    c.children.push_back(e);
                }
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            const QString said = sv.r.warnings.join(QLatin1Char(' '));
            QVERIFY2(said.contains(QStringLiteral("buckled")) && global(s, QStringLiteral("solid.omega2")) < 0 && global(s, QStringLiteral("solid.freq")) == 0
                         && s.snapshotFrequency(0) == 0,
                     qPrintable(said + QStringLiteral(" ω² %1").arg(global(s, QStringLiteral("solid.omega2")))));
            info(said);
        }
        // λ³ - λ = 0.2.
        double l = 1.1;
        for (int k = 0; k < 50; ++k) l -= (l * l * l - l - 0.2) / (3 * l * l - 1);
        const double ratio = std::sqrt((3 * l * l - 1) / 2);
        auto axial = [&](bool loaded) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("bar"), 0, 0, 0, 10, 1, 1);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")},
                                                  {QStringLiteral("rho"), QStringLiteral("7850[kg/m^3]")}});
            m.find(solid)->props.insert(QStringLiteral("large"), true);
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("bar"), QStringLiteral("left")));
            if (loaded)
                addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("bar"), QStringLiteral("right")), {{QStringLiteral("Fx"), QStringLiteral("20[GPa]")}});
            const double fa = std::sqrt(200e9 / 7850) / (4 * 10e-3) * (loaded ? ratio : 1.0);
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    Node e = m.make(QStringLiteral("eigenfrequency"));
                    e.props.insert(QStringLiteral("count"), 4);
                    e.props.insert(QStringLiteral("fshift"), QStringLiteral("%1[Hz]").arg(fa, 0, 'g', 17));
                    e.props.insert(QStringLiteral("prestress"), true);
                    c.children.push_back(e);
                }
            const Solved sv = solve(m);
            if (!sv.error.isEmpty()) {
                qWarning("%s", qPrintable(why(sv)));
                return 0.0;
            }
            // (The axial one: its tip moving along x, scaled to 1.)
            for (int k = 0; k < sv.s().snapshotCount(); ++k) {
                sv.s().select(k);
                if (std::abs(std::abs(valueAt(sv.s(), QStringLiteral("solid.u"), 10, 0.5, 0.5)) - 1) < 0.05) return sv.s().snapshotFrequency(k);
            }
            return 0.0;
        };
        const double rest = axial(false), stretched = axial(true);
        const QString said = QStringLiteral("axial mode %1 Hz at rest, %2 Hz stretched to λ %3: %4 times against %5").arg(rest).arg(stretched).arg(l).arg(stretched / rest).arg(ratio);
        QVERIFY2(rest > 0 && std::abs(stretched / rest - ratio) < 1e-3 * ratio, qPrintable(said));
        info(said);
    }

    // A neo-Hookean solid (large deformation): a block 2 x 1 x 1 mm, E 200
    // GPa, ν 0.3, rollers on its three faces through the origin, a dead load
    // P along x on its far end - uniaxial, homogeneous, exact on any mesh:
    // its stretches λ1 along and λ2 across from S22 = µ (1 - 1/λ2²) + λ ln J
    // /λ2² = 0 and P = λ1 S11 (J = λ1 λ2²), solved here by Newton's method;
    // its tip, its side, its Cauchy stress λ1 P/J and its stored energy ψ -
    // pulled by 40 GPa and pushed by 40 GPa (where Saint Venant-Kirchhoff's
    // softens). A neo-Hookean anisotropic solid refused.
    void neoHookean()
    {
        const double E = 200e9, nu = 0.3, mu = E / (2 * (1 + nu)), lam = E * nu / ((1 + nu) * (1 - 2 * nu));
        auto exact = [&](double P, double* l1, double* l2) {
            double a = 1 + P / E, b = 1 - nu * P / E;
            for (int k = 0; k < 100; ++k) {
                auto res = [&](double x, double y, double r[2]) {
                    const double J = x * y * y, L = std::log(J);
                    const double S11 = mu * (1 - 1 / (x * x)) + lam * L / (x * x), S22 = mu * (1 - 1 / (y * y)) + lam * L / (y * y);
                    r[0] = x * S11 - P;
                    r[1] = S22;
                };
                double r[2], ra[2], rb[2];
                res(a, b, r);
                const double h = 1e-7;
                res(a + h, b, ra);
                res(a, b + h, rb);
                const double j00 = (ra[0] - r[0]) / h, j10 = (ra[1] - r[1]) / h, j01 = (rb[0] - r[0]) / h, j11 = (rb[1] - r[1]) / h;
                const double det = j00 * j11 - j01 * j10;
                a -= (r[0] * j11 - r[1] * j01) / det;
                b -= (j00 * r[1] - j10 * r[0]) / det;
            }
            *l1 = a;
            *l2 = b;
        };
        auto model = [&](double P, bool anisotropic) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("blk"), 0, 0, 0, 2, 1, 1);
            const QString solid = anisotropic ? addSolid(m, 2, {{QStringLiteral("anisotropy"), QStringLiteral("anisotropic")},
                                                                {QStringLiteral("C"), QStringLiteral("C11=166[GPa]; C12=64[GPa]; C44=80[GPa]; C22=166[GPa]; C33=166[GPa]; C13=64[GPa]; C23=64[GPa]; C55=80[GPa]; C66=80[GPa]")}})
                                              : addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
            m.find(solid)->props.insert(QStringLiteral("large"), true);
            m.find(solid)->props.insert(QStringLiteral("hyperelastic"), QStringLiteral("neohookean"));
            for (const char* side : {"left", "front", "bottom"}) addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("blk"), QString::fromLatin1(side)));
            addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("blk"), QStringLiteral("right")),
                       {{QStringLiteral("Fx"), QStringLiteral("%1[Pa]").arg(P, 0, 'g', 17)}});
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    c.children.push_back(m.make(QStringLiteral("stationary")));
                }
            return m;
        };
        for (double P : {40e9, -40e9}) {
            double l1 = 0, l2 = 0;
            exact(P, &l1, &l2);
            const Solved sv = solve(model(P, false));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const double J = l1 * l2 * l2, L = std::log(J);
            const double tip = valueAt(s, QStringLiteral("solid.u"), 2, 0.5, 0.5), side = valueAt(s, QStringLiteral("solid.v"), 1, 1, 0.5);
            const double sx = valueAt(s, QStringLiteral("solid.sx"), 1, 0.5, 0.5), W = valueAt(s, QStringLiteral("solid.Ws"), 1, 0.5, 0.5);
            const double psi = 0.5 * mu * (l1 * l1 + 2 * l2 * l2 - 3) - mu * L + 0.5 * lam * L * L;
            const QString said = QStringLiteral("P %1 GPa: λ1 %2, λ2 %3 - tip %4 mm against %5, side %6 against %7, Cauchy %8 GPa against %9, ψ %10 against %11")
                                     .arg(P / 1e9).arg(l1, 0, 'g', 10).arg(l2, 0, 'g', 10).arg(tip * 1e3, 0, 'g', 10).arg((l1 - 1) * 2, 0, 'g', 10)
                                     .arg(side * 1e3, 0, 'g', 10).arg(l2 - 1, 0, 'g', 10).arg(sx / 1e9, 0, 'g', 10).arg(l1 * P / J / 1e9, 0, 'g', 10)
                                     .arg(W, 0, 'g', 10).arg(psi, 0, 'g', 10);
            QVERIFY2(std::abs(tip - (l1 - 1) * 2e-3) < 1e-9 * 2e-3 && std::abs(side - (l2 - 1) * 1e-3) < 1e-9 * 1e-3
                         && std::abs(sx - l1 * P / J) < 1e-7 * std::abs(P) && std::abs(W - psi) < 1e-7 * std::abs(psi),
                     qPrintable(said));
            info(said);
        }
        const Solved bad = solve(model(1e9, true));
        QVERIFY2(bad.error.contains(QStringLiteral("neo-Hookean")), qPrintable(bad.error));
    }

    // J2 plasticity, linear isotropic hardening (small strain): E 200 GPa,
    // ν 0.3, σy 250 MPa, Et 20 GPa - its plastic modulus H = E Et/(E - Et).
    // A block on rollers through the origin pulled by a dead 375 MPa
    // (uniaxial, homogeneous, exact on any mesh): its plastic strain (σ -
    // σy)/H along, its strain σ/E + εp along and -ν σ/E - εp/2 across, its
    // von Mises the load. Sheared by its faces held at u = γ y (γ 5e-3,
    // homogeneous): τ = G (γ - γp), γp = (γ - τy/G)/(1 + H/3G), τy = σy/√3,
    // its equivalent plastic strain γp/√3; perfectly plastic (Et 0), τ = τy.
    // Refused: with large deformation, anisotropic, Et not under E.
    void plasticity()
    {
        const double E = 200e9, nu = 0.3, sy = 250e6, G = E / (2 * (1 + nu));
        auto model = [&](bool shear, double Et, bool large, bool anisotropic, double held = 0) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("blk"), 0, 0, 0, 2, 1, 1);
            QJsonObject props = anisotropic ? QJsonObject{{QStringLiteral("anisotropy"), QStringLiteral("anisotropic")},
                                                          {QStringLiteral("C"), QStringLiteral("C11=166[GPa]; C12=64[GPa]; C44=80[GPa]; C22=166[GPa]; C33=166[GPa]; "
                                                                                               "C13=64[GPa]; C23=64[GPa]; C55=80[GPa]; C66=80[GPa]")}}
                                            : QJsonObject{{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}};
            props.insert(QStringLiteral("plastic"), true);
            props.insert(QStringLiteral("sigmay"), QStringLiteral("250[MPa]"));
            props.insert(QStringLiteral("Et"), QStringLiteral("%1[Pa]").arg(Et, 0, 'g', 17));
            const QString solid = addSolid(m, 2, props);
            if (large) m.find(solid)->props.insert(QStringLiteral("large"), true);
            if (shear) {
                addFeature(m, solid, QStringLiteral("solid/displacement"), rule(R"({"exterior": true})"),
                           {{QStringLiteral("x"), true}, {QStringLiteral("y"), true}, {QStringLiteral("z"), true},
                            {QStringLiteral("u0"), QStringLiteral("5e-3*y")}, {QStringLiteral("v0"), QStringLiteral("0[m]")}, {QStringLiteral("w0"), QStringLiteral("0[m]")}});
            } else {
                for (const char* side : {"left", "front", "bottom"}) addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("blk"), QString::fromLatin1(side)));
                if (held > 0)
                    addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("blk"), QStringLiteral("right")),
                               {{QStringLiteral("x"), true}, {QStringLiteral("u0"), QStringLiteral("%1[m]").arg(held, 0, 'g', 17)}});
                else
                    addFeature(m, solid, QStringLiteral("solid/load"), ofSide(QStringLiteral("blk"), QStringLiteral("right")), {{QStringLiteral("Fx"), QStringLiteral("375[MPa]")}});
            }
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    c.children.push_back(m.make(QStringLiteral("stationary")));
                }
            return m;
        };
        {
            const double Et = 20e9, H = E * Et / (E - Et), sig = 375e6, ep = (sig - sy) / H;
            const Solved sv = solve(model(false, Et, false, false));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const double tip = valueAt(s, QStringLiteral("solid.u"), 2, 0.5, 0.5), side = valueAt(s, QStringLiteral("solid.v"), 1, 1, 0.5);
            const double vm = valueAt(s, QStringLiteral("solid.mises"), 1, 0.5, 0.5), eq = valueAt(s, QStringLiteral("solid.epeq"), 1, 0.5, 0.5);
            const double wantTip = 2e-3 * (sig / E + ep), wantSide = 1e-3 * (-nu * sig / E - ep / 2);
            const QString said = QStringLiteral("uniaxial 375 MPa: tip %1 µm against %2, side %3 µm against %4, von Mises %5 MPa, equivalent plastic strain %6 against %7; %8")
                                     .arg(tip * 1e6, 0, 'g', 10).arg(wantTip * 1e6, 0, 'g', 10).arg(side * 1e6, 0, 'g', 10).arg(wantSide * 1e6, 0, 'g', 10)
                                     .arg(vm / 1e6, 0, 'g', 10).arg(eq, 0, 'g', 10).arg(ep, 0, 'g', 10)
                                     .arg(sv.r.log.filter(QStringLiteral("plasticity")).join(QLatin1Char(' ')));
            QVERIFY2(std::abs(tip - wantTip) < 1e-8 * wantTip && std::abs(side - wantSide) < 1e-8 * std::abs(wantSide) && std::abs(vm - sig) < 1e-7 * sig
                         && std::abs(eq - ep) < 1e-8 * ep,
                     qPrintable(said));
            info(said);
        }
        for (double Et : {20e9, 0.0}) {
            const double H = E * Et / (E - Et), g = 5e-3, ty = sy / std::sqrt(3.0);
            const double gp = (g - ty / G) / (1 + H / (3 * G)), tau = G * (g - gp);
            const Solved sv = solve(model(true, Et, false, false));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const double sxy = valueAt(s, QStringLiteral("solid.sxy"), 1, 0.5, 0.5), eq = valueAt(s, QStringLiteral("solid.epeq"), 1, 0.5, 0.5);
            const QString said = QStringLiteral("sheared 5e-3, Et %1 GPa: τ %2 MPa against %3, equivalent plastic strain %4 against %5")
                                     .arg(Et / 1e9).arg(sxy / 1e6, 0, 'g', 10).arg(tau / 1e6, 0, 'g', 10).arg(eq, 0, 'g', 10).arg(gp / std::sqrt(3.0), 0, 'g', 10);
            QVERIFY2(std::abs(sxy - tau) < 1e-7 * tau && std::abs(eq - gp / std::sqrt(3.0)) < 1e-7 * gp, qPrintable(said));
            info(said);
        }
        // Held at twice its yield strain, perfectly plastic (the review of
        // 82025124): its plastic strain gathers unevenly (the solution not
        // unique), and its stress at its points - each its nearest quadrature
        // point's strain and plastic strain - is nowhere over yield. (Its
        // σx not σy everywhere: the elements' equilibrium is weak, other
        // components where the plastic strain varies.)
        {
            const double u = 2 * sy / E * 2e-3;
            const Solved sv = solve(model(false, 0, false, false, u));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            QString said;
            double worstVm = -1e300, least = 1e300, most = 0;
            for (double x : {0.13, 0.5, 1.0, 1.37, 1.9})
                for (double y : {0.21, 0.5, 0.83})
                    for (double z : {0.2, 0.5, 0.8}) {
                        worstVm = std::max(worstVm, valueAt(sv.s(), QStringLiteral("solid.mises"), x, y, z) - sy);
                        const double eq = valueAt(sv.s(), QStringLiteral("solid.epeq"), x, y, z);
                        least = std::min(least, eq);
                        most = std::max(most, eq);
                    }
            said = QStringLiteral("held at twice its yield strain: von Mises over σy by %1 Pa at most; its plastic strain %2 to %3; %4")
                       .arg(worstVm).arg(least).arg(most).arg(sv.r.log.filter(QStringLiteral("plasticity")).join(QLatin1Char(' ')));
            QVERIFY2(worstVm < 1e-6 * sy && most > 1.05 * least, qPrintable(said));
            info(said);
        }
        QVERIFY(solve(model(false, 20e9, true, false)).error.contains(QStringLiteral("not with large deformation")));
        QVERIFY(solve(model(false, 20e9, false, true)).error.contains(QStringLiteral("an isotropic material's")));
        QVERIFY(solve(model(false, 250e9, false, false)).error.contains(QStringLiteral("less than its Young's modulus")));
    }

    // Contact (frictionless, by a penalty). Two blocks 1 mm a side, E 200
    // GPa, ν 0, 10 µm apart along z: the lower's foot fixed, the upper's top
    // pushed down d. At 20 µm they touch and press: each compressed by
    // (d - g)/2, the contact's force E A (d - g)/(2 mm) = 1000 N (a penalty
    // factor of 1e4: to 1e-3); at 5 µm they do not touch - no force, a gap
    // of 5 µm left. Pushed 20 µm and moved 3 µm along x, it slides: no
    // shear crosses (the lower block's top does not move along x), the
    // force the same. In large deformation the force is Saint
    // Venant-Kirchhoff's of the stretch each takes, (λ³ - λ) E A/2 with 2λ -
    // 2 = -(d - g)/1 mm.
    void contactBetweenBlocks()
    {
        auto model = [&](double d, double dx, bool large, const QJsonObject& only = {}, const QString& search = {}) {
            Model m = model3d(0.5);
            addBox(m, QStringLiteral("lower"), 0, 0, 0, 1, 1, 1);
            addBox(m, QStringLiteral("upper"), 0, 0, 1.01, 1, 1, 1);
            const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")}});
            if (large) m.find(solid)->props.insert(QStringLiteral("large"), true);
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("lower"), QStringLiteral("bottom")));
            addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("upper"), QStringLiteral("top")),
                       {{QStringLiteral("x"), true}, {QStringLiteral("y"), true}, {QStringLiteral("z"), true},
                        {QStringLiteral("u0"), QStringLiteral("%1[um]").arg(dx)}, {QStringLiteral("w0"), QStringLiteral("%1[um]").arg(-d)}});
            QJsonObject props{{QStringLiteral("penalty"), QStringLiteral("1e4")}};
            if (!search.isEmpty()) props.insert(QStringLiteral("search"), search);
            addFeature(m, solid, QStringLiteral("solid/contact"), only.isEmpty() ? boxRule(-0.1, -0.1, 0.99, 1.1, 1.1, 1.02) : only, props);
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    c.children.push_back(m.make(QStringLiteral("stationary")));
                }
            return m;
        };
        {
            const Solved sv = solve(model(20, 0, false));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const double F = global(s, QStringLiteral("solid.Fn")), w = valueAt(s, QStringLiteral("solid.w"), 0.5, 0.5, 1);
            const QString said = QStringLiteral("pressed 20 µm: force %1 N (1000), the lower's top %2 µm (-5), least gap %3 µm; %4")
                                     .arg(F).arg(w * 1e6).arg(global(s, QStringLiteral("solid.gapmin")) * 1e6).arg(sv.r.log.filter(QStringLiteral("contact")).join(QLatin1Char(' ')));
            QVERIFY2(std::abs(F - 1000) < 1e-3 * 1000 && std::abs(w + 5e-6) < 1e-3 * 5e-6, qPrintable(said));
            info(said);
        }
        {
            const Solved sv = solve(model(5, 0, false));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const QString said = QStringLiteral("pushed 5 µm: force %1 N, least gap %2 µm").arg(global(s, QStringLiteral("solid.Fn"))).arg(global(s, QStringLiteral("solid.gapmin")) * 1e6);
            QVERIFY2(global(s, QStringLiteral("solid.Fn")) == 0 && std::abs(global(s, QStringLiteral("solid.gapmin")) - 5e-6) < 1e-9 * 5e-6 + 1e-15, qPrintable(said));
        }
        {
            const Solved sv = solve(model(20, 3, false));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const Solution3& s = sv.s();
            const double F = global(s, QStringLiteral("solid.Fn")), u = valueAt(s, QStringLiteral("solid.u"), 0.5, 0.5, 1);
            const QString said = QStringLiteral("pressed and slid 3 µm: force %1 N, the lower's top along x %2 m").arg(F).arg(u);
            QVERIFY2(std::abs(F - 1000) < 1e-3 * 1000 && std::abs(u) < 1e-12, qPrintable(said));
        }
        {
            const Solved sv = solve(model(20, 0, true));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            // Each block's stretch: λ = 1 - 5e-3 (the penalty's share aside).
            const double l = 1 - 5e-3, want = (l * l * l - l) * 200e9 * 1e-6 / 2;
            const double F = global(sv.s(), QStringLiteral("solid.Fn"));
            const QString said = QStringLiteral("large: force %1 N against %2").arg(F).arg(-want);
            QVERIFY2(std::abs(F + want) < 2e-3 * std::abs(want), qPrintable(said));
            info(said);
        }
        // A Contact that pairs nothing (the review of 5fa21e07): said, in the
        // log and the warnings, and why - a search distance under the gap,
        // the nearest named; one domain's face alone -, its least gap not
        // nought but none.
        {
            const Solved sv = solve(model(20, 0, false, {}, QStringLiteral("1[um]")));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const QString said = sv.r.warnings.join(QLatin1Char(' '));
            QVERIFY2(said.contains(QStringLiteral("pairs nothing")) && said.contains(QStringLiteral("search distance")) && said.contains(QStringLiteral("10 µm apart")),
                     qPrintable(said));
            QVERIFY(!sv.s().global(QStringLiteral("solid.gapmin")) && global(sv.s(), QStringLiteral("solid.Fn")) == 0);
            info(said);
        }
        {
            const Solved sv = solve(model(20, 0, false, ofSide(QStringLiteral("lower"), QStringLiteral("top"))));
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            const QString said = sv.r.warnings.join(QLatin1Char(' '));
            QVERIFY2(said.contains(QStringLiteral("pairs nothing")) && said.contains(QStringLiteral("one domain's")), qPrintable(said));
            QVERIFY(!sv.s().global(QStringLiteral("solid.gapmin")));
        }
    }

    // Hertz's line contact: a cylinder (radius 10 mm, along z) on a flat
    // block, E 200 GPa, ν 0.3, in plane strain (rollers on the floors), half
    // of it (a roller on x = 0), its weight P' = π E* b²/(4R) a length for
    // a half-width b of 0.5 mm (E* = E/(2 (1 - ν²))). Under the contact, the
    // block's σyy at depth y is -p0/√(1 + y²/b²), p0 = 2P'/(π b): at b and
    // 2b to 3 % (0.1 and 2.4 % found); the contact's force P'/2 a length
    // (half of it) to 1 % (0.6 %). A penalty factor of 10: its
    // interpenetration some 0.07 % of b, a stiffer one's kinks slow
    // Newton's method.
    void hertzLineContact()
    {
        const double R = 10, E = 200e9, nu = 0.3, b = 0.5e-3;
        const double Es = E / (2 * (1 - nu * nu)), P = M_PI * Es * b * b / (4 * R * 1e-3), p0 = 2 * P / (M_PI * b);
        Model m = model3d(slowBuild() ? 2.0 : 1.5);
        addCylinder(m, QStringLiteral("whole"), R, 1);
        // (Moved up to touch y = 0, and halved.)
        for (Node& g : m.geometry().children)
            if (g.label == QLatin1String("whole")) g.props.insert(QStringLiteral("center"), pairOf(0, R));
        addBox(m, QStringLiteral("cut"), -2 * R, -1, -1, 2 * R, 3 * R, 3);
        Node d = m.make(QStringLiteral("difference"));
        d.label = QStringLiteral("roller");
        d.props.insert(QStringLiteral("input"), QJsonArray{QStringLiteral("whole")});
        d.props.insert(QStringLiteral("tools"), QJsonArray{QStringLiteral("cut")});
        m.add(m.geometry().tag, d);
        addBox(m, QStringLiteral("block"), 0, -10, 0, 15, 10, 1);
        Node size = m.make(QStringLiteral("mesh/size"));
        size.props.insert(QStringLiteral("level"), QStringLiteral("point"));
        size.props.insert(QStringLiteral("selection"), boxRule(-0.1, -0.1, -0.1, 0.1, 0.1, 1.1));
        size.props.insert(QStringLiteral("hmax"), slowBuild() ? QStringLiteral("0.12") : QStringLiteral("0.08"));
        m.add(m.mesh().tag, size);
        const QString solid = addSolid(m, 2, {{QStringLiteral("E"), QStringLiteral("200[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
        addFeature(m, solid, QStringLiteral("solid/roller"), boxRule(-0.01, -11, -0.1, 0.01, 2 * R + 1, 1.1));
        addFeature(m, solid, QStringLiteral("solid/roller"), boxRule(-1, -11, -0.01, R + 16, 2 * R + 1, 0.01));
        addFeature(m, solid, QStringLiteral("solid/roller"), boxRule(-1, -11, 0.99, R + 16, 2 * R + 1, 1.01));
        addFeature(m, solid, QStringLiteral("solid/fixed"), boxRule(-1, -10.01, -0.1, 16, -9.99, 1.1));
        addFeature(m, solid, QStringLiteral("solid/bodyload"), objects(QStringLiteral("roller")),
                   {{QStringLiteral("fy"), QStringLiteral("%1[N/m^3]").arg(-P / (M_PI * R * R * 1e-6), 0, 'g', 17)}});
        // (The block's top and the roller's round face - and their floors,
        // a millimetre apart: past the search distance asked.)
        addFeature(m, solid, QStringLiteral("solid/contact"), boxRule(-0.1, -0.1, -0.1, 16, 2 * R + 0.1, 1.1),
                   {{QStringLiteral("penalty"), QStringLiteral("10")}, {QStringLiteral("search"), QStringLiteral("0.5[mm]")}});
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                c.children.push_back(m.make(QStringLiteral("stationary")));
            }
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const Solution3& s = sv.s();
        const double F = global(s, QStringLiteral("solid.Fn"));
        const double s1 = valueAt(s, QStringLiteral("solid.sy"), 0.001, -0.5, 0.5), s2 = valueAt(s, QStringLiteral("solid.sy"), 0.001, -1.0, 0.5);
        const double w1 = -p0 / std::sqrt(2.0), w2 = -p0 / std::sqrt(5.0);
        const QString said = QStringLiteral("Hertz: force %1 N against %2; σyy %3 and %4 MPa at b and 2b against %5 and %6; %7, %8 unknowns")
                                 .arg(F).arg(P * 1e-3 / 2).arg(s1 / 1e6).arg(s2 / 1e6).arg(w1 / 1e6).arg(w2 / 1e6)
                                 .arg(sv.r.log.filter(QStringLiteral("contact")).join(QLatin1Char(' ')))
                                 .arg(3 * s.fields()[0].space->size());
        info(said);
        // (A sanitized build's coarser mesh: 8 % and 1.5 % - 6 % and 1 % found.)
        const double ts = slowBuild() ? 8e-2 : 3e-2, tf = slowBuild() ? 1.5e-2 : 1e-2;
        QVERIFY2(std::abs(F - P * 1e-3 / 2) < tf * P * 1e-3 / 2 && std::abs(s1 - w1) < ts * std::abs(w1) && std::abs(s2 - w2) < ts * std::abs(w2),
                 qPrintable(said));
    }

    // A piezoelectric block - e33 15 C/m², a stiffness of E 100 GPa and ν 0,
    // εr 1000 - between a grounded bottom and a top at 10 V, free to grow:
    // its strain e33 E3 / C33 (its top moves -e33 V / C33), its charge the
    // free capacitance's (ε + e33²/C33) A/h, the terminal sweep's es.C_top_top the
    // clamped one, ε A/h - solid and electrostatics solved in turn.
    void piezoelectricBlock()
    {
        const double e33 = 15, C33 = 100e9, eps = 1000 * 8.8541878188e-12, V = 10, h = 1e-3, A = 1e-6;
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("pzt"), 0, 0, 0, 1, 1, 1);
        Node es = m.make(QStringLiteral("electrostatics"));
        es.props.insert(QStringLiteral("order"), QStringLiteral("1"));
        const QString et = es.tag;
        m.add(m.component().tag, es);
        for (Node& c : m.find(et)->children)
            if (c.type == QLatin1String("electrostatics/charge")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("epsilonr"), QStringLiteral("1000"));
            }
        addFeature(m, et, QStringLiteral("electrostatics/ground"), ofSide(QStringLiteral("pzt"), QStringLiteral("bottom")));
        addFeature(m, et, QStringLiteral("electrostatics/terminal"), ofSide(QStringLiteral("pzt"), QStringLiteral("top")),
                   {{QStringLiteral("name"), QStringLiteral("top")}, {QStringLiteral("V0"), QStringLiteral("10[V]")}});
        stationary(m).props.insert(QStringLiteral("sweep"), true);
        const QString solid = addSolid(m, 1, {{QStringLiteral("E"), QStringLiteral("100[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0")}});
        for (const char* side : {"left", "front", "bottom"})
            addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("pzt"), QString::fromLatin1(side)));
        addFeature(m, solid, QStringLiteral("solid/piezo"), rule(R"({"all": true})"),
                   {{QStringLiteral("es"), QJsonArray{et}}, {QStringLiteral("source"), QStringLiteral("user")}, {QStringLiteral("e"), QStringLiteral("e33=15[C/m^2]")}});
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const double w = valueAt(sv.s(), QStringLiteral("solid.w"), 0.5, 0.5, 1);
        const double wantW = -e33 * V / C33;
        QVERIFY2(std::abs(w - wantW) < 1e-6 * std::abs(wantW), qPrintable(QStringLiteral("top w %1 m, -e33 V / C33 %2 m").arg(w).arg(wantW)));
        const double q = global(sv.s(), et + QStringLiteral(".Q_top"));
        const double free = (eps + e33 * e33 / C33) * A / h;
        QVERIFY2(std::abs(q / V - free) < 1e-6 * free, qPrintable(QStringLiteral("Q/V %1 F, free %2 F").arg(q / V).arg(free)));
        const double clamped = global(sv.s(), et + QStringLiteral(".C_top_top"));
        QVERIFY2(std::abs(clamped - eps * A / h) < 1e-6 * eps * A / h, qPrintable(QStringLiteral("C11 %1 F, clamped %2 F").arg(clamped).arg(eps * A / h)));
        // D = ε E + e S: its z component the charge's density.
        const double dz = valueAt(sv.s(), et + QStringLiteral(".Dz"), 0.5, 0.5, 0.5);
        QVERIFY2(std::abs(std::abs(dz) - free * V / A) < 1e-6 * free * V / A, qPrintable(QString::number(dz)));
    }

    // A solid's estimate as a vector's: its factor 3 x 3 blocks on its
    // nodes' pattern (nine times the nodes' factor), its direct work the
    // scalar fit's at its unknowns with the nodes' nonzeros a row, its
    // multigrid six times the iterations at 100,000 unknowns (as n^0.3) and
    // 13 kB an unknown - a scalar's (heat's) as it was. And against whole
    // solves of a box of steel measured (M2 Ultra, each in a process of its
    // own: the peak above the mesh's, the wall time).
    void estimatesAsAVectorsAre()
    {
        Model m = model3d(0.25);
        addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        for (int order : {1, 2}) {
            const Space3 sp(mb.mesh, order);
            const Pattern3 p = patternOn(sp);
            for (int c : {3, 1}) {
                Model mc = m;
                const QString tag = c == 3 ? addSolid(mc, order) : QString();
                if (c == 1) {
                    Node h = mc.make(QStringLiteral("heat"));
                    h.props.insert(QStringLiteral("order"), QString::number(order));
                    QVERIFY(mc.add(mc.component().tag, h));
                }
                const double n = double(p.dofs) * c, nnz = double(p.nonzeros) * c * c;
                const double entries = double(p.elements) * double(sp.perElement() * c) * double(sp.perElement() * c);
                const double matrix = 12 * nnz + 4 * n, assembly = 16 * entries + 2 * matrix;
                const double directBytes = std::max(assembly, matrix + c * c * directSolverBytes(n / c, nnz / (c * c))) + 48 * n;
                const double directSeconds = assemblySeconds(entries) + directSolverSeconds(n, nnz / c);
                const double multigrid = c > 1 ? std::max(iterativeSolverBytes(nnz), 13e3 * n) : iterativeSolverBytes(nnz);
                const double iterativeBytes = std::max(assembly, matrix + multigrid) + 48 * n;
                const double iterativeSeconds = assemblySeconds(entries) + (c > 1 ? 6 * std::pow(n / 1e5, 0.3) : 1.0) * iterativeSolverSeconds(nnz);
                const std::vector<Estimate3> e = estimate3(mc, mb.mesh, QStringLiteral("direct"));
                QCOMPARE(int(e.size()), 1);
                const Estimate3& x = e.front();
                QCOMPARE(x.unknowns, qint64(n));
                QCOMPARE(x.nonzeros, qint64(nnz));
                const auto same = [](double a, double b) { return std::abs(a / b - 1) < 1e-12; };
                QVERIFY2(same(x.directBytes, directBytes) && same(x.directSeconds, directSeconds) && same(x.iterativeBytes, iterativeBytes)
                             && same(x.iterativeSeconds, iterativeSeconds),
                         qPrintable(QStringLiteral("order %1, %2 unknowns a node: %3 / %4 bytes, %5 / %6 s direct; %7 / %8 bytes, %9 / %10 s iterative")
                                        .arg(order)
                                        .arg(c)
                                        .arg(x.directBytes)
                                        .arg(directBytes)
                                        .arg(x.directSeconds)
                                        .arg(directSeconds)
                                        .arg(x.iterativeBytes)
                                        .arg(iterativeBytes)
                                        .arg(x.iterativeSeconds)
                                        .arg(iterativeSeconds)));
            }
        }
        // The measured: a box 10 mm a side, its plan's triangles and its
        // layers of 10 / divisions, fixed at its bottom, pressed on its top -
        // at rest by Accelerate's Cholesky or by multigrid, or at 5 kHz.
        // Its memory within 30 %, its time within the fits' factor of two.
        const struct {
            int divisions, order;
            const char* solver;   // direct, iterative, or harmonic (direct at 5 kHz)
            double MB, seconds;
        } measured[] = {{12, 2, "direct", 1561, 1.55},    {15, 2, "direct", 3229, 3.19},    {26, 1, "direct", 1736, 1.60},
                        {32, 1, "direct", 2536, 3.35},    {12, 2, "iterative", 1154, 10.1}, {15, 2, "iterative", 2596, 22.3},
                        {20, 1, "iterative", 561, 2.40},  {32, 1, "iterative", 2433, 15.1}, {12, 2, "harmonic", 2170, 3.27},
                        {15, 2, "harmonic", 4787, 7.80}};
        for (const auto& r : measured) {
            Model mm = model3d(10.0 / r.divisions);
            addBox(mm, QStringLiteral("box"), 0, 0, 0, 10, 10, 10);
            zDivisions(mm, QStringLiteral("box"), r.divisions);
            addSolid(mm, r.order);
            const bool harmonic = QLatin1String(r.solver) == QLatin1String("harmonic");
            if (harmonic)
                for (Node& st : mm.root.children)
                    if (st.type == QLatin1String("study")) {
                        for (Node& c : st.children) c.enabled = false;
                        Node fr = mm.make(QStringLiteral("frequency"));
                        fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("5[kHz]"));
                        st.children.push_back(fr);
                    }
            const std::shared_ptr<ParameterScope> mps = evaluateParameters(mm);
            const GeometryBuild3 mg = buildGeometry3(mm, *mps);
            QVERIFY(mg.ok());
            const Mesh3Build mmb = buildMesh3(mm, *mps, mg.topology);
            QVERIFY(mmb.mesh);
            const std::vector<Estimate3> e = estimate3(mm, mmb.mesh, harmonic ? QStringLiteral("direct") : QString::fromLatin1(r.solver));
            QCOMPARE(int(e.size()), 1);
            const double bytes = e.front().bytes() / (r.MB * 1048576), seconds = e.front().seconds() / r.seconds;
            QVERIFY2(bytes > 0.7 && bytes < 1.3 && seconds > 0.5 && seconds < 2.2,
                     qPrintable(QStringLiteral("%1 divisions, order %2, %3: %4 unknowns, memory %5 and time %6 of the measured")
                                    .arg(r.divisions)
                                    .arg(r.order)
                                    .arg(QLatin1String(r.solver))
                                    .arg(e.front().unknowns)
                                    .arg(bytes)
                                    .arg(seconds)));
        }
    }

    // What is refused: a solid held nowhere; a domain without its elastic
    // properties. A 3D model's solid offers z's components, not the plane's
    // approximation, and is made of order 2; its estimate counts three
    // unknowns at each degree of freedom.
    void refusalsAndSchema()
    {
        Model m = model3d(0.5);
        addBox(m, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        QString solid = addSolid(m, 1, {{QStringLiteral("E"), QStringLiteral("1[GPa]")}, {QStringLiteral("nu"), QStringLiteral("0.3")}});
        Solved sv = solve(m);
        QVERIFY2(sv.error.contains(QStringLiteral("held nowhere")), qPrintable(sv.error));

        Model m2 = model3d(0.5);
        addBox(m2, QStringLiteral("cube"), 0, 0, 0, 1, 1, 1);
        solid = addSolid(m2, 1);
        addFeature(m2, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("cube"), QStringLiteral("left")));
        sv = solve(m2);
        QVERIFY2(sv.error.contains(QStringLiteral("no material")), qPrintable(sv.error));

        Model m3 = Model::blank3d();
        Node p = m3.make(QStringLiteral("solid"));
        QCOMPARE(p.text(QStringLiteral("order")), QStringLiteral("2"));
        const NodeKind* disp = nodeKind(QStringLiteral("solid/displacement"));
        QVERIFY(disp && disp->property(QStringLiteral("w0")) && (disp->property(QStringLiteral("w0"))->spaces & Spaces::ThreeD));
        QVERIFY(!(disp->property(QStringLiteral("w0"))->spaces & Spaces::Plane));
        const NodeKind* s = nodeKind(QStringLiteral("solid"));
        QVERIFY(s && s->property(QStringLiteral("model")) && !(s->property(QStringLiteral("model"))->spaces & Spaces::ThreeD));
        QVERIFY(s->spaces & Spaces::ThreeD);
        QVERIFY(unsolvedPhysics3(m).isEmpty());

        // Estimates: three unknowns at each dof.
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        const std::vector<Estimate3> e = estimate3(m, mb.mesh);
        QCOMPARE(int(e.size()), 1);
        QCOMPARE(e.front().unknowns, qint64(Space3(mb.mesh, 1).size()) * 3);
    }
};

QTEST_GUILESS_MAIN(TestFem3Solid)
#include "test_fem3_solid.moc"
