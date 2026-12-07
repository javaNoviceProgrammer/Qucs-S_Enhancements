/*
 * test_fem3_acoustics.cpp - pressure acoustics solved in 3D (multiphysics/
 *                           fem3_acoustics.cpp): a duct's plane waves against
 *                           their exact pressure, velocity, level and power
 *                           for each end the plane's test takes; a duct's
 *                           cross mode, travelling and evanescent; a
 *                           monopole's field through spherical waves going
 *                           out; cylindrical waves against the plane's own
 *                           solve; a rigid box's modes; a resonance refused
 *                           with no loss and with too small a one, each part
 *                           of the fluid judged by itself; a pressure and
 *                           a soft wall held on a face inside the fluid,
 *                           and a part behind it judged by itself;
 *                           its estimate; and what is refused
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
#include "fem3_solver.h"
#include "fem_results.h"
#include "fem_solver.h"

#include <QJsonDocument>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <complex>
#include <functional>

using namespace qucs_s::fem;

namespace {

using cd = std::complex<double>;

const double Rho = 1.204, C0 = 343.2;

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject rule(const char* json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

QJsonObject ofSide(const QString& object, const QString& side)
{
    return QJsonObject{{QStringLiteral("of"), QJsonArray{object}}, {QStringLiteral("side"), side}};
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

/// Divisions along z of an object's layers.
void zDivisions(Model& m, const QString& object, int count)
{
    Node z = m.make(QStringLiteral("mesh/zdistribution"));
    z.props.insert(QStringLiteral("selection"), objects(object));
    z.props.insert(QStringLiteral("count"), count);
    m.add(m.mesh().tag, z);
}

/// A pressure acoustics of \a order on \a selection (empty: everywhere),
/// its default Pressure Acoustics Model the user's air (ρ 1.204 kg/m³, c
/// 343.2 m/s) and its loss factor \a eta - or its material's, \a user false.
QString addAcoustics(Model& m, int order, const QString& eta = QStringLiteral("0"), const QJsonObject& selection = {}, bool user = true)
{
    Node p = m.make(QStringLiteral("acoustics"));
    p.props.insert(QStringLiteral("order"), QString::number(order));
    if (!selection.isEmpty()) p.props.insert(QStringLiteral("selection"), selection);
    const QString tag = p.tag;
    QString why;
    if (!m.add(m.component().tag, p, -1, &why)) return QString();
    for (Node& c : m.find(tag)->children)
        if (c.type == QLatin1String("acoustics/model")) {
            if (user) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                c.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
            }
            c.props.insert(QStringLiteral("eta"), eta);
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

/// Its study's one step: a Frequency Domain step at \a frequencies, or an
/// Eigenfrequency step of \a modes (frequencies empty).
void onlyStep(Model& m, const QString& frequencies, int modes = 0, const QString& about = {})
{
    for (Node& st : m.root.children)
        if (st.type == QLatin1String("study")) {
            for (Node& c : st.children) c.enabled = false;
            Node e = m.make(frequencies.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
            if (frequencies.isEmpty()) {
                e.props.insert(QStringLiteral("count"), modes);
                if (!about.isEmpty()) e.props.insert(QStringLiteral("fshift"), about);
            } else {
                e.props.insert(QStringLiteral("frequencies"), frequencies);
            }
            st.children.push_back(e);
        }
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

/// The complex pressure at a point (mm).
cd pressureAt(const Solution3& s, const QString& tag, double x, double y, double z)
{
    return cd(valueAt(s, tag + QStringLiteral(".p"), x, y, z), valueAt(s, tag + QStringLiteral(".p_im"), x, y, z));
}

double global(const Solution3& s, const QString& name)
{
    return s.global(name).value_or(std::nan(""));
}

QString why(const Solved& sv)
{
    return sv.error + QLatin1Char('\n') + sv.r.log.join(QLatin1Char('\n'));
}

QString complexText(cd z)
{
    return QStringLiteral("%1%2j").arg(z.real(), 0, 'g', 7).arg(z.imag(), 0, 'g', 7, QLatin1Char('+'));
}

} // namespace

class TestFem3Acoustics : public QObject
{
    Q_OBJECT

private slots:
    // A duct 500 x 20 x 20 mm, plane waves along it at 1 kHz: driven at its
    // left by a velocity, a pressure or a plane wave coming in at its right,
    // ended by a radiation, an impedance (lossy fluid too), a hard or a soft
    // wall - p = a e^{-jkx} + b e^{jkx}, the plane's test's own cases: its
    // pressure, velocity, level, its power out and its largest |p|; its air
    // its material's.
    void ductsAsThePlanesAre()
    {
        const double L = 0.5, f = 1000, w = 2 * M_PI * f, v0 = 1e-3, area = 0.02 * 0.02;
        struct Case {
            const char* name;
            int leftKind;    // 0 a velocity v0 in, 1 a pressure of 1 Pa, 2 hard
            int rightKind;   // 0 radiation, 1 impedance, 2 hard, 3 soft
            cd Z;
            double pin, eta;
        };
        const Case cases[] = {
            {"radiation", 0, 0, 0, 0, 0},       {"impedance", 0, 1, cd(826.4, 413.2), 0, 0}, {"lossy impedance", 0, 1, cd(826.4, 413.2), 0, 0.05},
            {"lossy radiation", 0, 0, 0, 0, 0.05}, {"hard end", 0, 2, 0, 0, 0},              {"soft end", 1, 3, 0, 0, 0},
            {"incident", 2, 0, 0, 1, 0},
        };
        for (const Case& k : cases) {
            const QString name = QString::fromLatin1(k.name);
            Model m = model3d(10);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 500, 20, 20);
            zDivisions(m, QStringLiteral("duct"), 2);
            addMaterial(m, QStringLiteral("air"), {{QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]")}, {QStringLiteral("cs"), QStringLiteral("343.2[m/s]")}},
                        objects(QStringLiteral("duct")));
            // (A lossless duct's η left empty: none given, nought.)
            const QString ac = addAcoustics(m, 2, k.eta > 0 ? QString::number(k.eta) : QString(), {}, false);
            QVERIFY2(!ac.isEmpty(), "pressure acoustics not added to a 3D model");
            const QJsonObject left = ofSide(QStringLiteral("duct"), QStringLiteral("left")), right = ofSide(QStringLiteral("duct"), QStringLiteral("right"));
            if (k.leftKind == 0) addFeature(m, ac, QStringLiteral("acoustics/velocity"), left, {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            if (k.leftKind == 1) addFeature(m, ac, QStringLiteral("acoustics/pressure"), left, {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
            if (k.rightKind == 0)
                addFeature(m, ac, QStringLiteral("acoustics/radiation"), right, {{QStringLiteral("pin"), QStringLiteral("%1[Pa]").arg(k.pin)}});
            if (k.rightKind == 1)
                addFeature(m, ac, QStringLiteral("acoustics/impedance"), right,
                           {{QStringLiteral("Z"), QStringLiteral("%1[Pa*s/m]").arg(k.Z.real())}, {QStringLiteral("Zim"), QStringLiteral("%1[Pa*s/m]").arg(k.Z.imag())}});
            if (k.rightKind == 3) addFeature(m, ac, QStringLiteral("acoustics/soft"), right);
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            // Its air's ρ and c its material's, its η as given (none: 0).
            QCOMPARE(valueAt(s, ac + QStringLiteral(".rho"), 250, 10, 10), Rho);
            QCOMPARE(valueAt(s, ac + QStringLiteral(".c"), 250, 10, 10), C0);
            QCOMPARE(valueAt(s, ac + QStringLiteral(".eta"), 250, 10, 10), k.eta);
            const cd kw = w / (C0 * std::sqrt(cd(1, k.eta))), j(0, 1);
            // p = a e^{-jkx} + b e^{jkx}: [row0; row1] [a; b] = [r0; r1].
            cd mm[2][2], rhs[2];
            if (k.leftKind == 0) {   // -(1/ρ) p'(0) = jω v0
                mm[0][0] = j * kw / Rho;
                mm[0][1] = -j * kw / Rho;
                rhs[0] = j * w * v0;
            } else if (k.leftKind == 1) {
                mm[0][0] = mm[0][1] = 1;
                rhs[0] = 1;
            } else {
                mm[0][0] = 1;
                mm[0][1] = -1;
                rhs[0] = 0;
            }
            const cd ea = std::exp(-j * kw * L), eb = std::exp(j * kw * L);
            if (k.rightKind == 3) {
                mm[1][0] = ea;
                mm[1][1] = eb;
                rhs[1] = 0;
            } else {
                const cd alpha = k.rightKind == 0 ? j * kw / Rho : k.rightKind == 1 ? j * w / k.Z : cd(0);
                const cd beta = k.rightKind == 0 ? 2.0 * j * kw / Rho : cd(0);
                mm[1][0] = (-j * kw / Rho + alpha) * ea;
                mm[1][1] = (j * kw / Rho + alpha) * eb;
                rhs[1] = beta * k.pin;
            }
            const cd det = mm[0][0] * mm[1][1] - mm[0][1] * mm[1][0];
            const cd a = (rhs[0] * mm[1][1] - mm[0][1] * rhs[1]) / det, b = (mm[0][0] * rhs[1] - mm[1][0] * rhs[0]) / det;
            double scale = 0;
            for (double x = 0; x <= L + 1e-9; x += L / 50) scale = std::max(scale, std::abs(a * std::exp(-j * kw * x) + b * std::exp(j * kw * x)));
            for (const double x : {0.002, 0.1, 0.25, 0.4, 0.498})
                for (const auto& [y, z] : {std::pair{10.0, 10.0}, std::pair{3.0, 17.0}}) {
                    const cd exact = a * std::exp(-j * kw * x) + b * std::exp(j * kw * x);
                    const cd got = pressureAt(s, ac, x * 1e3, y, z);
                    QVERIFY2(std::abs(got - exact) < 1e-4 * scale,
                             qPrintable(QStringLiteral("%1 at %2 m: p %3, exactly %4").arg(name).arg(x).arg(complexText(got), complexText(exact))));
                    // Its velocity -p'/(jωρ), across it nought; its level.
                    const cd vex = -(-j * kw * a * std::exp(-j * kw * x) + j * kw * b * std::exp(j * kw * x)) / (j * w * Rho);
                    const cd vx(valueAt(s, ac + QStringLiteral(".vx"), x * 1e3, y, z), valueAt(s, ac + QStringLiteral(".vx_im"), x * 1e3, y, z));
                    QVERIFY2(std::abs(vx - vex) < 1e-3 * scale / (Rho * C0),
                             qPrintable(QStringLiteral("%1 at %2 m: vx %3, exactly %4").arg(name).arg(x).arg(complexText(vx), complexText(vex))));
                    for (const char* across : {".vy", ".vy_im", ".vz", ".vz_im"})
                        QVERIFY2(std::abs(valueAt(s, ac + QString::fromLatin1(across), x * 1e3, y, z)) < 1e-3 * scale / (Rho * C0),
                                 qPrintable(QStringLiteral("%1 at %2 m: %3 not nought").arg(name).arg(x).arg(QString::fromLatin1(across))));
                    // Its intensity ½ Re(p v*), along it alone.
                    const double Iex = 0.5 * (exact * std::conj(vex)).real(), Imost = 0.5 * scale * scale / (Rho * C0);
                    QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".Ix"), x * 1e3, y, z) - Iex) < 2e-3 * Imost,
                             qPrintable(QStringLiteral("%1 at %2 m: Ix %3, exactly %4").arg(name).arg(x).arg(valueAt(s, ac + QStringLiteral(".Ix"), x * 1e3, y, z)).arg(Iex)));
                    QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".normI"), x * 1e3, y, z) - std::abs(Iex)) < 2e-3 * Imost,
                             qPrintable(QStringLiteral("%1 at %2 m: normI %3, exactly %4").arg(name).arg(x).arg(valueAt(s, ac + QStringLiteral(".normI"), x * 1e3, y, z)).arg(std::abs(Iex))));
                    if (std::abs(exact) > 0.1 * scale) {
                        const double Lp = 20 * std::log10(std::abs(exact) / std::sqrt(2.0) / 20e-6);
                        QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".Lp"), x * 1e3, y, z) - Lp) < 1e-3,
                                 qPrintable(QStringLiteral("%1 at %2 m: Lp %3, exactly %4").arg(name).arg(x).arg(valueAt(s, ac + QStringLiteral(".Lp"), x * 1e3, y, z)).arg(Lp)));
                    }
                }
            // What goes out of its end: ½ Re(p v*) across it.
            const cd pL = a * ea + b * eb, vL = -(-j * kw * a * ea + j * kw * b * eb) / (j * w * Rho);
            const double Pout = k.rightKind <= 1 ? 0.5 * (pL * std::conj(vL)).real() * area : 0.0;
            const double Pgot = global(s, ac + QStringLiteral(".Pout"));
            QVERIFY2(std::abs(Pgot - Pout) < 1e-4 * std::max(std::abs(Pout), 0.5 * scale * scale / (Rho * C0) * area),
                     qPrintable(QStringLiteral("%1: Pout %2 W, exactly %3").arg(name).arg(Pgot).arg(Pout)));
            QVERIFY2(std::abs(global(s, ac + QStringLiteral(".pmax")) / scale - 1) < 1e-2,
                     qPrintable(QStringLiteral("%1: pmax %2, exactly %3").arg(name).arg(global(s, ac + QStringLiteral(".pmax"))).arg(scale)));
            QCOMPARE(global(s, QStringLiteral("freq")), f);
        }
    }

    // A duct 500 x 20 x 20 mm against a block outside its fluid, its end
    // there radiating plane waves and its other end driven by a velocity:
    // p = ρ c v0 e^{-jk s}, s from the driven end - its radiation on its
    // fluid's side of the face they share (its ρ, c and normal), the block
    // on its right and on its left alike.
    void anEndAgainstAnotherDomain()
    {
        const double f = 1000, k = 2 * M_PI * f / C0, v0 = 1e-3, area = 0.02 * 0.02;
        for (const bool right : {true, false}) {
            const QString name = right ? QStringLiteral("the block on its right") : QStringLiteral("the block on its left");
            Model m = model3d(10);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 500, 20, 20);
            addBox(m, QStringLiteral("block"), right ? 500 : -100, 0, 0, 100, 20, 20);
            zDivisions(m, QStringLiteral("duct"), 2);
            const QString ac = addAcoustics(m, 2, QString(), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("duct")}}});
            const QJsonObject left = ofSide(QStringLiteral("duct"), QStringLiteral("left")), rightSide = ofSide(QStringLiteral("duct"), QStringLiteral("right"));
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), right ? left : rightSide, {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), right ? rightSide : left);
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            const double scale = Rho * C0 * v0;
            for (const double x : {0.002, 0.1, 0.25, 0.4, 0.498}) {
                const cd exact = scale * std::exp(cd(0, -k * (right ? x : 0.5 - x))), got = pressureAt(s, ac, x * 1e3, 10, 10);
                QVERIFY2(std::abs(got - exact) < 1e-4 * scale,
                         qPrintable(QStringLiteral("%1 at %2 m: p %3, exactly %4").arg(name).arg(x).arg(complexText(got), complexText(exact))));
            }
            const double Pout = 0.5 * scale * v0 * area, Pgot = global(s, ac + QStringLiteral(".Pout"));
            QVERIFY2(std::abs(Pgot / Pout - 1) < 1e-4, qPrintable(QStringLiteral("%1: Pout %2 W, exactly %3").arg(name).arg(Pgot).arg(Pout)));
        }
    }

    // A duct 300 x 100 x 20 mm driven at its left by vn = v0 cos(πy/W), hard
    // elsewhere: its first cross mode alone, p = A cos(πy/W) cos(kx (L - x)),
    // kx² = k² - (π/W)² - travelling at 2.5 kHz, evanescent at 1 kHz,
    // lossless and lossy, each loss's two frequencies one sweep (each
    // solved at its own, not the first's); its velocity across, vy, too.
    void aCrossModeOfADuct()
    {
        const double L = 0.3, W = 0.1, v0 = 1e-3, ky = M_PI / W;
        for (const double eta : {0.0, 0.02}) {
            Model m = model3d(10);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 300, 100, 20);
            zDivisions(m, QStringLiteral("duct"), 2);
            const QString ac = addAcoustics(m, 2, QString::number(eta));
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("left")),
                       {{QStringLiteral("vn"), QStringLiteral("1[mm/s]*cos(pi*y/100[mm])")}});
            onlyStep(m, QStringLiteral("2500[Hz], 1000[Hz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(QStringLiteral("η %1: ").arg(eta) + why(sv)));
            Solution3& s = sv.s();
            QCOMPARE(s.snapshotCount(), 2);
            for (int i = 0; i < 2; ++i) {
                const double f = i == 0 ? 2500 : 1000;
                const QString name = QStringLiteral("at %1 Hz, η %2").arg(f).arg(eta);
                s.select(i);
                QCOMPARE(global(s, QStringLiteral("freq")), f);
                const double w = 2 * M_PI * f;
                const cd j(0, 1), k = w / (C0 * std::sqrt(cd(1, eta))), kx = std::sqrt(k * k - ky * ky);
                const cd A = -j * w * Rho * v0 / (kx * std::sin(kx * L));
                const auto exact = [&](double x, double y) { return A * std::cos(ky * y) * std::cos(kx * (L - x)); };
                double scale = 0;
                for (double x = 0; x <= L + 1e-9; x += L / 30) scale = std::max(scale, std::abs(exact(x, 0)));
                for (const auto& [x, y, z] : {std::tuple{20.0, 25.0, 10.0}, std::tuple{150.0, 60.0, 5.0}, std::tuple{280.0, 90.0, 15.0},
                                              std::tuple{75.0, 0.0, 10.0}, std::tuple{230.0, 50.0, 10.0}, std::tuple{2.0, 97.0, 3.0}}) {
                    const cd want = exact(x * 1e-3, y * 1e-3), got = pressureAt(s, ac, x, y, z);
                    QVERIFY2(std::abs(got - want) < 1e-3 * scale,
                             qPrintable(QStringLiteral("%1 at (%2, %3, %4): p %5, exactly %6").arg(name).arg(x).arg(y).arg(z).arg(complexText(got), complexText(want))));
                    // vy = -(1/jωρ) ∂p/∂y.
                    const cd vy = -(-A * ky * std::sin(ky * y * 1e-3) * std::cos(kx * (L - x * 1e-3))) / (j * w * Rho);
                    const cd vgot(valueAt(s, ac + QStringLiteral(".vy"), x, y, z), valueAt(s, ac + QStringLiteral(".vy_im"), x, y, z));
                    QVERIFY2(std::abs(vgot - vy) < 1e-2 * scale * ky / (w * Rho),
                             qPrintable(QStringLiteral("%1 at (%2, %3, %4): vy %5, exactly %6").arg(name).arg(x).arg(y).arg(z).arg(complexText(vgot), complexText(vy))));
                    QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".vz"), x, y, z)) < 1e-2 * scale * ky / (w * Rho), qPrintable(name));
                }
            }
        }
    }

    // A monopole, p = A e^{-jkr}/r about (30, -20, 50) mm - off the origin,
    // its centre's x, y and z each read: a cube of air 160 mm across round a
    // core 40 mm across, the core's faces held at the monopole's pressure
    // (its real part and its imaginary part solved apart and put together -
    // a pressure given is real), its outer faces' waves spherical from its
    // centre going out: the monopole's field, its outer condition exact for
    // it (within 0.07 %, the mesh's error). Plane waves going out instead
    // reflect from the cube's faces: some 40 % off. (12,643 unknowns: some
    // 190 MB by Accelerate's LDLT, 390 MB by Eigen's LU.)
    void aMonopoleThroughSphericalWaves()
    {
        const double f = 1000, k = 2 * M_PI * f / C0, Cx = 30, Cy = -20, Cz = 50;
        const auto model = [&](const QString& wave, const QString& p0) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("outer"), Cx - 80, Cy - 80, Cz - 80, 160, 160, 160);
            addBox(m, QStringLiteral("inner"), Cx - 20, Cy - 20, Cz - 20, 40, 40, 40);
            zDivisions(m, QStringLiteral("outer"), 8);
            const QString ac = addAcoustics(m, 2, QStringLiteral("0"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("outer")}}});
            addFeature(m, ac, QStringLiteral("acoustics/pressure"), QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("inner")}}},
                       {{QStringLiteral("p0"), p0}});
            QJsonObject rad{{QStringLiteral("wave"), wave}};
            if (wave != QLatin1String("plane")) {
                rad.insert(QStringLiteral("center"), pairOf(Cx, Cy));
                rad.insert(QStringLiteral("cz"), QString::number(Cz));
            }
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), rule(R"({"exterior": true})"), rad);
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
            return std::pair{m, ac};
        };
        const QString r = QStringLiteral("sqrt((x-(%1[mm]))^2+(y-(%2[mm]))^2+(z-(%3[mm]))^2)").arg(Cx).arg(Cy).arg(Cz), kk = QString::number(k, 'g', 17);
        const QString re = QStringLiteral("1[Pa*m]*cos(%1[1/m]*%2)/%2").arg(kk, r), im = QStringLiteral("-1[Pa*m]*sin(%1[1/m]*%2)/%2").arg(kk, r);
        const std::tuple<double, double, double> points[] = {{60, 0, 0}, {0, 70, 0}, {50, 50, 50}, {30, -60, 20}, {70, 10, -40}, {-45, -45, 65}};
        double worst[2] = {0, 0};
        QString said;
        for (int spherical : {1, 0}) {
            const QString wave = spherical ? QStringLiteral("spherical") : QStringLiteral("plane");
            const auto [mre, ac] = model(wave, re);
            const auto [mim, ac2] = model(wave, im);
            const Solved a = solve(mre), b = solve(mim);
            QVERIFY2(a.error.isEmpty() && b.error.isEmpty(), qPrintable(wave + QStringLiteral(": ") + why(a) + why(b)));
            a.s().select(0);
            b.s().select(0);
            for (const auto& [dx, dy, dz] : points) {
                const double x = Cx + dx, y = Cy + dy, z = Cz + dz, rr = std::sqrt(dx * dx + dy * dy + dz * dz) * 1e-3;
                const cd exact = std::exp(cd(0, -k * rr)) / rr;
                const cd got = pressureAt(a.s(), ac, x, y, z) + cd(0, 1) * pressureAt(b.s(), ac2, x, y, z);
                const double off = std::abs(got - exact) / std::abs(exact);
                worst[spherical] = std::max(worst[spherical], off);
                said += QStringLiteral(" %1 at r %2 mm: %3, exactly %4 (off %5);").arg(wave).arg(rr * 1e3, 0, 'g', 4).arg(complexText(got), complexText(exact)).arg(off, 0, 'g', 3);
            }
        }
        QVERIFY2(worst[1] < 2e-3, qPrintable(said));
        QVERIFY2(worst[0] > 0.1, qPrintable(said));
    }

    // Cylindrical waves from a vertical axis: a square of air 200 mm across
    // round a core 40 mm across held at 1 Pa, its outer walls' waves
    // cylindrical from the axis, its floor and ceiling hard - the plane's
    // own solve of that square, at each point alike.
    void cylindricalWavesAsThePlanesAre()
    {
        const double f = 1000;
        const Run2 plane = solvePlane(f);
        QVERIFY2(plane.error.isEmpty(), qPrintable(plane.error));
        Model m = model3d(8);
        addBox(m, QStringLiteral("outer"), -100, -100, 0, 200, 200, 20);
        addBox(m, QStringLiteral("inner"), -20, -20, 0, 40, 40, 20);
        zDivisions(m, QStringLiteral("outer"), 2);
        const QString ac = addAcoustics(m, 2, QStringLiteral("0"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("outer")}}});
        addFeature(m, ac, QStringLiteral("acoustics/pressure"), QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("inner")}}},
                   {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
        addFeature(m, ac, QStringLiteral("acoustics/radiation"),
                   QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("outer")}},
                               {QStringLiteral("side"), QJsonArray{QStringLiteral("left"), QStringLiteral("right"), QStringLiteral("front"), QStringLiteral("back")}},
                               {QStringLiteral("own"), true}},
                   {{QStringLiteral("wave"), QStringLiteral("cylindrical")}, {QStringLiteral("center"), pairOf(0, 0)}});
        onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        sv.s().select(0);
        QString said;
        double worst = 0;
        for (const auto& [x, y] : {std::pair{60.0, 0.0}, std::pair{50.0, 50.0}, std::pair{-30.0, 70.0}, std::pair{85.0, -85.0}, std::pair{0.0, -40.0}})
            for (double z : {3.0, 10.0, 17.0}) {
                const cd want(plane.at(QStringLiteral("acpr.p"), x, y), plane.at(QStringLiteral("acpr.p_im"), x, y));
                const cd got = pressureAt(sv.s(), ac, x, y, z);
                const double off = std::abs(got - want);
                worst = std::max(worst, off);
                said += QStringLiteral(" (%1, %2, %3): %4, the plane's %5;").arg(x).arg(y).arg(z).arg(complexText(got), complexText(want));
            }
        QVERIFY2(worst < 3e-3, qPrintable(said));
        // Its power out the same per metre of height as the plane's (its
        // thickness 1 m): 20 mm of it.
        const double P3 = global(sv.s(), ac + QStringLiteral(".Pout")), P2 = plane.global(QStringLiteral("acpr.Pout"));
        QVERIFY2(std::abs(P3 / (0.02 * P2) - 1) < 5e-3, qPrintable(QStringLiteral("Pout %1 W, the plane's %2 W/m").arg(P3).arg(P2)));
    }

    // A rigid box 310 x 230 x 130 mm: its modes c/2 √((l/a)² + (m/b)² +
    // (n/c)²), the uniform pressure's at 0 Hz first; its floor soft
    // instead, its modes' n odd halves (n + ½ in its place); each mode a
    // snapshot, scaled to a largest |p| of 1.
    void cavityModes()
    {
        const double a = 0.31, b = 0.23, c = 0.13;
        for (bool soft : {false, true}) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("box"), 0, 0, 0, 310, 230, 130);
            zDivisions(m, QStringLiteral("box"), 7);
            const QString ac = addAcoustics(m, 2, QStringLiteral("0.01"));
            if (soft) addFeature(m, ac, QStringLiteral("acoustics/soft"), ofSide(QStringLiteral("box"), QStringLiteral("bottom")));
            const int count = 8;
            onlyStep(m, QString(), count);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            std::vector<double> exact;
            for (int l = 0; l < 6; ++l)
                for (int mm = 0; mm < 6; ++mm)
                    for (int n = 0; n < 6; ++n) {
                        const double nz = soft ? n + 0.5 : n;
                        exact.push_back(C0 / 2 * std::sqrt(std::pow(l / a, 2) + std::pow(mm / b, 2) + std::pow(nz / c, 2)));
                    }
            std::sort(exact.begin(), exact.end());
            QCOMPARE(sv.s().snapshotCount(), count);
            QString said;
            for (int i = 0; i < count; ++i) said += QStringLiteral(" %1 (%2)").arg(sv.s().snapshotFrequency(i), 0, 'g', 8).arg(exact[std::size_t(i)], 0, 'g', 8);
            for (int i = 0; i < count; ++i) {
                const double got = sv.s().snapshotFrequency(i), want = exact[std::size_t(i)];
                QVERIFY2(want == 0 ? std::abs(got) < 1e-3 : std::abs(got / want - 1) < 1e-4, qPrintable(QStringLiteral("soft %1:%2").arg(soft).arg(said)));
                QVERIFY(sv.s().snapshotMode(i));
                sv.s().select(i);
                QVERIFY2(std::abs(global(sv.s(), ac + QStringLiteral(".pmax")) - 1) < 1e-12, qPrintable(said));
                QCOMPARE(global(sv.s(), ac + QStringLiteral(".freq")), std::max(got, 0.0));
                QCOMPARE(valueAt(sv.s(), ac + QStringLiteral(".p_im"), 150, 100, 50), 0.0);
            }
            QVERIFY2(sv.r.log.join(QLatin1Char('\n')).contains(QStringLiteral("its loss factor is the frequency domain's")), qPrintable(why(sv)));
        }
    }

    // Driven at its discrete resonance - a hard-walled duct 100 x 20 x 20 mm
    // pushed at its left, its second mode found by an Eigenfrequency step
    // first: with no loss refused, and just off it accepted (ω² 5e-8 off)
    // or refused (3e-9 off) as its residual's limit, 1e-6 of its load, has
    // it; with a loss its pressure times η the
    // same down to a small loss, and a loss too small to bound it refused;
    // two ducts apart, one lossy and driven hard, the other lossless at its
    // own resonance, refused - each part judged by itself. By the default
    // solver and by Eigen's LU (Linux's, without Accelerate) alike, the
    // lossy part's residual against its load some 1.3e-14/η: a loss of 1e-11
    // within 0.1° of its answer; 3e-13 (some 0.04, under half the 10 %
    // limit) accepted, within 5°; 5e-14 (0.22-0.27, over twice it) refused -
    // the limit pinned from both sides.
    void aResonanceRefusedWithoutLoss()
    {
        // (QUCS_FEM_SOLVER as it was, however the function ends.)
        struct Restore {
            QByteArray before = qgetenv("QUCS_FEM_SOLVER");
            bool had = qEnvironmentVariableIsSet("QUCS_FEM_SOLVER");
            ~Restore()
            {
                if (had) qputenv("QUCS_FEM_SOLVER", before);
                else qunsetenv("QUCS_FEM_SOLVER");
            }
        } restore;
        struct Duct {
            QString label;
            double y, length;
            QString vn, eta;   // (eta empty: lossless)
        };
        const auto model = [](const std::vector<Duct>& ducts, const QString& frequencies, int modes) {
            Model m = model3d(5);
            for (const Duct& d : ducts) {
                addBox(m, d.label, 0, d.y, 0, d.length, 20, 20);
                zDivisions(m, d.label, 2);
            }
            const QString ac = addAcoustics(m, 2, QStringLiteral("0"));
            for (const Duct& d : ducts) {
                addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(d.label, QStringLiteral("left")), {{QStringLiteral("vn"), d.vn}});
                if (!d.eta.isEmpty()) {
                    Node own = m.make(QStringLiteral("acoustics/model"));
                    own.props.insert(QStringLiteral("selection"), objects(d.label));
                    own.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                    own.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                    own.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
                    own.props.insert(QStringLiteral("eta"), d.eta);
                    m.add(ac, own);
                }
            }
            onlyStep(m, frequencies, modes);
            return std::pair{m, ac};
        };
        // (Each case: its ducts with η where the one judged is lossy, where its
        // pressure is read, its mode nearest c/L of that length among how
        // many, the losses accepted - right within 'right' of η 1e-6's p η -
        // and those refused.)
        struct Case {
            QString what;
            std::function<std::vector<Duct>(const QString& eta)> ducts;
            double x, y, length;
            int modes;
            std::vector<std::pair<double, double>> accepted;
            std::vector<double> refused;
        };
        const QString v = QStringLiteral("1[mm/s]");
        const std::vector<Case> cases{
            {QStringLiteral("the duct"), [&](const QString& eta) { return std::vector<Duct>{{QStringLiteral("duct"), 0, 100, v, eta}}; }, 100, 10, 0.1, 4,
             {{1e-10, 1e-3}, {1e-11, 1e-2}, {3e-13, 0.12}}, {5e-14, 1e-15}},
            {QStringLiteral("a duct beside one driven harder"),
             [&](const QString& eta) {
                 return std::vector<Duct>{{QStringLiteral("a"), 0, 100, QStringLiteral("1[m/s]"), QStringLiteral("0.01")}, {QStringLiteral("b"), 40, 90, v, eta}};
             },
             89, 50, 0.09, 8, {{1e-10, 1e-3}, {1e-11, 1e-2}, {3e-13, 0.12}}, {5e-14, 1e-15}}};
        for (const char* solver : {"", "eigen"})
        for (const Case& c0 : cases) {
            if (*solver) qputenv("QUCS_FEM_SOLVER", solver);
            else if (restore.had) qputenv("QUCS_FEM_SOLVER", restore.before);
            else qunsetenv("QUCS_FEM_SOLVER");
            Case c = c0;
            c.what += *solver ? QStringLiteral(" by Eigen's LU") : QStringLiteral(" by the default solver");
            const double fa = C0 / c.length;
            const auto [mm, ac] = model(c.ducts(QString()), QString(), c.modes);
            const Solved modes = solve(mm);
            QVERIFY2(modes.error.isEmpty(), qPrintable(c.what + QStringLiteral(": ") + why(modes)));
            double f = 0;
            for (int k = 0; k < modes.s().snapshotCount(); ++k)
                if (std::abs(modes.s().snapshotFrequency(k) - fa) < std::abs(f - fa)) f = modes.s().snapshotFrequency(k);
            QVERIFY2(std::abs(f / fa - 1) < 1e-3, qPrintable(QStringLiteral("%1: its mode %2 Hz, c/L %3").arg(c.what).arg(f).arg(fa)));
            QString at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
            auto pTimes = [&](double eta, QString* error) {
                const auto [m1, a1] = model(c.ducts(QString::number(eta, 'g', 17)), at, 0);
                const Solved sv = solve(m1);
                *error = sv.error;
                if (!sv.error.isEmpty()) return cd(0, 0);
                sv.s().select(0);
                return eta * pressureAt(sv.s(), a1, c.x, c.y, 10);
            };
            QString error;
            // (Its frequency made the discrete resonance's to rounding: the
            // eigensolve's leaves ω² some 2e-10 off, and a loss under that
            // is not at the resonance. Near it p ∝ 1/(δ + jη), δ = (ωr² -
            // ω²)/ω²: p η at η 1e-9 over its own at 1e-6 is 1/(1 - jδ/1e-9).)
            for (int pass = 0; pass < 2; ++pass) {
                const cd big = pTimes(1e-6, &error), small = pTimes(1e-9, &error);
                QVERIFY2(error.isEmpty() && std::abs(big) > 0, qPrintable(c.what + QStringLiteral(": ") + error));
                const double delta = -(big / small).imag() * 1e-9;
                f *= std::sqrt(1 + delta);
                at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
            }
            QString said = QStringLiteral("%1 at %2 Hz:").arg(c.what).arg(f, 0, 'g', 15);
            // Lossless: refused.
            {
                const auto [m0, a0] = model(c.ducts(QString()), at, 0);
                const Solved sv = solve(m0);
                QVERIFY2(sv.error.contains(QStringLiteral("a resonance of a cavity with no losses")), qPrintable(said + QStringLiteral(" lossless: ") + why(sv)));
            }
            const cd ref = pTimes(1e-6, &error);
            QVERIFY2(error.isEmpty() && std::abs(ref) > 0, qPrintable(said + QStringLiteral(" η 1e-6: ") + error));
            said += QStringLiteral(" p η at 1e-6 %1;").arg(complexText(ref));
            // Lossless just off it, ω² (1 + d): its residual against its
            // load some 1.25e-14/d - at d 5e-8 a quarter of the limit,
            // accepted, p = j (p η at 1e-6)/(-d) as p ∝ 1/(δ + jη) has it; at
            // 3e-9 four times the limit, refused.
            for (const double d : {5e-8, 3e-9}) {
                const auto [m0, a0] = model(c.ducts(QString()), QStringLiteral("%1[Hz]").arg(f * std::sqrt(1 + d), 0, 'g', 17), 0);
                const Solved sv = solve(m0);
                if (d > 1e-8) {
                    QVERIFY2(sv.error.isEmpty(), qPrintable(said + QStringLiteral(" lossless, %1 off: ").arg(d) + why(sv)));
                    sv.s().select(0);
                    const cd ratio = pressureAt(sv.s(), a0, c.x, c.y, 10) * (-d) / (cd(0, 1) * ref);
                    QVERIFY2(std::abs(ratio - 1.0) < 1e-3, qPrintable(said + QStringLiteral(" lossless, %1 off: p off by %2").arg(d).arg(complexText(ratio - 1.0))));
                } else {
                    QVERIFY2(sv.error.contains(QStringLiteral("a resonance of a cavity with no losses")),
                             qPrintable(said + QStringLiteral(" lossless, %1 off: ").arg(d) + why(sv)));
                }
            }
            for (const auto& [eta, right] : c.accepted) {
                const cd got = pTimes(eta, &error);
                const cd ratio = error.isEmpty() ? got / ref : cd(0, 0);
                said += QStringLiteral(" at %1 |p| η off by %2, its phase by %3°;").arg(eta).arg(std::abs(ratio) - 1, 0, 'g', 3).arg(std::arg(ratio) * 180 / M_PI, 0, 'g', 3);
                QVERIFY2(error.isEmpty(), qPrintable(said + error));
                QVERIFY2(std::abs(ratio - 1.0) < right, qPrintable(said));
            }
            for (double eta : c.refused) {
                (void)pTimes(eta, &error);
                said += QStringLiteral(" η %1: %2;").arg(eta).arg(error.isEmpty() ? QStringLiteral("(solved)") : error.left(90));
                QVERIFY2(error.contains(QStringLiteral("a resonance its losses are too small to bound")), qPrintable(said));
            }
        }
    }

    // A Pressure and a Sound Soft Boundary held on a face inside the fluid,
    // between two boxes of it (a 0-60 mm, b 60-100 mm along x, 20 x 20 mm),
    // as on its outer faces. Held at 1 Pa there, b's right end soft and a's
    // left hard: p = cos(kx)/cos(ka) in a, sin(k(L - x))/sin(k(L - a)) in b.
    // Held soft there, a's left pushed by v0 and b's right hard: p = j ρ c v0
    // sin(k(a - x))/cos(ka) in a, and b - not driven - silent.
    void aPressureInsideTheFluid()
    {
        const double f = 1000, k = 2 * M_PI * f / C0, a = 0.06, L = 0.1, v0 = 1e-3;
        for (int soft = 0; soft < 2; ++soft) {
            Model m = model3d(5);
            addBox(m, QStringLiteral("a"), 0, 0, 0, 60, 20, 20);
            addBox(m, QStringLiteral("b"), 60, 0, 0, 40, 20, 20);
            zDivisions(m, QStringLiteral("a"), 2);
            zDivisions(m, QStringLiteral("b"), 2);
            const QString ac = addAcoustics(m, 2);
            if (soft) {
                addFeature(m, ac, QStringLiteral("acoustics/soft"), ofSide(QStringLiteral("a"), QStringLiteral("right")));
                addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("a"), QStringLiteral("left")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            } else {
                addFeature(m, ac, QStringLiteral("acoustics/pressure"), ofSide(QStringLiteral("a"), QStringLiteral("right")), {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
                addFeature(m, ac, QStringLiteral("acoustics/soft"), ofSide(QStringLiteral("b"), QStringLiteral("right")));
            }
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
            const Solved sv = solve(m);
            const QString name = soft ? QStringLiteral("soft inside") : QStringLiteral("a pressure inside");
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            sv.s().select(0);
            const double scale = soft ? Rho * C0 * v0 / std::abs(std::cos(k * a)) : 1 / std::abs(std::sin(k * (L - a)));
            for (double x : {5.0, 25.0, 50.0, 59.0, 61.0, 75.0, 95.0}) {
                const double s = x * 1e-3;
                cd want;
                if (soft) want = s < a ? cd(0, Rho * C0 * v0) * std::sin(k * (a - s)) / std::cos(k * a) : cd(0);
                else want = s < a ? std::cos(k * s) / std::cos(k * a) : std::sin(k * (L - s)) / std::sin(k * (L - a));
                const cd got = pressureAt(sv.s(), ac, x, 10, 10);
                QVERIFY2(std::abs(got - want) < 1e-3 * scale,
                         qPrintable(QStringLiteral("%1 at x %2 mm: p %3, exactly %4").arg(name).arg(x).arg(complexText(got), complexText(want))));
            }
        }
    }

    // Two fluids meeting only at a face held at 1 Pa share no rows, each a
    // part of its own: a (0-60 mm, η 0.01, pushed at its left) and b (60-100
    // mm, lossless, hard at its right), at b's quarter-wave resonance (found
    // by an Eigenfrequency step, then made the discrete one's to rounding
    // with a small loss in b, as aResonanceRefusedWithoutLoss does). b is
    // refused as a cavity with no losses whether a is pushed hard or
    // faintly - judged with a, as one lossy part, it was solved, |p| at b's
    // far end some 1e14 Pa, or refused as a loss too small to bound -, and
    // solved with a loss of 1e-6 in b.
    void aPartBehindAHeldFace()
    {
        const auto model = [](const QString& vA, const QString& etaB, const QString& frequencies, int modes) {
            Model m = model3d(5);
            addBox(m, QStringLiteral("a"), 0, 0, 0, 60, 20, 20);
            addBox(m, QStringLiteral("b"), 60, 0, 0, 40, 20, 20);
            zDivisions(m, QStringLiteral("a"), 2);
            zDivisions(m, QStringLiteral("b"), 2);
            const QString ac = addAcoustics(m, 2);
            const auto lossOf = [&m, &ac](const QString& label, const QString& eta) {
                Node own = m.make(QStringLiteral("acoustics/model"));
                own.props.insert(QStringLiteral("selection"), objects(label));
                own.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                own.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                own.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
                own.props.insert(QStringLiteral("eta"), eta);
                m.add(ac, own);
            };
            lossOf(QStringLiteral("a"), QStringLiteral("0.01"));
            if (!etaB.isEmpty()) lossOf(QStringLiteral("b"), etaB);
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("a"), QStringLiteral("left")), {{QStringLiteral("vn"), vA}});
            addFeature(m, ac, QStringLiteral("acoustics/pressure"), ofSide(QStringLiteral("b"), QStringLiteral("left")), {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
            onlyStep(m, frequencies, modes);
            return std::pair{m, ac};
        };
        const QString hard = QStringLiteral("1[m/s]"), faint = QStringLiteral("1[mm/s]");
        const double fq = C0 / (4 * 0.04);
        const auto [mm, acm] = model(hard, QString(), QString(), 4);
        (void)acm;
        const Solved modes = solve(mm);
        QVERIFY2(modes.error.isEmpty(), qPrintable(why(modes)));
        double f = 0;
        for (int k = 0; k < modes.s().snapshotCount(); ++k)
            if (std::abs(modes.s().snapshotFrequency(k) - fq) < std::abs(f - fq)) f = modes.s().snapshotFrequency(k);
        QVERIFY2(std::abs(f / fq - 1) < 1e-3, qPrintable(QStringLiteral("b's mode %1 Hz, c/4L %2").arg(f).arg(fq)));
        const auto pTimes = [&](double eta, double at, QString* error) {
            const auto [m1, a1] = model(hard, QString::number(eta, 'g', 17), QStringLiteral("%1[Hz]").arg(at, 0, 'g', 17), 0);
            const Solved sv = solve(m1);
            *error = sv.error;
            if (!sv.error.isEmpty()) return cd(0, 0);
            sv.s().select(0);
            return eta * pressureAt(sv.s(), a1, 99, 10, 10);
        };
        QString error;
        for (int pass = 0; pass < 2; ++pass) {
            const cd big = pTimes(1e-6, f, &error), small = pTimes(1e-9, f, &error);
            QVERIFY2(error.isEmpty() && std::abs(big) > 0, qPrintable(error));
            f *= std::sqrt(1 - (big / small).imag() * 1e-9);
        }
        const QString at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
        for (const QString& v : {hard, faint}) {
            const auto [m0, a0] = model(v, QString(), at, 0);
            const Solved sv = solve(m0);
            QString said = sv.error;
            if (sv.error.isEmpty()) {
                sv.s().select(0);
                said = QStringLiteral("solved, |p| at b's far end %1 Pa").arg(std::abs(pressureAt(sv.s(), a0, 99, 10, 10)), 0, 'g', 3);
            }
            QVERIFY2(sv.error.contains(QStringLiteral("a resonance of a cavity with no losses")),
                     qPrintable(QStringLiteral("a pushed at %1, b lossless, at %2: %3").arg(v, at, said)));
        }
        (void)pTimes(1e-6, f, &error);
        QVERIFY2(error.isEmpty(), qPrintable(QStringLiteral("b's loss 1e-6 at %1: %2").arg(at, error)));
    }

    // Its estimate before a solve and the solver's as a harmonic solid's: by
    // LDLᵀ, twice a real system's memory (complex), four times its time at
    // each frequency of its sweep.
    void anEstimateAsAHarmonicSolidsIs()
    {
        Model m = model3d(10);
        addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
        const QString ac = addAcoustics(m, 1);
        addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("left")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
        onlyStep(m, QStringLiteral("500[Hz], 700[Hz]"));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const Space3 space(sv.mesh, 1);
        const Estimate3 real = estimateOn(space, patternNonzeros(space), QString());
        const auto check = [&](const std::vector<Estimate3>& estimates, const char* which) {
            const Estimate3* e = nullptr;
            for (const Estimate3& x : estimates)
                if (x.physics == ac) e = &x;
            QVERIFY2(e, which);
            QVERIFY2(e->method == QLatin1String("direct"), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(which), e->method)));
            QCOMPARE(e->unknowns, real.unknowns);
            QVERIFY2(std::abs(e->directBytes / (2 * real.directBytes) - 1) < 1e-12 && std::abs(e->directSeconds / (8 * real.directSeconds) - 1) < 1e-12,
                     qPrintable(QStringLiteral("%1: %2 bytes, %3 s; a real system's %4, %5").arg(QLatin1String(which)).arg(e->directBytes).arg(e->directSeconds).arg(real.directBytes).arg(real.directSeconds)));
        };
        check(sv.r.estimates, "the solver's");
        check(estimate3(m, sv.mesh, QString()), "before a solve");
    }

    // What is refused: a Stationary step; an Acoustic-Structure Boundary (not
    // offered in 3D, as a file could have it); waves coming in through a
    // spherical radiation; a cavity's modes with an impedance; a domain with
    // no density.
    void refusals()
    {
        const auto base = [](QString* tag) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
            *tag = addAcoustics(m, 1);
            return m;
        };
        QString ac;
        {
            Model m = base(&ac);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("solved in a Frequency Domain step")), qPrintable(why(sv)));
        }
        {
            Model m = base(&ac);
            Node s = m.make(QStringLiteral("acoustics/structure"));
            QVERIFY2(!m.add(ac, s), "an Acoustic-Structure Boundary offered in 3D");
            s.props.insert(QStringLiteral("selection"), ofSide(QStringLiteral("duct"), QStringLiteral("right")));
            m.find(ac)->children.push_back(s);
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("Acoustic-Structure Boundary is not solved in 3D yet")), qPrintable(why(sv)));
        }
        {
            Model m = base(&ac);
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("duct"), QStringLiteral("right")),
                       {{QStringLiteral("wave"), QStringLiteral("spherical")}, {QStringLiteral("pin"), QStringLiteral("1[Pa]")}});
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("a wave comes in only through a plane wave's radiation")), qPrintable(why(sv)));
        }
        {
            Model m = base(&ac);
            addFeature(m, ac, QStringLiteral("acoustics/impedance"), ofSide(QStringLiteral("duct"), QStringLiteral("right")));
            onlyStep(m, QString(), 3);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("its modes are a closed cavity's")), qPrintable(why(sv)));
        }
        {
            Model m = model3d(20);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
            ac = addAcoustics(m, 1, QStringLiteral("0"), {}, false);
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("its density ρ and speed of sound c are needed")), qPrintable(why(sv)));
        }
    }

private:
    /// The plane's square of air round its core, solved at \a f.
    struct Run2 {
        std::shared_ptr<Solution> solution;
        QString error;
        double at(const QString& text, double x, double y) const
        {
            const Locator locator(*solution->meshPtr());
            QString why;
            const std::optional<double> v = evaluateAt(*solution, locator, text, QPointF(x, y), &why);
            return v ? *v : std::nan("");
        }
        double global(const QString& name) const { return solution->global(name).value_or(std::nan("")); }
    };
    static Run2 solvePlane(double f)
    {
        Run2 out;
        QString why;
        const std::optional<Model> m = Model::fromJson(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
            {"type": "rectangle", "name": "outer", "position": ["-100", "-100"], "size": ["200", "200"]},
            {"type": "rectangle", "name": "inner", "position": ["-20", "-20"], "size": ["40", "40"]},
            {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
            "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
              {"type": "model", "source": "user", "rho": "1.204[kg/m^3]", "cs": "343.2[m/s]", "selection": {"all": true}},
              {"type": "pressure", "p0": "1[Pa]", "selection": {"between": [["air"], ["inner"]]}},
              {"type": "radiation", "wave": "cylindrical", "center": ["0", "0"], "selection": {"of": ["outer"]}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "4"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                                                                .arg(f, 0, 'g', 17)
                                                                .toUtf8(),
                                                            &why);
        if (!m) {
            out.error = why;
            return out;
        }
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(*m);
        const GeometryBuild g = buildGeometry(*m, *ps);
        if (!g.ok()) {
            out.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
            return out;
        }
        const StudyRun r = runStudy(*m, ps, g.topology, nullptr, QString());
        if (!r.ok()) {
            out.error = r.error;
            return out;
        }
        out.solution = r.solutions.back();
        return out;
    }
};

QTEST_GUILESS_MAIN(TestFem3Acoustics)
#include "test_fem3_acoustics.moc"
