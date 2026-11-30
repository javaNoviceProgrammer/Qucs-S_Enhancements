/*
 * test_fem3_rf.cpp - a 3D model's RF structures by the finite element method
 *                    in full, against what is known: a parallel-plate line
 *                    between lumped ports (its TEM wave the ports' own
 *                    field), loaded by a lumped resistor, lossy plates, an
 *                    absorbing end, a PML; a hollow guide's TE10 between
 *                    waveguide ports, a dielectric step in it; reciprocity
 *                    and the fast sweep against the exact
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_export.h"
#include "fem3_geometry.h"
#include "fem3_mesh.h"
#include "fem3_results.h"
#include "fem3_rf.h"
#include "fem3_solver.h"
#include "fem_solver.h"
#include "fem_sparse.h"

#include <QJsonArray>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QtTest>

#include <cmath>
#include <complex>

using namespace qucs_s::fem;

namespace {

using cd = std::complex<double>;
constexpr double C0 = 299792458.0;
constexpr double Eta0 = 376.730313668;
const cd J(0, 1);

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject objects(const QStringList& names)
{
    QJsonArray of;
    for (const QString& n : names) of.append(n);
    return QJsonObject{{QStringLiteral("objects"), of}};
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

/// Why a large solve is left out here (\a what: what it is), or nothing: a
/// sanitized build, or Eigen's LU factorizing it (no Accelerate LU, as the
/// optical full-wave tests leave theirs out).
QString leftOut(const char* what)
{
    if (slowBuild()) return QStringLiteral("a sanitized build: %1").arg(QLatin1String(what));
    if (acceleratedLu()) return {};
    const QString why = acceleratedLuHindrance();
    return QStringLiteral("Eigen's LU (%1): %2").arg(why.isEmpty() ? QStringLiteral("chosen") : why, QLatin1String(what));
}

/// A 3D model in mm, its mesh \a h at most.
Model model3d(double h)
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QString::number(h, 'g', 17));
    return m;
}

void addBox(Model& m, const QString& label, double x0, double x1, double y0, double y1, double z0, double z1)
{
    Node n = m.make(QStringLiteral("box"));
    n.label = label;
    n.props.insert(QStringLiteral("position"), pairOf(x0, y0));
    n.props.insert(QStringLiteral("size"), pairOf(x1 - x0, y1 - y0));
    n.props.insert(QStringLiteral("z"), QString::number(z0, 'g', 17));
    n.props.insert(QStringLiteral("height"), QString::number(z1 - z0, 'g', 17));
    m.add(m.geometry().tag, n);
}

void addMaterial(Model& m, const QString& label, const QStringList& on, const QString& epsr, const QString& tand = {}, const QString& sigma = {})
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    mat.props.insert(QStringLiteral("epsilonr"), epsr);
    if (!tand.isEmpty()) mat.props.insert(QStringLiteral("tand"), tand);
    if (!sigma.isEmpty()) mat.props.insert(QStringLiteral("sigma"), sigma);
    mat.props.insert(QStringLiteral("selection"), objects(on));
    m.add(m.materials().tag, mat);
}

struct Built {
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<const Topology3> topology;
    std::shared_ptr<const Mesh3> mesh;
};

Built build(const Model& m)
{
    Built b;
    b.parameters = evaluateParameters(m);
    GeometryBuild3 g = buildGeometry3(m, *b.parameters);
    if (!g.ok()) qFatal("geometry: %s", qPrintable(QStringList(g.errors.values()).join(QLatin1String("; "))));
    b.topology = g.topology;
    Mesh3Build mb = buildMesh3(m, *b.parameters, g.topology);
    if (!mb.mesh) qFatal("mesh: %s", qPrintable(mb.error));
    b.mesh = mb.mesh;
    return b;
}

/// The faces of \a b's geometry in the plane \a axis = \a v.
std::vector<int> facesAt(const Model& m, const Built& b, const char* axis, double v)
{
    QString why;
    const QVector<int> f =
        resolveSelection3(*b.topology, m, Level::Boundary, QJsonObject{{QStringLiteral("plane"), QJsonObject{{QString::fromLatin1(axis), v}}}}, &why);
    return std::vector<int>(f.begin(), f.end());
}

std::vector<int> domainsOf(const Model& m, const Built& b, const QStringList& names)
{
    QString why;
    const QVector<int> d = resolveSelection3(*b.topology, m, Level::Domain, objects(names), &why);
    return std::vector<int>(d.begin(), d.end());
}

/// A line of impedance \a zc and electrical length \a theta between ports of
/// \a z0: its S11 and S21.
std::pair<cd, cd> lineS(cd zc, double z0, cd theta)
{
    const cd d = 2.0 * zc * z0 * std::cos(theta) + J * (zc * zc + z0 * z0) * std::sin(theta);
    return {J * (zc * zc - z0 * z0) * std::sin(theta) / d, 2.0 * zc * z0 / d};
}

/// A parallel-plate line along x: plates (metal, the outside's default) at
/// z = 0 and \a h, magnetic walls at y = 0 and \a w, \a L long, εr \a epsr.
Model plates(double L, double w, double h, double mesh, const QString& epsr = QStringLiteral("1"))
{
    Model m = model3d(mesh);
    addBox(m, QStringLiteral("line"), 0, L, 0, w, 0, h);
    addMaterial(m, QStringLiteral("fill"), {QStringLiteral("line")}, epsr);
    return m;
}

/// Lumped ports across the line's ends (+z, from one plate to the other).
Rf3Settings platesSettings(const Model& m, const Built& b, double L, double w)
{
    Rf3Settings st;
    Rf3Lumped p1;
    p1.name = QStringLiteral("1");
    p1.faces = facesAt(m, b, "x", 0);
    p1.axis = 2;
    Rf3Lumped p2 = p1;
    p2.name = QStringLiteral("2");
    p2.faces = facesAt(m, b, "x", L);
    st.lumped = {p1, p2};
    st.pmcFaces = facesAt(m, b, "y", 0);
    const std::vector<int> far = facesAt(m, b, "y", w);
    st.pmcFaces.insert(st.pmcFaces.end(), far.begin(), far.end());
    return st;
}

} // namespace

class TestFem3Rf : public QObject
{
    Q_OBJECT

private slots:
    /// A parallel-plate line between lumped ports across its ends: its TEM
    /// wave's E is uniform across the ends - the lumped ports' own field -,
    /// so S is the line's of Zc = η0 h/(w √εr) between 50 Ω; and between 30
    /// and 75 Ω, each port's S of its own.
    void parallelPlatesBetweenLumpedPorts()
    {
        const double L = 50, w = 2, h = 1;
        const Model m = plates(L, w, h, 2.5, QStringLiteral("2.2"));
        const Built b = build(m);
        Rf3Settings st = platesSettings(m, b, L, w);
        const double f = 1e9, er = 2.2;
        const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
        QVERIFY2(r.ok(), qPrintable(r.error));
        const double zc = Eta0 * h / (w * std::sqrt(er));
        const double theta = 2 * M_PI * f * std::sqrt(er) / C0 * L * 1e-3;
        const auto [s11, s21] = lineS(zc, 50, theta);
        qInfo("S11 %g%+gj (%g%+gj), S21 %g%+gj (%g%+gj), unknowns %d", r.S(0, 0).real(), r.S(0, 0).imag(), s11.real(), s11.imag(), r.S(1, 0).real(),
              r.S(1, 0).imag(), s21.real(), s21.imag(), r.unknowns);
        QVERIFY(std::abs(r.S(0, 0) - s11) < 2e-3);
        QVERIFY(std::abs(r.S(1, 0) - s21) < 2e-3);
        QVERIFY(std::abs(r.S(0, 1) - r.S(1, 0)) < 1e-9);
        QVERIFY(std::abs(r.balance[0] - 1) < 1e-6);
        // Ports of 30 and 75 Ω: the line's ABCD between them - S11 (A Z2 + B
        // - C Z1 Z2 - D Z1)/Δ, S22 (-A Z2 + B - C Z1 Z2 + D Z1)/Δ, S21
        // 2√(Z1 Z2)/Δ, Δ = A Z2 + B + C Z1 Z2 + D Z1.
        st.lumped[0].z0 = 30;
        st.lumped[1].z0 = 75;
        const Rf3Result q = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
        QVERIFY2(q.ok(), qPrintable(q.error));
        const cd A = std::cos(theta), B = J * zc * std::sin(theta), C = J * std::sin(theta) / zc, D = A;
        const double z1 = 30, z2 = 75;
        const cd delta = A * z2 + B + C * z1 * z2 + D * z1;
        const cd w11 = (A * z2 + B - C * z1 * z2 - D * z1) / delta, w22 = (-A * z2 + B - C * z1 * z2 + D * z1) / delta, w21 = 2 * std::sqrt(z1 * z2) / delta;
        qInfo("30 and 75 Ω: S11 %g%+gj (%g%+gj), S22 %g%+gj (%g%+gj), S21 %g%+gj (%g%+gj)", q.S(0, 0).real(), q.S(0, 0).imag(), w11.real(), w11.imag(),
              q.S(1, 1).real(), q.S(1, 1).imag(), w22.real(), w22.imag(), q.S(1, 0).real(), q.S(1, 0).imag(), w21.real(), w21.imag());
        QVERIFY(std::abs(q.S(0, 0) - w11) < 2e-3);
        QVERIFY(std::abs(q.S(1, 1) - w22) < 2e-3);
        QVERIFY(std::abs(q.S(1, 0) - w21) < 2e-3);
        QVERIFY(std::abs(q.S(0, 1) - q.S(1, 0)) < 1e-9);
    }

    /// The same line loaded at its far end by a lumped element - 100 Ω, then
    /// 30 Ω in series with 5 nH and 2 pF, then 100 Ω in parallel with 10 nH
    /// and 1 pF: S11 of Zin = Zc (ZL + jZc tan θ) / (Zc + jZL tan θ), ZL the
    /// circuit's (not the element's own admittance()).
    void lineLoadedByALumpedElement()
    {
        const double L = 50, w = 2, h = 1, er = 2.2, f = 1.3e9;
        const Model m = plates(L, w, h, 2.5, QStringLiteral("2.2"));
        const Built b = build(m);
        for (int k = 0; k < 3; ++k) {
            Rf3Settings st = platesSettings(m, b, L, w);
            Rf3Lumped& load = st.lumped[1];
            load.port = false;
            load.name = QStringLiteral("load");
            load.parallel = k == 2;
            load.R = k == 1 ? 30 : 100;
            load.L = k == 0 ? 0 : k == 1 ? 5e-9 : 10e-9;
            load.C = k == 0 ? 0 : k == 1 ? 2e-12 : 1e-12;
            const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
            QVERIFY2(r.ok(), qPrintable(r.error));
            QCOMPARE(int(r.S.rows()), 1);
            const double omega = 2 * M_PI * f, zc = Eta0 * h / (w * std::sqrt(er)), theta = omega * std::sqrt(er) / C0 * L * 1e-3;
            const cd zl = k == 0   ? cd(100)
                          : k == 1 ? 30.0 + J * omega * 5e-9 + 1.0 / (J * omega * 2e-12)
                                   : 1.0 / (1.0 / 100 + 1.0 / (J * omega * 10e-9) + J * omega * 1e-12);
            QVERIFY(std::abs(load.admittance(omega) * zl - 1.0) < 1e-12);
            const cd zin = zc * (zl + J * zc * std::tan(theta)) / (zc + J * zl * std::tan(theta));
            const cd s11 = (zin - 50.0) / (zin + 50.0);
            qInfo("load %d: S11 %g%+gj against %g%+gj", k, r.S(0, 0).real(), r.S(0, 0).imag(), s11.real(), s11.imag());
            QVERIFY(std::abs(r.S(0, 0) - s11) < 2e-3);
            // (What the load takes: 1 - |S11|².)
            QVERIFY(std::abs(r.balance[0] - std::norm(r.S(0, 0))) < 1e-9);
        }
    }

    /// Lossy plates (an Impedance Boundary, σ 1e5 S/m): the line's series
    /// impedance jωµ0 h/w + 2 Zs/w, Zs = √(jωµ0/(σ + jωε0)) - its loss and
    /// its plates' inner inductance alike; the upper plate then a metal
    /// domain, the impedance on its face (a trace's copper by its skin) - the
    /// same.
    void lossyPlates()
    {
        const double L = 50, w = 2, h = 1, er = 2.2, f = 1e9, sigma = 1e5;
        const double omega = 2 * M_PI * f, mu0 = 4e-7 * M_PI, eps0 = 1 / (mu0 * C0 * C0);
        const cd zs = std::sqrt(J * omega * mu0 / (sigma + J * omega * eps0));
        const cd Zs = J * omega * mu0 * h / w + 2.0 * zs / (w * 1e-3), Yp = J * omega * eps0 * er * w / h;
        const cd zc = std::sqrt(Zs / Yp), gamma = std::sqrt(Zs * Yp);
        const auto [s11, s21] = lineS(zc, 50, -J * gamma * L * 1e-3);
        for (int metal = 0; metal < 2; ++metal) {
            Model m = plates(L, w, h, 2.5, QStringLiteral("2.2"));
            if (metal) addBox(m, QStringLiteral("plate"), 0, L, 0, w, h, 1.5 * h);
            const Built b = build(m);
            Rf3Settings st = platesSettings(m, b, L, w);
            if (metal) {
                st.metalDomains = domainsOf(m, b, {QStringLiteral("plate")});
                for (Rf3Lumped& p : st.lumped) {
                    std::vector<int> kept;
                    for (int fc : p.faces)
                        if (b.topology->faces[std::size_t(fc)].bounds.z1 <= h + 1e-9) kept.push_back(fc);
                    p.faces = kept;
                }
            }
            Rf3Impedance im;
            im.sigma = sigma;
            im.faces = facesAt(m, b, "z", 0);
            const std::vector<int> top = facesAt(m, b, "z", h);
            im.faces.insert(im.faces.end(), top.begin(), top.end());
            st.impedances = {im};
            const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
            QVERIFY2(r.ok(), qPrintable(r.error));
            qInfo("%s: S21 %g%+gj (%g%+gj; lossless |S21| %g), S11 %g%+gj (%g%+gj)", metal ? "a metal domain's face" : "the outside", r.S(1, 0).real(),
                  r.S(1, 0).imag(), s21.real(), s21.imag(),
                  std::abs(lineS(Eta0 * h / (w * std::sqrt(er)), 50, omega * std::sqrt(er) / C0 * L * 1e-3).second), r.S(0, 0).real(), r.S(0, 0).imag(),
                  s11.real(), s11.imag());
            QVERIFY(std::abs(r.S(1, 0) - s21) < 2e-3);
            QVERIFY(std::abs(r.S(0, 0) - s11) < 2e-3);
            QVERIFY(r.balance[0] < 0.99);
        }
    }

    /// The line ending in an absorbing boundary (a Scattering Boundary at
    /// its end) or in a PML: no wave back, S11 the line's own impedance's,
    /// (Zc - 50)/(Zc + 50).
    void lineEndingInAnAbsorber()
    {
        const double L = 30, w = 2, h = 1, er = 2.2, f = 2e9;
        const double zc = Eta0 * h / (w * std::sqrt(er));
        const cd want = (zc - 50) / (zc + 50);
        for (int pml = 0; pml < 2; ++pml) {
            Model m = plates(L, w, h, 2, QStringLiteral("2.2"));
            if (pml) {
                addBox(m, QStringLiteral("pml"), L, L + 20, 0, w, 0, h);
                addMaterial(m, QStringLiteral("pmlfill"), {QStringLiteral("pml")}, QStringLiteral("2.2"));
            }
            const Built b = build(m);
            Rf3Settings st = platesSettings(m, b, pml ? L + 20 : L, w);
            st.lumped.pop_back();
            if (pml) st.pmlDomains = domainsOf(m, b, {QStringLiteral("pml")});
            else st.scatteringFaces = facesAt(m, b, "x", L);
            const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
            QVERIFY2(r.ok(), qPrintable(r.error));
            qInfo("%s: S11 %g%+gj against %g", pml ? "PML" : "absorbing", r.S(0, 0).real(), r.S(0, 0).imag(), want.real());
            QVERIFY(std::abs(r.S(0, 0) - want) < (pml ? 5e-3 : 2e-3));
        }
    }

    /// A hollow guide (WR-90, 22.86 x 10.16 mm) between waveguide ports at
    /// 10 GHz: TE10 through, S21 e^-jβL, β = √(k0² - (π/a)²); then a
    /// dielectric step in it (εr 2.2, 15 mm): TE10's impedance ωµ0/β each
    /// side, a line's S between them; then a slab across half its width, 3
    /// mm from port 1, in a lossy guide (its air of tan δ 0.01, TE10's Im β
    /// 0.9 % of Re β): the power balance |S11|² + |S21|², TE10 carrying its
    /// power though it dies along the guide.
    void hollowGuideBetweenWaveguidePorts()
    {
        const double a = 22.86, bb = 10.16, f = 10e9, k0 = 2 * M_PI * f / C0;
        const double beta = std::sqrt(k0 * k0 - std::pow(M_PI / (a * 1e-3), 2));
        for (int step = 0; step < 3; ++step) {
            const double L = 40;
            Model m = model3d(3);
            addBox(m, QStringLiteral("guide"), 0, L, 0, a, 0, bb);
            addMaterial(m, QStringLiteral("air"), {QStringLiteral("guide")}, QStringLiteral("1"), step == 2 ? QStringLiteral("0.01") : QString());
            if (step == 2) {
                addBox(m, QStringLiteral("slab"), 3, 12, 0, a / 2, 0, bb);
                addMaterial(m, QStringLiteral("ptfe"), {QStringLiteral("slab")}, QStringLiteral("2.2"));
            } else if (step) {
                addBox(m, QStringLiteral("slab"), 12.5, 27.5, 0, a, 0, bb);
                addMaterial(m, QStringLiteral("ptfe"), {QStringLiteral("slab")}, QStringLiteral("2.2"));
            }
            const Built b = build(m);
            Rf3Settings st;
            Rf3WavePort p1;
            p1.name = QStringLiteral("1");
            p1.faces = facesAt(m, b, "x", 0);
            p1.absorbed = 3;
            Rf3WavePort p2 = p1;
            p2.name = QStringLiteral("2");
            p2.faces = facesAt(m, b, "x", L);
            st.wavePorts = {p1, p2};
            st.portMeshFrequency = f;
            const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
            QVERIFY2(r.ok(), qPrintable(r.error));
            QCOMPARE(int(r.S.rows()), 2);
            qInfo("neff %g (%g)", r.ports[0].neff.real(), beta / k0);
            QVERIFY(std::abs(r.ports[0].neff.real() - beta / k0) < 1e-3);
            if (step == 2) {
                qInfo("half-width slab: |S11| %g, |S21| %g, balance %g, %g", std::abs(r.S(0, 0)), std::abs(r.S(1, 0)), r.balance[0], r.balance[1]);
                QVERIFY(std::abs(r.S(0, 0)) > 0.05);
                QVERIFY(std::abs(r.balance[0] - std::norm(r.S(0, 0)) - std::norm(r.S(1, 0))) < 1e-9);
                QVERIFY(std::abs(r.balance[1] - std::norm(r.S(0, 1)) - std::norm(r.S(1, 1))) < 1e-9);
                QVERIFY(r.balance[0] > 0.8 && r.balance[0] < 0.99);
                continue;
            }
            cd s11 = 0, s21 = std::exp(-J * beta * L * 1e-3);
            if (step) {
                const double bd = std::sqrt(2.2 * k0 * k0 - std::pow(M_PI / (a * 1e-3), 2));
                // (Normalized: Z1 = 1, Zd = β/βd.)
                const auto [t11, t21] = lineS(beta / bd, 1, bd * 15e-3);
                s11 = t11 * std::exp(-J * beta * 2.0 * 12.5e-3);
                s21 = t21 * std::exp(-J * beta * 25e-3);
            }
            qInfo("step %d: S11 %g%+gj (%g%+gj), S21 %g%+gj (%g%+gj), unknowns %d", step, r.S(0, 0).real(), r.S(0, 0).imag(), s11.real(), s11.imag(),
                  r.S(1, 0).real(), r.S(1, 0).imag(), s21.real(), s21.imag(), r.unknowns);
            QVERIFY(std::abs(r.S(0, 0) - s11) < 1e-2);
            QVERIFY(std::abs(r.S(1, 0) - s21) < 1e-2);
            QVERIFY(std::abs(r.S(0, 1) - r.S(1, 0)) < 1e-6);
            QVERIFY(std::abs(r.balance[0] - 1) < 1e-6);
        }
    }

    /// A metal domain as the upper plate, and then an interior perfect
    /// conductor between the line and a box of air above: the line's S
    /// either way, the air's box shut away.
    void metalDomainsAndSheets()
    {
        const double L = 50, w = 2, h = 1, er = 2.2, f = 1e9;
        const double zc = Eta0 * h / (w * std::sqrt(er)), theta = 2 * M_PI * f * std::sqrt(er) / C0 * L * 1e-3;
        const auto [s11, s21] = lineS(zc, 50, theta);
        for (int sheet = 0; sheet < 2; ++sheet) {
            Model m = plates(L, w, h, 2.5, QStringLiteral("2.2"));
            addBox(m, QStringLiteral("above"), 0, L, 0, w, h, 2 * h);
            if (sheet) addMaterial(m, QStringLiteral("air"), {QStringLiteral("above")}, QStringLiteral("1"));
            const Built b = build(m);
            Rf3Settings st = platesSettings(m, b, L, w);
            // (The ports on the line's ends alone: its faces at x = 0 and L below h.)
            for (Rf3Lumped& p : st.lumped) {
                std::vector<int> kept;
                for (int fc : p.faces)
                    if (b.topology->faces[std::size_t(fc)].bounds.z1 <= h + 1e-9) kept.push_back(fc);
                p.faces = kept;
            }
            if (sheet) st.pecFaces = facesAt(m, b, "z", h);
            else st.metalDomains = domainsOf(m, b, {QStringLiteral("above")});
            const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
            QVERIFY2(r.ok(), qPrintable(r.error));
            qInfo("%s: S11 %g%+gj (%g%+gj), S21 %g%+gj", sheet ? "sheet" : "metal domain", r.S(0, 0).real(), r.S(0, 0).imag(), s11.real(), s11.imag(),
                  r.S(1, 0).real(), r.S(1, 0).imag());
            QVERIFY(std::abs(r.S(0, 0) - s11) < 2e-3);
            QVERIFY(std::abs(r.S(1, 0) - s21) < 2e-3);
        }
    }

    /// A square coax - its inner conductor a metal domain, a hole in the
    /// waveguide ports' cuts -, filled with εr 2.2: its TEM mode's index √εr,
    /// S21 e^-jk0√εr L.
    void coaxBetweenWaveguidePorts()
    {
        const double L = 40, f = 2e9, er = 2.2, k = 2 * M_PI * f / C0 * std::sqrt(er);
        Model m = model3d(1);
        addBox(m, QStringLiteral("outer"), 0, L, -3, 3, -3, 3);
        addBox(m, QStringLiteral("inner"), 0, L, -1, 1, -1, 1);
        addMaterial(m, QStringLiteral("ptfe"), {QStringLiteral("outer")}, QStringLiteral("2.2"));
        const Built b = build(m);
        Rf3Settings st;
        st.metalDomains = domainsOf(m, b, {QStringLiteral("inner")});
        Rf3WavePort p1;
        p1.name = QStringLiteral("1");
        p1.faces = facesAt(m, b, "x", 0);
        p1.absorbed = 2;
        Rf3WavePort p2 = p1;
        p2.name = QStringLiteral("2");
        p2.faces = facesAt(m, b, "x", L);
        st.wavePorts = {p1, p2};
        const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
        QVERIFY2(r.ok(), qPrintable(r.error));
        const cd s21 = std::exp(-J * k * L * 1e-3);
        qInfo("neff %g (%g), S11 %g%+gj, S21 %g%+gj (%g%+gj)", r.ports[0].neff.real(), std::sqrt(er), r.S(0, 0).real(), r.S(0, 0).imag(), r.S(1, 0).real(),
              r.S(1, 0).imag(), s21.real(), s21.imag());
        QVERIFY(std::abs(r.ports[0].neff.real() - std::sqrt(er)) < 2e-3);
        QVERIFY(std::abs(r.S(0, 0)) < 5e-3);
        QVERIFY(std::abs(r.S(1, 0) - s21) < 5e-3);
        // Each port's second mode the eigensolver's spurious one (n_eff some
        // 0.01 - 0.003j - the cut's TE11 far under its cutoff not found),
        // carrying no power: the balance the TEM mode's alone, 1 - but the
        // 4e-5 its column takes.
        QVERIFY(std::abs(r.balance[0] - std::norm(r.S(0, 0)) - std::norm(r.S(1, 0))) < 1e-9);
        QVERIFY(std::abs(r.balance[0] - 1) < 1e-4);
    }

    /// The fast sweep against each frequency solved exactly: the stub filter
    /// example (FR-4's loss, the stub's notch) at 31 frequencies, and a line
    /// into a PML (its stretching each frequency's own), a parallel RC across
    /// it, at 21 - the reduced S within 1e-12 of the exact (Galerkin's on a
    /// symmetric matrix: its error the residual's square).
    void fastSweepAgainstExact()
    {
        for (int pml = 0; pml < 2; ++pml) {
            Model m;
            Built b;
            Rf3Settings st;
            std::vector<double> fs;
            if (!pml) {
                QFile f(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/microstrip_stub_filter.qfem3d"));
                QVERIFY(f.open(QIODevice::ReadOnly));
                m = *Model::fromJson(f.readAll());
                b = build(m);
                QString why;
                QVERIFY2(readRf3Settings(m, *m.find(QStringLiteral("rf")), *b.topology, *b.parameters, &st, &why), qPrintable(why));
                for (int k = 0; k <= 30; ++k) fs.push_back(1e9 + k * 0.1e9);
            } else {
                const double L = 30, w = 2, h = 1;
                m = plates(L, w, h, 2, QStringLiteral("2.2"));
                addBox(m, QStringLiteral("pml"), L, L + 20, 0, w, 0, h);
                addMaterial(m, QStringLiteral("pmlfill"), {QStringLiteral("pml")}, QStringLiteral("2.2"));
                b = build(m);
                st = platesSettings(m, b, L + 20, w);
                st.lumped.pop_back();
                Rf3Lumped load;
                load.port = false;
                load.name = QStringLiteral("shunt");
                load.faces = facesAt(m, b, "x", L);
                load.axis = 2;
                load.R = 200;
                load.C = 1e-12;
                load.parallel = true;
                st.lumped.push_back(load);
                st.pmlDomains = domainsOf(m, b, {QStringLiteral("pml")});
                for (int k = 0; k <= 20; ++k) fs.push_back(1e9 + k * 0.2e9);
            }
            QStringList log;
            QString why;
            st.fastSweep = true;
            st.sweepTolerance = 1e-5;
            int fields = 0;
            const std::vector<Rf3Result> fast = sweepRf3(m, b.parameters, *b.topology, b.mesh, st, fs, &log, &why, [&](int, Rf3Result& r) {
                fields += r.fields.empty() ? 0 : 1;
            });
            QVERIFY2(why.isEmpty(), qPrintable(why));
            qInfo("%s", qPrintable(log.join(QLatin1Char('\n'))));
            st.fastSweep = false;
            const std::vector<Rf3Result> exact = sweepRf3(m, b.parameters, *b.topology, b.mesh, st, fs, &log, &why);
            QVERIFY2(why.isEmpty(), qPrintable(why));
            double worst = 0;
            int reduced = 0;
            for (std::size_t k = 0; k < fs.size(); ++k) {
                reduced += fast[k].reduced ? 1 : 0;
                // (Each reduced one's residual under the tolerance: else solved
                // exactly.)
                QVERIFY(!fast[k].reduced || fast[k].residual <= st.sweepTolerance);
                worst = std::max(worst, (fast[k].S - exact[k].S).cwiseAbs().maxCoeff());
                // (Their fields handed over and let go.)
                QVERIFY(fast[k].fields.empty());
            }
            qInfo("%s: %d of %zu reduced, the largest difference %g", pml ? "PML" : "the filter", reduced, fs.size(), worst);
            QCOMPARE(fields, int(fs.size()));
            // (A PML's stretching changes with the frequency as the materials'
            // mass does not: its moments carry the basis less far - 9 of 21
            // solved exactly, where the filter took 3 of 31.)
            QVERIFY(reduced >= (pml ? 10 : int(fs.size()) - 6));
            QVERIFY(worst < 1e-4);
        }
    }

    /// The model's own way: an Electromagnetic Waves, RF physics of Lumped
    /// Ports and magnetic walls, a Frequency Domain step of five frequencies
    /// (swept fast) - its globals (S, the input impedance, the Z-matrix: a
    /// line's -jZc cot θ and -jZc/sin θ), its field, its Touchstone file.
    void aFrequencyDomainStepSolvesRf()
    {
        const double L = 50, w = 2, h = 1, er = 2.2;
        Model m = plates(L, w, h, 2.5, QStringLiteral("2.2"));
        Node rf = m.make(QStringLiteral("rf3"));
        QCOMPARE(rf.tag, QStringLiteral("rf"));
        QVERIFY(m.add(m.component().tag, rf));
        for (int k = 0; k < 2; ++k) {
            Node port = m.make(QStringLiteral("rf3/lumpedport"));
            port.props.insert(QStringLiteral("name"), QString::number(k + 1));
            port.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("plane"), QJsonObject{{QStringLiteral("x"), k == 0 ? 0.0 : L}}}});
            QString why;
            QVERIFY2(m.add(QStringLiteral("rf"), port, -1, &why), qPrintable(why));
            Node pmc = m.make(QStringLiteral("rf3/pmc"));
            pmc.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("plane"), QJsonObject{{QStringLiteral("y"), k == 0 ? 0.0 : w}}}});
            QVERIFY2(m.add(QStringLiteral("rf"), pmc, -1, &why), qPrintable(why));
        }
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                Node step = m.make(QStringLiteral("frequency"));
                step.props.insert(QStringLiteral("frequencies"), QStringLiteral("1[GHz], 1.5[GHz], 2[GHz], 2.5[GHz], 3[GHz]"));
                c.children.push_back(step);
            }
        QVERIFY(nodeKind(QStringLiteral("rf3")) && (nodeKind(QStringLiteral("rf3"))->spaces & Spaces::ThreeD));
        QVERIFY(!(nodeKind(QStringLiteral("rf3"))->spaces & Spaces::TwoD));
        QVERIFY(childKinds(m.component(), Spaces::ThreeD).contains(QStringLiteral("rf3")));
        auto ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const StudyRun3 run = runStudy3(m, ps, g.topology, nullptr, QString(), {});
        QVERIFY2(run.ok(), qPrintable(run.error));
        const QString log = run.log.join(QLatin1Char('\n'));
        QVERIFY2(log.contains(QLatin1String("Estimated: rf")), qPrintable(log));
        QVERIFY2(log.contains(QLatin1String("Fast sweep: 5 frequencies")), qPrintable(log));
        const std::shared_ptr<Solution3> s = run.solutions.back();
        QVERIFY(s->spectral && s->inHertz);
        QCOMPARE(s->snapshotCount(), 5);
        QCOMPARE(int(s->optics.size()), 1);
        QVERIFY(s->optics.front().rf);
        const double zc = Eta0 * h / (w * std::sqrt(er));
        for (int k = 0; k < 5; ++k) {
            s->select(k);
            const double f = s->snapshotFrequency(k), theta = 2 * M_PI * f * std::sqrt(er) / C0 * L * 1e-3;
            const auto [s11, s21] = lineS(zc, 50, theta);
            const cd S21(*s->global(QStringLiteral("rf.S21")), *s->global(QStringLiteral("rf.S21_im")));
            const cd S11(*s->global(QStringLiteral("rf.S11")), *s->global(QStringLiteral("rf.S11_im")));
            QVERIFY(std::abs(S21 - s21) < 2e-3);
            QVERIFY(std::abs(S11 - s11) < 2e-3);
            QVERIFY(std::abs(*s->global(QStringLiteral("rf.S21dB")) - 20 * std::log10(std::abs(s21))) < 0.05);
            const cd zin = zc * (50.0 + J * zc * std::tan(theta)) / (zc + J * 50.0 * std::tan(theta));
            const cd Zin(*s->global(QStringLiteral("rf.Zin1")), *s->global(QStringLiteral("rf.Zin1_im")));
            QVERIFY2(std::abs(Zin - zin) < 0.01 * std::abs(zin), qPrintable(QStringLiteral("Zin %1%2j against %3%4j").arg(Zin.real()).arg(Zin.imag()).arg(zin.real()).arg(zin.imag())));
            // (Near the line's half wavelength, 2 GHz, Z's poles: its error there
            // S's magnified - 1.4 % of 3850 Ω; at 3 GHz 0.2 Ω of 6.3.)
            const double z11 = -zc / std::tan(theta), z21 = -zc / std::sin(theta);
            QVERIFY(std::abs(*s->global(QStringLiteral("rf.Z11_im")) - z11) < 0.02 * std::abs(z11) + 0.005 * zc);
            QVERIFY(std::abs(*s->global(QStringLiteral("rf.Z21_im")) - z21) < 0.02 * std::abs(z21) + 0.005 * zc);
            QVERIFY(std::abs(*s->global(QStringLiteral("rf.Z11"))) < 1e-6 * zc / std::abs(std::sin(theta)));
            QVERIFY(std::abs(*s->global(QStringLiteral("rf.L"))) < 1e-6);
            // Its field: |E| between the plates of 1 W fed (rms), the line's
            // voltage over h - at port 1 √z0 (1 + S11) of the 1 W wave in,
            // I1 = (1 - S11)/√z0, V(x) = V1 cos βx - j Zc I1 sin βx.
            const Expression e = Expression::compile(QStringLiteral("rf.normE"), s->pointScope());
            QVERIFY(e.isValid());
            PointEvaluator3 ev(*s);
            const double beta = 2 * M_PI * f * std::sqrt(er) / C0;
            for (double x : {0.1, 1.0, 20.0, L - 0.1}) {
                QVERIFY(ev.at(Vec3{x * 1e-3, 1e-3, 0.5e-3}));
                const double E = ev.eval(e);
                const cd v1 = std::sqrt(50.0) * (1.0 + S11), i1 = (1.0 - S11) / std::sqrt(50.0);
                const double want = std::abs(v1 * std::cos(beta * x * 1e-3) - J * zc * i1 * std::sin(beta * x * 1e-3)) / (h * 1e-3);
                QVERIFY2(std::abs(E - want) < 0.03 * want, qPrintable(QStringLiteral("|E| %1 at x %2 mm against %3").arg(E).arg(x).arg(want)));
            }
        }
        Node ts = m.make(QStringLiteral("touchstone"));
        const Export3 out = export3(run.solutions, ts, QStringLiteral("line"));
        QVERIFY2(out.main.error.isEmpty(), qPrintable(out.main.error));
        QCOMPARE(out.main.suffix, QStringLiteral("s2p"));
        QVERIFY2(out.main.text.contains(QLatin1String("# Hz S RI R 50")), qPrintable(out.main.text));
        QVERIFY(out.main.text.contains(QLatin1String("lumped port 1, 50 ohms")));
        QCOMPARE(int(out.main.text.split(QLatin1Char('\n'), Qt::SkipEmptyParts).filter(QRegularExpression(QStringLiteral("^[0-9]"))).size()), 5);
        // No port: refused, and said.
        Model none = m;
        for (Node& c : none.root.children)
            if (c.type == QLatin1String("component"))
                for (Node& p : c.children)
                    if (p.type == QLatin1String("rf3")) p.children.clear();
        const StudyRun3 refused = runStudy3(none, evaluateParameters(none), g.topology, nullptr, QString(), {});
        QVERIFY(!refused.ok());
        QVERIFY2(refused.error.contains(QLatin1String("has no port")), qPrintable(refused.error));
    }

    /// A microstrip on FR-4 (εr 4.4, 0.8 mm; its trace 1.5 mm wide, 35 µm of
    /// copper - a metal domain) in a box 8 mm wide and 4 high: between
    /// waveguide ports (its cross-section's quasi-TEM mode, the trace a hole
    /// in the cut) its index Hammerstad and Jensen's √εeff (1.823; 2 % under
    /// in the box), no reflection, S21 e^-jβL of its own index;
    /// between lumped ports inside the box (from the ground up to the
    /// trace's ends, 1 mm from the walls), the 50.3 Ω line's S, but what a
    /// lumped port's own field adds.
    void microstripBetweenPorts()
    {
        if (const QString why = leftOut("two solves of 300,000 unknowns"); !why.isEmpty()) QSKIP(qPrintable(why));
        const double L = 20, w = 1.5, h = 0.8, t = 0.035, er = 4.4, f = 3e9, k0 = 2 * M_PI * f / C0;
        const double u = w / h, eeff = (er + 1) / 2 + (er - 1) / 2 / std::sqrt(1 + 12 / u);
        const double z0 = Eta0 / (std::sqrt(eeff) * (u + 1.393 + 0.667 * std::log(u + 1.444)));
        for (int lumped = 0; lumped < 2; ++lumped) {
            const double x0 = lumped ? 1 : 0, x1 = lumped ? L - 1 : L;
            Model m = model3d(2);
            addBox(m, QStringLiteral("air"), 0, L, -4, 4, 0, 4);
            addBox(m, QStringLiteral("sub"), 0, L, -4, 4, 0, h);
            addBox(m, QStringLiteral("trace"), x0, x1, -w / 2, w / 2, h, h + t);
            if (lumped) {
                addBox(m, QStringLiteral("feed1"), x0 - 0.5, x0, -w / 2, w / 2, 0, h);
                addBox(m, QStringLiteral("feed2"), x1, x1 + 0.5, -w / 2, w / 2, 0, h);
            }
            addMaterial(m, QStringLiteral("air"), {QStringLiteral("air")}, QStringLiteral("1"));
            addMaterial(m, QStringLiteral("fr4"), {QStringLiteral("sub"), QStringLiteral("feed1"), QStringLiteral("feed2")}, QStringLiteral("4.4"));
            Node sz = m.make(QStringLiteral("mesh/size"));
            sz.props.insert(QStringLiteral("level"), QStringLiteral("domain"));
            sz.props.insert(QStringLiteral("hmax"), QStringLiteral("0.5"));
            sz.props.insert(QStringLiteral("selection"), objects({QStringLiteral("trace")}));
            m.add(m.mesh().tag, sz);
            const Built b = build(m);
            Rf3Settings st;
            st.metalDomains = domainsOf(m, b, {QStringLiteral("trace")});
            if (lumped) {
                // (The faces where each feed meets the substrate under the
                // trace: x0 and x1.)
                for (int k = 0; k < 2; ++k) {
                    Rf3Lumped p;
                    p.name = QString::number(k + 1);
                    const std::vector<int> feed = domainsOf(m, b, {k == 0 ? QStringLiteral("feed1") : QStringLiteral("feed2")});
                    for (int fc : facesAt(m, b, "x", k == 0 ? x0 : x1)) {
                        const Topology3::Face& tf = b.topology->faces[std::size_t(fc)];
                        if (std::find(feed.begin(), feed.end(), tf.back) != feed.end() || std::find(feed.begin(), feed.end(), tf.front) != feed.end())
                            p.faces.push_back(fc);
                    }
                    QCOMPARE(int(p.faces.size()), 1);
                    st.lumped.push_back(p);
                }
            } else {
                for (int k = 0; k < 2; ++k) {
                    Rf3WavePort p;
                    p.name = QString::number(k + 1);
                    p.faces = facesAt(m, b, "x", k == 0 ? 0 : L);
                    p.absorbed = 3;
                    st.wavePorts.push_back(p);
                }
                st.portMeshFrequency = f;
            }
            const Rf3Result r = solveRf3(m, b.parameters, *b.topology, b.mesh, st, f);
            QVERIFY2(r.ok(), qPrintable(r.error));
            for (const QString& l : r.log) qInfo("%s", qPrintable(l));
            if (!lumped) {
                const double n = r.ports[0].neff.real();
                const cd s21 = std::exp(-J * k0 * n * L * 1e-3);
                qInfo("waveguide ports: neff %g (√εeff %g), |S11| %g, S21 %g%+gj (%g%+gj)", n, std::sqrt(eeff), std::abs(r.S(0, 0)), r.S(1, 0).real(),
                      r.S(1, 0).imag(), s21.real(), s21.imag());
                // (2.1 % under: the box's walls pull its field into the air.)
                QVERIFY(std::abs(n / std::sqrt(eeff) - 1) < 0.03);
                QVERIFY(std::abs(r.S(0, 0)) < 0.02);
                QVERIFY(std::abs(r.S(1, 0) - s21) < 0.03);
            } else {
                const double beta = k0 * std::sqrt(eeff);
                const auto [s11, s21] = lineS(z0, 50, beta * (x1 - x0) * 1e-3);
                qInfo("lumped ports: S11 %g%+gj (|%g|; %g%+gj), S21 %g%+gj (%g%+gj): phase %g° (%g°), balance %g", r.S(0, 0).real(), r.S(0, 0).imag(),
                      std::abs(r.S(0, 0)), s11.real(), s11.imag(), r.S(1, 0).real(), r.S(1, 0).imag(), s21.real(), s21.imag(),
                      std::arg(r.S(1, 0)) * 180 / M_PI, std::arg(s21) * 180 / M_PI, r.balance[0]);
                QVERIFY(std::abs(r.S(0, 0)) < 0.15);
                QVERIFY(std::abs(std::arg(r.S(1, 0) / s21)) < 0.1 * beta * (x1 - x0) * 1e-3);
                QVERIFY(std::abs(r.balance[0] - 1) < 1e-6);
            }
            QVERIFY(std::abs(r.S(0, 1) - r.S(1, 0)) < 1e-6);
        }
    }

    /// The example, microstrip_stub_filter.qfem3d: a 50 Ω microstrip on FR-4
    /// with an open stub 16 mm long at its middle, between lumped ports, 31
    /// frequencies from 1 to 4 GHz swept fast - its notch where the stub is a
    /// quarter of a wavelength (2.6 GHz, -23.5 dB; at order 2, 92 s for 3.4,
    /// 2.6 GHz too and -26.6 dB), the line itself passing either side, the
    /// stub's admittance at 1 GHz its |S11| (j0.73 Y0: -9.3 dB; -8.2 here,
    /// -9.1 at order 2), FR-4's loss.
    void theStubFilterExample()
    {
        QFile f(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/microstrip_stub_filter.qfem3d"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QString why;
        std::optional<Model> loaded = Model::fromJson(f.readAll(), &why);
        QVERIFY2(loaded, qPrintable(why));
        Model m = *loaded;
        auto ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        QElapsedTimer timer;
        timer.start();
        const StudyRun3 run = runStudy3(m, ps, g.topology, nullptr, QString(), {});
        QVERIFY2(run.ok(), qPrintable(run.error));
        QVERIFY2(run.warnings.isEmpty(), qPrintable(run.warnings.join(QLatin1Char('\n'))));
        const std::shared_ptr<Solution3> s = run.solutions.back();
        QCOMPARE(s->snapshotCount(), 31);
        double fmin = 0, s21min = 0;
        for (int k = 0; k < s->snapshotCount(); ++k) {
            s->select(k);
            const double s21 = *s->global(QStringLiteral("rf.S21dB"));
            if (s21 < s21min) {
                s21min = s21;
                fmin = s->snapshotFrequency(k);
            }
        }
        s->select(0);
        const double s11at1 = *s->global(QStringLiteral("rf.S11dB")), s21at1 = *s->global(QStringLiteral("rf.S21dB")), loss = *s->global(QStringLiteral("rf.L"));
        qInfo("the notch %.2f dB at %.2f GHz; at 1 GHz S11 %.2f dB, S21 %.2f dB, lost %.3f; %lld ms", s21min, fmin / 1e9, s11at1, s21at1, loss, timer.elapsed());
        QVERIFY(s21min < -20 && fmin > 2.3e9 && fmin < 2.8e9);
        QVERIFY(std::abs(s11at1 + 9.3) < 1.5 && s21at1 > -1.5);
        QVERIFY(loss > 0.005 && loss < 0.08);
    }
};

QTEST_GUILESS_MAIN(TestFem3Rf)
#include "test_fem3_rf.moc"
