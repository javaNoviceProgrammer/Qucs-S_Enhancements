/*
 * test_fem3_flow.cpp - laminar flow in 3D against what is known: Poiseuille's
 *                      flow between plates (its sides slip: exact on
 *                      quadratic prisms), Hagen-Poiseuille's pipe along z, a
 *                      fan's operating point at a duct's intake and inside
 *                      it, the heat a developed flow between plates carries
 *                      from its walls (Nusselt's 7.54)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_estimate.h"
#include "fem3_fe.h"
#include "fem3_results.h"
#include "fem_results.h"
#include "fem3_solver.h"
#include "fem_solver.h"

#include <QJsonDocument>
#include <QtTest>

#include <cmath>

using namespace qucs_s::fem;

namespace {

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject boxRule(double x0, double y0, double z0, double x1, double y1, double z1)
{
    QJsonArray b;
    for (double v : {x0, y0, z0, x1, y1, z1}) b.append(v);
    return QJsonObject{{QStringLiteral("box"), b}};
}

QJsonObject objects(const QString& object)
{
    return QJsonObject{{QStringLiteral("objects"), QJsonArray{object}}};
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

void zDivisions(Model& m, const QString& object, int count)
{
    Node z = m.make(QStringLiteral("mesh/zdistribution"));
    z.props.insert(QStringLiteral("selection"), objects(object));
    z.props.insert(QStringLiteral("count"), count);
    m.add(m.mesh().tag, z);
}

void addMaterial(Model& m, const QString& label, const QJsonObject& props)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    for (auto it = props.begin(); it != props.end(); ++it) mat.props.insert(it.key(), it.value());
    mat.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
    m.add(m.materials().tag, mat);
}

QString addPhysics(Model& m, const QString& type, const QJsonObject& props = {})
{
    Node p = m.make(type);
    for (auto it = props.begin(); it != props.end(); ++it) p.props.insert(it.key(), it.value());
    const QString tag = p.tag;
    m.add(m.component().tag, p);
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

double valueAt(const Solution3& s, const QString& text, double x, double y, double z)
{
    PointEvaluator3 ev(s);
    const double k = s.mesh().unitScale;
    if (!ev.at(Vec3{x * k, y * k, z * k})) return std::nan("");
    return ev.eval(Expression::compile(text, s.pointScope()));
}

double global(const Solution3& s, const QString& name)
{
    const std::optional<double> v = s.global(name);
    if (!v) {
        QStringList names;
        for (const Variable& g : s.globals()) names << g.name;
        qWarning("no global %s (%s)", qPrintable(name), qPrintable(names.join(QLatin1String(", "))));
    }
    return v.value_or(std::nan(""));
}

bool near(double got, double want, double relative, double absolute = 0)
{
    return std::abs(got - want) <= relative * std::abs(want) + absolute;
}

QString says(double got, double want) { return QStringLiteral("%1, wanted %2").arg(got, 0, 'g', 8).arg(want, 0, 'g', 8); }

QString why(const Solved& sv)
{
    return sv.error + QLatin1Char('\n') + sv.r.log.join(QLatin1Char('\n'));
}

/// A channel of water between plates 2 mm apart (z = 0, 2), 20 mm along x
/// and 4 mm across y, its sides (y = 0, 4) slipping: Poiseuille's flow
/// between the plates - its resistance 12 µ L / (H³ W), 7.5e6 Pa per m³/s.
Model channel(bool inertia = true, bool split = false, int layers = 2)
{
    Model m = model3d(1);
    if (split) {
        addBox(m, QStringLiteral("a"), 0, 0, 0, 10, 4, 2);
        addBox(m, QStringLiteral("b"), 10, 0, 0, 10, 4, 2);
        zDivisions(m, QStringLiteral("a"), layers);
        zDivisions(m, QStringLiteral("b"), layers);
    } else {
        addBox(m, QStringLiteral("duct"), 0, 0, 0, 20, 4, 2);
        zDivisions(m, QStringLiteral("duct"), layers);
    }
    addMaterial(m, QStringLiteral("water"), {{"rho", "1000[kg/m^3]"}, {"mu", "1e-3[Pa*s]"}});
    const QString spf = addPhysics(m, QStringLiteral("flow"), {{"inertia", inertia}});
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1, -0.01, -1, 21, 0.01, 3));
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1, 3.99, -1, 21, 4.01, 3));
    return m;
}

} // namespace

class TestFem3Flow : public QObject
{
    Q_OBJECT

private slots:
    void poiseuilleBetweenPlates();
    void developingFlowAsThePlanes();
    void hagenPoiseuillePipe();
    void startUpInTime();
    void fanAtTheIntake();
    void fanInTheDuct();
    void aThinWallShutsTheDuct();
    void aPressureInletsTotalPressure();
    void aPipeWhoseWallSlips();
    void heatCarriedFromTheWalls();
    void aLayerTooThinToResolve();
    void anEstimateAsAnLusIs();
};

void TestFem3Flow::poiseuilleBetweenPlates()
{
    // A developed parabola coming in, 1 cm/s on average: u = 1.5 U at the
    // middle all along, the pressure falling by 12 µ U L / H² - exact, the
    // prisms' velocity quadratic in z; the plates carrying what the pressure
    // pushes.
    Model m = channel();
    const QString spf = QStringLiteral("spf");
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 5, 3), {{"U0", "6*0.01[m/s]*z*(2[mm]-z)/(2[mm])^2"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 5, 3));
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    const double U = 0.01, H = 0.002, W = 0.004, L = 0.02, mu = 1e-3;
    for (double x : {2.0, 10.0, 18.0})
        for (double y : {0.5, 2.0, 3.5}) {
            QVERIFY2(near(valueAt(s, QStringLiteral("spf.u"), x, y, 1), 1.5 * U, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.u"), x, y, 1), 1.5 * U)));
            QVERIFY2(near(valueAt(s, QStringLiteral("spf.u"), x, y, 0.5), 1.5 * U * 0.75, 1e-5),
                     qPrintable(says(valueAt(s, QStringLiteral("spf.u"), x, y, 0.5), 1.125 * U)));
            QVERIFY2(std::abs(valueAt(s, QStringLiteral("spf.v"), x, y, 0.7)) < 1e-6 * U && std::abs(valueAt(s, QStringLiteral("spf.w"), x, y, 0.7)) < 1e-6 * U,
                     qPrintable(QStringLiteral("%1, %2").arg(valueAt(s, QStringLiteral("spf.v"), x, y, 0.7)).arg(valueAt(s, QStringLiteral("spf.w"), x, y, 0.7))));
        }
    const double drop = 12 * mu * U * L / (H * H);
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), 0, 2, 1), drop, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), 0, 2, 1), drop)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.px"), 7, 1, 0.3), -drop / L, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.px"), 7, 1, 0.3), -drop / L)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.U"), 7, 1, 1), 1.5 * U, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.U"), 7, 1, 1), 1.5 * U)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.vorty"), 7, 1, 0), 6 * U / H, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.vorty"), 7, 1, 0), 6 * U / H)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_inl1")), U * H * W, 1e-6), qPrintable(says(global(s, QStringLiteral("spf.Q_inl1")), U * H * W)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_out1")), U * H * W, 1e-5), qPrintable(says(global(s, QStringLiteral("spf.Q_out1")), U * H * W)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Umax")), 1.5 * U, 1e-6), qPrintable(says(global(s, QStringLiteral("spf.Umax")), 1.5 * U)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Fx_wall_spf")), drop * H * W, 1e-4), qPrintable(says(global(s, QStringLiteral("spf.Fx_wall_spf")), drop * H * W)));
}

void TestFem3Flow::developingFlowAsThePlanes()
{
    // Water coming in at 5 cm/s across plates 2 mm apart - Re 100 -, its
    // profile developing toward the parabola over some 10 mm: the inertia's
    // term at work. Its sides slipping, the 3D channel is the plane's: its
    // middle's speed along it as the 2D solver has it (no code of theirs
    // shared) - to five digits on 20 layers across the gap (on 10, 1.7 %
    // short at 16 mm: the inlet's corners).
    Model m = model3d(0.2);
    addBox(m, QStringLiteral("duct"), 0, 0, 0, 20, 0.6, 2);
    zDivisions(m, QStringLiteral("duct"), 20);
    addMaterial(m, QStringLiteral("water"), {{"rho", "1000[kg/m^3]"}, {"mu", "1e-3[Pa*s]"}});
    const QString spf = addPhysics(m, QStringLiteral("flow"));
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1, -0.01, -1, 21, 0.01, 3));
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1, 0.59, -1, 21, 0.61, 3));
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 2, 3), {{"U0", "0.05[m/s]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 2, 3));
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    QString err;
    std::optional<Model> plane = Model::fromJson(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["20", "2"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "inlet", "U0": "0.05[m/s]", "selection": {"of": ["duct"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.1"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json", &err);
    QVERIFY2(plane, qPrintable(err));
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(*plane);
    const GeometryBuild g = buildGeometry(*plane, *ps);
    QVERIFY(g.ok());
    const StudyRun run = runStudy(*plane, ps, g.topology, nullptr, QString());
    QVERIFY2(run.ok(), qPrintable(run.error));
    const Solution& s2 = *run.solutions.back();
    const Locator locator(s2.mesh());
    double worst = 0;
    for (double x : {1.0, 2.0, 4.0, 8.0, 16.0}) {
        QString why2;
        const double planar = evaluateAt(s2, locator, QStringLiteral("spf.u"), QPointF(x, 1), &why2).value_or(NAN);
        const double solid = valueAt(sv.s(), QStringLiteral("spf.u"), x, 0.3, 1);
        worst = std::max(worst, std::abs(solid - planar) / planar);
        QVERIFY2(near(solid, planar, 0.002), qPrintable(QStringLiteral("x = %1 mm: ").arg(x) + says(solid, planar)));
    }
    qInfo("developing flow: 3D against the plane's, its middle's speed within %.3f %%; at 16 mm %.5f m/s (developed 0.075)", 100 * worst,
          valueAt(sv.s(), QStringLiteral("spf.u"), 16, 0.3, 1));
    // Developing: faster at the middle the further along.
    QVERIFY(valueAt(sv.s(), QStringLiteral("spf.u"), 2, 0.3, 1) < valueAt(sv.s(), QStringLiteral("spf.u"), 8, 0.3, 1));
}

void TestFem3Flow::hagenPoiseuillePipe()
{
    // A pipe of radius 1 mm, 10 mm up along z: w = 2 U (1 - r²/R²) in at
    // its bottom, the pressure falling by 8 µ L U / R², Q = π R² U - its
    // circle a polygon of quadratic arcs.
    Model m = model3d(0.25);
    addCylinder(m, QStringLiteral("pipe"), 1, 10);
    zDivisions(m, QStringLiteral("pipe"), 10);
    addMaterial(m, QStringLiteral("water"), {{"rho", "1000[kg/m^3]"}, {"mu", "1e-3[Pa*s]"}});
    const QString spf = addPhysics(m, QStringLiteral("flow"));
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-2, -2, -0.01, 2, 2, 0.01), {{"U0", "2*0.02[m/s]*(1-(x^2+y^2)/(1[mm])^2)"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(-2, -2, 9.99, 2, 2, 10.01));
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    const double U = 0.02, R = 0.001, L = 0.01, mu = 1e-3;
    const double drop = 8 * mu * L * U / (R * R);
    const double wc = valueAt(s, QStringLiteral("spf.w"), 0, 0, 5), p0 = valueAt(s, QStringLiteral("spf.p"), 0.3, 0, 0);
    qInfo("a 3D pipe: w %.6f m/s at its axis (%.6f), the pressure %.6f Pa in (%.6f), Q %.6e m³/s (%.6e)", wc, 2 * U, p0, drop,
          global(s, QStringLiteral("spf.Q_out1")), M_PI * R * R * U);
    QVERIFY2(near(wc, 2 * U, 0.01), qPrintable(says(wc, 2 * U)));
    QVERIFY2(near(p0, drop, 0.02), qPrintable(says(p0, drop)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_out1")), global(s, QStringLiteral("spf.Q_inl1")), 1e-3),
             qPrintable(says(global(s, QStringLiteral("spf.Q_out1")), global(s, QStringLiteral("spf.Q_inl1")))));
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_inl1")), M_PI * R * R * U, 0.01), qPrintable(says(global(s, QStringLiteral("spf.Q_inl1")), M_PI * R * R * U)));
    QVERIFY2(std::abs(valueAt(s, QStringLiteral("spf.u"), 0.3, 0.2, 5)) < 1e-3 * U, qPrintable(QString::number(valueAt(s, QStringLiteral("spf.u"), 0.3, 0.2, 5))));
}

void TestFem3Flow::startUpInTime()
{
    // The channel's water at rest, 8 mPa across its 20 mm switched on: its
    // middle's speed as the plane's series has it, G H²/8µ - Σ (odd n) 4 G
    // H²/(µ π³ n³) (-1)^((n-1)/2) exp(-n² π² ν t / H²) - Stokes'.
    Model m = channel(false);
    const QString spf = QStringLiteral("spf");
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 5, 3), {{"kind", "pressure"}, {"p0", "0.04[Pa]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 5, 3));
    for (Node& c : m.root.children)
        if (c.type == QLatin1String("study")) {
            for (Node& st : c.children) st.enabled = false;
            Node step = m.make(QStringLiteral("transient"));
            step.props.insert(QStringLiteral("times"), QStringLiteral("range(0, 0.5, 2)"));
            step.props.insert(QStringLiteral("rtol"), QStringLiteral("1e-5"));
            QVERIFY(m.add(c.tag, step) != nullptr);
            break;
        }
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    Solution3& s = sv.s();
    QCOMPARE(s.snapshotCount(), 5);
    const double G = 0.04 / 0.02, H = 0.002, mu = 1e-3, nu = 1e-6;
    auto exact = [&](double t) {
        double u = G * H * H / (8 * mu);
        for (int n = 1; n < 200; n += 2) u -= 4 * G * H * H / (mu * std::pow(M_PI * n, 3)) * ((n / 2) % 2 ? -1 : 1) * std::exp(-n * n * M_PI * M_PI * nu * t / (H * H));
        return u;
    };
    for (int k = 1; k < s.snapshotCount(); ++k) {
        s.select(k);
        const double t = s.snapshotTime(k), want = exact(t), got = valueAt(s, QStringLiteral("spf.u"), 10, 2, 1);
        QVERIFY2(near(got, want, 0.01), qPrintable(QStringLiteral("t = %1 s: ").arg(t) + says(got, want)));
    }
}

void TestFem3Flow::fanAtTheIntake()
{
    // An intake fan of 1 Pa at no flow, 2e-7 m³/s free: where its curve
    // meets the channel's 7.5e6 Pa per m³/s, 8e-8 m³/s at 0.6 Pa - Stokes'
    // (its p0 the static pressure), exact.
    Model m = channel(false);
    const QString spf = QStringLiteral("spf");
    addFeature(m, spf, QStringLiteral("flow/fan"), boxRule(-0.01, -1, -1, 0.01, 5, 3), {{"dp0", "1[Pa]"}, {"Qmax", "2e-7[m^3/s]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 5, 3));
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_fan1")), 8e-8, 1e-5), qPrintable(says(global(s, QStringLiteral("spf.Q_fan1")), 8e-8)));
    QVERIFY2(near(global(s, QStringLiteral("spf.dp_fan1")), 0.6, 1e-5), qPrintable(says(global(s, QStringLiteral("spf.dp_fan1")), 0.6)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), 0, 2, 1), 0.6, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), 0, 2, 1), 0.6)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_out1")), 8e-8, 1e-5), qPrintable(says(global(s, QStringLiteral("spf.Q_out1")), 8e-8)));
}

void TestFem3Flow::fanInTheDuct()
{
    // The same fan between the duct's two halves, open at both ends: the
    // same operating point, its jump spread over the prisms beside it.
    Model m = channel(false, true);
    const QString spf = QStringLiteral("spf");
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 5, 3), {{"kind", "pressure"}, {"p0", "0[Pa]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 5, 3));
    addFeature(m, spf, QStringLiteral("flow/fan"), boxRule(9.99, -1, -1, 10.01, 5, 3), {{"dp0", "1[Pa]"}, {"Qmax", "2e-7[m^3/s]"}});
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_fan1")), 8e-8, 1e-5), qPrintable(says(global(s, QStringLiteral("spf.Q_fan1")), 8e-8)));
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_out1")), 8e-8, 1e-5), qPrintable(says(global(s, QStringLiteral("spf.Q_out1")), 8e-8)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.u"), 10, 2, 1), 1.5 * 8e-8 / (0.002 * 0.004), 1e-5),
             qPrintable(says(valueAt(s, QStringLiteral("spf.u"), 10, 2, 1), 0.015)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), 5, 2, 1), -0.15, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), 5, 2, 1), -0.15)));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), 15, 2, 1), 0.15, 1e-5), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), 15, 2, 1), 0.15)));
}

void TestFem3Flow::aThinWallShutsTheDuct()
{
    // A wall across the channel between its halves, 1 Pa against it: nothing
    // through (as the plane's: one pressure across it, 81 % of the open
    // flow) - Stokes' and Navier-Stokes'.
    for (const bool inertia : {false, true}) {
    Model m = channel(inertia, true);
    const QString spf = QStringLiteral("spf");
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 5, 3), {{"kind", "pressure"}, {"p0", "1[Pa]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 5, 3));
    addFeature(m, spf, QStringLiteral("flow/wall"), boxRule(9.99, -1, -1, 10.01, 5, 3));
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    const double open = 1.0 / 7.5e6;
    for (const char* q : {"spf.Q_inl1", "spf.Q_out1"})
        QVERIFY2(std::abs(global(s, QString::fromLatin1(q))) < 1e-9 * open, qPrintable(QStringLiteral("%1: %2").arg(q).arg(global(s, QString::fromLatin1(q)))));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), 5, 2, 1), 1, 1e-9), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), 5, 2, 1), 1)));
    QVERIFY2(std::abs(valueAt(s, QStringLiteral("spf.p"), 15, 2, 1)) < 1e-9, qPrintable(QString::number(valueAt(s, QStringLiteral("spf.p"), 15, 2, 1))));
    QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), 9.97, 2, 1), 1, 1e-9), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), 9.97, 2, 1), 1)));
    QVERIFY2(std::abs(valueAt(s, QStringLiteral("spf.p"), 10.03, 2, 1)) < 1e-9, qPrintable(QString::number(valueAt(s, QStringLiteral("spf.p"), 10.03, 2, 1))));
    QVERIFY2(near(global(s, QStringLiteral("spf.Fx_wall1")), 1 * 0.002 * 0.004, 1e-6), qPrintable(says(global(s, QStringLiteral("spf.Fx_wall1")), 8e-6)));
    for (const char* q : {"spf.Fy_wall1", "spf.Fz_wall1"})
        QVERIFY2(std::abs(global(s, QString::fromLatin1(q))) < 1e-9 * 8e-6, qPrintable(QStringLiteral("%1: %2").arg(q).arg(global(s, QString::fromLatin1(q)))));
    }
}

void TestFem3Flow::aPressureInletsTotalPressure()
{
    // Navier-Stokes from a pressure inlet of 0.6 Pa: its p0 the total
    // pressure of the water at rest outside, ρu²/2 less where it comes in
    // (as the plane's) - its gap in 10 layers.
    Model m = channel(true, false, 10);
    const QString spf = QStringLiteral("spf");
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 5, 3), {{"kind", "pressure"}, {"p0", "0.6[Pa]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(19.99, -1, -1, 20.01, 5, 3));
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    const double u = valueAt(s, QStringLiteral("spf.u"), 0, 2, 1), p = valueAt(s, QStringLiteral("spf.p"), 0, 2, 1);
    const double want = 0.6 - 0.5 * 1000 * u * u;
    qInfo("a 3D pressure inlet: %.4f Pa where it comes in at %.4f m/s (%.4f Pa)", p, u, want);
    QVERIFY2(std::abs(p - want) < 0.05 * 0.5 * 1000 * u * u, qPrintable(says(p, want)));
    QVERIFY2(global(s, QStringLiteral("spf.Q_inl1")) < 0.99 * 8e-8 && global(s, QStringLiteral("spf.Q_inl1")) > 0.8 * 8e-8,
             qPrintable(QString::number(global(s, QStringLiteral("spf.Q_inl1")))));
}

void TestFem3Flow::aPipeWhoseWallSlips()
{
    // A pipe whose curved wall slips (by a penalty: it is no plane across an
    // axis), 2 cm/s in evenly, 10 mPa at its outlet: the flow plug-like all
    // along, the pressure the outlet's - none leaving through the wall it
    // would push out of, were it not held.
    Model m = model3d(0.3);
    addCylinder(m, QStringLiteral("pipe"), 1, 5);
    zDivisions(m, QStringLiteral("pipe"), 5);
    addMaterial(m, QStringLiteral("water"), {{"rho", "1000[kg/m^3]"}, {"mu", "1e-3[Pa*s]"}});
    const QString spf = addPhysics(m, QStringLiteral("flow"));
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1.1, -1.1, -0.1, 1.1, 1.1, 5.1));
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-2, -2, -0.01, 2, 2, 0.01), {{"U0", "0.02[m/s]"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(-2, -2, 4.99, 2, 2, 5.01), {{"p0", "0.01[Pa]"}});
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    QVERIFY2(near(global(s, QStringLiteral("spf.Q_out1")), global(s, QStringLiteral("spf.Q_inl1")), 1e-4),
             qPrintable(says(global(s, QStringLiteral("spf.Q_out1")), global(s, QStringLiteral("spf.Q_inl1")))));
    for (const auto& pt : {std::array<double, 3>{0, 0, 2.5}, std::array<double, 3>{0.8, 0.3, 1}, std::array<double, 3>{-0.5, 0.7, 4}}) {
        QVERIFY2(near(valueAt(s, QStringLiteral("spf.w"), pt[0], pt[1], pt[2]), 0.02, 1e-4), qPrintable(says(valueAt(s, QStringLiteral("spf.w"), pt[0], pt[1], pt[2]), 0.02)));
        QVERIFY2(near(valueAt(s, QStringLiteral("spf.p"), pt[0], pt[1], pt[2]), 0.01, 1e-3), qPrintable(says(valueAt(s, QStringLiteral("spf.p"), pt[0], pt[1], pt[2]), 0.01)));
    }
}

void TestFem3Flow::heatCarriedFromTheWalls()
{
    // The developed flow between the plates, 1 mm apart now, the plates at
    // 310 K and 300 K coming in: down the channel the temperature's
    // difference from them decays as exp(-λx), λ = Nu k / (ρ Cp U H²), Nu
    // 7.5407 (Pe 200), the flow's velocity carrying the heat.
    Model m = model3d(0.25);
    addBox(m, QStringLiteral("duct"), 0, 0, 0, 40, 1, 1);
    zDivisions(m, QStringLiteral("duct"), 4);
    addMaterial(m, QStringLiteral("fluid"), {{"rho", "1000[kg/m^3]"}, {"mu", "1e-3[Pa*s]"}, {"k", "0.1[W/(m*K)]"}, {"Cp", "2000[J/(kg*K)]"}});
    const QString spf = addPhysics(m, QStringLiteral("flow"));
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1, -0.01, -1, 41, 0.01, 2));
    addFeature(m, spf, QStringLiteral("flow/symmetry"), boxRule(-1, 0.99, -1, 41, 1.01, 2));
    addFeature(m, spf, QStringLiteral("flow/inlet"), boxRule(-0.01, -1, -1, 0.01, 2, 2), {{"U0", "6*0.01[m/s]*z*(1[mm]-z)/(1[mm])^2"}});
    addFeature(m, spf, QStringLiteral("flow/outlet"), boxRule(39.99, -1, -1, 40.01, 2, 2));
    const QString ht = addPhysics(m, QStringLiteral("heat"), {{"order", "2"}});
    addFeature(m, ht, QStringLiteral("heat/fluid"), QJsonObject{{QStringLiteral("all"), true}});
    addFeature(m, ht, QStringLiteral("heat/temperature"), boxRule(-1, -1, -0.01, 41, 2, 0.01), {{"T0", "310[K]"}});
    addFeature(m, ht, QStringLiteral("heat/temperature"), boxRule(-1, -1, 0.99, 41, 2, 1.01), {{"T0", "310[K]"}});
    addFeature(m, ht, QStringLiteral("heat/temperature"), boxRule(-0.01, -1, -1, 0.01, 2, 2), {{"T0", "300[K]"}});
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const Solution3& s = sv.s();
    const double t1 = 310 - valueAt(s, QStringLiteral("ht.T"), 20, 0.5, 0.5), t2 = 310 - valueAt(s, QStringLiteral("ht.T"), 35, 0.5, 0.5);
    const double nu = std::log(t1 / t2) / 0.015 * 1000 * 2000 * 0.01 * 1e-6 / 0.1;
    qInfo("heat carried in 3D: Nu %.4f (7.5407)", nu);
    QVERIFY2(near(nu, 7.5407, 0.02), qPrintable(says(nu, 7.5407)));
}

void TestFem3Flow::aLayerTooThinToResolve()
{
    // Heat carried at 1 m/s against a conduction of 1e-4 through a bar 1 m
    // long: 0 in, 1 held at the outflow - a layer 0.1 mm thick, far thinner
    // than a prism. Streamline upwind keeps it at 0 to within a few prisms of
    // the layer (Galerkin's alone wiggles from end to end; the linear prisms
    // dip 0.07 K two prisms short of it). Its ρCp 1, then water's 4e6, k
    // with it: the same (its upwinding along ρCp u - along u alone, water's
    // wiggled).
    double first = std::nan("");
    for (const auto& props : {std::pair<const char*, const char*>{"1e-4[W/(m*K)]", "1[J/(kg*K)]"},
                              std::pair<const char*, const char*>{"400[W/(m*K)]", "4e6[J/(kg*K)]"}}) {
    Model m = model3d(0.05);
    addBox(m, QStringLiteral("bar"), 0, 0, 0, 1000, 100, 100);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("50"));
    zDivisions(m, QStringLiteral("bar"), 2);
    const QString ht = addPhysics(m, QStringLiteral("heat"));
    addFeature(m, ht, QStringLiteral("heat/fluid"), QJsonObject{{QStringLiteral("all"), true}},
               {{"source", "user"}, {"k", props.first}, {"rho", "1[kg/m^3]"}, {"Cp", props.second}, {"velocity", "user"}, {"ux", "1[m/s]"}});
    addFeature(m, ht, QStringLiteral("heat/temperature"), boxRule(-0.01, -1, -1, 0.01, 101, 101), {{"T0", "0[K]"}});
    addFeature(m, ht, QStringLiteral("heat/temperature"), boxRule(999.99, -1, -1, 1000.01, 101, 101), {{"T0", "1[K]"}});
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    double upstream = 0, lo = 1, hi = 0;
    for (double x = 10; x < 990; x += 13)
        for (double y : {20.0, 50.0, 80.0}) {
            const double T = valueAt(sv.s(), QStringLiteral("ht.T"), x, y, 50);
            lo = std::min(lo, T);
            hi = std::max(hi, T);
            if (x < 800) upstream = std::max(upstream, std::abs(T));
        }
    qInfo("a layer too thin in 3D: T from %.4f to %.4f K, upstream within %.2e K", lo, hi, upstream);
    QVERIFY2(upstream < 1e-3, qPrintable(QString::number(upstream)));
    QVERIFY2(lo > -0.1 && hi < 1.02, qPrintable(QStringLiteral("%1 to %2").arg(lo).arg(hi)));
    // The two the same field: T 50 mm short of the outflow.
    const double near50 = valueAt(sv.s(), QStringLiteral("ht.T"), 950, 50, 50);
    if (std::isnan(first))
        first = near50;
    else
        QVERIFY2(std::abs(near50 - first) <= 1e-9 + 1e-6 * std::abs(first), qPrintable(says(near50, first)));
    }
}

namespace {

/// Whether \a e is an LU's estimate on \a mesh's whole space of \a order,
/// \a c unknowns a node, as fem3_estimate makes it: its factor 1.65 (n /
/// 100,000)^0.29 times the Cholesky's of c x c blocks, its work 1.1 (n /
/// 100,000)^0.64 times the scalar fit's at its unknowns with the nodes'
/// nonzeros a row - neither below the Cholesky's. Empty, or what differs.
QString notAnLus(const Estimate3& e, std::shared_ptr<const Mesh3> mesh, int order, double c)
{
    const Space3 sp(mesh, order);
    const Pattern3 p = patternOn(sp);
    const double n = double(p.dofs) * c, nnz = double(p.nonzeros) * c * c;
    const double entries = double(p.elements) * (sp.perElement() * c) * (sp.perElement() * c);
    const double matrix = 12 * nnz + 4 * n;
    const double factor = c * c * directSolverBytes(n / c, nnz / (c * c));
    const double bytes = std::max(16 * entries + 2 * matrix, matrix + std::max(1.0, 1.65 * std::pow(n / 1e5, 0.29)) * factor) + 48 * n;
    const double seconds = assemblySeconds(entries) + std::max(1.0, 1.1 * std::pow(n / 1e5, 0.64)) * directSolverSeconds(n, nnz / c);
    if (e.method == QLatin1String("direct") && e.unknowns == qint64(n) && std::abs(e.directBytes / bytes - 1) < 1e-12
        && std::abs(e.directSeconds / seconds - 1) < 1e-12)
        return {};
    return QStringLiteral("%1 (%2 unknowns, wanted %3): %4 / %5 bytes, %6 / %7 s")
        .arg(e.method)
        .arg(e.unknowns)
        .arg(n)
        .arg(e.directBytes)
        .arg(bytes)
        .arg(e.directSeconds)
        .arg(seconds);
}

} // namespace

void TestFem3Flow::anEstimateAsAnLusIs()
{
    // Its estimate against whole Stokes solves measured (M2 Ultra, each in a
    // process of its own: the peak above the mesh's, the wall time): water
    // in a box 10 mm a side, its plan's triangles and its layers of 10 /
    // divisions, coming in at its left, out at its right - by LU alone, its
    // factor filling faster than a Cholesky's as it grows. Its memory within
    // 30 %, its time within 0.7 to 1.6 times (1.06 to 1.23 measured, its
    // timings within 20 % of each other); the solver's own the same.
    const struct {
        int divisions;
        double MB, seconds;
    } measured[] = {{9, 1175, 0.98}, {12, 3600, 3.65}, {15, 11300, 14.1}};
    for (const auto& r : measured) {
        Model m = model3d(10.0 / r.divisions);
        addBox(m, QStringLiteral("box"), 0, 0, 0, 10, 10, 10);
        zDivisions(m, QStringLiteral("box"), r.divisions);
        addMaterial(m, QStringLiteral("water"), {{"rho", "1000[kg/m^3]"}, {"mu", "1e-3[Pa*s]"}});
        addPhysics(m, QStringLiteral("flow"), {{"inertia", false}});
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        const std::vector<Estimate3> e = estimate3(m, mb.mesh);
        QCOMPARE(int(e.size()), 1);
        QCOMPARE(e.front().method, QStringLiteral("direct"));
        const QString why = notAnLus(e.front(), mb.mesh, 2, 4);
        // Past a limit multigrid's estimate would fit, not offered the
        // iterative solver: it solves by LU all the same.
        QVERIFY(e.front().iterativeBytes < e.front().directBytes);
        const QString past = pastTheLimit(e, e.front().iterativeBytes);
        QVERIFY2(past.contains(QStringLiteral("a coarser mesh")) && !past.contains(QStringLiteral("iterative")), qPrintable(past));
        QVERIFY2(why.isEmpty(), qPrintable(why));
        const double bytes = e.front().bytes() / (r.MB * 1048576), seconds = e.front().seconds() / r.seconds;
        QVERIFY2(bytes > 0.7 && bytes < 1.3 && seconds > 0.7 && seconds < 1.6,
                 qPrintable(QStringLiteral("%1 divisions: %2 unknowns, memory %3 and time %4 of the measured").arg(r.divisions).arg(e.front().unknowns).arg(bytes).arg(seconds)));
    }
    // A semiconductor's Newton steps by LU too, whatever the solver asked
    // (three unknowns a node, of order 1); on a small mesh a flow's and its
    // no less than a Cholesky's (its fits' factors below one there).
    for (const auto& [type, divisions] : {std::pair{"flow", 2}, std::pair{"semiconductor", 2}, std::pair{"semiconductor", 20}}) {
        Model m = model3d(10.0 / divisions);
        addBox(m, QStringLiteral("box"), 0, 0, 0, 10, 10, 10);
        zDivisions(m, QStringLiteral("box"), divisions);
        addPhysics(m, QString::fromLatin1(type));
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
        QVERIFY(mb.mesh);
        const bool flow = QLatin1String(type) == QLatin1String("flow");
        const std::vector<Estimate3> e = estimate3(m, mb.mesh, QStringLiteral("iterative"));
        QCOMPARE(int(e.size()), 1);
        const QString why = notAnLus(e.front(), mb.mesh, flow ? 2 : 1, flow ? 4 : 3);
        QVERIFY2(why.isEmpty(), qPrintable(QStringLiteral("%1, %2 divisions: %3").arg(QLatin1String(type)).arg(divisions).arg(why)));
        // (Below 18,000 unknowns its memory's floor; past it the fit's.)
        QVERIFY2((e.front().unknowns < 18000) == (divisions == 2), qPrintable(QString::number(e.front().unknowns)));
    }
    // (The solver's, said as it begins: a channel's, as estimate3()'s.)
    const Model m = channel(false);
    const Solved sv = solve(m);
    QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
    const std::vector<Estimate3> before = estimate3(m, sv.mesh);
    QVERIFY(before.size() == 1 && sv.r.estimates.size() == 1);
    QCOMPARE(sv.r.estimates.front().method, QStringLiteral("direct"));
    QCOMPARE(sv.r.estimates.front().directBytes, before.front().directBytes);
    QCOMPARE(sv.r.estimates.front().directSeconds, before.front().directSeconds);
    // Said solved by a direct solve alone - no solver asked -, where heat
    // with the direct solver asked says so, and iterating says neither.
    const QString log = sv.r.log.join(QLatin1Char('\n'));
    QVERIFY2(log.contains(QStringLiteral("(by a direct solve alone)")) && !log.contains(QStringLiteral("(direct asked)")), qPrintable(log));
    Model mh = model3d(1);
    addBox(mh, QStringLiteral("box"), 0, 0, 0, 4, 4, 2);
    addPhysics(mh, QStringLiteral("heat"));
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(mh);
    const GeometryBuild3 g = buildGeometry3(mh, *ps);
    QVERIFY(g.ok());
    const Mesh3Build mb = buildMesh3(mh, *ps, g.topology);
    QVERIFY(mb.mesh);
    const QString asked = estimateText(estimate3(mh, mb.mesh, QStringLiteral("direct")).front());
    const QString iterated = estimateText(estimate3(mh, mb.mesh, QStringLiteral("iterative")).front());
    QVERIFY2(asked.endsWith(QStringLiteral(" (direct asked)")), qPrintable(asked));
    QVERIFY2(!iterated.contains(QStringLiteral("direct asked")) && !iterated.contains(QStringLiteral("alone")), qPrintable(iterated));
    // Nothing asked - auto where a Cholesky is multithreaded, else
    // iterating -: nothing said.
    const Estimate3 none = estimate3(mh, mb.mesh, QString()).front();
    QVERIFY2(none.method != QLatin1String("direct") && !estimateText(none).endsWith(QLatin1Char(')')), qPrintable(estimateText(none)));
    // (Heat past a limit multigrid's estimate would fit offered the
    // iterative solver, as a flow is not - above.)
    Estimate3 heat = estimate3(mh, mb.mesh, QStringLiteral("direct")).front();
    heat.iterativeBytes = 0.5 * heat.directBytes;
    QVERIFY(pastTheLimit({heat}, heat.iterativeBytes).contains(QStringLiteral("the iterative solver")));
}

QTEST_GUILESS_MAIN(TestFem3Flow)
#include "test_fem3_flow.moc"
