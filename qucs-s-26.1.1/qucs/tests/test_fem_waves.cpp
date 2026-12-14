/*
 * test_fem_waves.cpp - the multiphysics solver's waves against what is
 *                      known: the eigensolver, a rectangular waveguide's
 *                      modes, a dielectric slab's (its transcendental
 *                      equation), a coax's TEM mode, a lossy filling, a
 *                      thermo-optic shift; waves in the plane - a
 *                      parallel-plate guide's S-parameters, an iris's power
 *                      kept, a PML that does not reflect; a periodic cell's
 *                      reflectance and transmittance against Fresnel, thin
 *                      films' characteristic matrices and a grating's coupled
 *                      waves; adaptive meshes; the examples
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_edge.h"
#include "fem_export.h"
#include "fem_results.h"

#include <Eigen/Dense>

#include <QElapsedTimer>
#include <QJsonArray>
#include <QRegularExpression>
#include <QtTest>

#include <array>
#include <cmath>
#include <complex>

using namespace qucs_s::fem;

namespace {

constexpr double C0 = 299792458.0;
using cd = std::complex<double>;
/// The L-shaped gap's energy (J per metre, 1 V) on a uniform mesh of
/// 104,386 triangles (hmax 0.01 mm), linear elements.
/// (Both of the meshes of 8 November, the same on every standard library
/// now. The iris's moved
/// by 3e-3 from the mesh before, 34,488 triangles: its tolerance below
/// tells meshes apart, not the error.)
constexpr double FineCornerEnergy = 1.132889e-11;
/// The iris's S21 at 20 GHz on a uniform mesh of 34,511 triangles (hmax
/// 0.2 mm), quadratic elements.
const std::complex<double> FineIrisS21(-0.29448092, 0.21103677);

bool slowBuild()
{
    // (QUCS_TEST_SLOW: a slow build's path in any, to check it quickly.)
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

Model modelOf(const QByteArray& json)
{
    QString why;
    std::optional<Model> m = Model::fromJson(json, &why);
    if (!m) qFatal("not a model: %s", qPrintable(why));
    if (!why.isEmpty()) qWarning("%s", qPrintable(why));
    return *m;
}

struct Run {
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<Solution> solution;
    StudyRun study;
    QString error;
};

Run run(const Model& model, const Progress& progress = {})
{
    Run r;
    r.parameters = evaluateParameters(model);
    const GeometryBuild g = buildGeometry(model, *r.parameters);
    if (!g.ok()) {
        r.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
        return r;
    }
    r.study = runStudy(model, r.parameters, g.topology, nullptr, QString(), progress);
    if (!r.study.ok()) {
        r.error = r.study.error;
        return r;
    }
    r.solution = r.study.solutions.back();
    return r;
}

double global(Solution& s, const QString& name)
{
    const std::optional<double> v = s.global(name);
    return v ? *v : NAN;
}

/// The effective indices of a solution's modes, at its first frequency.
std::vector<double> indices(Solution& s, const QString& tag = QStringLiteral("emw"))
{
    std::vector<double> out;
    for (int k = 0; k < s.snapshotCount(); ++k) {
        if (s.snapshotFrequency(k) != s.snapshotFrequency(0)) break;
        s.select(k);
        out.push_back(global(s, tag + QStringLiteral(".neff")));
    }
    return out;
}

/// A unit cell \a width µm wide: layers from the bottom up (thickness in
/// µm, its material's properties: "\"n\": \"1.5\""), its sides periodic,
/// a periodic port fed at its top at \a angle (degrees), another at its
/// bottom; at the wavelength \a lambda (µm). \a extra: geometry, materials
/// and features added (JSON array items, each list led by a comma), and
/// mesh properties.
struct Extra {
    QString geometry, materials, features, mesh;
};
QByteArray cell(double width, const std::vector<std::pair<double, QString>>& layers, const QString& pol, double angle, double lambda,
                double hmax, const Extra& extra = {})
{
    QStringList geometry, materials, names;
    double y = 0;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const QString name = QStringLiteral("L%1").arg(i);
        names << QStringLiteral("\"%1\"").arg(name);
        geometry << QStringLiteral(R"({"type": "rectangle", "name": "%1", "position": ["0", "%2"], "size": ["%3", "%4"]})")
                        .arg(name)
                        .arg(y, 0, 'g', 17)
                        .arg(width, 0, 'g', 17)
                        .arg(layers[i].first, 0, 'g', 17);
        materials << QStringLiteral(R"({"label": "m%1", %2, "selection": {"only": ["%1"]}})").arg(name, layers[i].second);
        y += layers[i].first;
    }
    const QString top = QStringLiteral("L%1").arg(layers.size() - 1);
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [%1 %2],
        "materials": [%3 %4],
        "physics": [{"type": "waves", "tag": "ewfd", "polarization": "%5", "features": [
          {"type": "periodic", "selection": {"of": [%6], "side": ["left", "right"]}},
          {"type": "periodicport", "name": "in", "angle": "%7", "selection": {"of": ["%8"], "side": "top"}},
          {"type": "periodicport", "name": "out", "excite": false, "selection": {"of": ["L0"], "side": "bottom"}} %9]}],
        "mesh": {"size": "fine", "custom": true, "hmax": "%10" %11}}],
      "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%12[THz]"}]}]})json")
        .arg(geometry.join(QLatin1String(", ")), extra.geometry, materials.join(QLatin1String(", ")), extra.materials, pol,
             names.join(QLatin1String(", ")))
        .arg(angle, 0, 'g', 17)
        .arg(top, extra.features)
        .arg(hmax, 0, 'g', 17)
        .arg(extra.mesh)
        .arg(C0 / (lambda * 1e-6) / 1e12, 0, 'g', 17)
        .toUtf8();
}

/// A film stack's R, T and A by Macleod's characteristic matrices and
/// tilted admittances (n - jκ): \a layers (index, thickness in µm) from the
/// incident side, between a lossless \a n0 and a substrate \a ns; TE or TM
/// at \a deg in n0, at \a lambda µm.
struct Rta {
    double R = 0, T = 0, A = 0;
};
Rta films(double n0, const std::vector<std::pair<cd, double>>& layers, cd ns, bool tm, double deg, double lambda)
{
    const double s0 = n0 * std::sin(deg * M_PI / 180);
    // n cosθ in each: its imaginary part not above 0 (a wave dying away).
    auto ncos = [s0](cd n) {
        cd c = n * std::sqrt(1.0 - (s0 / n) * (s0 / n));
        if (c.imag() > 1e-15 || (std::abs(c.imag()) <= 1e-15 && c.real() < 0)) c = -c;
        return c;
    };
    auto eta = [&](cd n) { return tm ? n * n / ncos(n) : ncos(n); };
    Eigen::Matrix2cd M = Eigen::Matrix2cd::Identity();
    for (const auto& [n, d] : layers) {
        const cd delta = 2 * M_PI * ncos(n) * d / lambda;
        const cd e = eta(n);
        Eigen::Matrix2cd Mj;
        Mj << std::cos(delta), cd(0, 1) * std::sin(delta) / e, cd(0, 1) * e * std::sin(delta), std::cos(delta);
        M = M * Mj;
    }
    const Eigen::Vector2cd bc = M * Eigen::Vector2cd(1, eta(ns));
    const cd e0 = eta(n0), den = e0 * bc(0) + bc(1);
    Rta out;
    out.R = std::norm((e0 * bc(0) - bc(1)) / den);
    out.T = 4 * e0.real() * eta(ns).real() / std::norm(den);
    out.A = 1 - out.R - out.T;
    return out;
}

/// A lamellar grating's diffraction efficiencies by rigorous coupled waves,
/// TE (Moharam, Grann, Pommet and Gaylord, JOSA A 12, 1068, 1995): from n1
/// at \a deg onto a layer \a depth µm deep - a ridge of \a nr a fraction \a
/// fill of the period \a period µm, the rest \a ng - over \a n3; 2N + 1
/// orders. Order m (along +x, as the cell's) at index m + N.
struct Efficiencies {
    std::vector<double> R, T;
};
Efficiencies rcwaTE(double n1, double nr, double ng, double n3, double period, double fill, double depth, double deg, double lambda, int N)
{
    const int n = 2 * N + 1;
    const double k0 = 2 * M_PI / lambda, K = 2 * M_PI / period, th = deg * M_PI / 180;
    // (Moharam's order i: k_xi = k0 n1 sinθ - i K; the cell's m = -i.)
    Eigen::VectorXcd kx(n), z1(n), z3(n);
    auto kz = [](double nn, cd k) {
        const cd v = nn * nn - k * k;
        return v.real() >= 0 ? std::sqrt(v) : cd(0, -1) * std::sqrt(-v);
    };
    for (int i = -N; i <= N; ++i) {
        kx(i + N) = n1 * std::sin(th) - double(i) * K / k0;
        z1(i + N) = kz(n1, kx(i + N));
        z3(i + N) = kz(n3, kx(i + N));
    }
    // ε(x) = Σ ε_h e^{jhKx}, the ridge from 0 to fill: ε_h = (1/Λ) ∫ ε e^{-jhKx}.
    auto epsh = [&](int h) -> cd {
        if (h == 0) return ng * ng + (nr * nr - ng * ng) * fill;
        const double a = 2 * M_PI * h * fill;
        return (nr * nr - ng * ng) * (std::exp(cd(0, -a)) - 1.0) / cd(0, -2 * M_PI * h);
    };
    Eigen::MatrixXcd A(n, n);
    for (int i = 0; i < n; ++i)
        for (int p = 0; p < n; ++p) A(i, p) = (i == p ? kx(i) * kx(i) : cd(0)) - epsh(i - p);
    Eigen::ComplexEigenSolver<Eigen::MatrixXcd> es(A);
    const Eigen::MatrixXcd W = es.eigenvectors();
    Eigen::VectorXcd q(n);
    for (int m = 0; m < n; ++m) {
        q(m) = std::sqrt(es.eigenvalues()(m));
        if (q(m).real() < 0) q(m) = -q(m);
    }
    const Eigen::MatrixXcd V = W * q.asDiagonal();
    Eigen::VectorXcd x(n);
    for (int m = 0; m < n; ++m) x(m) = std::exp(-k0 * q(m) * depth);
    const Eigen::MatrixXcd X = x.asDiagonal(), I = Eigen::MatrixXcd::Identity(n, n);
    const cd J(0, 1);
    // [R; c+; c-; T]: δ + R = W c+ + W X c-; j n1 cosθ δ - j Y1 R = V c+ - V X c-;
    // W X c+ + W c- = T; V X c+ - V c- = j Y3 T.
    Eigen::MatrixXcd M = Eigen::MatrixXcd::Zero(4 * n, 4 * n);
    Eigen::VectorXcd b = Eigen::VectorXcd::Zero(4 * n);
    M.block(0, 0, n, n) = -I;
    M.block(0, n, n, n) = W;
    M.block(0, 2 * n, n, n) = W * X;
    M.block(n, 0, n, n) = J * Eigen::MatrixXcd(z1.asDiagonal());
    M.block(n, n, n, n) = V;
    M.block(n, 2 * n, n, n) = -V * X;
    M.block(2 * n, n, n, n) = W * X;
    M.block(2 * n, 2 * n, n, n) = W;
    M.block(2 * n, 3 * n, n, n) = -I;
    M.block(3 * n, n, n, n) = V * X;
    M.block(3 * n, 2 * n, n, n) = -V;
    M.block(3 * n, 3 * n, n, n) = -J * Eigen::MatrixXcd(z3.asDiagonal());
    b(N) = 1;
    b(n + N) = J * n1 * std::cos(th);
    const Eigen::VectorXcd u = M.fullPivLu().solve(b);
    Efficiencies out;
    out.R.assign(std::size_t(n), 0);
    out.T.assign(std::size_t(n), 0);
    for (int i = -N; i <= N; ++i) {
        const int m = -i;
        out.R[std::size_t(m + N)] = std::norm(u(i + N)) * (z1(i + N) / (n1 * std::cos(th))).real();
        out.T[std::size_t(m + N)] = std::norm(u(3 * n + i + N)) * (z3(i + N) / (n1 * std::cos(th))).real();
    }
    return out;
}

/// A symmetric slab's TE0: tan(κ d/2) = γ/κ (κ in the core, γ outside).
double slabTE0(double n1, double n2, double d, double lambda)
{
    const double k0 = 2 * M_PI / lambda;
    double lo = n2 + 1e-9, hi = n1 - 1e-9;
    auto g = [&](double n) {
        const double kappa = k0 * std::sqrt(n1 * n1 - n * n), gamma = k0 * std::sqrt(n * n - n2 * n2);
        return std::tan(kappa * d / 2) - gamma / kappa;
    };
    for (int i = 0; i < 200; ++i) {
        const double mid = (lo + hi) / 2;
        // (κ d/2 below π/2 for the first: tan rises from 0 as n falls)
        const double kappa = k0 * std::sqrt(n1 * n1 - mid * mid);
        if (kappa * d / 2 >= M_PI / 2 || g(mid) > 0) lo = mid;
        else hi = mid;
    }
    return (lo + hi) / 2;
}

/// A symmetric slab's TM0: tan(κ d/2) = (n1/n2)² γ/κ.
double slabTM0(double n1, double n2, double d, double lambda)
{
    const double k0 = 2 * M_PI / lambda;
    double lo = n2 + 1e-9, hi = n1 - 1e-9;
    for (int i = 0; i < 200; ++i) {
        const double mid = (lo + hi) / 2;
        const double kappa = k0 * std::sqrt(n1 * n1 - mid * mid), gamma = k0 * std::sqrt(mid * mid - n2 * n2);
        if (kappa * d / 2 >= M_PI / 2 || std::tan(kappa * d / 2) - (n1 * n1) / (n2 * n2) * gamma / kappa > 0) lo = mid;
        else hi = mid;
    }
    return (lo + hi) / 2;
}

/// A silicon slab 220 nm thick (its index \a core) in oxide across a window
/// \a width µm wide, 1.5 µm of oxide above and below: its walls \a sides
/// (none: metal), its mode step's more \a step; its core's confinement
/// factors g1 (|E|²), g2 (Sz) and g3 (the index's).
QByteArray slabWindow(const QString& sides, const QString& step, const QString& core, const QString& width = QStringLiteral("2"))
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "oxide", "position": ["0", "-1.5"], "size": ["%6", "3.22"]},
                     {"type": "rectangle", "name": "core", "size": ["%6", "0.22"]}],
        "materials": [{"label": "oxide", "n": "1.444", "selection": {"only": ["oxide"]}},
                      {"label": "silicon", "n": "%3", "selection": {"only": ["core"]}}],
        "physics": [{"type": "modes", "tag": "emw", "features": [%1]}],
        "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"only": ["core"]}, "hmax": "%4"},
                                              {"type": "size", "level": "domain", "selection": {"only": ["oxide"]}, "hmax": "%5"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "1550[nm]", "modes": 1, "neff": "3" %2}]}],
      "results": {"derived": [{"type": "confinement", "tag": "g1", "selection": {"only": ["core"]}},
                              {"type": "confinement", "tag": "g2", "selection": {"only": ["core"]}, "kind": "power"},
                              {"type": "confinement", "tag": "g3", "selection": {"only": ["core"]}, "kind": "index"}]}})json")
        .arg(sides, step, core, slowBuild() ? QStringLiteral("0.055") : QStringLiteral("0.02"), slowBuild() ? QStringLiteral("0.3") : QStringLiteral("0.08"), width)
        .toUtf8();
}

/// A rectangular metal waveguide a × b (mm), its modes at \a f.
QByteArray rectangular(const QString& f, int modes, const QString& fill = QStringLiteral("\"n\": \"1\""), int order = 2,
                       const QString& guess = QStringLiteral("1"))
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm",
        "geometry": [{"type": "rectangle", "name": "guide", "size": ["22.86", "10.16"]}],
        "materials": [{"label": "fill", %3, "selection": {"all": true}}],
        "physics": [{"type": "modes", "tag": "emw", "order": "%4"}],
        "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
      "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "%1", "modes": %2, "neff": "%5"}]}]})json")
        .arg(f)
        .arg(modes)
        .arg(fill)
        .arg(order)
        .arg(guess)
        .toUtf8();
}

} // namespace

class TestFemWaves : public QObject
{
    Q_OBJECT

private slots:
    void eigensolver()
    {
        // A diagonal of 1 ... 50 and a little coupling: its largest five.
        const int n = 50;
        Eigen::MatrixXcd A = Eigen::MatrixXcd::Zero(n, n);
        for (int i = 0; i < n; ++i) {
            A(i, i) = double(i + 1);
            if (i + 1 < n) A(i, i + 1) = A(i + 1, i) = 0.1;
        }
        Eigen::SelfAdjointEigenSolver<Eigen::MatrixXcd> exact(A);
        const EigenResult r = largestEigenvalues(n, 5, [&](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) { y = A * x; });
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.values.size()), 5);
        for (int i = 0; i < 5; ++i) {
            QVERIFY(std::abs(r.values[std::size_t(i)] - exact.eigenvalues()(n - 1 - i)) < 1e-9);
            QVERIFY(((A * r.vectors[std::size_t(i)]) - r.values[std::size_t(i)] * r.vectors[std::size_t(i)]).norm() < 1e-7);
        }
        // Non-Hermitian, complex: against a dense solver.
        Eigen::MatrixXcd B = A;
        for (int i = 0; i + 2 < n; ++i) B(i, i + 2) = cd(0.05, 0.3);
        Eigen::ComplexEigenSolver<Eigen::MatrixXcd> dense(B);
        std::vector<cd> all(dense.eigenvalues().data(), dense.eigenvalues().data() + n);
        std::sort(all.begin(), all.end(), [](cd a, cd b) { return std::abs(a) > std::abs(b); });
        const EigenResult rb = largestEigenvalues(n, 3, [&](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) { y = B * x; });
        QCOMPARE(int(rb.values.size()), 3);
        for (int i = 0; i < 3; ++i) QVERIFY(std::abs(rb.values[std::size_t(i)] - all[std::size_t(i)]) < 1e-8 * std::abs(all[std::size_t(i)]));
    }

    // A mode search stops when asked: after its factorization and before
    // each product of its Krylov search. It looked nowhere, so a model's
    // close and fem_stop waited out the whole solve (a VCSEL's 17 s, minutes
    // under the sanitizers: the fuzzing of 2026-10-16).
    void searchesStopWhenAsked()
    {
        const int n = 60;
        Eigen::MatrixXcd A = Eigen::MatrixXcd::Zero(n, n);
        for (int i = 0; i < n; ++i) A(i, i) = 1.0 + i;
        const auto apply = [&A](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) { y = A * x; };
        int asked = 0;
        const EigenResult stopped = largestEigenvalues(n, 4, apply, 0, 1e-10, 300, [&asked] { return ++asked > 3; });
        QVERIFY(stopped.cancelled);
        QCOMPARE(stopped.products, 3);
        QCOMPARE(asked, 4);
        QVERIFY(stopped.values.empty() && stopped.vectors.empty());
        asked = 0;
        const EigenResult whole = largestEigenvalues(n, 4, apply, 0, 1e-10, 300, [&asked] { return ++asked < 0; });
        QVERIFY(!whole.cancelled);
        QCOMPARE(int(whole.values.size()), 4);
        QCOMPARE(asked, whole.products);
        // The mode analysis: asked once at its frequency, once after its
        // factorization and before each product (the count its log gives).
        const Model guide = modelOf(rectangular(QStringLiteral("20[GHz]"), 5));
        int checks = 0;
        const Run all = run(guide, [&checks](double, const QString& what) {
            checks += what.contains(QLatin1String("modes at")) ? 1 : 0;
            return true;
        });
        QVERIFY2(all.error.isEmpty(), qPrintable(all.error));
        static const QRegularExpression productsRe(QStringLiteral("\\((\\d+) products"));
        const QRegularExpressionMatch m = productsRe.match(all.solution->log.join(QLatin1Char('\n')));
        QVERIFY2(m.hasMatch(), qPrintable(all.solution->log.join(QLatin1Char('\n'))));
        const int products = m.captured(1).toInt();
        QVERIFY(products > 10);
        QCOMPARE(checks, 2 + products);
        // Stopped at each of those: cancelled, not asked again.
        for (int at : {1, 2, 3, products / 2, products + 2}) {
            int seen = 0;
            const Run part = run(guide, [&seen, at](double, const QString& what) {
                if (!what.contains(QLatin1String("modes at"))) return true;
                return ++seen < at;
            });
            QVERIFY2(part.error.contains(QLatin1String("cancelled")), qPrintable(QStringLiteral("at %1: %2").arg(at).arg(part.error)));
            QCOMPARE(seen, at);
        }
    }

    // The update check of 8bd5709: the Thermo-optic option warms κ with n -
    // In0.53Ga0.47As's κ rises with T (its gap falls), the mode's loss held
    // at 300 K's while its index followed -; a material's own index takes no
    // range of its library entry's (In0.2Ga0.8As's n given at 980 nm was said
    // to be outside its 0.999 to 17 µm); a choice none of its kind's refused
    // (a mode step's "choose": "bogus" ran as "first").
    void theThermoOpticAndTheChoices()
    {
        // (A sanitized build: a coarse mesh - fine, its four solves passed
        // QtTest's 300 s there.)
        const QString size = slowBuild() ? QStringLiteral("coarse") : QStringLiteral("fine");
        auto box = [&size](const QString& T, const QString& material, const QString& more, const QString& side = QStringLiteral("6")) {
            return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
              "parameters": [{"name": "Tk", "expression": "%1"}],
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "box", "size": ["%6", "%6"]}],
                "materials": [{"library": "%2", "selection": {"all": true} %3}],
                "physics": [{"type": "modes", "tag": "emw", "features": [{"type": "wave", "thermooptic": true, "T": "Tk", "Tref": "300[K]", "selection": {"all": true}}]}],
                "mesh": {"size": "%5"}}],
              "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "c_const/1550[nm]", "modes": 1, "neff": "3.6" %4}]}]})json")
                .arg(T, material, more.section(QLatin1Char('|'), 0, 0), more.section(QLatin1Char('|'), 1, 1), size, side)
                .toUtf8();
        };
        double loss[2], neff[2];
        for (int k = 0; k < 2; ++k) {
            const Run r = run(modelOf(box(k ? QStringLiteral("350[K]") : QStringLiteral("300[K]"), QStringLiteral("Indium gallium arsenide"), QString())));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            loss[k] = global(*r.solution, QStringLiteral("emw.loss"));
            neff[k] = global(*r.solution, QStringLiteral("emw.neff"));
        }
        qInfo("In0.53Ga0.47As: neff %.6f to %.6f, loss %.4g to %.4g dB/m from 300 to 350 K", neff[0], neff[1], loss[0], loss[1]);
        QVERIFY(neff[1] > neff[0]);
        QVERIFY2(loss[1] > 1.1 * loss[0], qPrintable(QStringLiteral("%1 %2").arg(loss[0]).arg(loss[1])));
        // Its own index: no range warned. (The range is said as the media
        // are made, before the search: a box 1 µm a side - InAs's own
        // absorbing mode in the 6 µm one took 12 s, 400 under the
        // sanitizers.)
        Run own = run(modelOf(box(QStringLiteral("300[K]"), QStringLiteral("Indium arsenide"), QStringLiteral(R"(, "n": "3.5", "kappa": "0"|)"), QStringLiteral("1"))));
        QVERIFY2(own.error.isEmpty(), qPrintable(own.error));
        QVERIFY2(!own.solution->log.join(QLatin1Char(' ')).contains(QLatin1String("index holds from")), qPrintable(own.solution->log.join(QLatin1Char(' '))));
        Run library = run(modelOf(box(QStringLiteral("300[K]"), QStringLiteral("Indium arsenide"), QString(), QStringLiteral("1"))));
        QVERIFY2(library.error.isEmpty() && library.solution->log.join(QLatin1Char(' ')).contains(QLatin1String("index holds from")), qPrintable(library.error));
        // A choice none of its kind's.
        for (const auto& [more, said] : {std::pair{QStringLiteral(R"(|, "choose": "bogus")"), "its Mode chosen is \"bogus\" - one of first, share, te, tm"},
                                         {QStringLiteral(R"(|, "polarization": "xy")"), "its Polarization is \"xy\" - one of any, te, tm"}}) {
            const Run bad = run(modelOf(box(QStringLiteral("300[K]"), QStringLiteral("Indium arsenide"), more, QStringLiteral("1"))));
            QVERIFY2(bad.error.contains(QLatin1String(said)), qPrintable(bad.error));
        }
    }

    // A choice it cannot make well is said (the update check of 8bd5709):
    // an SOI wire 500 by 220 nm in oxide - 8 modes about n = 2, "te" TE0 at
    // 2.445, nothing said; 8 about 1.4, none guided (all below the oxide's
    // 1.444): "te" took 1.4239 silently; 2 about 2, {1.770, 1.493} without
    // TE0: "te" took 1.493, TE 0.70, as TE. A slab across its window (its
    // edge as high as its core): nothing said of a cladding.
    void aChoiceItCannotMakeIsSaid()
    {
        const bool slow = slowBuild();
        auto wire = [slow](const QString& step) {
            return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "oxide", "position": ["-1.5", "-1"], "size": ["3", "2.22"]},
                             {"type": "rectangle", "name": "core", "position": ["-0.25", "0"], "size": ["0.5", "0.22"]}],
                "materials": [{"label": "oxide", "n": "1.444", "selection": {"only": ["oxide"]}},
                              {"label": "silicon", "n": "3.476", "selection": {"only": ["core"]}}],
                "physics": [{"type": "modes", "tag": "emw"}],
                "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"only": ["core"]}, "hmax": "%2"},
                                                      {"type": "size", "level": "domain", "selection": {"only": ["oxide"]}, "hmax": "%3"}]}}],
              "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "1550[nm]", %1, "choose": "te"}]}]})json")
                .arg(step, slow ? QStringLiteral("0.05") : QStringLiteral("0.03"), slow ? QStringLiteral("0.25") : QStringLiteral("0.12"))
                .toUtf8();
        };
        auto chosen = [](const Run& r) {
            for (int k = 0; k < r.solution->snapshotCount(); ++k)
                if (r.solution->snapshotChosen(k)) {
                    r.solution->select(k);
                    return std::pair{*r.solution->global(QStringLiteral("emw.neff")), *r.solution->global(QStringLiteral("emw.TEfraction"))};
                }
            return std::pair{std::nan(""), std::nan("")};
        };
        const QString below = QStringLiteral("below its cladding's index"), hybrid = QStringLiteral("is a hybrid");
        // (A sanitized build: the set of eight left out - some 100 s there;
        // the slab says nothing is said where nothing is wrong.)
        if (!slow) {
            const Run good = run(modelOf(wire(QStringLiteral(R"("modes": 8, "neff": "2")"))));
            QVERIFY2(good.error.isEmpty(), qPrintable(good.error));
            const auto [n0, te0] = chosen(good);
            qInfo("8 about 2: TE chosen at %.6f (TE %.3f); warned: %s", n0, te0, qPrintable(good.study.warnings.join(QLatin1String(" | "))));
            QVERIFY(n0 > 2.3 && te0 > 0.9);
            QVERIFY2(good.study.warnings.isEmpty(), qPrintable(good.study.warnings.join(QLatin1String(" | "))));
        }
        const Run low = run(modelOf(wire(QStringLiteral(R"("modes": 4, "neff": "1.2")"))));
        QVERIFY2(low.error.isEmpty(), qPrintable(low.error));
        const auto [n1, te1] = chosen(low);
        qInfo("4 about 1.2: chosen %.6f (TE %.3f); warned: %s", n1, te1, qPrintable(low.study.warnings.join(QLatin1String(" | "))));
        QVERIFY(n1 < 1.444);
        QVERIFY2(low.study.warnings.join(QLatin1Char(' ')).contains(below), qPrintable(low.study.warnings.join(QLatin1String(" | "))));
        QVERIFY(low.solution->log.join(QLatin1Char(' ')).contains(QLatin1String("the cladding's 1.444")));
        const Run two = run(modelOf(wire(QStringLiteral(R"("modes": 2, "neff": "2")"))));
        QVERIFY2(two.error.isEmpty(), qPrintable(two.error));
        const auto [n2, te2] = chosen(two);
        qInfo("2 about 2: chosen %.6f (TE %.3f); warned: %s", n2, te2, qPrintable(two.study.warnings.join(QLatin1String(" | "))));
        QVERIFY(te2 < 0.9);
        QVERIFY2(two.study.warnings.join(QLatin1Char(' ')).contains(hybrid), qPrintable(two.study.warnings.join(QLatin1String(" | "))));
        QVERIFY(!two.study.warnings.join(QLatin1Char(' ')).contains(below));
        // (A slab across its window, about an index below the oxide's: its
        // edge is its core's - nothing said of a cladding.)
        const Run slab = run(modelOf(slabWindow(QString(), QStringLiteral(R"(, "modes": 3)"), QStringLiteral("3.476"))));
        QVERIFY2(slab.error.isEmpty(), qPrintable(slab.error));
        QVERIFY2(!slab.study.warnings.join(QLatin1Char(' ')).contains(below), qPrintable(slab.study.warnings.join(QLatin1String(" | "))));
    }

    // A sweep's points at once where a mode step searches about its own
    // index (Follow off; several modes, or domains tracked, alike); one after
    // another where it follows the mode from the point before - said.
    void aModeFollowedIsSweptInTurn()
    {
        auto swept = [](bool follow) {
            QByteArray json = rectangular(QStringLiteral("fr"), 1);
            json.replace(R"("format": "qucs-s multiphysics 1",)", R"("format": "qucs-s multiphysics 1", "parameters": [{"name": "fr", "expression": "20[GHz]"}],)");
            json.replace(R"([{"type": "mode", "frequency": "fr", "modes": 1, "neff": "1"}])",
                         QStringLiteral(R"([{"type": "sweep", "parameters": [["fr", "18, 20, 22", "GHz"]], "parallel": 3}, {"type": "mode", "frequency": "fr", "modes": 1, "neff": "1"%1}])")
                             .arg(follow ? QStringLiteral(R"(, "follow": true)") : QStringLiteral(R"(, "follow": false)"))
                             .toUtf8());
            return run(modelOf(json));
        };
        const Run atOnce = swept(false), inTurn = swept(true);
        QVERIFY2(atOnce.error.isEmpty() && inTurn.error.isEmpty(), qPrintable(atOnce.error + inTurn.error));
        QCOMPARE(int(atOnce.study.solutions.size()), 3);
        QCOMPARE(atOnce.study.solutions[0]->atOnce, 3);
        QCOMPARE(inTurn.study.solutions[0]->atOnce, 1);
        QVERIFY2(inTurn.study.log.join(QLatin1Char(' ')).contains(QLatin1String("one point after another")), qPrintable(inTurn.study.log.join(QLatin1Char('\n'))));
        // (TE10 at each: as at once as in turn.)
        for (int k = 0; k < 3; ++k)
            QVERIFY(std::abs(*atOnce.study.solutions[std::size_t(k)]->global(QStringLiteral("emw.neff")) - *inTurn.study.solutions[std::size_t(k)]->global(QStringLiteral("emw.neff"))) < 1e-12);
    }

    void rectangularWaveguide()
    {
        // WR-90 at 20 GHz: TE10, TE20, TE01, then TE11 and TM11 (one cutoff).
        const Run r = run(modelOf(rectangular(QStringLiteral("20[GHz]"), 5)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QVERIFY(s.modeAnalysis);
        const std::vector<double> got = indices(s);
        QCOMPARE(int(got.size()), 5);
        const double a = 22.86e-3, b = 10.16e-3, f = 20e9;
        auto neff = [&](int m, int n) { return std::sqrt(1 - std::pow(C0 / (2 * f), 2) * (std::pow(m / a, 2) + std::pow(n / b, 2))); };
        const double expected[5] = {neff(1, 0), neff(2, 0), neff(0, 1), neff(1, 1), neff(1, 1)};
        for (int i = 0; i < 5; ++i)
            QVERIFY2(std::abs(got[std::size_t(i)] - expected[i]) < 2e-4,
                     qPrintable(QStringLiteral("mode %1: %2 against %3").arg(i + 1).arg(got[std::size_t(i)]).arg(expected[i])));
        // TE10: E along y, its power 1 W, nothing along z.
        s.select(0);
        const Locator locator(s.mesh());
        const double ey = std::hypot(*evaluateAt(s, locator, QStringLiteral("emw.Ey"), {11.43, 5.08}),
                                     *evaluateAt(s, locator, QStringLiteral("emw.Ey_im"), {11.43, 5.08}));
        const double ex = std::hypot(*evaluateAt(s, locator, QStringLiteral("emw.Ex"), {11.43, 5.08}),
                                     *evaluateAt(s, locator, QStringLiteral("emw.Ex_im"), {11.43, 5.08}));
        QVERIFY(ey > 100 * ex);
        QVERIFY(*evaluateAt(s, locator, QStringLiteral("emw.normE"), {1, 5.08}) < 0.2 * ey);
        // A lossless mode at a phase of nought: real, not as the eigensolver
        // happened to turn it.
        QVERIFY(std::abs(*evaluateAt(s, locator, QStringLiteral("emw.Ey_im"), {11.43, 5.08})) < 1e-6 * ey);
        Node power;
        power.type = QStringLiteral("integral");
        power.props.insert(QStringLiteral("expression"), QStringLiteral("emw.Sz"));
        power.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
        const DerivedResult p = evaluateDerived(s, power);
        QVERIFY2(p.error.isEmpty(), qPrintable(p.error));
        QVERIFY2(std::abs(p.values.at(0).value - 1) < 1e-6, qPrintable(QString::number(p.values.at(0).value)));
        // Its wave impedance Ey/Hx = η0/neff.
        const double hx = std::hypot(*evaluateAt(s, locator, QStringLiteral("emw.Hx"), {11.43, 5.08}),
                                     *evaluateAt(s, locator, QStringLiteral("emw.Hx_im"), {11.43, 5.08}));
        const double eta0 = 376.730313;
        QVERIFY2(std::abs(ey / hx / (eta0 / expected[0]) - 1) < 1e-3, qPrintable(QString::number(ey / hx)));
        // Linear elements, coarser: still near.
        const Run lin = run(modelOf(rectangular(QStringLiteral("20[GHz]"), 3, QStringLiteral("\"n\": \"1\""), 1)));
        QVERIFY2(lin.error.isEmpty(), qPrintable(lin.error));
        const std::vector<double> l = indices(*lin.solution);
        QVERIFY(std::abs(l.at(0) - expected[0]) < 5e-3 && std::abs(l.at(0) - expected[0]) > std::abs(got[0] - expected[0]));
    }

    // The group index of each mode, c/vg, which the step reports as
    // emw.ng. A hollow metal guide has ng = 1/neff (β = k0 neff with
    // neff² = 1 - (fc/f)²), whatever the mode; with a filling whose index
    // follows the wavelength it is n(n + ω dn/dω)/neff - so the media's own
    // dispersion counts, which otherwise had to be worked out by hand
    // from a sweep of wavelengths.
    void theGroupIndex()
    {
        const Run r = run(modelOf(rectangular(QStringLiteral("20[GHz]"), 3)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const std::vector<double> neff = indices(s);
        QCOMPARE(int(neff.size()), 3);
        for (int k = 0; k < 3; ++k) {
            s.select(k);
            const double ng = global(s, QStringLiteral("emw.ng"));
            QVERIFY2(std::abs(ng * neff[std::size_t(k)] - 1) < 2e-3,
                     qPrintable(QStringLiteral("mode %1: ng %2, neff %3, their product %4")
                                    .arg(k + 1).arg(ng).arg(neff[std::size_t(k)]).arg(ng * neff[std::size_t(k)])));
            // (Above its cutoff a guided mode is slower than light.)
            QVERIFY2(ng > 1, qPrintable(QString::number(ng)));
        }
        // A filling of n = 1.5 + 0.1 λ1/λ0: n at 20 GHz 1.6007, and
        // ω dn/dω = -λ dn/dλ = +0.1 λ1/λ0 - taken from the index at two
        // wavelengths a thousandth apart, not from the step's own.
        const Run dispersive = run(modelOf(rectangular(QStringLiteral("20[GHz]"), 1, QStringLiteral("\"n\": \"1.5 + 0.1*15[mm]/lambda0\""))));
        QVERIFY2(dispersive.error.isEmpty(), qPrintable(dispersive.error));
        Solution& d = *dispersive.solution;
        const double lambda = C0 / 20e9, n = 1.5 + 0.1 * 15e-3 / lambda, dn = 0.1 * 15e-3 / lambda;
        const double got = global(d, QStringLiteral("emw.ng")), index = global(d, QStringLiteral("emw.neff"));
        const double expected = n * (n + dn) / index;
        qInfo("filled: n %.6f, ω dn/dω %.6f, neff %.6f, ng %.6f against %.6f", n, dn, index, got, expected);
        QVERIFY2(std::abs(got / expected - 1) < 2e-3, qPrintable(QStringLiteral("ng %1 against %2").arg(got).arg(expected)));
        // Without the media's dispersion it would be 1/neff times n², a
        // tenth of the index out: the two must not be confused.
        QVERIFY2(std::abs(got - n * n / index) > 0.05, qPrintable(QStringLiteral("ng %1, without dispersion %2").arg(got).arg(n * n / index)));
    }

    void lossyFilling()
    {
        // Filled with εr = 2.2 (1 - j 0.01): β² = k0² εr - (π/a)², complex
        // (its wave equation by permittivity).
        // (About 1.5: TE10's 1.33 is nearer than TE20's 0.69.)
        Model m = modelOf(rectangular(QStringLiteral("10[GHz]"), 1, QStringLiteral(R"("epsilonr": "2.2", "tand": "0.01")"), 2, QStringLiteral("1.5")));
        Node* phys = nullptr;
        for (Node& c : m.component().children)
            if (c.type == QLatin1String("modes")) phys = &c;
        QVERIFY(phys);
        for (Node& f : phys->children)
            if (f.type == QLatin1String("modes/wave")) f.props.insert(QStringLiteral("constitutive"), QStringLiteral("epsilonr"));
        const Run lr = run(m);
        QVERIFY2(lr.error.isEmpty(), qPrintable(lr.error));
        Solution& s = *lr.solution;
        s.select(0);
        const double f = 10e9, a = 22.86e-3, k0 = 2 * M_PI * f / C0;
        const cd beta = std::sqrt(k0 * k0 * cd(2.2, -0.022) - std::pow(M_PI / a, 2));
        const double neff = global(s, QStringLiteral("emw.neff")), alpha = global(s, QStringLiteral("emw.alpha"));
        QVERIFY2(std::abs(neff - beta.real() / k0) < 2e-4, qPrintable(QStringLiteral("%1 against %2").arg(neff).arg(beta.real() / k0)));
        QVERIFY2(std::abs(alpha / -beta.imag() - 1) < 2e-3, qPrintable(QStringLiteral("α %1 against %2").arg(alpha).arg(-beta.imag())));
        QVERIFY(std::abs(global(s, QStringLiteral("emw.loss")) - alpha * 20 / std::log(10.0)) < 1e-9);
    }

    void dielectricSlab()
    {
        // A silicon slab 220 nm thick in oxide, across the window (its sides
        // conductors: the TE slab mode, E along x, meets them at right
        // angles): its TE0 at 1550 nm against the slab's equation.
        const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "oxide", "position": ["0", "-1.5"], "size": ["0.4", "3.22"]},
                         {"type": "rectangle", "name": "core", "size": ["0.4", "0.22"]}],
            "materials": [{"label": "oxide", "n": "1.444", "selection": {"only": ["oxide"]}},
                          {"label": "silicon", "n": "3.476", "selection": {"only": ["core"]}}],
            "physics": [{"type": "modes", "tag": "emw"}],
            "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"only": ["core"]}, "hmax": "0.02"},
                                                  {"type": "size", "level": "domain", "selection": {"only": ["oxide"]}, "hmax": "0.08"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "1550[nm]", "modes": 1, "neff": "3"}]}]})json";
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        s.select(0);
        const double expected = slabTE0(3.476, 1.444, 0.22e-6, 1.55e-6);
        const double got = global(s, QStringLiteral("emw.neff"));
        qInfo("slab TE0: neff %.6f, the slab's equation %.6f", got, expected);
        QVERIFY2(std::abs(got - expected) < 2e-5, qPrintable(QStringLiteral("%1 against %2").arg(got).arg(expected)));
        // Its wavelength said back.
        QVERIFY(std::abs(global(s, QStringLiteral("emw.lambda0")) - 1.55e-6) < 1e-15);
        QVERIFY(std::abs(s.frequency() - C0 / 1.55e-6) < 1);
    }

    // A silicon slab 220 nm thick in oxide across a window 2 µm wide, its
    // sides magnetic walls: a TE mode varying across the window (E along x)
    // outranks the slab's TM0 - the one found about the index; asked for
    // TM, the slab's TM0, its equation's, emw.TEfraction nought. 4 µm wide
    // (Release builds only: a sanitized one's mode solves take a minute):
    // some ten lateral TE modes above TM0, more than the first search finds
    // - sought until there is a TM one.
    void modesByPolarization()
    {
        const QString pmc = QStringLiteral(R"({"type": "pmc", "selection": {"of": ["oxide", "core"], "side": "left"}},
                                              {"type": "pmc", "selection": {"of": ["oxide", "core"], "side": "right"}})");
        const Run any = run(modelOf(slabWindow(pmc, QString(), QStringLiteral("3.476"))));
        const Run tm = run(modelOf(slabWindow(pmc, QStringLiteral(R"(, "polarization": "tm")"), QStringLiteral("3.476"))));
        QVERIFY2(any.error.isEmpty() && tm.error.isEmpty(), qPrintable(any.error + tm.error));
        any.solution->select(0);
        tm.solution->select(0);
        const double nAny = global(*any.solution, QStringLiteral("emw.neff")), teAny = global(*any.solution, QStringLiteral("emw.TEfraction"));
        const double nTM = global(*tm.solution, QStringLiteral("emw.neff")), teTM = global(*tm.solution, QStringLiteral("emw.TEfraction"));
        const double tm0 = slabTM0(3.476, 1.444, 0.22e-6, 1.55e-6);
        qInfo("magnetic sides: about n 3 a TE mode %.5f (TE fraction %.4f); asked for TM %.6f (%.4f), the slab's TM0 %.6f", nAny, teAny, nTM, teTM, tm0);
        QVERIFY(teAny > 0.99 && nAny > tm0 + 0.5);
        QVERIFY(teTM < 0.01);
        QVERIFY2(std::abs(nTM - tm0) < (slowBuild() ? 3e-4 : 1e-4), qPrintable(QString::number(nTM - tm0)));
        QVERIFY(tm.solution->log.join(QLatin1Char(' ')).contains(QLatin1String("TE modes left out")));
        if (slowBuild()) return;
        const Run wide = run(modelOf(slabWindow(pmc, QStringLiteral(R"(, "polarization": "tm")"), QStringLiteral("3.476"), QStringLiteral("4"))));
        QVERIFY2(wide.error.isEmpty(), qPrintable(wide.error));
        wide.solution->select(0);
        const double nWide = global(*wide.solution, QStringLiteral("emw.neff"));
        qInfo("4 µm wide, asked for TM: %.6f (TE fraction %.4f)", nWide, global(*wide.solution, QStringLiteral("emw.TEfraction")));
        QVERIFY(global(*wide.solution, QStringLiteral("emw.TEfraction")) < 0.01);
        QVERIFY2(std::abs(nWide - tm0) < 1e-4, qPrintable(QString::number(nWide - tm0)));
    }

    // The slab's window with metal sides, TE asked: the TE0 slab mode (E
    // along x meets them at right angles) and its confinement factors -
    // - |E|² in the core: (a + sin 2κa/2κ)/(a + sin 2κa/2κ + cos²κa/γ), the
    //   slab's (a half its thickness);
    // - Sz's share the same (a TE mode's Sz is |Ex|²'s);
    // - the index's, (c ε0/2) ∫ n |E|²/∫ Sz, n_core/neff times that, and
    //   (Release builds) what neff moves for the core's index moved by 1e-3.
    void confinementFactors()
    {
        const Model te = modelOf(slabWindow(QString(), QStringLiteral(R"(, "polarization": "te")"), QStringLiteral("3.476")));
        const Run r = run(te);
        const Run moved = slowBuild() ? Run() : run(modelOf(slabWindow(QString(), QStringLiteral(R"(, "polarization": "te")"), QStringLiteral("3.477"))));
        QVERIFY2(r.error.isEmpty() && moved.error.isEmpty(), qPrintable(r.error + moved.error));
        r.solution->select(0);
        if (moved.solution) moved.solution->select(0);
        const double neff = global(*r.solution, QStringLiteral("emw.neff")), te0 = slabTE0(3.476, 1.444, 0.22e-6, 1.55e-6);
        auto derived = [&](const char* tag) {
            const DerivedResult d = evaluateDerived(*r.solution, *te.find(QString::fromLatin1(tag)));
            return d.values.isEmpty() ? NAN : d.values.front().value;
        };
        const double g1 = derived("g1"), g2 = derived("g2"), g3 = derived("g3");
        const double k0 = 2 * M_PI / 1.55e-6, a = 0.11e-6;
        const double kappa = k0 * std::sqrt(3.476 * 3.476 - te0 * te0), gamma = k0 * std::sqrt(te0 * te0 - 1.444 * 1.444);
        const double inCore = a + std::sin(2 * kappa * a) / (2 * kappa), exact = inCore / (inCore + std::pow(std::cos(kappa * a), 2) / gamma);
        const double slope = moved.solution ? (global(*moved.solution, QStringLiteral("emw.neff")) - neff) / 1e-3 : NAN;
        qInfo("TE0 %.6f (the slab's %.6f), TE fraction %.5f; Γ %.5f (the slab's %.5f), of Sz %.5f, the index's %.5f (n/neff Γ %.5f, dneff/dn %.5f)", neff,
              te0, global(*r.solution, QStringLiteral("emw.TEfraction")), g1, exact, g2, g3, 3.476 / neff * g1, slope);
        QVERIFY2(std::abs(neff - te0) < (slowBuild() ? 1e-4 : 3e-5), qPrintable(QString::number(neff - te0)));
        QVERIFY(global(*r.solution, QStringLiteral("emw.TEfraction")) > 0.999);
        QVERIFY2(std::abs(g1 / exact - 1) < 1e-3, qPrintable(QString::number(g1 / exact)));
        QVERIFY2(std::abs(g2 / g1 - 1) < 1e-3, qPrintable(QString::number(g2 / g1)));
        QVERIFY2(std::abs(g3 / (3.476 / neff * g1) - 1) < 1e-3, qPrintable(QString::number(g3 / (3.476 / neff * g1))));
        if (moved.solution) QVERIFY2(std::abs(slope / g3 - 1) < 3e-3, qPrintable(QString::number(slope / g3)));
    }

    void coaxTEM()
    {
        // A coax filled with n = 1.45: its TEM mode's neff is n.
        const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm",
            "geometry": [{"type": "circle", "name": "fill", "radius": "3"}, {"type": "circle", "name": "inner", "radius": "1"}],
            "materials": [{"label": "fill", "n": "1.45", "selection": {"only": ["fill"]}}],
            "physics": [{"type": "modes", "tag": "emw", "selection": {"only": ["fill"]}}],
            "mesh": {"size": "fine"}}],
          "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "1[GHz]", "modes": 1, "neff": "1.45"}]}]})json";
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        r.solution->select(0);
        const double got = global(*r.solution, QStringLiteral("emw.neff"));
        QVERIFY2(std::abs(got - 1.45) < 1e-4, qPrintable(QString::number(got, 'g', 10)));
    }

    void thermoOptic()
    {
        // The slab warmed 10 K in a thermo-optic silicon: as the index raised
        // by dn/dT × 10 K.
        auto slab = [](const QString& core) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "oxide", "position": ["0", "-1.5"], "size": ["0.4", "3.22"]},
                             {"type": "rectangle", "name": "core", "size": ["0.4", "0.22"]}],
                "materials": [{"label": "oxide", "n": "1.444", "selection": {"only": ["oxide"]}},
                              {"label": "silicon", "n": "3.476", "dndT": "1.86e-4[1/K]", "selection": {"only": ["core"]}}],
                "physics": [{"type": "modes", "tag": "emw", "features": [%1]}],
                "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"only": ["core"]}, "hmax": "0.03"}]}}],
              "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "1550[nm]", "modes": 1, "neff": "3"}]}]})json")
                .arg(core)
                .toUtf8();
        };
        const Run warm = run(modelOf(slab(QStringLiteral(
            R"({"type": "wave", "thermooptic": true, "T": "303.15[K]", "selection": {"only": ["core"]}})"))));
        QVERIFY2(warm.error.isEmpty(), qPrintable(warm.error));
        const Run raised = run(modelOf(slab(QStringLiteral(
            R"({"type": "wave", "source": "user", "n": "3.476 + 1.86e-3", "selection": {"only": ["core"]}})"))));
        QVERIFY2(raised.error.isEmpty(), qPrintable(raised.error));
        const Run cold = run(modelOf(slab(QString())));
        QVERIFY2(cold.error.isEmpty(), qPrintable(cold.error));
        warm.solution->select(0);
        raised.solution->select(0);
        cold.solution->select(0);
        const double w = global(*warm.solution, QStringLiteral("emw.neff")), r = global(*raised.solution, QStringLiteral("emw.neff"));
        const double c = global(*cold.solution, QStringLiteral("emw.neff"));
        QVERIFY(std::abs(w - r) < 1e-9);
        QVERIFY(w - c > 1e-3 && w - c < 1.86e-3);
    }

    void modeStepSolvesWhatItReads()
    {
        // A core heated, its oxide's k(T) nonlinear, the mode thermo-optic:
        // a mode step that solves the heat too takes Newton's method to the
        // end (a step without a Maximum iterations had one Newton step) - the
        // same as a stationary step before it; asked for one step, it fails.
        auto model = [](const QString& steps) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "oxide", "position": ["-1", "-1.5"], "size": ["2.4", "3.22"]},
                             {"type": "rectangle", "name": "core", "size": ["0.4", "0.22"]}],
                "materials": [{"label": "oxide", "n": "1.444", "k": "1.4[W/(m*K)]*(T/293.15[K])^3", "selection": {"only": ["oxide"]}},
                              {"label": "silicon", "n": "3.476", "dndT": "1.86e-4[1/K]", "k": "1.4[W/(m*K)]*(T/293.15[K])^3", "selection": {"only": ["core"]}}],
                "physics": [{"type": "heat", "tag": "ht", "features": [
                               {"type": "source", "Q0": "3e15[W/m^3]", "selection": {"only": ["core"]}},
                               {"type": "temperature", "T0": "293.15[K]", "selection": {"exterior": true}}]},
                            {"type": "modes", "tag": "emw", "features": [
                               {"type": "wave", "thermooptic": true, "T": "ht.T", "selection": {"only": ["core"]}}]}],
                "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"only": ["core"]}, "hmax": "0.04"}]}}],
              "studies": [{"type": "study", "steps": [%1]}]})json")
                .arg(steps)
                .toUtf8();
        };
        const QString mode = QStringLiteral(R"x({"type": "mode", "physics": ["ht", "emw"], "frequency": "1550[nm]", "modes": 1, "neff": "3" %1})x");
        const Run inOne = run(modelOf(model(mode.arg(QString()))));
        QVERIFY2(inOne.error.isEmpty(), qPrintable(inOne.error));
        const Run before = run(modelOf(model(QStringLiteral(R"x({"type": "stationary", "physics": ["ht"], "maxiter": 100},
            {"type": "mode", "physics": ["emw"], "frequency": "1550[nm]", "modes": 1, "neff": "3"})x"))));
        QVERIFY2(before.error.isEmpty(), qPrintable(before.error));
        inOne.solution->select(0);
        before.solution->select(0);
        const double t1 = global(*inOne.solution, QStringLiteral("ht.Tmax")), t2 = global(*before.solution, QStringLiteral("ht.Tmax"));
        const double n1 = global(*inOne.solution, QStringLiteral("emw.neff")), n2 = global(*before.solution, QStringLiteral("emw.neff"));
        qInfo("a mode step's heat: Tmax %.6f K (%.6f a step before), neff %.9f (%.9f); %s", t1, t2, n1, n2,
              qPrintable(inOne.solution->log.filter(QStringLiteral("Newton")).join(QLatin1String("; "))));
        QVERIFY(t1 > 330);
        QVERIFY(std::abs(t1 - t2) < 1e-6 && std::abs(n1 - n2) < 1e-9);
        QVERIFY(inOne.solution->log.filter(QStringLiteral("did not converge")).isEmpty());
        QVERIFY(inOne.study.warnings.isEmpty());
        // One Newton step asked for: the step fails, saying why.
        const Run one = run(modelOf(model(mode.arg(QStringLiteral(R"(, "maxiter": 1)")))));
        QVERIFY(!one.error.isEmpty());
        QVERIFY2(one.error.contains(QLatin1String("did not converge")) && one.error.contains(QLatin1String("Maximum iterations")), qPrintable(one.error));
        // A stationary step's: its study's warnings say it (not the log alone).
        const Run rest = run(modelOf(model(QStringLiteral(R"x({"type": "stationary", "physics": ["ht"], "maxiter": 1})x"))));
        QVERIFY2(rest.error.isEmpty(), qPrintable(rest.error));
        QVERIFY2(rest.study.warnings.join(QLatin1String("; ")).contains(QLatin1String("did not converge")),
                 qPrintable(rest.study.warnings.join(QLatin1String("; "))));
    }

    void trackingAMode()
    {
        // A wide block and a narrow wire of silicon 2 µm apart: about n 3
        // the block's mode comes first; tracking the wire, the wire's - its
        // effective index the wire's alone, its share of |E|² emw.Gamma.
        auto model = [](bool block, const QString& track) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "oxide", "position": ["-2", "-1.5"], "size": ["5.8", "3.22"]},
                             {"type": "rectangle", "name": "wire", "size": ["0.4", "0.22"]} %1],
                "materials": [{"label": "oxide", "n": "1.444", "selection": {"all": true}},
                              {"label": "silicon", "n": "3.476", "selection": {"objects": [%4]}}],
                "physics": [{"type": "modes", "tag": "emw"}],
                "mesh": {"size": "%5", "features": [{"type": "size", "level": "domain", "selection": {"objects": [%4]}, "hmax": "%3"}]}}],
              "studies": [{"type": "study", "steps": [{"type": "mode", "frequency": "1550[nm]", "modes": 1, "neff": "3" %2}]}]})json")
                .arg(block ? QStringLiteral(R"(, {"type": "rectangle", "name": "block", "position": ["2.4", "0"], "size": ["1", "0.22"]})") : QString(),
                     track, slowBuild() ? QStringLiteral("0.08") : QStringLiteral("0.04"),
                     block ? QStringLiteral(R"("wire", "block")") : QStringLiteral(R"("wire")"),
                     slowBuild() ? QStringLiteral("coarser") : QStringLiteral("normal"))
                .toUtf8();
        };
        const Run plain = run(modelOf(model(true, QString())));
        const Run tracked = run(modelOf(model(true, QStringLiteral(R"(, "track": {"only": ["wire"]})"))));
        const Run alone = run(modelOf(model(false, QString())));
        QVERIFY2(plain.error.isEmpty() && tracked.error.isEmpty() && alone.error.isEmpty(), qPrintable(plain.error + tracked.error + alone.error));
        for (const Run* r : {&plain, &tracked, &alone}) r->solution->select(0);
        const double np = global(*plain.solution, QStringLiteral("emw.neff")), nt = global(*tracked.solution, QStringLiteral("emw.neff"));
        const double na = global(*alone.solution, QStringLiteral("emw.neff")), gamma = global(*tracked.solution, QStringLiteral("emw.Gamma"));
        qInfo("tracking: about n 3 the block's mode %.6f; tracking the wire %.6f (the wire alone %.6f), its share %.3f", np, nt, na, gamma);
        QVERIFY(np > nt + 0.05);
        QVERIFY(std::abs(nt - na) < 2e-4);
        QVERIFY(gamma > 0.5 && gamma < 1);
        QVERIFY(!plain.solution->global(QStringLiteral("emw.Gamma")));
    }

    void parallelPlate()
    {
        // An H-plane guide 10 mm wide (Ez: sin(πy/w)), 30 mm long, a port at
        // each end: S21 = e^-jβL, S11 nought; Hz: its TEM mode, β = k0.
        auto guide = [](const QString& pol, const QString& extra) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "mm",
                "geometry": [{"type": "rectangle", "name": "guide", "size": ["30", "10"]} %2],
                "materials": [{"label": "air", "n": "1", "selection": {"all": true}}],
                "physics": [{"type": "waves", "tag": "ewfd", "polarization": "%1", "features": [
                  {"type": "port", "name": "1", "selection": {"of": ["guide"], "side": "left"}},
                  {"type": "port", "name": "2", "selection": {"of": ["guide"], "side": "right"}}]}],
                "mesh": {"size": "fine", "custom": true, "hmax": "0.8"}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "20[GHz]"}]}]})json")
                .arg(pol, extra)
                .toUtf8();
        };
        const Run r = run(modelOf(guide(QStringLiteral("ez"), QString())));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const double k0 = 2 * M_PI * 20e9 / C0;
        const double beta = std::sqrt(k0 * k0 - std::pow(M_PI / 10e-3, 2));
        QVERIFY2(std::abs(global(s, QStringLiteral("ewfd.beta_1")) / beta - 1) < 1e-4,
                 qPrintable(QStringLiteral("%1 against %2").arg(global(s, QStringLiteral("ewfd.beta_1"))).arg(beta)));
        const cd s21(global(s, QStringLiteral("ewfd.S21")), global(s, QStringLiteral("ewfd.S21_im")));
        const cd s11(global(s, QStringLiteral("ewfd.S11")), global(s, QStringLiteral("ewfd.S11_im")));
        const cd expected = std::exp(cd(0, -beta * 30e-3));
        qInfo("parallel plate: S21 %.5f%+.5fj (e^-jβL %.5f%+.5fj), |S11| %.2e", s21.real(), s21.imag(), expected.real(), expected.imag(), std::abs(s11));
        QVERIFY(std::abs(s21 - expected) < 2e-3);
        QVERIFY(std::abs(s11) < 2e-3);
        QVERIFY(std::abs(global(s, QStringLiteral("ewfd.S12")) - global(s, QStringLiteral("ewfd.S21"))) < 1e-6);
        // Hz: the TEM mode.
        const Run h = run(modelOf(guide(QStringLiteral("hz"), QString())));
        QVERIFY2(h.error.isEmpty(), qPrintable(h.error));
        QVERIFY(std::abs(global(*h.solution, QStringLiteral("ewfd.beta_1")) / k0 - 1) < 1e-6);
        const cd h21(global(*h.solution, QStringLiteral("ewfd.S21")), global(*h.solution, QStringLiteral("ewfd.S21_im")));
        QVERIFY(std::abs(h21 - std::exp(cd(0, -k0 * 30e-3))) < 2e-3);
    }

    void irisKeepsPower()
    {
        // An inductive iris across the guide: |S11|² + |S21|² = 1, S12 = S21.
        const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm",
            "geometry": [{"type": "rectangle", "name": "guide", "size": ["40", "10"]},
                         {"type": "rectangle", "name": "iris1", "position": ["19.5", "0"], "size": ["1", "3"]},
                         {"type": "rectangle", "name": "iris2", "position": ["19.5", "7"], "size": ["1", "3"]},
                         {"type": "difference", "name": "hollow", "input": ["guide"], "tools": ["iris1", "iris2"]}],
            "materials": [{"label": "air", "n": "1", "selection": {"all": true}}],
            "physics": [{"type": "waves", "tag": "ewfd", "features": [
              {"type": "port", "name": "1", "selection": {"of": ["hollow"], "side": "left"}},
              {"type": "port", "name": "2", "selection": {"of": ["hollow"], "side": "right"}}]}],
            "mesh": {"size": "fine", "custom": true, "hmax": "0.8"}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "17[GHz], 20[GHz]"}]}]})json";
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 2);
        for (int k = 0; k < 2; ++k) {
            s.select(k);
            const double a11 = global(s, QStringLiteral("ewfd.S11_abs")), a21 = global(s, QStringLiteral("ewfd.S21_abs"));
            qInfo("iris at %.0f GHz: |S11| %.4f, |S21| %.4f, sum of squares %.6f", s.frequency() / 1e9, a11, a21, a11 * a11 + a21 * a21);
            QVERIFY(a11 > 0.1);
            QVERIFY(std::abs(a11 * a11 + a21 * a21 - 1) < 1e-3);
            QVERIFY(std::abs(global(s, QStringLiteral("ewfd.S12")) - global(s, QStringLiteral("ewfd.S21"))) < 1e-4);
            QVERIFY(std::abs(global(s, QStringLiteral("ewfd.S12_im")) - global(s, QStringLiteral("ewfd.S21_im"))) < 1e-4);
            // Reflectance and transmittance: port 1's, |S11|² and |S21|²; nothing absorbed.
            QVERIFY(std::abs(global(s, QStringLiteral("ewfd.R")) - a11 * a11) < 1e-12);
            QVERIFY(std::abs(global(s, QStringLiteral("ewfd.T")) - a21 * a21) < 1e-12);
            QVERIFY(std::abs(global(s, QStringLiteral("ewfd.A"))) < 1e-3);
        }
    }

    void pmlMatches()
    {
        // The guide ended by a PML: nothing comes back to its port.
        const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm",
            "geometry": [{"type": "rectangle", "name": "guide", "size": ["30", "10"]},
                         {"type": "rectangle", "name": "absorber", "position": ["30", "0"], "size": ["15", "10"]}],
            "materials": [{"label": "air", "n": "1", "selection": {"all": true}}],
            "physics": [{"type": "waves", "tag": "ewfd", "features": [
              {"type": "pml", "selection": {"only": ["absorber"]}},
              {"type": "port", "name": "1", "selection": {"of": ["guide"], "side": "left"}}]}],
            "mesh": {"size": "fine", "custom": true, "hmax": "0.6"}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "20[GHz]"}]}]})json";
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double s11 = global(*r.solution, QStringLiteral("ewfd.S11_abs"));
        qInfo("PML: |S11| %.2e", s11);
        QVERIFY2(s11 < 0.02, qPrintable(QString::number(s11)));
    }

    void portsBeforePmls()
    {
        // The parallel-plate guide with a PML behind each port, as a full
        // wave's ports are: each port fed on its line, the PML behind taking
        // what passes - S21 = e^-jβL, S11 nought, as with the ports at the
        // ends; the medium the guide's, not the PML's (β its own) - the PMLs
        // drawn before the guide or after it, its ports' edges seen from
        // either side. A port half before a PML and half on the edge refused.
        auto guide = [](const QString& pol, double absorberTo, bool pmlsFirst = false, const QString& pmlIndex = QStringLiteral("1")) {
            const QString guideItem = QStringLiteral(R"({"type": "rectangle", "name": "guide", "size": ["30", "10"]})");
            const QString pmls = QStringLiteral(R"({"type": "rectangle", "name": "west", "position": ["-15", "0"], "size": ["15", "10"]},
                             {"type": "rectangle", "name": "east", "position": ["30", "0"], "size": ["15", "%1"]})").arg(absorberTo);
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "mm",
                "geometry": [%2],
                "materials": [{"label": "air", "n": "1", "selection": {"all": true}},
                              {"label": "behind", "n": "%3", "selection": {"only": ["west", "east"]}}],
                "physics": [{"type": "waves", "tag": "ewfd", "polarization": "%1", "features": [
                  {"type": "pml", "selection": {"only": ["west", "east"]}},
                  {"type": "port", "name": "1", "selection": {"of": ["guide"], "side": "left"}},
                  {"type": "port", "name": "2", "selection": {"of": ["guide"], "side": "right"}}]}],
                "mesh": {"size": "fine", "custom": true, "hmax": "0.6"}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "20[GHz]"}]}]})json")
                .arg(pol, pmlsFirst ? pmls + QStringLiteral(", ") + guideItem : guideItem + QStringLiteral(", ") + pmls, pmlIndex)
                .toUtf8();
        };
        const double k0 = 2 * M_PI * 20e9 / C0;
        for (const char* pol : {"ez", "hz", "ez first", "hz first"}) {
            const bool first = QByteArray(pol).endsWith("first");
            const Run r = run(modelOf(guide(QString::fromLatin1(pol).left(2), 10, first)));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            const bool ez = QByteArray(pol).startsWith("ez");
            const double beta = ez ? std::sqrt(k0 * k0 - std::pow(M_PI / 10e-3, 2)) : k0;
            QVERIFY(std::abs(global(s, QStringLiteral("ewfd.beta_2")) / beta - 1) < 1e-4);
            const cd s21(global(s, QStringLiteral("ewfd.S21")), global(s, QStringLiteral("ewfd.S21_im")));
            const cd s11(global(s, QStringLiteral("ewfd.S11")), global(s, QStringLiteral("ewfd.S11_im")));
            const cd expected = std::exp(cd(0, -beta * 30e-3));
            qInfo("ports before PMLs, %s: S21 %.5f%+.5fj (e^-jβL %.5f%+.5fj), |S11| %.2e", pol, s21.real(), s21.imag(), expected.real(),
                  expected.imag(), std::abs(s11));
            QVERIFY(std::abs(s21 - expected) < 2e-3);
            QVERIFY(std::abs(s11) < 2e-3);
            // (Its PMLs 15 mm deep, a wavelength at 20 GHz: nothing said.)
            QVERIFY(!s.log.join(QLatin1Char('\n')).contains(QLatin1String("deepen it")));
        }
        // (PMLs of another medium behind: refused - the mode reflected at the
        // port's line as at a facet; however drawn.)
        for (bool first : {false, true}) {
            const Run r = run(modelOf(guide(QStringLiteral("ez"), 10, first, QStringLiteral("1.4"))));
            QVERIFY2(r.error.contains(QLatin1String("port 1 is before a PML of another medium on ")), qPrintable(r.error));
            QVERIFY2(r.error.contains(QLatin1String("the guide must run on into the PML")), qPrintable(r.error));
        }
        const Run half = run(modelOf(guide(QStringLiteral("ez"), 5)));
        QVERIFY2(half.error.contains(QLatin1String("port 2 is partly on the model's edge and partly before a PML")), qPrintable(half.error));
    }

    void portLinesAcrossPmls()
    {
        // A slab of n 1.5, 0.6 µm thick, in 5 µm of air, 5 µm long, at
        // 1.55 µm, framed by PMLs (2 µm deep at its ends: a backed port reads
        // what the PML behind the other reflects - 1 µm, some 1 %); each port's line across the whole frame,
        // its edges in the PMLs above and below (between two, and on one's
        // outer edge) left out - the slab's mode read, not a PML's. Its end
        // PMLs plain air, the slab not run on into them: refused. A port on
        // PMLs alone refused.
        auto slab = [](bool slabThroughEnds, const QString& ports, int depth = 2) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "frame", "position": ["-%5", "-3.5"], "size": ["%6", "7"]},
                             {"type": "rectangle", "name": "box", "position": ["0", "-2.5"], "size": ["5", "5"]},
                             {"type": "rectangle", "name": "west", "position": ["-%5", "-3.5"], "size": ["%5", "7"]},
                             {"type": "rectangle", "name": "east", "position": ["5", "-3.5"], "size": ["%5", "7"]},
                             {"type": "rectangle", "name": "core", "position": ["%1", "-0.3"], "size": ["%2", "0.6"]},
                             {"type": "form union"}],
                "materials": [{"label": "air", "n": "1", "selection": {"all": true}},
                              {"label": "glass", "n": "1.5", "selection": {"only": ["core"]}}],
                "physics": [{"type": "waves", "tag": "ewfd", "polarization": "ez", "features": [
                  {"type": "pml", "selection": {"all": true, "except": {"box": [0, -2.5, 5, 2.5]}}} %3]}],
                "mesh": {"size": "fine", "custom": true, "hmax": "%4"}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "193.414[THz]"}]}]})json")
                .arg(slabThroughEnds ? QString::number(-depth) : QStringLiteral("0"), slabThroughEnds ? QString::number(5 + 2 * depth) : QStringLiteral("5"), ports,
                     QStringLiteral("0.08"), QString::number(depth), QString::number(5 + 2 * depth))
                .toUtf8();
        };
        const QString across = QStringLiteral(R"(, {"type": "port", "name": "1", "selection": {"box": [0, -3.5, 0, 3.5]}},
                  {"type": "port", "name": "2", "selection": {"box": [5, -3.5, 5, 3.5]}})");
        const Run r = run(modelOf(slab(true, across)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const double n1 = global(s, QStringLiteral("ewfd.beta_1")) * 1.55e-6 / (2 * M_PI), n2 = global(s, QStringLiteral("ewfd.beta_2")) * 1.55e-6 / (2 * M_PI);
        const double a21 = global(s, QStringLiteral("ewfd.S21_abs")), a11 = global(s, QStringLiteral("ewfd.S11_abs"));
        qInfo("across the frame: beta/k0 %.6f %.6f, |S21| %.6f, |S11| %.2e", n1, n2, a21, a11);
        QVERIFY(n1 > 1 && n1 < 1.5 && std::abs(n1 - n2) < 1e-6);
        QVERIFY(std::abs(a21 - 1) < 1e-3 && a11 < 1e-3);
        // (2 µm behind each port, over a wavelength: nothing said of it.)
        QVERIFY2(!s.log.join(QLatin1Char('\n')).contains(QLatin1String("deepen it")), qPrintable(s.log.join(QLatin1Char('\n'))));
        // 1 µm behind each, two-thirds of a wavelength: what the far PML
        // reflects read at the ports (|S21| 0.988), said of each port once.
        {
            const Run shallow = run(modelOf(slab(true, across, 1)));
            QVERIFY2(shallow.error.isEmpty(), qPrintable(shallow.error));
            const QStringList log = shallow.solution->log;
            int said = 0;
            for (const QString& l : log)
                if (l.contains(QLatin1String("deepen it"))) {
                    qInfo("%s", qPrintable(l));
                    QVERIFY2(l.contains(QStringLiteral("the PML behind port ")) && l.contains(QStringLiteral(" is 1 µm deep, under a wavelength (1.55 µm)"))
                                 && l.contains(QStringLiteral("little for a strongly guided mode (a silicon wire in oxide, under 0.1 % at a third"))
                                 && l.contains(QStringLiteral("up to some 2 % for a weakly guided one (a glass slab in air")),
                             qPrintable(l));
                    ++said;
                }
            QCOMPARE(said, 2);
            QVERIFY(std::abs(global(*shallow.solution, QStringLiteral("ewfd.S21_abs")) - 1) > 5e-3);
        }
        // The end PMLs' own materials written otherwise - "1.0" and "1.50"
        // beside "1" and "1.5", a parameter beside its value, a dispersive
        // index rewritten -: one medium by their values, solved alike. One
        // 1e-5 off, or dispersive and apart from the guide at the wavelength
        // solved (1.5016 at 1.55 µm), refused.
        auto rewritten = [&](const QString& air, const QString& glass, const QString& guideGlass, const QString& glassMu = QStringLiteral("1"),
                             const QString& frequencies = QStringLiteral("193.414[THz]")) {
            QString j = QString::fromUtf8(slab(true, across));
            j.replace(QStringLiteral(R"("frequencies": "193.414[THz]")"), QStringLiteral(R"("frequencies": "%1")").arg(frequencies));
            const QString was = QStringLiteral(R"({"label": "glass", "n": "1.5", "selection": {"only": ["core"]}}])");
            if (!j.contains(was)) return Run{};
            j.replace(was, QStringLiteral(R"({"label": "glass", "n": "%3", "selection": {"only": ["core"]}},
                              {"label": "air west", "n": "%1", "selection": {"box": [-2, -3.5, 0, 3.5]}},
                              {"label": "air east", "n": "%1", "selection": {"box": [5, -3.5, 7, 3.5]}},
                              {"label": "glass west", "n": "%2", "mur": "%4", "selection": {"box": [-2, -0.3, 0, 0.3]}},
                              {"label": "glass east", "n": "%2", "mur": "%4", "selection": {"box": [5, -0.3, 7, 0.3]}}])")
                               .arg(air, glass, guideGlass, glassMu));
            j.replace(QStringLiteral(R"("format": "qucs-s multiphysics 1",)"),
                      QStringLiteral(R"("format": "qucs-s multiphysics 1", "parameters": [{"name": "ng", "expression": "1.5"}],)"));
            return run(modelOf(j.toUtf8()));
        };
        for (const auto& [air, glass, guide] : {std::array<const char*, 3>{"1.0", "1.50", "1.5"}, std::array<const char*, 3>{"1", "ng", "1.5"},
                                                std::array<const char*, 3>{"1", "1.5", "ng"},
                                                std::array<const char*, 3>{"1", "1.45 + 0.05*1.55[um]/lambda0", "1.45 + 0.05*(1550[nm]/lambda0)"}}) {
            const Run same = rewritten(QString::fromLatin1(air), QString::fromLatin1(glass), QString::fromLatin1(guide));
            QVERIFY2(same.error.isEmpty() && same.solution, qPrintable(QStringLiteral("%1 / %2 / %3: %4").arg(air, glass, guide, same.error)));
            const double b21 = global(*same.solution, QStringLiteral("ewfd.S21_abs"));
            qInfo("air %s, glass %s beside %s: |S21| %.6f", air, glass, guide, b21);
            // (The dispersive one's index 1.5 at 1.55 µm, as the plain slab's.)
            QVERIFY2(std::abs(b21 - a21) < 1e-9, qPrintable(QStringLiteral("%1 / %2: |S21| %3 against %4").arg(air, glass).arg(b21).arg(a21)));
        }
        for (const auto& [air, glass, guide] : {std::array<const char*, 3>{"1", "1.50001", "1.5"}, std::array<const char*, 3>{"1.00001", "1.5", "1.5"},
                                                std::array<const char*, 3>{"1", "1.45 + 0.05*1600[nm]/lambda0", "1.5"}}) {
            const Run other = rewritten(QString::fromLatin1(air), QString::fromLatin1(glass), QString::fromLatin1(guide));
            QVERIFY2(other.error.contains(QLatin1String("port 1 is before a PML of another medium on ")) && other.error.contains(QStringLiteral(" at 1.55 µm: ")),
                     qPrintable(QStringLiteral("%1 / %2 / %3: %4").arg(air, glass, guide, other.error)));
        }
        // Its µ alone apart (its index the guide's): refused - the text
        // compared before never looked at µ.
        {
            const Run mu = rewritten(QStringLiteral("1"), QStringLiteral("1.5"), QStringLiteral("1.5"), QStringLiteral("1.00001"));
            QVERIFY2(mu.error.contains(QLatin1String("port 1 is before a PML of another medium on ")), qPrintable(mu.error));
        }
        // A dispersive PML core the guide's at 1.55 µm alone (exactly: c0 /
        // 1.55 µm), swept 1.55 then 1.6 µm: the first solved, refused at
        // the second.
        {
            const Run later = rewritten(QStringLiteral("1"), QStringLiteral("1.45 + 0.05*1.55[um]/lambda0"), QStringLiteral("1.5"), QStringLiteral("1"),
                                        QStringLiteral("193.414489032[THz], 187.37[THz]"));
            QVERIFY2(later.error.contains(QLatin1String("port 1 is before a PML of another medium on ")) && later.error.contains(QStringLiteral(" at 1.6 µm: ")),
                     qPrintable(later.error));
        }
        // The slab ending at the ports, the PMLs behind plain air.
        const Run facet = run(modelOf(slab(false, across)));
        QVERIFY2(facet.error.contains(QLatin1String("is before a PML of another medium")), qPrintable(facet.error));
        // A port on the PMLs alone: the west one's outer edge.
        const QString inPml = QStringLiteral(R"(, {"type": "port", "name": "1", "selection": {"box": [-2, -3.5, -2, 3.5]}})");
        const Run alone = run(modelOf(slab(true, inPml)));
        QVERIFY2(alone.error.contains(QLatin1String("port 1 is on PMLs alone")), qPrintable(alone.error));
    }

    void shallowPmlSaidByPort()
    {
        // The depth said is the PML's behind each port, on the port's side.
        auto model = [](const QString& geometry, const QString& materials, const QString& frequencies) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um", "geometry": [%1, {"type": "form union"}], "materials": [%2],
                "physics": [{"type": "waves", "tag": "ewfd", "polarization": "ez", "features": [
                  {"type": "pml", "selection": {"all": true, "except": {"box": [0, -2.5, 5, 2.5]}}},
                  {"type": "port", "name": "1", "selection": {"box": [0, -3.5, 0, 3.5]}},
                  {"type": "port", "name": "2", "selection": {"box": [5, -3.5, 5, 3.5]}}]}],
                "mesh": {"size": "fine", "custom": true, "hmax": "0.08"}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%3"}]}]})json")
                .arg(geometry, materials, frequencies)
                .toUtf8();
        };
        auto saidOf = [](const Run& r) {
            QStringList out;
            if (r.solution)
                for (const QString& l : r.solution->log)
                    if (l.contains(QLatin1String("deepen it"))) out << l;
            return out;
        };
        {
            // One graded medium everywhere, its PML one ring round the box,
            // 1 µm deep at the west end and 3 µm at the east: port 1 said,
            // by its own end, not the ring's deeper one.
            const Run ring = run(modelOf(model(QStringLiteral(R"({"type": "rectangle", "name": "frame", "position": ["-1", "-3.5"], "size": ["9", "7"]},
                                                                   {"type": "rectangle", "name": "box", "position": ["0", "-2.5"], "size": ["5", "5"]})"),
                                               QStringLiteral(R"j({"label": "graded", "n": "1 + 0.5*exp(-(y/0.3[um])^2)", "selection": {"all": true}})j"),
                                               QStringLiteral("193.414[THz]"))));
            QVERIFY2(ring.error.isEmpty(), qPrintable(ring.error));
            const QStringList said = saidOf(ring);
            qInfo("ring: %s", qPrintable(said.join(QLatin1String(" | "))));
            QCOMPARE(said.size(), 1);
            QVERIFY2(said.front().contains(QStringLiteral("the PML behind port 1 is 1 µm deep")), qPrintable(said.front()));
        }
        {
            // Behind port 1 the core's part 1 µm deep, the air's 3 µm: the
            // thinner said. Over three wavelengths, out of order: once, at
            // the first solved.
            const Run mixed = run(modelOf(model(QStringLiteral(R"({"type": "rectangle", "name": "frame", "position": ["-3", "-3.5"], "size": ["11", "7"]},
                                                                    {"type": "rectangle", "name": "box", "position": ["0", "-2.5"], "size": ["5", "5"]},
                                                                    {"type": "rectangle", "name": "west", "position": ["-3", "-3.5"], "size": ["3", "7"]},
                                                                    {"type": "rectangle", "name": "east", "position": ["5", "-3.5"], "size": ["3", "7"]},
                                                                    {"type": "rectangle", "name": "core", "position": ["-1", "-0.3"], "size": ["9", "0.6"]})"),
                                                QStringLiteral(R"({"label": "air", "n": "1", "selection": {"all": true}},
                                                                   {"label": "glass", "n": "1.5", "selection": {"only": ["core"]}})"),
                                                QStringLiteral("199.862[THz], 187.37[THz], 193.414[THz]"))));
            QVERIFY2(mixed.error.isEmpty(), qPrintable(mixed.error));
            const QStringList said = saidOf(mixed);
            qInfo("mixed: %s", qPrintable(said.join(QLatin1String(" | "))));
            QCOMPARE(said.size(), 1);
            QVERIFY2(said.front().contains(QStringLiteral("the PML behind port 1 is 1 µm deep, under a wavelength (1.5 µm)")), qPrintable(said.front()));
        }
    }

    // ---- Point sources: a line current, a dipole

    /// A box \a across µm wide of index \a n, a PML a quarter as deep round
    /// it, at λ0 1 µm; \a features its sources (JSON items, each led by a
    /// comma).
    static QByteArray sourceBox(const QString& pol, double n, const QString& features, double hmax, double across = 4)
    {
        return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "pml", "base": "center", "size": ["%5", "%5"]},
                         {"type": "rectangle", "name": "box", "base": "center", "size": ["%6", "%6"]},
                         {"type": "form union"}],
            "materials": [{"label": "medium", "n": "%2", "selection": {"all": true}}],
            "physics": [{"type": "waves", "tag": "ewfd", "polarization": "%1", "features": [
              {"type": "pml", "selection": {"only": ["pml"]}} %3]}],
            "mesh": {"size": "fine", "custom": true, "hmax": "%4"}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "299.792458[THz]"}]}]})json")
            .arg(pol)
            .arg(n)
            .arg(features)
            .arg(hmax)
            .arg(1.5 * across)
            .arg(across)
            .toUtf8();
    }

    void aGainIsSaidInAModeAnalysis()
    {
        // A mode analysis's silicon core of κ -1e-4 - a gain: taken as none,
        // its mode's index real, and said once.
        const Run r = run(modelOf(slabWindow(QString(), QString(), QStringLiteral(R"(3.476", "kappa": "-1e-4)"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const QString log = r.solution->log.join(QLatin1Char('\n'));
        QCOMPARE(int(log.count(QStringLiteral("its κ is below nought - a gain"))), 1);
        const std::optional<double> im = r.solution->global(QStringLiteral("emw.neff_im"));
        QVERIFY(im);
        qInfo("neff %.6f, its imaginary part %.1e", *r.solution->global(QStringLiteral("emw.neff")), *im);
        QVERIFY(std::abs(*im) < 1e-12);
    }

    void aGainIsSaidWithoutModePorts()
    {
        // A line current in a box of n 1.5 and its PML, no mode ports, at one
        // frequency: a κ of -1e-4 - a gain - as a constant and as an
        // expression of x, taken as none (the power the source gives the
        // lossless box's) and said once a domain, the box's and the PML's.
        const QString line = QStringLiteral(R"(, {"type": "linecurrent", "position": ["0.137", "0.071"], "I": "1[A]"})");
        const QByteArray lossless = sourceBox(QStringLiteral("ez"), 1.5, line, 0.1, 2);
        QVERIFY(lossless.contains("\"n\": \"1.5\""));
        const Run none = run(modelOf(lossless));
        QVERIFY2(none.error.isEmpty(), qPrintable(none.error));
        const double P0 = global(*none.solution, QStringLiteral("ewfd.Psource"));
        QVERIFY(!none.solution->log.join(QLatin1Char('\n')).contains(QStringLiteral("below nought")));
        for (const char* kappa : {"-1e-4", "-1e-4*(1 + 0.001*x/1[um])"}) {
            QByteArray json = lossless;
            json.replace("\"n\": \"1.5\"", QByteArray("\"n\": \"1.5\", \"kappa\": \"") + kappa + "\"");
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const QString log = r.solution->log.join(QLatin1Char('\n'));
            QVERIFY2(int(log.count(QStringLiteral("below nought"))) == 2, qPrintable(QStringLiteral("κ %1: %2").arg(QLatin1String(kappa), log)));
            for (int d = 1; d <= 2; ++d) QVERIFY2(log.contains(QStringLiteral("domain %1: its κ is below nought").arg(d)), qPrintable(log));
            const double P = global(*r.solution, QStringLiteral("ewfd.Psource"));
            qInfo("κ %s: Psource %.9g W/m, the lossless box's %.9g", kappa, P, P0);
            QVERIFY(std::abs(P / P0 - 1) < 1e-12);
        }
    }

    void pointSources()
    {
        // In 2D a source's power is the same in every homogeneous medium: a
        // line current's ω µ0 |I|²/8, a dipole's µ0 ω³ |p|²/8 out of the
        // plane (a line current jω pz), /16 in it - the PML taking what it
        // gives. At a point inside a triangle, on a node, in glass. The mesh
        // four times finer about a source: the dipole in the plane's power
        // is read from its near field (1/r) - without it, in glass on a
        // node at hmax 0.05 µm, 4.2 % high; 0.39 % with it. (A sanitized
        // build: a box half as wide, a mesh twice as coarse, the last case
        // and the two at 0° left out - CI's sanitized Eigen took some 100 s
        // a solve at hmax 0.08 µm in the larger box.)
        const bool slow = slowBuild();
        const double hmax = slow ? 0.1 : 0.05, across = slow ? 2 : 4, omega = 2 * M_PI * 299.792458e12, mu0 = 1.25663706127e-6;
        struct Case {
            const char* what;
            QString pol;
            double n;
            QString feature;
            double P0;
        };
        const double p = 1e-20, I = 1;
        const std::vector<Case> cases = {
            {"line current", QStringLiteral("ez"), 1,
             QStringLiteral(R"(, {"type": "linecurrent", "position": ["0.137", "0.071"], "I": "1[A]"})"), omega * mu0 * I * I / 8},
            {"dipole out of the plane", QStringLiteral("ez"), 1,
             QStringLiteral(R"(, {"type": "dipole", "position": ["0.137", "0.071"], "px": "0[C]", "pz": "1e-20[C]"})"),
             mu0 * omega * omega * omega * p * p / 8},
            {"dipole in the plane", QStringLiteral("hz"), 1,
             QStringLiteral(R"(, {"type": "dipole", "position": ["0.137", "0.071"], "px": "1e-20[C]"})"), mu0 * omega * omega * omega * p * p / 16},
            {"dipole in the plane in glass, on the centre, along xy", QStringLiteral("hz"), 2,
             QStringLiteral(R"(, {"type": "dipole", "position": ["0", "0"], "px": "0.6e-20[C]", "py": "0.8e-20[C]", "phase": "45"})"),
             mu0 * omega * omega * omega * p * p / 16},
            {"line current in glass, on the centre", QStringLiteral("ez"), 1.5,
             QStringLiteral(R"(, {"type": "linecurrent", "position": ["0", "0"], "I": "1[A]", "phase": "30"})"), omega * mu0 * I * I / 8},
        };
        std::vector<double> purcell;
        for (const Case& c : cases) {
            if (slow && &c == &cases.back()) break;
            const Run r = run(modelOf(sourceBox(c.pol, c.n, c.feature, hmax, across)));
            QVERIFY2(r.error.isEmpty(), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.what), r.error)));
            Solution& s = *r.solution;
            const double P = global(s, QStringLiteral("ewfd.Psource")), P0 = global(s, QStringLiteral("ewfd.Psource0"));
            const double F = global(s, QStringLiteral("ewfd.Purcell"));
            qInfo("%s: Psource %.6g W/m, homogeneous %.6g (%.6g), Purcell %.5f", c.what, P, P0, c.P0, F);
            QVERIFY2(std::abs(P0 / c.P0 - 1) < 1e-9, c.what);
            QVERIFY2(std::abs(F - P / P0) < 1e-12, c.what);
            // (sanitized, in glass of n 2 at hmax 0.1 µm - λ/5 there - 1.6 %)
            QVERIFY2(std::abs(F - 1) < (slow ? 0.025 : 0.005), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.what)).arg(F)));
            QVERIFY2(!s.log.join(QLatin1Char('\n')).contains(QStringLiteral("Warning")), qPrintable(s.log.join(QLatin1Char('\n'))));
            purcell.push_back(F);
            // Its triangle's edges a quarter of hmax, give or take the growth:
            // a triangle is cut while its circumradius passes 0.62 of the size
            // at its centroid, and the smoothing after moves it (0.63 to 0.67
            // seen about these sources); the source may be by a corner, the
            // centroid up to 2/3 of the longest edge L away, the size grown
            // there by 0.25 of it ("fine"). So L up to 2 · 0.67 (hmax/4 +
            // 0.25 · 2L/3), 0.43 hmax - without the source's refinement, more
            // than hmax. (0.4 was the margin of one machine's arithmetic: CI's
            // Linux, the glass case, 0.4006.)
            const Mesh& mesh = s.mesh();
            const QStringList at = QString::fromUtf8(c.feature.toUtf8()).section(QStringLiteral("\"position\": ["), 1).section(QLatin1Char(']'), 0, 0).remove(QLatin1Char('"')).split(QLatin1Char(','));
            const Locator locator(mesh);
            int t = -1;
            double xi = 0, eta = 0;
            QVERIFY(locator.locate(QPointF(at.value(0).toDouble(), at.value(1).toDouble()), &t, &xi, &eta));
            double longest = 0;
            for (int k = 0; k < 3; ++k)
                longest = std::max(longest, QLineF(mesh.nodes[std::size_t(mesh.triangles[std::size_t(t)][std::size_t(k)])],
                                                   mesh.nodes[std::size_t(mesh.triangles[std::size_t(t)][std::size_t((k + 1) % 3)])])
                                                .length());
            QVERIFY2(longest < 0.45 * hmax, qPrintable(QStringLiteral("%1: %2 µm").arg(QLatin1String(c.what)).arg(longest)));
        }
        // A dipole pz is a line current jω pz: the same field, the same ratio.
        QVERIFY(std::abs(purcell[1] - purcell[0]) < 1e-9);
        // Two at one place, each's power with the field of both: a line
        // current of 1 A and a dipole of 1/ω C at 90° (a current jω pz =
        // -1 A) cancel; at 270° they double the current, four times the
        // power of one (two sources' worth: Purcell 2); at 0°, 1 + j, twice.
        for (const auto& [phase, expected] : std::vector<std::pair<int, double>>{{90, 0}, {270, 2}, {0, 1}}) {
            if (slow && phase == 0) break;
            const QString both = QStringLiteral(R"(, {"type": "linecurrent", "position": ["0.137", "0.071"], "I": "1[A]"},
                {"type": "dipole", "position": ["0.137", "0.071"], "px": "0[C]", "pz": "%1[C]", "phase": "%2"})")
                                     .arg(1 / omega, 0, 'g', 17)
                                     .arg(phase);
            const Run r = run(modelOf(sourceBox(QStringLiteral("ez"), 1, both, hmax, across)));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const double F = global(*r.solution, QStringLiteral("ewfd.Purcell"));
            qInfo("a line current and a dipole at %d°: Purcell %.6g", phase, F);
            QVERIFY2(std::abs(F - expected * purcell[0]) < 1e-6, qPrintable(QStringLiteral("%1°: %2").arg(phase).arg(F)));
        }
    }

    void pointSourcesInAGuide()
    {
        // A line current midway across a parallel-plate guide 10 mm wide at
        // 20 GHz (Ez: TE1 alone propagates): its power ω µ0 |I|² / 2wβ, half
        // out of each matched port; a dipole across it (Hz: TEM, and TM1 not
        // excited midway) ω k0 |p|² / 4 ε0 w.
        const double w = 10e-3, omega = 2 * M_PI * 20e9, k0 = omega / C0, mu0 = 1.25663706127e-6, eps0 = 8.8541878188e-12;
        const double beta = std::sqrt(k0 * k0 - std::pow(M_PI / w, 2));
        // (A sanitized build: a mesh twice as coarse - the dipole's power
        // 1.5e-4 high there.)
        const bool slow = slowBuild();
        const QString hmax = slow ? QStringLiteral("0.5") : QStringLiteral("0.25");
        auto guide = [&hmax](const QString& pol, const QString& source, const QString& fed) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "mm",
                "geometry": [{"type": "rectangle", "name": "guide", "size": ["40", "10"]}],
                "materials": [{"label": "air", "n": "1", "selection": {"all": true}}],
                "physics": [{"type": "waves", "tag": "ewfd", "polarization": "%1", "features": [
                  {"type": "port", "name": "1", "excite": %3, "selection": {"of": ["guide"], "side": "left"}},
                  {"type": "port", "name": "2", "excite": false, "selection": {"of": ["guide"], "side": "right"}}, %2]}],
                "mesh": {"size": "fine", "custom": true, "hmax": "%4"}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "20[GHz]"}]}]})json")
                .arg(pol, source, fed, hmax)
                .toUtf8();
        };
        struct Case {
            const char* what;
            QString pol, source;
            double P;
        };
        const std::vector<Case> cases = {
            {"line current", QStringLiteral("ez"), QStringLiteral(R"({"type": "linecurrent", "position": ["20", "5"], "I": "1[A]"})"),
             omega * mu0 / (2 * w * beta)},
            {"dipole across", QStringLiteral("hz"), QStringLiteral(R"({"type": "dipole", "position": ["20", "5"], "px": "0[C]", "py": "1e-12[C]"})"),
             omega * k0 * 1e-24 / (4 * eps0 * w)},
        };
        for (const Case& c : cases) {
            const Run r = run(modelOf(guide(c.pol, c.source, QStringLiteral("false"))));
            QVERIFY2(r.error.isEmpty(), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.what), r.error)));
            Solution& s = *r.solution;
            const double P = global(s, QStringLiteral("ewfd.Psource"));
            const double P1 = global(s, QStringLiteral("ewfd.Pport_1")), P2 = global(s, QStringLiteral("ewfd.Pport_2"));
            qInfo("%s in a guide: Psource %.7g W/m (%.7g), out by port 1 %.7g, 2 %.7g", c.what, P, c.P, P1, P2);
            QVERIFY2(std::abs(P / c.P - 1) < (slow ? 1e-3 : 2e-4), c.what);
            // (what it gives the ports take: no loss)
            QVERIFY2(std::abs((P1 + P2) / P - 1) < 1e-5, c.what);
            QVERIFY2(std::abs(P1 / P2 - 1) < 1e-5, c.what);
            // (no S-parameters: no port is fed)
            QVERIFY(std::isnan(global(s, QStringLiteral("ewfd.S11"))));
        }
        // The mesh about a source a quarter of its domain's size (a Size
        // feature's), not of the whole's.
        {
            const QString sized = QString::fromUtf8(guide(QStringLiteral("ez"), cases[0].source, QStringLiteral("false")))
                                      .replace(QStringLiteral(R"("hmax": "%1"}}])").arg(hmax),
                                               QStringLiteral(R"("hmax": "1", "features": [{"type": "size", "level": "domain", "hmax": "0.4", "selection": {"all": true}}]}}])"));
            QVERIFY(sized.contains(QLatin1String("\"size\", \"level\"")));
            // (meshed, not solved)
            const Model model = modelOf(sized.toUtf8());
            const std::shared_ptr<ParameterScope> parameters = evaluateParameters(model);
            const GeometryBuild g = buildGeometry(model, *parameters);
            QVERIFY(g.ok());
            const MeshBuild built = buildMesh(model, *parameters, g.topology);
            QVERIFY2(built.mesh, qPrintable(built.error));
            const Mesh& mesh = *built.mesh;
            const Locator locator(mesh);
            int t = -1;
            double xi = 0, eta = 0;
            QVERIFY(locator.locate(QPointF(20, 5), &t, &xi, &eta));
            double longest = 0;
            for (int k = 0; k < 3; ++k)
                longest = std::max(longest, QLineF(mesh.nodes[std::size_t(mesh.triangles[std::size_t(t)][std::size_t(k)])],
                                                   mesh.nodes[std::size_t(mesh.triangles[std::size_t(t)][std::size_t((k + 1) % 3)])])
                                                .length());
            QVERIFY2(longest < 0.4 * 0.4, qPrintable(QString::number(longest)));
        }
        // A fed port with a source: refused.
        const Run fed = run(modelOf(guide(QStringLiteral("ez"), cases[0].source, QStringLiteral("true"))));
        QVERIFY2(fed.error.contains(QStringLiteral("a point source and a fed port (1)")), qPrintable(fed.error));
    }

    void pointSourceRefusals()
    {
        const double hmax = 0.3;
        struct Case {
            QString pol, feature, error;
        };
        const std::vector<Case> cases = {
            {QStringLiteral("ez"), QStringLiteral(R"(, {"type": "linecurrent", "position": ["7", "0"]})"), QStringLiteral("is in none of")},
            {QStringLiteral("hz"), QStringLiteral(R"(, {"type": "linecurrent", "position": ["0", "0"]})"), QStringLiteral("a current along z drives Ez")},
            {QStringLiteral("hz"), QStringLiteral(R"(, {"type": "dipole", "position": ["0", "0"], "px": "0[C]", "pz": "1e-20[C]"})"),
             QStringLiteral("its moment in the plane is nought")},
            {QStringLiteral("ez"), QStringLiteral(R"(, {"type": "dipole", "position": ["0", "0"]})"), QStringLiteral("its moment out of the plane is nought")},
            {QStringLiteral("ez"), QStringLiteral(R"(, {"type": "linecurrent", "position": ["0", "x"]})"), QStringLiteral("its position")},
            {QStringLiteral("ez"),
             QStringLiteral(R"(, {"type": "linecurrent", "position": ["0", "0"]}, {"type": "scattering", "incident": "plane", "selection": {"all": true}})"),
             QStringLiteral("a point source and a plane wave coming in")},
        };
        for (const Case& c : cases) {
            const Run r = run(modelOf(sourceBox(c.pol, 1, c.feature, hmax)));
            QVERIFY2(r.error.contains(c.error), qPrintable(QStringLiteral("%1: %2").arg(c.feature, r.error)));
        }
        // Said: the other polarization's part left out, a source in the PML.
        const Run other = run(modelOf(sourceBox(QStringLiteral("ez"), 1, QStringLiteral(R"(, {"type": "dipole", "position": ["0", "0"], "pz": "1e-20[C]"})"), hmax)));
        QVERIFY2(other.error.isEmpty(), qPrintable(other.error));
        QVERIFY2(other.solution->log.join(QLatin1Char('\n')).contains(QStringLiteral("its moment px, py drives the other polarization")),
                 qPrintable(other.solution->log.join(QLatin1Char('\n'))));
        const Run unit = run(modelOf(sourceBox(QStringLiteral("ez"), 1, QStringLiteral(R"(, {"type": "dipole", "position": ["0", "0"], "px": "0[C]", "pz": "1e-20[V]"})"), hmax)));
        QVERIFY2(unit.error.isEmpty(), qPrintable(unit.error));
        QVERIFY2(unit.solution->log.join(QLatin1Char('\n')).contains(QStringLiteral("its pz: its unit is")), qPrintable(unit.solution->log.join(QLatin1Char('\n'))));
        const Run inPml = run(modelOf(sourceBox(QStringLiteral("ez"), 1, QStringLiteral(R"(, {"type": "linecurrent", "position": ["2.5", "0"]})"), hmax)));
        QVERIFY2(inPml.error.isEmpty(), qPrintable(inPml.error));
        QVERIFY2(inPml.solution->log.join(QLatin1Char('\n')).contains(QStringLiteral("a point source in an absorbing medium")),
                 qPrintable(inPml.solution->log.join(QLatin1Char('\n'))));
    }

    // ---- The array scan: one source in a periodic structure from its cell

    /// A periodic stack at λ0 1 µm, cells 0.4 µm wide: glass (n 1.5), an
    /// absorbing film (2 - j \a kappa, 0.1 µm), a spacer (1.7, 0.1 µm) with
    /// a dipole px at (0.13, 0.66), a tooth of glass 0.2 µm wide on it in
    /// each cell, air; PMLs above and below (or periodic ports not fed,
    /// \a ports). \a cells side by side, their sides \a periodic's (a
    /// Periodic Condition's properties) - or none, PMLs 0.8 µm deep beside
    /// them (a window). All of it meshed as layers: a supercell's mesh its
    /// cell's again and again.
    static QByteArray scanStack(int cells, const QString& periodic, double kappa = 0.3, bool ports = false)
    {
        const double L = 0.4, W = cells * L, side = periodic.isEmpty() ? 0.8 : 0;
        struct Band {
            QString name;
            double y, h;
            QString material;
            int rows;
        };
        const QString air = QStringLiteral(R"("n": "1")"), glass = QStringLiteral(R"("n": "1.5")");
        const std::vector<Band> bands = {
            {QStringLiteral("below"), -0.4, 0.4, glass, 8},
            {QStringLiteral("glass"), 0, 0.5, glass, 10},
            {QStringLiteral("film"), 0.5, 0.1, QStringLiteral(R"("n": "2", "kappa": "%1")").arg(kappa), 4},
            {QStringLiteral("spacer"), 0.6, 0.1, QStringLiteral(R"("n": "1.7")"), 4},
            {QStringLiteral("teeth"), 0.7, 0.1, air, 4},
            {QStringLiteral("air"), 0.8, 0.5, air, 10},
            {QStringLiteral("above"), 1.3, 0.4, air, 8},
        };
        QStringList geometry, materials, layered, pml, all;
        auto rect = [&geometry, &all](const QString& name, double x, double y, double w, double h) {
            geometry << QStringLiteral(R"({"type": "rectangle", "name": "%1", "position": ["%2", "%3"], "size": ["%4", "%5"]})")
                            .arg(name)
                            .arg(x, 0, 'g', 17)
                            .arg(y, 0, 'g', 17)
                            .arg(w, 0, 'g', 17)
                            .arg(h, 0, 'g', 17);
            all << QStringLiteral("\"%1\"").arg(name);
        };
        auto layers = [&layered](const QStringList& names, int rows, double lateral) {
            layered << QStringLiteral(R"({"type": "layered", "axis": "y", "count": "%1", "hlateral": "%2", "selection": {"only": [%3]}})")
                           .arg(rows)
                           .arg(lateral)
                           .arg(names.join(QLatin1String(", ")));
        };
        for (const Band& b : bands) {
            const bool outer = !ports && (b.name == QLatin1String("below") || b.name == QLatin1String("above"));
            if (ports && (b.name == QLatin1String("below") || b.name == QLatin1String("above"))) continue;
            QStringList names;
            if (b.name == QLatin1String("teeth")) {
                QStringList teeth;
                for (int c = 0; c < cells; ++c) {
                    const QString n = QStringLiteral("t%1"), a = QStringLiteral("a%1_%2");
                    rect(a.arg(c).arg(0), c * L, b.y, 0.1, b.h);
                    rect(n.arg(c), c * L + 0.1, b.y, 0.2, b.h);
                    rect(a.arg(c).arg(1), c * L + 0.3, b.y, 0.1, b.h);
                    names << QStringLiteral("\"%1\"").arg(a.arg(c).arg(0)) << QStringLiteral("\"%1\"").arg(a.arg(c).arg(1));
                    teeth << QStringLiteral("\"%1\"").arg(n.arg(c));
                }
                materials << QStringLiteral(R"({"label": "tooth", %1, "selection": {"only": [%2]}})").arg(glass, teeth.join(QLatin1String(", ")));
                layers(teeth, b.rows, 0.05);
            } else {
                rect(b.name, 0, b.y, W, b.h);
                names << QStringLiteral("\"%1\"").arg(b.name);
                if (outer) pml << names.last();
            }
            if (side > 0) {
                rect(b.name + QStringLiteral("_l"), -side, b.y, side, b.h);
                rect(b.name + QStringLiteral("_r"), W, b.y, side, b.h);
                const QStringList sides = {QStringLiteral("\"%1_l\"").arg(b.name), QStringLiteral("\"%1_r\"").arg(b.name)};
                pml << sides;
                layers(sides, b.rows, 0.1);
                names << sides;
            }
            materials << QStringLiteral(R"({"label": "%1", %2, "selection": {"only": [%3]}})").arg(b.name, b.material, names.join(QLatin1String(", ")));
            layers(QStringList(names.mid(0, names.size() - (side > 0 ? 2 : 0))), b.rows, 0.05);
        }
        // (a window's in its middle cell)
        const double x0 = (periodic.isEmpty() ? cells / 2 * L : 0) + 0.13;
        QString features = QStringLiteral(R"({"type": "dipole", "position": ["%1", "0.66"], "px": "1e-20[C]"})").arg(x0, 0, 'g', 17);
        if (!pml.isEmpty()) features += QStringLiteral(R"(, {"type": "pml", "selection": {"only": [%1]}})").arg(pml.join(QLatin1String(", ")));
        if (!periodic.isEmpty())
            features += QStringLiteral(R"(, {"type": "periodic", %1, "selection": {"of": [%2], "side": ["left", "right"]}})").arg(periodic, all.join(QLatin1String(", ")));
        if (ports)
            features += QStringLiteral(R"(, {"type": "periodicport", "name": "up", "excite": false, "selection": {"of": ["air"], "side": "top"}},
                {"type": "periodicport", "name": "down", "excite": false, "selection": {"of": ["glass"], "side": "bottom"}})");
        return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um", "geometry": [%1], "materials": [%2],
            "physics": [{"type": "waves", "tag": "ewfd", "polarization": "hz", "features": [%3]}],
            "mesh": {"size": "fine", "features": [%4]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "299.792458[THz]"}]}]})json")
            .arg(geometry.join(QLatin1String(", ")), materials.join(QLatin1String(", ")), features, layered.join(QLatin1String(", ")))
            .toUtf8();
    }

    // A scan's kF points, a solve each, from 2 to 1000: 2147483646 was a
    // list past memory - refused, said.
    void aScansPointsAreBounded()
    {
        for (const char* n : {"2147483646", "1002", "0"}) {
            const Run r = run(modelOf(scanStack(1, QStringLiteral(R"("floquet": "scan", "points": %1)").arg(QLatin1String(n)))));
            QVERIFY2(r.error.contains(QLatin1String("an even number from 2 to 1000")), qPrintable(r.error));
        }
    }

    void anArrayScanIsASupercell()
    {
        // N kF points on one cell, the mean of their fields, are a supercell
        // of N cells with one source - on these meshes, cell for cell the
        // same, to rounding: its power, its field here and there.
        const Run scan = run(modelOf(scanStack(1, QStringLiteral(R"("floquet": "scan", "points": 4, "sampling": "even")"))));
        QVERIFY2(scan.error.isEmpty(), qPrintable(scan.error));
        const Run super = run(modelOf(scanStack(4, QStringLiteral(R"("floquet": "continuity")"))));
        QVERIFY2(super.error.isEmpty(), qPrintable(super.error));
        Solution& a = *scan.solution;
        Solution& b = *super.solution;
        const double Pa = global(a, QStringLiteral("ewfd.Psource")), Pb = global(b, QStringLiteral("ewfd.Psource"));
        qInfo("4 kF on a cell: Psource %.10g W/m; a supercell of 4: %.10g; Purcell %.6f", Pa, Pb, global(a, QStringLiteral("ewfd.Purcell")));
        QVERIFY2(std::abs(Pa / Pb - 1) < 1e-9, qPrintable(QStringLiteral("%1 against %2").arg(Pa, 0, 'g', 12).arg(Pb, 0, 'g', 12)));
        QCOMPARE(a.mesh().triangles.size() * 4, b.mesh().triangles.size());
        for (const QPointF& at : {QPointF(0.13, 1.0), QPointF(0.31, 0.2), QPointF(0.05, 0.75)}) {
            PointEvaluator ea(a), eb(b);
            const Locator la(a.mesh()), lb(b.mesh());
            int ta = -1, tb = -1;
            double xa = 0, ya = 0, xb = 0, yb = 0;
            QVERIFY(la.locate(at, &ta, &xa, &ya) && lb.locate(at, &tb, &xb, &yb));
            ea.moveTo(ta, xa, ya);
            eb.moveTo(tb, xb, yb);
            const cd ha(ea.eval(Expression::compile(QStringLiteral("ewfd.Hz"), a.pointScope())), ea.eval(Expression::compile(QStringLiteral("ewfd.Hz_im"), a.pointScope())));
            const cd hb(eb.eval(Expression::compile(QStringLiteral("ewfd.Hz"), b.pointScope())), eb.eval(Expression::compile(QStringLiteral("ewfd.Hz_im"), b.pointScope())));
            QVERIFY2(std::abs(ha - hb) < 1e-8 * std::abs(hb), qPrintable(QStringLiteral("(%1, %2): %3 against %4").arg(at.x()).arg(at.y()).arg(std::abs(ha)).arg(std::abs(hb))));
        }
        // Said: its kF, and what half of them give.
        QVERIFY2(a.log.join(QLatin1Char('\n')).contains(QStringLiteral("the array scan's 4 kF - Psource")), qPrintable(a.log.join(QLatin1Char('\n'))));
        // Lossless, between periodic ports not fed: what it gives they take,
        // at each kF and so in all.
        const Run lossless = run(modelOf(scanStack(1, QStringLiteral(R"("floquet": "scan", "points": 8)"), 0, true)));
        QVERIFY2(lossless.error.isEmpty(), qPrintable(lossless.error));
        Solution& c = *lossless.solution;
        const double P = global(c, QStringLiteral("ewfd.Psource")), up = global(c, QStringLiteral("ewfd.Pport_up")),
                     down = global(c, QStringLiteral("ewfd.Pport_down"));
        qInfo("lossless, 8 kF: Psource %.8g W/m, up %.8g, down %.8g (%.2e apart)", P, up, down, (up + down) / P - 1);
        QVERIFY2(std::abs((up + down) / P - 1) < 1e-8, qPrintable(QStringLiteral("%1 + %2 against %3").arg(up).arg(down).arg(P)));
        QVERIFY(up > 0.05 * P && down > 0.05 * P);
    }

    void anArrayScanAgainstAWindow()
    {
        // The dipole of the stack in a window of cells, PMLs beside it (as
        // the OLED model was), against its array scan: the same Purcell
        // factor. The scan's kF clustered about the anomalies converges -
        // 128 kF and 256 agree to 1e-9 between periodic ports; evenly, as
        // a supercell, it does not (1.198, 1.112, 1.090, 1.124 at 8 to 64
        // kF, 1.131 at 256: Rayleigh's anomaly at kF ±k0, the glass's -1
        // order and the air's 0 there both grazing).
        // (Sanitized, the window's Purcell factor as a Release build solves
        // it - 22,000 unknowns, some 40 s with Eigen's LU sanitized; the
        // scan's own the same in any build. 12 cells 1.1320155, 48 1.1319936.)
        const bool slow = slowBuild();
        const int cells = 24;
        double window = 1.1324522;
        if (!slow) {
            const Run w = run(modelOf(scanStack(cells, QString())));
            QVERIFY2(w.error.isEmpty(), qPrintable(w.error));
            window = global(*w.solution, QStringLiteral("ewfd.Purcell"));
            QVERIFY2(std::abs(window - 1.1324522) < 1e-6, qPrintable(QString::number(window, 'g', 10)));
        }
        auto scan = [](int n, const char* sampling, bool ports, double* half) -> double {
            const Run r = run(modelOf(scanStack(1, QStringLiteral(R"("floquet": "scan", "points": %1, "sampling": "%2")").arg(n).arg(QLatin1String(sampling)), 0.3, ports)));
            if (!r.error.isEmpty()) qWarning("%s", qPrintable(r.error));
            if (!r.solution) return NAN;
            // (the log: Psource, with half of them, how far apart)
            static const QRegularExpression apart(QStringLiteral("with half of them [^:]*: ([0-9.e+-]+) % apart"));
            const QRegularExpressionMatch m = apart.match(r.solution->log.join(QLatin1Char('\n')));
            *half = m.hasMatch() ? m.captured(1).toDouble() / 100 : NAN;
            return global(*r.solution, QStringLiteral("ewfd.Purcell"));
        };
        double h16 = 0, h128 = 0, h256 = 0, hEven = 0, hPml = 0;
        // (sanitized, 128 kF the reference: CI's few cores solve some 600 cells here otherwise)
        const double p16 = scan(16, "anomalies", true, &h16), p128 = scan(128, "anomalies", true, &h128);
        const double p256 = slow ? p128 : scan(256, "anomalies", true, &h256);
        const double pml = scan(128, "anomalies", false, &hPml), even = scan(64, "even", false, &hEven);
        qInfo("a window of %d cells: Purcell %.7f; its scan between periodic ports %.7f (128 kF, %.1e from half), %.7f (256, %.1e); "
              "with the PMLs %.7f (128, %.1e); evenly %.7f (64, %.1e)",
              cells, window, p128, h128, p256, h256, pml, hPml, even, hEven);
        QVERIFY2(std::abs(p128 / p256 - 1) < 1e-6, qPrintable(QString::number(p128 / p256 - 1)));
        QVERIFY(h128 < 1e-3 && (slow || h256 < 1e-6));
        // (its half's estimate, where it is not yet there, at least the error)
        QVERIFY2(h16 > 1e-3 && std::abs(p16 / p256 - 1) < h16, qPrintable(QStringLiteral("%1 off, %2 said").arg(std::abs(p16 / p256 - 1)).arg(h16)));
        QVERIFY2(std::abs(pml / window - 1) < 1e-3, qPrintable(QStringLiteral("%1 against %2").arg(pml).arg(window)));
        QVERIFY2(std::abs(p128 / window - 1) < 1e-3, qPrintable(QStringLiteral("%1 against %2").arg(p128).arg(window)));
        // (evenly: its half says it is off)
        QVERIFY(std::abs(even / window - 1) > 3e-3 && hEven > 3e-3);
        // Said: where the anomalies are, and why not the number asked - the
        // rule's points in each interval between them less its ends, the
        // anomalies (the update check of 48d5fa8, 3: 64 asked, 60 said).
        const Run r = run(modelOf(scanStack(1, QStringLiteral(R"("floquet": "scan", "points": 16)"))));
        const QString log = r.solution ? r.solution->log.join(QLatin1Char('\n')) : r.error;
        QVERIFY2(log.contains(QStringLiteral("clustered about Rayleigh's anomalies at kF ±")), qPrintable(log));
        const QRegularExpressionMatch m =
            QRegularExpression(QStringLiteral("the array scan's (\\d+) kF .* - of the (\\d+) asked, tanh-sinh's rule between them \\(([0-9 +]+) points")).match(log);
        QVERIFY2(m.hasMatch() && m.captured(2) == QLatin1String("16"), qPrintable(log));
        int points = 0, intervals = 0;
        for (const QString& each : m.captured(3).split(QLatin1Char('+'))) {
            points += each.trimmed().toInt();
            ++intervals;
        }
        QVERIFY2(m.captured(1).toInt() == points - 2 * intervals && points >= 16, qPrintable(m.captured(0)));
    }

    // A plot of a field the polarization leaves nought - its default plot
    // group's Ez kept when Hz was chosen -: said, with the fields it solves
    // (the update check of 48d5fa8, 5: fem_solve "shown" Ez, nought).
    void aPlotOfAFieldNotSolvedIsSaid()
    {
        auto window = [](const QString& plotted, const QString& polarization) {
            QByteArray json = scanStack(1, QString());
            json.replace(R"("polarization": "hz")", QStringLiteral(R"("polarization": "%1")").arg(polarization).toUtf8());
            json.replace(R"("studies": [)", QStringLiteral(R"("results": {"plots": [{"type": "plotgroup", "label": "Field", "plots": [
                {"type": "surface", "expression": "%1"}]}]}, "studies": [)").arg(plotted).toUtf8());
            return run(modelOf(json)).study.warnings.join(QLatin1Char('\n'));
        };
        QString said = window(QStringLiteral("ewfd.Ez"), QStringLiteral("hz"));
        QVERIFY2(said.contains(QLatin1String("Field: it shows ewfd.Ez, nought under the Hz polarization")) && said.contains(QLatin1String("it solves ewfd.Hz")),
                 qPrintable(said));
        said = window(QStringLiteral("abs(ewfd.Hy_im)"), QStringLiteral("hz"));
        QVERIFY2(said.contains(QLatin1String("it shows ewfd.Hy_im, nought")), qPrintable(said));
        for (const char* shown : {"ewfd.Hz", "ewfd.normE", "ewfd.Ex", "ewfd.Ezz"}) {
            said = window(QLatin1String(shown), QStringLiteral("hz"));
            QVERIFY2(!said.contains(QLatin1String("nought under")), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(shown), said)));
        }
        said = window(QStringLiteral("ewfd.Hz"), QStringLiteral("ez"));
        QVERIFY2(said.contains(QLatin1String("it shows ewfd.Hz, nought under the Ez polarization")), qPrintable(said));
    }

    void arrayScanRefusals()
    {
        struct Case {
            QString periodic;
            QString error;
        };
        const std::vector<Case> cases = {
            {QStringLiteral(R"("floquet": "scan", "points": 7)"), QStringLiteral("7 kF points - an even number")},
            {QStringLiteral(R"("floquet": "scan", "points": 0)"), QStringLiteral("0 kF points")},
        };
        for (const Case& c : cases) {
            const Run r = run(modelOf(scanStack(1, c.periodic)));
            QVERIFY2(r.error.contains(c.error), qPrintable(QStringLiteral("%1: %2").arg(c.periodic, r.error)));
        }
        // Without a point source.
        QString none = QString::fromUtf8(scanStack(1, QStringLiteral(R"("floquet": "scan")")));
        none.replace(QStringLiteral(R"({"type": "dipole", "position": ["0.13", "0.66"], "px": "1e-20[C]"}, )"), QString());
        QVERIFY(!none.contains(QLatin1String("dipole")));
        const Run lone = run(modelOf(none.toUtf8()));
        QVERIFY2(lone.error.contains(QStringLiteral("an array scan without a point source")), qPrintable(lone.error));
        // A Floquet solve of its own (kF given) with the source between
        // periodic ports not fed: a periodic array's, what it gives they take.
        const Run given = run(modelOf(scanStack(1, QStringLiteral(R"("floquet": "given", "kx": "2[1/um]")"), 0, true)));
        QVERIFY2(given.error.isEmpty(), qPrintable(given.error));
        const double P = global(*given.solution, QStringLiteral("ewfd.Psource"));
        const double out = global(*given.solution, QStringLiteral("ewfd.Pport_up")) + global(*given.solution, QStringLiteral("ewfd.Pport_down"));
        QVERIFY2(std::abs(out / P - 1) < 1e-8, qPrintable(QStringLiteral("%1 against %2").arg(out).arg(P)));
    }

    // ---- Periodic cells: Floquet's condition, periodic ports, R and T

    void periodicFresnel()
    {
        // Air over glass in a cell 0.4 µm wide at λ 1 µm (the zeroth order
        // alone propagates): Fresnel's R and T, TE (Ez) and TM (Hz), and the
        // zeroth orders' fields at the ports' lines - the interface 1 µm
        // from each: r e^-2jβ1 d, t e^-j(β1 + β2) d (t = 1 + r: TE's E, TM's H).
        const double n1 = 1, n2 = 1.5, lambda = 1, d = 1e-6, k0 = 2 * M_PI / (lambda * 1e-6);
        // (A sanitized build: a mesh twice as coarse, its errors some ten
        // times larger - t_0's 6.4e-5.)
        const bool slow = slowBuild();
        const double hmax = slow ? 0.04 : 0.02, tolR = slow ? 5e-6 : 1e-6, tolr = slow ? 2e-5 : 1e-6, tolt = slow ? 1e-4 : 1e-5;
        for (const QString& pol : {QStringLiteral("ez"), QStringLiteral("hz")})
            for (double deg : {0.0, 30.0, 60.0}) {
                const Run r = run(modelOf(cell(0.4, {{1.0, QStringLiteral(R"("n": "1.5")")}, {1.0, QStringLiteral(R"("n": "1")")}}, pol, deg, lambda, hmax)));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                Solution& s = *r.solution;
                const double ti = deg * M_PI / 180, tt = std::asin(n1 * std::sin(ti) / n2);
                const double c1 = std::cos(ti), c2 = std::cos(tt);
                const cd rf = pol == QLatin1String("ez") ? (n1 * c1 - n2 * c2) / (n1 * c1 + n2 * c2) : (n2 * c1 - n1 * c2) / (n2 * c1 + n1 * c2);
                const double Tf = pol == QLatin1String("ez") ? std::norm(1.0 + rf) * n2 * c2 / (n1 * c1)
                                                             : std::norm(1.0 + rf) * (c2 / n2) / (c1 / n1);
                const cd r0e = rf * std::exp(cd(0, -2 * k0 * n1 * c1 * d));
                const cd t0e = (1.0 + rf) * std::exp(cd(0, -k0 * (n1 * c1 + n2 * c2) * d));
                const double R = global(s, QStringLiteral("ewfd.R")), T = global(s, QStringLiteral("ewfd.T"));
                const cd r0(global(s, QStringLiteral("ewfd.r_0")), global(s, QStringLiteral("ewfd.r_0_im")));
                const cd t0(global(s, QStringLiteral("ewfd.t_0")), global(s, QStringLiteral("ewfd.t_0_im")));
                qInfo("%s at %g°: R %.7f (Fresnel %.7f), T %.7f (%.7f), |r0 - r| %.1e, |t0 - t| %.1e", qPrintable(pol), deg, R, std::norm(rf), T, Tf,
                      std::abs(r0 - r0e), std::abs(t0 - t0e));
                QVERIFY2(std::abs(R - std::norm(rf)) < tolR, qPrintable(QStringLiteral("%1 %2°: R %3").arg(pol).arg(deg).arg(R)));
                QVERIFY2(std::abs(T - Tf) < tolR, qPrintable(QStringLiteral("%1 %2°: T %3").arg(pol).arg(deg).arg(T)));
                QVERIFY(std::abs(global(s, QStringLiteral("ewfd.A"))) < 1e-9);
                // (t's phase over 2 µm, one in glass: some 2.5e-6 off on this mesh)
                QVERIFY2(std::abs(r0 - r0e) < tolr && std::abs(t0 - t0e) < tolt,
                         qPrintable(QStringLiteral("%1 %2").arg(std::abs(r0 - r0e)).arg(std::abs(t0 - t0e))));
                QCOMPARE(global(s, QStringLiteral("ewfd.R_0")), R);
                QCOMPARE(global(s, QStringLiteral("ewfd.T_0")), T);
                QVERIFY(std::isnan(global(s, QStringLiteral("ewfd.R_1"))));   // (none propagates)
                QVERIFY(std::abs(global(s, QStringLiteral("ewfd.kF")) - k0 * n1 * std::sin(ti)) < 1e-6 * k0);
                // The orders that propagate, and their angles, said.
                QVERIFY2(s.log.join(QLatin1Char('\n')).contains(QStringLiteral("out: 0 (%1°)").arg(tt * 180 / M_PI, 0, 'f', 2)),
                         qPrintable(s.log.join(QLatin1Char('\n'))));
            }
    }

    void periodicThinFilms()
    {
        // A film 0.3 µm thick of n 2 on glass (n 1.5), from air at λ 1 µm -
        // and the film absorbing (n 2 - 0.1j): R, T and A against the
        // characteristic matrices, TE and TM, at 0° and 45°.
        for (const bool lossy : {false, true})
            for (const QString& pol : {QStringLiteral("ez"), QStringLiteral("hz")})
                for (double deg : {0.0, 45.0}) {
                    const QString film = lossy ? QStringLiteral(R"("n": "2", "kappa": "0.1")") : QStringLiteral(R"("n": "2")");
                    // (A sanitized build: twice as coarse - 2.1e-5 off.)
                    const double tol = slowBuild() ? 5e-5 : 2e-6;
                    const Run r = run(modelOf(cell(0.4, {{0.8, QStringLiteral(R"("n": "1.5")")}, {0.3, film}, {0.8, QStringLiteral(R"("n": "1")")}}, pol, deg, 1.0,
                                                   slowBuild() ? 0.04 : 0.02)));
                    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                    Solution& s = *r.solution;
                    const Rta e = films(1.0, {{cd(2, lossy ? -0.1 : 0), 0.3}}, 1.5, pol == QLatin1String("hz"), deg, 1.0);
                    const double R = global(s, QStringLiteral("ewfd.R")), T = global(s, QStringLiteral("ewfd.T")), A = global(s, QStringLiteral("ewfd.A"));
                    qInfo("%s film, %s at %g°: R %.6f (%.6f), T %.6f (%.6f), A %.6f (%.6f)", lossy ? "absorbing" : "clear", qPrintable(pol), deg, R, e.R, T, e.T, A, e.A);
                    QVERIFY2(std::abs(R - e.R) < tol && std::abs(T - e.T) < tol && std::abs(A - e.A) < tol,
                             qPrintable(QStringLiteral("%1 %2° %3: R %4 T %5 A %6").arg(pol).arg(deg).arg(lossy).arg(R).arg(T).arg(A)));
                    if (!lossy) QVERIFY(std::abs(A) < 1e-9);
                }
    }

    void gratingOrders()
    {
        // A lamellar grating (ridges of n 1.5, half the period of 1 µm, 0.3 µm
        // deep, on glass) lit from air at 10°, λ 0.6328 µm, TE: three
        // reflected orders (-1, 0, 1) and five transmitted (-2 to 2), each
        // against rigorous coupled waves (81 orders); none lost.
        const double lambda = 0.6328, deg = 10;
        // (the coupled waves, a homogeneous layer: the characteristic matrix's)
        const Efficiencies flat = rcwaTE(1.0, 1.5, 1.5, 1.5, 1.0, 0.5, 0.3, deg, lambda, 10);
        QVERIFY(std::abs(flat.R[10] - films(1.0, {}, 1.5, false, deg, lambda).R) < 1e-9);
        const Efficiencies ref = rcwaTE(1.0, 1.5, 1.0, 1.5, 1.0, 0.5, 0.3, deg, lambda, 40);
        Extra ridge;
        ridge.geometry = QStringLiteral(R"(, {"type": "rectangle", "name": "ridge", "position": ["0", "0.6"], "size": ["0.5", "0.3"]})");
        ridge.materials = QStringLiteral(R"(, {"label": "mridge", "n": "1.5", "selection": {"objects": ["ridge"]}})");
        const Run r = run(modelOf(cell(1.0, {{0.6, QStringLiteral(R"("n": "1.5")")}, {0.3, QStringLiteral(R"("n": "1")")}, {0.8, QStringLiteral(R"("n": "1")")}},
                                       QStringLiteral("ez"), deg, lambda, slowBuild() ? 0.03 : 0.015, ridge)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const auto order = [](int m) { return m < 0 ? QStringLiteral("n%1").arg(-m) : QString::number(m); };
        double sum = 0;
        int reflected = 0, transmitted = 0;
        for (int m = -3; m <= 3; ++m) {
            const double R = global(s, QStringLiteral("ewfd.R_") + order(m)), T = global(s, QStringLiteral("ewfd.T_") + order(m));
            const double Rr = ref.R[std::size_t(m + 40)], Tr = ref.T[std::size_t(m + 40)];
            qInfo("order %+d: R %.6f (coupled waves %.6f), T %.6f (%.6f)", m, R, Rr, T, Tr);
            // (One that does not propagate here: nought - defined, as it
            // propagates at another angle.)
            QVERIFY(!std::isnan(R) && !std::isnan(T));
            if (Rr == 0) QVERIFY(R == 0);
            if (Tr == 0) QVERIFY(T == 0);
            if (Rr > 0) {
                ++reflected;
                sum += R;
                QVERIFY2(std::abs(R - Rr) < 5e-4, qPrintable(QStringLiteral("R %1: %2 against %3").arg(m).arg(R).arg(Rr)));
            }
            if (Tr > 0) {
                ++transmitted;
                sum += T;
                QVERIFY2(std::abs(T - Tr) < 5e-4, qPrintable(QStringLiteral("T %1: %2 against %3").arg(m).arg(T).arg(Tr)));
            }
        }
        QCOMPARE(reflected, 3);
        QCOMPARE(transmitted, 5);
        QVERIFY2(std::abs(sum - 1) < 1e-9 && std::abs(global(s, QStringLiteral("ewfd.A"))) < 1e-9, qPrintable(QString::number(sum - 1)));
        QVERIFY(std::abs(global(s, QStringLiteral("ewfd.R")) + global(s, QStringLiteral("ewfd.T")) - 1) < 1e-9);
        // The ports 50 nm from it, in its near field: each order the same -
        // the orders that die away taken out by the ports as well.
        Extra close = ridge;
        close.geometry = QStringLiteral(R"(, {"type": "rectangle", "name": "ridge", "position": ["0", "0.05"], "size": ["0.5", "0.3"]})");
        const Run c = run(modelOf(cell(1.0, {{0.05, QStringLiteral(R"("n": "1.5")")}, {0.3, QStringLiteral(R"("n": "1")")}, {0.05, QStringLiteral(R"("n": "1")")}},
                                       QStringLiteral("ez"), deg, lambda, slowBuild() ? 0.02 : 0.01, close)));
        QVERIFY2(c.error.isEmpty(), qPrintable(c.error));
        for (int m = -2; m <= 2; ++m) {
            const double T = global(*c.solution, QStringLiteral("ewfd.T_") + order(m)), Tr = ref.T[std::size_t(m + 40)];
            QVERIFY2(std::abs(T - Tr) < 5e-4, qPrintable(QStringLiteral("near: T %1: %2 against %3").arg(m).arg(T).arg(Tr)));
        }
        for (int m = -1; m <= 1; ++m) {
            const double R = global(*c.solution, QStringLiteral("ewfd.R_") + order(m)), Rr = ref.R[std::size_t(m + 40)];
            QVERIFY2(std::abs(R - Rr) < 5e-4, qPrintable(QStringLiteral("near: R %1: %2 against %3").arg(m).arg(R).arg(Rr)));
        }
    }

    void periodicSidesMeshedAlike()
    {
        // A cell whose left wall has a point of its own (a block in the glass
        // against it): its two walls still meshed node for node, and Fresnel's
        // R as before - no warning of an interpolation.
        Extra block;
        block.geometry = QStringLiteral(R"(, {"type": "rectangle", "name": "block", "position": ["0", "0.37"], "size": ["0.11", "0.23"]})");
        block.materials = QStringLiteral(R"(, {"label": "mblock", "n": "1.5", "selection": {"objects": ["block"]}})");
        const Run r = run(modelOf(cell(0.4, {{1.0, QStringLiteral(R"("n": "1.5")")}, {1.0, QStringLiteral(R"("n": "1")")}}, QStringLiteral("hz"), 40, 1.0, 0.03, block)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const QString log = s.log.join(QLatin1Char('\n'));
        QVERIFY2(!log.contains(QLatin1String("meshed apart")), qPrintable(log));
        const double ti = 40 * M_PI / 180, tt = std::asin(std::sin(ti) / 1.5);
        const double rp = (1.5 * std::cos(ti) - std::cos(tt)) / (1.5 * std::cos(ti) + std::cos(tt));
        QVERIFY2(std::abs(global(s, QStringLiteral("ewfd.R")) - rp * rp) < 1e-6, qPrintable(QString::number(global(s, QStringLiteral("ewfd.R")))));
        // The mesh's walls: each node on one, one on the other 0.4 µm across.
        const Mesh& mesh = s.mesh();
        std::vector<double> left, right;
        for (const QPointF& p : mesh.nodes) {
            if (std::abs(p.x()) < 1e-9) left.push_back(p.y());
            if (std::abs(p.x() - 0.4) < 1e-9) right.push_back(p.y());
        }
        std::sort(left.begin(), left.end());
        std::sort(right.begin(), right.end());
        QCOMPARE(left.size(), right.size());
        for (std::size_t i = 0; i < left.size(); ++i) QVERIFY(std::abs(left[i] - right[i]) < 1e-9);
    }

    // An order exactly at its cutoff - a period of the wavelength, lit
    // straight: orders ±1 grazing the air - closed, as in any medium (β²
    // nought to 1e-9 of k²): not listed, nought; it was listed open in the
    // substrate at -90°, not in the air, by its rounding.
    void anOrderAtItsCutoff()
    {
        // (Grazing the air or the substrate below, orders 1 and 2: whichever
        // way its rounding leans, none listed open at ±90°, each nought.)
        for (const auto& [substrate, lambda] : {std::pair{1.0, 1.0}, std::pair{1.0, 0.5}, std::pair{1.5, 1.5}, std::pair{1.5, 0.75}}) {
            const std::vector<std::pair<double, QString>> stack{{1.0, QStringLiteral(R"("n": "%1")").arg(substrate)}, {1.0, QStringLiteral(R"("n": "1")")}};
            const Run r = run(modelOf(cell(1.0, stack, QStringLiteral("ez"), 0, lambda, slowBuild() ? 0.1 : 0.04)));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const QString log = r.solution->log.join(QLatin1Char('\n'));
            const QRegularExpressionMatch m = QRegularExpression(QStringLiteral("in: ([^;]*); out: ([^\n]*)")).match(log);
            QVERIFY2(m.hasMatch(), qPrintable(log));
            qInfo("n %g, %g um - open: in %s; out %s", substrate, lambda, qPrintable(m.captured(1)), qPrintable(m.captured(2)));
            QVERIFY2(!m.captured(0).contains(QLatin1String("90.00")), qPrintable(m.captured(0)));
            const auto order = [](int k) { return k < 0 ? QStringLiteral("n%1").arg(-k) : QString::number(k); };
            const int edge = qRound(substrate / lambda);   // (the order grazing the substrate; the air's 1/λ)
            for (int k : {edge, -edge})
                QCOMPARE(global(*r.solution, QStringLiteral("ewfd.T_") + order(k)), 0.0);
        }
    }

    void periodicRefusals()
    {
        auto error = [](const QByteArray& json) { return run(modelOf(json)).error; };
        const std::vector<std::pair<double, QString>> stack{{1.0, QStringLiteral(R"("n": "1.5")")}, {1.0, QStringLiteral(R"("n": "1")")}};
        // Two plane waves fed.
        QString why = error(cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05).replace(R"("excite": false, )", ""));
        QVERIFY2(why.contains(QLatin1String("is fed already")), qPrintable(why));
        // None fed.
        why = error(cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05).replace(R"("name": "in", )", R"("name": "in", "excite": false, )"));
        QVERIFY2(why.contains(QLatin1String("no periodic port is fed")), qPrintable(why));
        // The walls not one the other moved: one wall and the top, a run.
        why = error(cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05).replace(R"("side": ["left", "right"])", R"("side": ["left", "top"])"));
        // (Said where each is: a stepped wall's pieces, its steps not chosen,
        // are walls of their own - "6 boundaries make 3 runs" said nothing.)
        QVERIFY2(why.contains(QLatin1String("walls, each a line")) && why.contains(QLatin1String(") to (")) && why.contains(QLatin1String("its steps")),
                 qPrintable(why));
        // Continuity with a plane wave at 30°: its kF disagrees.
        why = error(cell(0.4, stack, QStringLiteral("ez"), 30, 1, 0.05).replace(R"({"type": "periodic", )", R"({"type": "periodic", "floquet": "continuity", )"));
        QVERIFY2(why.contains(QLatin1String("Floquet, the fed periodic port's")), qPrintable(why));
        // ... a kF given, its own: accepted, the same R as the port's.
        const double kF = 2 * M_PI / 1e-6 * std::sin(30 * M_PI / 180);
        const Run given = run(modelOf(cell(0.4, stack, QStringLiteral("ez"), 30, 1, 0.05)
                                          .replace(R"({"type": "periodic", )", QStringLiteral(R"({"type": "periodic", "floquet": "given", "kx": "%1[1/m]", )").arg(kF, 0, 'g', 17).toUtf8())));
        const Run port = run(modelOf(cell(0.4, stack, QStringLiteral("ez"), 30, 1, 0.05)));
        QVERIFY2(given.error.isEmpty() && port.error.isEmpty(), qPrintable(given.error + port.error));
        QVERIFY(std::abs(global(*given.solution, QStringLiteral("ewfd.R")) - global(*port.solution, QStringLiteral("ewfd.R"))) < 1e-12);
        // No periodic condition.
        QByteArray noSides = cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05);
        noSides.replace(R"({"type": "periodic", "selection": {"of": ["L0", "L1"], "side": ["left", "right"]}},)", "");
        why = error(noSides);
        QVERIFY2(why.contains(QLatin1String("needs a Periodic Condition")), qPrintable(why));
        // A port half the period long, and one over two media.
        Extra halves;
        halves.geometry = QStringLiteral(R"(, {"type": "rectangle", "name": "half", "position": ["0", "1"], "size": ["0.2", "1"]})");
        halves.materials = QStringLiteral(R"(, {"label": "mhalf", "n": "1.2", "selection": {"objects": ["half"]}})");
        why = error(cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05, halves));
        QVERIFY2(why.contains(QLatin1String("not the same all along it")), qPrintable(why));
        QByteArray shortPort = cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05, halves);
        shortPort.replace(R"("selection": {"of": ["L1"], "side": "top"})", R"("selection": {"of": ["half"], "side": "top"})");
        shortPort.replace(R"("n": "1.2")", R"("n": "1")");
        why = error(shortPort);
        QVERIFY2(why.contains(QLatin1String("needs a Periodic Condition")), qPrintable(why));
        // With a waveguide's port.
        QByteArray mixed = cell(0.4, stack, QStringLiteral("ez"), 0, 1, 0.05);
        mixed.replace(R"({"type": "periodicport", "name": "out", )", R"({"type": "port", "name": "out", )");
        why = error(mixed);
        QVERIFY2(why.contains(QLatin1String("periodic ports and ports together")), qPrintable(why));
    }

    void adaptiveMeshRefinement()
    {
        // An L-shaped plate, its potential 0 on the sides of its reentrant
        // corner and 1 on the far ones: the field infinite at the corner. Its
        // energy on a mesh refined where the error is against a uniform fine
        // one's.
        auto plate = [](const QString& mesh, bool adaptive) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "mm",
                "geometry": [{"type": "rectangle", "name": "square", "size": ["2", "2"]},
                             {"type": "rectangle", "name": "cut", "position": ["1", "1"], "size": ["1", "1"]},
                             {"type": "difference", "name": "plate", "input": ["square"], "tools": ["cut"]}],
                "materials": [{"label": "m", "epsilonr": "1", "selection": {"all": true}}],
                "physics": [{"type": "electrostatics", "tag": "es", "order": "1", "features": [
                  {"type": "ground", "selection": {"box": [0.99, 0.99, 2.01, 1.01]}},
                  {"type": "ground", "selection": {"box": [0.99, 0.99, 1.01, 2.01]}},
                  {"type": "potential", "V0": "1[V]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
                  {"type": "potential", "V0": "1[V]", "selection": {"box": [-0.01, -0.01, 2.01, 0.01]}}]}],
                "mesh": %1}],
              "studies": [{"type": "study", "steps": [{"type": "stationary", "adaptive": %2, "adaptsteps": 4}]}]})json")
                .arg(mesh, adaptive ? QStringLiteral("true") : QStringLiteral("false"))
                .toUtf8();
        };
        const QString coarse = QStringLiteral(R"({"size": "normal", "custom": true, "hmax": "0.25"})");
        const Run fine = run(modelOf(plate(QStringLiteral(R"({"size": "normal", "custom": true, "hmax": "0.01"})"), false)));
        QVERIFY2(fine.error.isEmpty(), qPrintable(fine.error));
        const Run first = run(modelOf(plate(coarse, false)));
        QVERIFY2(first.error.isEmpty(), qPrintable(first.error));
        const Run adapted = run(modelOf(plate(coarse, true)));
        QVERIFY2(adapted.error.isEmpty(), qPrintable(adapted.error));
        const double ref = global(*fine.solution, QStringLiteral("es.W")), w0 = global(*first.solution, QStringLiteral("es.W"));
        const double wa = global(*adapted.solution, QStringLiteral("es.W"));
        const int n0 = int(first.solution->mesh().triangles.size()), na = int(adapted.solution->mesh().triangles.size());
        const int nf = int(fine.solution->mesh().triangles.size());
        qInfo("adaptive: W %.6e on %d triangles, %.6e on %d refined (fine %.6e on %d); %s", w0, n0, wa, na, ref, nf,
              qPrintable(adapted.solution->log.filter(QStringLiteral("Adaptive")).join(QString())));
        QVERIFY(na > n0 && na < nf / 4);
        QVERIFY2(std::abs(wa - ref) < std::abs(w0 - ref) / 4, qPrintable(QStringLiteral("%1 %2").arg(std::abs(wa - ref)).arg(std::abs(w0 - ref))));
        // Its smallest triangles at the corner.
        const Mesh& m = adapted.solution->mesh();
        double smallest = 1e300;
        QPointF where;
        for (const auto& t : m.triangles) {
            const QPointF a = m.nodes[std::size_t(t[0])], b = m.nodes[std::size_t(t[1])], c = m.nodes[std::size_t(t[2])];
            const double area = std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
            if (area < smallest) {
                smallest = area;
                where = (a + b + c) / 3.0;
            }
        }
        QVERIFY2(std::hypot(where.x() - 1, where.y() - 1) < 0.1, qPrintable(QStringLiteral("%1 %2").arg(where.x()).arg(where.y())));
    }

    void adaptiveInFrequency()
    {
        // The iris at 20 GHz on a coarse mesh refined where the field's error
        // is (its corners): S21 near a fine mesh's.
        auto iris = [](const QString& hmax, bool adaptive) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "mm",
                "geometry": [{"type": "rectangle", "name": "guide", "size": ["40", "10"]},
                             {"type": "rectangle", "name": "iris1", "position": ["19.5", "0"], "size": ["1", "3"]},
                             {"type": "rectangle", "name": "iris2", "position": ["19.5", "7"], "size": ["1", "3"]},
                             {"type": "difference", "name": "hollow", "input": ["guide"], "tools": ["iris1", "iris2"]}],
                "materials": [{"label": "air", "n": "1", "selection": {"all": true}}],
                "physics": [{"type": "waves", "tag": "ewfd", "features": [
                  {"type": "port", "name": "1", "selection": {"of": ["hollow"], "side": "left"}},
                  {"type": "port", "name": "2", "selection": {"of": ["hollow"], "side": "right"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "%1"}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "20[GHz]", "adaptive": %2, "adaptsteps": 4}]}]})json")
                .arg(hmax, adaptive ? QStringLiteral("true") : QStringLiteral("false"))
                .toUtf8();
        };
        auto s21 = [](const Run& r) {
            return cd(global(*r.solution, QStringLiteral("ewfd.S21")), global(*r.solution, QStringLiteral("ewfd.S21_im")));
        };
        // (A sanitized build: the fine mesh's S21 as an optimized one finds
        // it, 34,511 triangles; its complex LU takes minutes there.)
        cd ref = FineIrisS21;
        int nf = 34511;
        if (!slowBuild()) {
            const Run fine = run(modelOf(iris(QStringLiteral("0.2"), false)));
            QVERIFY2(fine.error.isEmpty(), qPrintable(fine.error));
            ref = s21(fine);
            nf = int(fine.solution->mesh().triangles.size());
            qInfo("the fine iris: S21 %.8f%+.8fj", ref.real(), ref.imag());
            QVERIFY(std::abs(ref - FineIrisS21) < 1e-4);   // (another platform's mesh a little different)
        }
        const Run coarse = run(modelOf(iris(QStringLiteral("2.5"), false)));
        QVERIFY2(coarse.error.isEmpty(), qPrintable(coarse.error));
        const Run adapted = run(modelOf(iris(QStringLiteral("2.5"), true)));
        QVERIFY2(adapted.error.isEmpty(), qPrintable(adapted.error));
        const double e0 = std::abs(s21(coarse) - ref), ea = std::abs(s21(adapted) - ref);
        const int n0 = int(coarse.solution->mesh().triangles.size()), na = int(adapted.solution->mesh().triangles.size());
        qInfo("adaptive in frequency: S21 off by %.2e on %d triangles, %.2e on %d refined (fine: %d); %s", e0, n0, ea, na, nf,
              qPrintable(adapted.solution->log.filter(QStringLiteral("Adaptive")).join(QString())));
        QVERIFY(na > n0 && na < nf / 3);
        QVERIFY2(ea < e0 / 3, qPrintable(QStringLiteral("%1 %2").arg(ea).arg(e0)));
    }

    void theExamples()
    {
        // Phase 4's examples, solved as they come, against what they say.
        const QString dir = QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/");
        auto load = [&](const QString& name) {
            QFile f(dir + name);
            if (!f.open(QIODevice::ReadOnly)) qFatal("no example %s", qPrintable(name));
            Model m = modelOf(f.readAll());
            m.fileName = dir + name;
            return m;
        };
        QElapsedTimer timer;
        {
            // WR-90 at 20 GHz: TE10, TE20, TE01, TE11 and TM11.
            timer.start();
            const Run r = run(load(QStringLiteral("wr90_modes.qfem")));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const std::vector<double> got = indices(*r.solution);
            QCOMPARE(int(got.size()), 5);
            const double a = 22.86e-3, b = 10.16e-3, f = 20e9;
            auto neff = [&](int m, int n) { return std::sqrt(1 - (std::pow(m / a, 2) + std::pow(n / b, 2)) * C0 * C0 / (4 * f * f)); };
            const double want[5] = {neff(1, 0), neff(2, 0), neff(0, 1), neff(1, 1), neff(1, 1)};
            QStringList each;
            for (int k = 0; k < 5; ++k) {
                each << QStringLiteral("%1 (%2)").arg(got[std::size_t(k)], 0, 'f', 5).arg(want[k], 0, 'f', 5);
                QVERIFY2(std::abs(got[std::size_t(k)] - want[k]) < 1e-4, qPrintable(each.join(QLatin1String(", "))));
            }
            qInfo("WR-90: %s; %lld ms", qPrintable(each.join(QLatin1String(", "))), timer.elapsed());
        }
        // (The SOI wire and the phase shifter are solved in an optimized
        // build only: a sanitized Debug one takes minutes over each.)
        if (!slowBuild()) {
            // The SOI wire: TE0 about 2.44 at 1550 nm, TM0 below; both falling
            // with the wavelength; nothing lost but to the layers' little.
            timer.start();
            const Run r = run(load(QStringLiteral("soi_waveguide_modes.qfem")));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            QCOMPARE(s.snapshotCount(), 6);
            std::vector<double> n, loss;
            for (int k = 0; k < 6; ++k) {
                s.select(k);
                n.push_back(global(s, QStringLiteral("emw.neff")));
                loss.push_back(global(s, QStringLiteral("emw.loss")));
            }
            const int at1550 = 2;
            QStringList each;
            for (std::size_t k = 0; k < n.size(); ++k) each << QStringLiteral("%1 (%2 dB/m)").arg(n[k], 0, 'f', 4).arg(loss[k], 0, 'g', 2);
            qInfo("SOI: TE0, TM0 %s (1500, 1550, 1600 nm); %s; %lld ms", qPrintable(each.join(QLatin1String(", "))),
                  qPrintable(s.log.filter(QStringLiteral("left out")).value(0)), timer.elapsed());
            QVERIFY2(std::abs(n[std::size_t(at1550)] - 2.445) < 0.01, qPrintable(QString::number(n[std::size_t(at1550)])));
            QVERIFY(n[std::size_t(at1550) + 1] > 1.6 && n[std::size_t(at1550) + 1] < 1.9);
            QVERIFY(n[0] > n[2] && n[2] > n[4]);
            QVERIFY(n[1] > n[3] && n[3] > n[5]);
            // A plot at a wavelength: 1550 nm's second mode.
            SolutionSet set;
            set.solutions = r.study.solutions;
            const std::vector<Instance> at = instances(set, false, 0, QString(), QStringLiteral("1550[nm]"), 2);
            QCOMPARE(int(at.size()), 1);
            QCOMPARE(at.front().snapshot, 3);
            QCOMPARE(instances(set, false, 0, QString(), QStringLiteral("199.86[THz]"), 1).front().snapshot, 0);
            // (Nothing lost, but to the layers: TE0's tail barely reaches them,
            // TM0's a little - a PML turns an evanescent tail's phase, not
            // its size, so its β moves either way by about that.)
            for (std::size_t k = 0; k < loss.size(); ++k)
                QVERIFY2(std::abs(loss[k]) < (k % 2 ? 1.0 : 1e-3), qPrintable(each.join(QLatin1String(", "))));
        }
        if (!slowBuild()) {
            // The thermo-optic phase shifter: neff rising with the power, π
            // at about 24 mW over a millimetre.
            timer.start();
            const Run r = run(load(QStringLiteral("thermo_optic_modes.qfem")));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            std::vector<double> n;
            for (const auto& s : r.study.solutions) {
                s->select(s->snapshotCount() - 1);
                n.push_back(global(*s, QStringLiteral("emw.neff")));
            }
            QCOMPARE(int(n.size()), 4);
            const double perMilliwatt = (n.back() - n.front()) / 30;
            const double pi = 1.55e-6 / (2 * 1e-3 * perMilliwatt);
            QStringList each;
            for (double v : n) each << QString::number(v, 'f', 6);
            qInfo("thermo-optic: neff %s; π at %.1f mW; %lld ms", qPrintable(each.join(QLatin1String(", "))), pi, timer.elapsed());
            for (std::size_t k = 1; k < n.size(); ++k) QVERIFY(n[k] > n[k - 1]);
            QVERIFY2(std::abs(n.front() - 2.44) < 0.05, qPrintable(QString::number(n.front())));
            QVERIFY2(pi > 18 && pi < 35, qPrintable(QString::number(pi)));
        }
        {
            // The two-iris filter: no loss, passing near 10 GHz; its S-matrix
            // as a Touchstone file.
            timer.start();
            Model m = load(QStringLiteral("iris_filter.qfem"));
            const int count = slowBuild() ? 3 : 41;
            if (slowBuild())
                for (Node& step : m.find(m.studies().front()->tag)->children)
                    if (step.type == QLatin1String("frequency"))
                        step.props.insert(QStringLiteral("frequencies"), QStringLiteral("8[GHz], 10.1[GHz], 12[GHz]"));
            const Run r = run(m);
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            QCOMPARE(s.snapshotCount(), count);
            double best = 0, at = 0, worst = 1;
            for (int k = 0; k < count; ++k) {
                s.select(k);
                const double a11 = global(s, QStringLiteral("ewfd.S11_abs")), a21 = global(s, QStringLiteral("ewfd.S21_abs"));
                QVERIFY2(std::abs(a11 * a11 + a21 * a21 - 1) < 1e-3, qPrintable(QString::number(a11 * a11 + a21 * a21)));
                if (a21 > best) {
                    best = a21;
                    at = s.frequency();
                }
                worst = std::min(worst, a21);
            }
            qInfo("iris filter: |S21| at most %.4f at %.2f GHz, at least %.4f; %lld ms", best, at / 1e9, worst, timer.elapsed());
            QVERIFY(best > 0.99);
            QVERIFY2(at > 9.5e9 && at < 10.5e9, qPrintable(QString::number(at)));
            QVERIFY(worst < 0.7);
            SolutionSet set;
            set.solutions = r.study.solutions;
            const ExportText e = exportText(m, set, *m.find(QStringLiteral("ts1")), QStringLiteral("26.1.8"));
            QVERIFY2(e.error.isEmpty(), qPrintable(e.error));
            QCOMPARE(e.suffix, QStringLiteral("s2p"));
            QVERIFY(e.text.contains(QStringLiteral("# Hz S RI R 50")));
            QCOMPARE(e.text.count(QRegularExpression(QStringLiteral("^[0-9]"), QRegularExpression::MultilineOption)), count);
        }
        {
            // The corner: the adapted mesh's energy near a far finer one's.
            timer.start();
            const Model m = load(QStringLiteral("adaptive_corner.qfem"));
            const Run r = run(m);
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const double w = global(*r.solution, QStringLiteral("es.W"));
            const int n = int(r.solution->mesh().triangles.size());
            // (A sanitized build: the fine mesh's energy as an optimized one
            // finds it, 104,386 triangles.)
            double ref = FineCornerEnergy;
            int nf = 104386;
            if (!slowBuild()) {
                Model fine = m;
                fine.find(fine.mesh().tag)->props.insert(QStringLiteral("hmax"), QStringLiteral("0.01"));
                for (Node& step : fine.find(fine.studies().front()->tag)->children) step.props.insert(QStringLiteral("adaptive"), false);
                const Run f = run(fine);
                QVERIFY2(f.error.isEmpty(), qPrintable(f.error));
                ref = global(*f.solution, QStringLiteral("es.W"));
                nf = int(f.solution->mesh().triangles.size());
                QVERIFY(std::abs(ref / FineCornerEnergy - 1) < 5e-4);   // (another platform's mesh a little different)
            }
            qInfo("corner: W %.6e on %d triangles, %.6e on %d; %s; %lld ms", w, n, ref, nf,
                  qPrintable(r.solution->log.filter(QStringLiteral("Adaptive")).join(QString())), timer.elapsed());
            QVERIFY2(std::abs(w / ref - 1) < 2e-3, qPrintable(QString::number(w / ref - 1)));
            QVERIFY(n < nf / 20);
        }
        {
            // The grating: at 10° each order as the coupled waves have it,
            // nothing lost at any angle; the +1st reflected at 0°, gone past
            // grazing at 40° (sin θ + λ/P > 1 from 21.5°) - its share nought
            // there, as each order's that could propagate at another angle.
            timer.start();
            Model m = load(QStringLiteral("grating_orders.qfem"));
            // (A sanitized build: three of its angles.)
            const bool slow = slowBuild();
            if (slow) {
                QJsonArray rows;   // (by append: a braced list of one list is a copy to some compilers)
                rows.append(QJsonArray{QStringLiteral("theta"), QStringLiteral("0, 10, 40"), QString()});
                for (Node& step : m.find(m.studies().front()->tag)->children)
                    if (step.type == QLatin1String("sweep")) step.props.insert(QStringLiteral("parameters"), rows);
            }
            const Run r = run(m);
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QCOMPARE(int(r.study.solutions.size()), slow ? 3 : 9);
            for (const auto& point : r.study.solutions)
                QVERIFY(std::abs(global(*point, QStringLiteral("ewfd.R")) + global(*point, QStringLiteral("ewfd.T")) - 1) < 1e-9);
            Solution& at10 = *r.study.solutions[slow ? 1 : 2];
            const Efficiencies ref = rcwaTE(1.0, 1.5, 1.0, 1.5, 1.0, 0.5, 0.3, 10, 0.6328, 40);
            for (const auto& [name, value] : std::vector<std::pair<QString, double>>{{QStringLiteral("R_0"), ref.R[40]}, {QStringLiteral("T_0"), ref.T[40]},
                                                                                     {QStringLiteral("T_n1"), ref.T[39]}, {QStringLiteral("T_1"), ref.T[41]}})
                QVERIFY2(std::abs(global(at10, QStringLiteral("ewfd.") + name) - value) < 5e-4,
                         qPrintable(QStringLiteral("%1 %2 against %3").arg(name).arg(global(at10, QStringLiteral("ewfd.") + name)).arg(value)));
            QVERIFY(global(*r.study.solutions.front(), QStringLiteral("ewfd.R_1")) > 0);
            // (Past grazing: there, nought - each order that propagates at
            // some angle its global at every angle, "Each order" read at each:
            // it was not a parameter from 15°.)
            QCOMPARE(global(*r.study.solutions.back(), QStringLiteral("ewfd.R_1")), 0.0);
            QVERIFY(global(*r.study.solutions.back(), QStringLiteral("ewfd.R_n1")) > 0);
            const Node* each = nullptr;
            for (const Node& d : m.results().child(QStringLiteral("derived"))->children) each = &d;
            QVERIFY(each);
            for (const auto& point : r.study.solutions) {
                const DerivedResult d = evaluateDerived(*point, *each);
                QVERIFY2(d.error.isEmpty() && d.values.size() == 10, qPrintable(point->label + QStringLiteral(": ") + d.error));
                for (const char* name : {"ewfd.R_n3", "ewfd.R_3", "ewfd.T_n3", "ewfd.T_3"}) QVERIFY2(point->global(QLatin1String(name)), name);
                QVERIFY(!point->global(QStringLiteral("ewfd.R_4")));
            }
            qInfo("grating: at 10° R_0 %.5f, T_0 %.5f, T_n1 %.5f, T_1 %.5f; %lld ms", global(at10, QStringLiteral("ewfd.R_0")), global(at10, QStringLiteral("ewfd.T_0")),
                  global(at10, QStringLiteral("ewfd.T_n1")), global(at10, QStringLiteral("ewfd.T_1")), timer.elapsed());
        }
    }
};

QTEST_GUILESS_MAIN(TestFemWaves)
#include "test_fem_waves.moc"
