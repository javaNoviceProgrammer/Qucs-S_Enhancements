/*
 * test_fem_devices.cpp - semiconductor devices beyond drift and diffusion
 *                        at its simplest: impact ionization (breakdown,
 *                        avalanche gain), a MOSFET's mobility (Lombardi's
 *                        surface scattering, saturation along the current),
 *                        heavy doping (Fermi-Dirac, band gap narrowing,
 *                        dopants ionized in part), interface traps,
 *                        Schrödinger-Poisson, the carriers' heat and
 *                        self-heating, tunnelling (band to band,
 *                        Fowler-Nordheim), implants and their anneal
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_geometry.h"
#include "fem_mesh.h"
#include "fem_model.h"
#include "fem_results.h"
#include "fem_solver.h"

#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QtTest>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <vector>

using namespace qucs_s::fem;

namespace {

constexpr double Q = 1.602176634e-19, Eps0 = 8.8541878188e-12;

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

Run run(const Model& model, const QString& study = {})
{
    Run r;
    r.parameters = evaluateParameters(model);
    const GeometryBuild g = buildGeometry(model, *r.parameters);
    if (!g.ok()) {
        r.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
        return r;
    }
    r.study = runStudy(model, r.parameters, g.topology, nullptr, study);
    if (!r.study.ok()) {
        r.error = r.study.error;
        return r;
    }
    r.solution = r.study.solutions.back();
    return r;
}

double global(const Solution& s, const QString& name)
{
    const std::optional<double> v = s.global(name);
    return v ? *v : NAN;
}

/// A one-sided abrupt silicon junction along x (µm): p⁺ 1e19 cm⁻³ 0.5 wide,
/// then n-type \a N over \a L; ohmic contacts at its ends (the anode a at
/// Va); \a features the semiconductor's more, \a steps its study's, \a hmax
/// the mesh's.
QByteArray diode(const QString& N, const QString& L, const QString& features, const QString& steps, const QString& hmax)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "Va", "expression": "0[V]"}],
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "label": "pplus", "position": ["-0.5", "0"], "size": ["0.5", "0.2"]},
                     {"type": "rectangle", "label": "nside", "position": ["0", "0"], "size": ["%2", "0.2"]}],
        "materials": [{"material": "Silicon", "selection": {"all": true}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "acceptor", "N0": "1e19[1/cm^3]", "selection": {"only": ["pplus"]}},
          {"type": "doping", "dopant": "donor", "N0": "%1", "selection": {"only": ["nside"]}},
          {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["pplus"], "side": "left"}},
          {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["nside"], "side": "right"}} %3]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%5"}}],
      "studies": [{"type": "study", "steps": [%4]}]})json")
        .arg(N, L, features, steps, hmax)
        .toUtf8();
}

/// An n-channel MOSFET (µm), its sizes \a g's: a channel g.L long under 10
/// nm of oxide on p-type \a Na, n⁺ 1e20 cm⁻³ source and drain g.w wide and
/// 0.1 deep, an n⁺ polysilicon gate at Vg, the drain at Vd; \a model the
/// semiconductor model's more, \a steps its study's; the channel's top
/// g.layer (and the oxide) meshed at g.fine, the rest coarser.
struct MosSizes {
    double L, w, depth, layer, fine, near, far;
};
QByteArray mosfet(const QString& Na, const QString& model, const QString& steps, const MosSizes& g)
{
    auto n = [](double v) { return QString::number(v, 'g', 10); };
    const double width = g.L + 2 * g.w;
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "Vg", "expression": "0[V]"}, {"name": "Vd", "expression": "0.1[V]"}],
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "label": "src", "position": ["0", "-0.1"], "size": ["%5", "0.1"]},
                     {"type": "rectangle", "label": "drn", "position": ["%6", "-0.1"], "size": ["%5", "0.1"]},
                     {"type": "rectangle", "label": "chan", "position": ["%5", "-%8"], "size": ["%7", "%8"]},
                     {"type": "rectangle", "label": "under", "position": ["%5", "-0.1"], "size": ["%7", "%9"]},
                     {"type": "rectangle", "label": "bulk", "position": ["0", "-%10"], "size": ["%11", "%12"]},
                     {"type": "rectangle", "label": "oxide", "position": ["0", "0"], "size": ["%11", "0.01"]}],
        "materials": [{"material": "Silicon", "selection": {"only": ["src", "drn", "chan", "under", "bulk"]}},
                      {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "acceptor", "N0": "%1", "selection": {"only": ["src", "drn", "chan", "under", "bulk"]}},
          {"type": "doping", "dopant": "donor", "N0": "1e20[1/cm^3]", "selection": {"only": ["src", "drn"]}},
          {"type": "model", "mobility": "doping" %2, "selection": {"all": true}},
          {"type": "gate", "name": "g", "V0": "Vg", "phim": "4.05[eV]", "selection": {"of": ["oxide"], "side": "top"}},
          {"type": "ohmic", "name": "s", "V0": "0[V]", "selection": {"of": ["src"], "side": "left"}},
          {"type": "ohmic", "name": "d", "V0": "Vd", "selection": {"of": ["drn"], "side": "right"}},
          {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["bulk"], "side": "bottom"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%14", "features": [
          {"type": "size", "level": "domain", "selection": {"only": ["chan", "oxide"]}, "hmax": "%4"},
          {"type": "size", "level": "domain", "selection": {"only": ["src", "drn", "under"]}, "hmax": "%13"}]}}],
      "studies": [{"type": "study", "steps": [%3]}]})json")
        .arg(Na, model, steps, n(g.fine), n(g.w), n(g.w + g.L), n(g.L), n(g.layer), n(0.1 - g.layer))
        .arg(n(g.depth), n(width), n(g.depth - 0.1), n(g.near), n(g.far))
        .toUtf8();
}

/// Lombardi's surface mobility (m²/(V s)) for silicon's electrons: µbulk
/// with acoustic phonons and the surface's roughness at E⊥ (V/m), doping N
/// (1/m³), d from the interface (m), lcrit 10 nm, 300 K.
double lombardiElectrons(double bulk, double across, double N, double d)
{
    across = std::max(across, 100.0);
    const double ac = 4.75e5 / across + 1e-4 * 1.74e5 * std::pow(std::max(N * 1e-6, 1.0), 0.125) / (300 * std::cbrt(across / 100));
    const double sr = 5.82e14 / (across * across), D = std::exp(-d / 1e-8);
    return 1 / (1 / bulk + D / ac + D / sr);
}

/// A silicon bar along x (µm), 0.2 high: \a body its regions and doping
/// (features), ohmic contacts l at x = 0 (at Va) and r at its end;
/// \a model the semiconductor model's more, \a steps its study's.
QByteArray siliconBar(const QString& geometry, const QString& doping, const QString& model, const QString& steps, const QString& hmax)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "Va", "expression": "0[V]"}],
      "components": [{"unit": "um",
        "geometry": [%1],
        "materials": [{"material": "Silicon", "selection": {"all": true}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          %2,
          {"type": "model" %3, "selection": {"all": true}},
          {"type": "ohmic", "name": "l", "V0": "Va", "selection": {"of": ["left"], "side": "left"}},
          {"type": "ohmic", "name": "r", "V0": "0[V]", "selection": {"of": ["right"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%5"}}],
      "studies": [{"type": "study", "steps": [%4]}]})json")
        .arg(geometry, doping, model, steps, hmax)
        .toUtf8();
}

/// A MOS capacitor (µm): 10 nm of oxide on p-type 1e17 cm⁻³ silicon 0.4
/// deep, \a width wide, an n⁺ polysilicon gate g at Vg, the substrate b;
/// \a traps its interface's features, \a steps its study's; its top 20
/// nm and the oxide meshed at \a fine.
QByteArray mosCapacitor(const QString& traps, const QString& steps, const QString& width = QStringLiteral("0.1"),
                        const QString& fine = QStringLiteral("0.002"))
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "Vg", "expression": "0[V]"}],
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "bulk", "position": ["0", "-0.4"], "size": ["%3", "0.38"]},
                     {"type": "rectangle", "name": "surface", "position": ["0", "-0.02"], "size": ["%3", "0.02"]},
                     {"type": "rectangle", "name": "oxide", "size": ["%3", "0.01"]}],
        "materials": [{"material": "Silicon", "selection": {"only": ["bulk", "surface"]}},
                      {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "acceptor", "N0": "1e17[1/cm^3]", "selection": {"only": ["bulk", "surface"]}},
          {"type": "gate", "name": "g", "V0": "Vg", "phim": "4.05[eV]", "selection": {"of": ["oxide"], "side": "top"}},
          {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["bulk"], "side": "bottom"}} %1]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.02", "features": [
          {"type": "size", "level": "domain", "selection": {"only": ["surface", "oxide"]}, "hmax": "%4"}]}}],
      "studies": [{"type": "study", "steps": [%2]}]})json")
        .arg(traps, steps, width, fine)
        .toUtf8();
}

/// A pn junction (µm): p 1e18 cm⁻³ and n 1e16, 1 µm each, 0.2 high, its
/// mobilities by doping, lifetimes 10 ns, the anode a at \a va; meshed at
/// \a hmax.
QByteArray diodeHeat(const QString& va, const QString& hmax)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "p", "size": ["1", "0.2"]},
                     {"type": "rectangle", "name": "n", "position": ["1", "0"], "size": ["1", "0.2"]}],
        "materials": [{"material": "Silicon", "selection": {"all": true}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "acceptor", "N0": "1e18[1/cm^3]", "selection": {"only": ["p"]}},
          {"type": "doping", "dopant": "donor", "N0": "1e16[1/cm^3]", "selection": {"only": ["n"]}},
          {"type": "model", "mobility": "doping", "selection": {"all": true}},
          {"type": "srh", "source": "user", "taun": "10[ns]", "taup": "10[ns]", "selection": {"all": true}},
          {"type": "ohmic", "name": "a", "V0": "%1", "selection": {"of": ["p"], "side": "left"}},
          {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["n"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%2"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
        .arg(va, hmax)
        .toUtf8();
}

/// \a expression at (x, y) (µm) of \a s.
double at1(const Solution& s, const QString& expression, double x, double y)
{
    const Locator locator(s.mesh());
    const std::optional<double> v = evaluateAt(s, locator, expression, QPointF(x, y));
    return v ? *v : NAN;
}

/// \a expression's mean along y = \a y from x = \a x0 to \a x1, at the
/// middles of \a n pieces.
double meanAlong(const Solution& s, const QString& expression, double x0, double x1, double y, int n = 200)
{
    const Locator locator(s.mesh());
    double sum = 0;
    for (int i = 0; i < n; ++i) {
        const std::optional<double> v = evaluateAt(s, locator, expression, QPointF(x0 + (x1 - x0) * (i + 0.5) / n, y));
        sum += v ? *v : NAN;
    }
    return sum / n;
}

/// Fermi-Dirac's integral of order 1/2, normalized (e^η where carriers are
/// few): Simpson's rule in t = √ε, fine.
double fermiHalf(double eta)
{
    const double T = std::sqrt(std::max(eta, 0.0) + 70);
    const int m = 20000;
    const double h = T / m;
    double sum = 0;
    for (int j = 0; j <= m; ++j) {
        const double t = j * h, w = (j == 0 || j == m) ? 1 : (j % 2 ? 4 : 2);
        sum += w * t * t / (1 + std::exp(t * t - eta));
    }
    return 4 / std::sqrt(M_PI) * sum * h / 3;
}

/// η where fermiHalf(η) = u (halved).
double fermiHalfInverse(double u)
{
    double lo = std::log(u) - 1, hi = std::max(std::log(u), 0.0) + 2 * std::pow(u, 2.0 / 3) + 2;
    for (int k = 0; k < 100; ++k) {
        const double mid = (lo + hi) / 2;
        (fermiHalf(mid) < u ? lo : hi) = mid;
    }
    return (lo + hi) / 2;
}

/// Silicon's ionization rates (van Overstraeten and de Man), 1/m at E V/m.
void siliconAlphas(double E, double* an, double* ap)
{
    *an = E > 1e3 ? 7.03e7 * std::exp(-1.231e8 / E) : 0;
    *ap = E > 1e3 ? (E <= 4e7 ? 1.582e8 * std::exp(-2.036e8 / E) : 6.71e7 * std::exp(-1.693e8 / E)) : 0;
}

/// A one-sided abrupt junction's ionization integrals at its highest field
/// \a Emax: its field falling straight to nought over W = εs Emax/(q N)
/// (electrons from the junction into the n side, holes back).
void triangleIntegrals(double Emax, double N, double* In, double* Ip)
{
    const int n = 20000;
    const double W = 11.7 * Eps0 * Emax / (Q * N);
    std::vector<double> an(n + 1), ap(n + 1);
    for (int i = 0; i <= n; ++i) siliconAlphas(Emax * (1 - double(i) / n), &an[std::size_t(i)], &ap[std::size_t(i)]);
    const double dx = W / n;
    // Electrons from x = 0 on; holes from W back.
    double K = 0, total = 0;
    for (int i = 1; i <= n; ++i) {
        const std::size_t a = std::size_t(i - 1), b = std::size_t(i);
        const double before = an[a] * std::exp(-K);
        K += 0.5 * ((an[a] - ap[a]) + (an[b] - ap[b])) * dx;
        total += 0.5 * (before + an[b] * std::exp(-K)) * dx;
    }
    *In = total;
    K = 0;
    total = 0;
    for (int i = n - 1; i >= 0; --i) {
        const std::size_t a = std::size_t(i + 1), b = std::size_t(i);
        const double before = ap[a] * std::exp(-K);
        K += 0.5 * ((ap[a] - an[a]) + (ap[b] - an[b])) * dx;
        total += 0.5 * (before + ap[b] * std::exp(-K)) * dx;
    }
    *Ip = total;
}

/// The depletion approximation's breakdown voltage of a one-sided abrupt
/// silicon junction (p⁺ 1e19 cm⁻³ on N, m⁻³): where its triangle's
/// electrons' integral reaches 1, the field's highest √(2 q N (V + Vbi -
/// 2 Vt)/εs).
double triangleBreakdown(double N)
{
    const double vt = 1.380649e-23 * 300 / Q, ni = 9.65e15, vbi = vt * std::log(1e25 * N / (ni * ni));
    double lo = 1, hi = 1000;
    for (int i = 0; i < 60; ++i) {
        const double V = (lo + hi) / 2, Emax = std::sqrt(2 * Q * N * (V + vbi - 2 * vt) / (11.7 * Eps0));
        double In = 0, Ip = 0;
        triangleIntegrals(Emax, N, &In, &Ip);
        (In < 1 ? lo : hi) = V;
    }
    return lo;
}

/// A bar of n-type silicon (1e17 cm⁻³, µ 0.14 m²/(V s)) \a L long, its ends
/// at 300 K, \a V across it, heating itself: the one-dimensional problem,
/// -k T'' = J² ρ(T), ρ = ρ300 (T/300 K)^2.5, V = J ∫ρ dx - T by finite
/// differences (Picard's in ρ(T)), J by the secant's on V. Its current
/// density (A/m²), its middle's temperature in \a Tmid.
/// The library's silicon's conductivity of heat, 130 W/(m K) (T/300 K)^-1.65:
/// the temperature at Kirchhoff's U = ∫ k(T)/k(300 K) dT from 300 K (its
/// -k(300 K) U'' = Q what -∇·(k ∇T) = Q is).
double kirchhoffTemperature(double U)
{
    const double a = 1 - 1.65;
    return 300 * std::pow(std::max(1 + a * U / 300, 1e-9), 1 / a);
}

double selfHeated(double L, double V, double* Tmid)
{
    const double k = 130, n = 1e23, mu = 0.14;
    const double rho0 = 1 / (Q * n * mu);
    const int m = 2000;
    const double h = L / m;
    auto voltage = [&](double J) {
        // (Kirchhoff's U, 0 at the ends: the conductivity's change with T.)
        std::vector<double> U(m + 1, 0.0), T(m + 1, 300.0);
        for (int it = 0; it < 200; ++it) {
            // -k (U[i-1] - 2U[i] + U[i+1])/h² = J² ρ(T[i]) (the Thomas algorithm).
            std::vector<double> a(m + 1, -1), b(m + 1, 2), c(m + 1, -1), d(m + 1, 0);
            for (int i = 1; i < m; ++i) d[i] = J * J * rho0 * std::pow(T[i] / 300, 2.5) * h * h / k;
            b[0] = b[m] = 1;
            c[0] = a[m] = 0;
            d[0] = d[m] = 0;
            for (int i = 1; i <= m; ++i) {
                const double w = a[i] / b[i - 1];
                b[i] -= w * c[i - 1];
                d[i] -= w * d[i - 1];
            }
            std::vector<double> next(m + 1);
            next[m] = d[m] / b[m];
            for (int i = m - 1; i >= 0; --i) next[i] = (d[i] - c[i] * next[i + 1]) / b[i];
            double change = 0;
            for (int i = 0; i <= m; ++i) {
                const double t = kirchhoffTemperature(next[i]);
                change = std::max(change, std::abs(t - T[i]));
                T[i] = t;
            }
            U = next;
            if (change < 1e-10) break;
        }
        double sum = 0;
        for (int i = 0; i < m; ++i) sum += 0.5 * (std::pow(T[i] / 300, 2.5) + std::pow(T[i + 1] / 300, 2.5)) * rho0 * h;
        return std::pair{J * sum, T[m / 2]};
    };
    double J0 = V / (rho0 * L), J1 = 0.9 * J0;
    double v0 = voltage(J0).first - V, v1 = voltage(J1).first - V;
    for (int it = 0; it < 50 && std::abs(v1) > 1e-12; ++it) {
        const double J2 = J1 - v1 * (J1 - J0) / (v1 - v0);
        J0 = J1;
        v0 = v1;
        J1 = J2;
        v1 = voltage(J1).first - V;
    }
    if (Tmid) *Tmid = voltage(J1).second;
    return J1;
}

/// Example \a name of the multiphysics examples, read as it is shipped.
Model exampleModel(const QString& name)
{
    const QString dir = QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/");
    QFile f(dir + name);
    if (!f.open(QIODevice::ReadOnly)) qFatal("no example %s", qPrintable(name));
    Model m = modelOf(f.readAll());
    m.fileName = dir + name;
    return m;
}

/// Every node of \a type in \a m given \a key's \a value.
void setAll(Model& m, const QString& type, const QString& key, const QJsonValue& value)
{
    std::function<void(Node&)> walk = [&](Node& n) {
        if (n.type == type) n.props.insert(key, value);
        for (Node& c : n.children) walk(c);
    };
    for (Node& n : m.root.children) walk(n);
}

/// \a m's sweeps over \a name alone, at \a values (\a unit).
void sweepOnly(Model& m, const QString& name, const QString& values, const QString& unit)
{
    QJsonArray rows;
    rows.append(QJsonArray{name, values, unit});
    setAll(m, QStringLiteral("sweep"), QStringLiteral("parameters"), rows);
}

} // namespace

class TestFemDevices : public QObject
{
    Q_OBJECT

private slots:
    void aSweepStartsFromTheLast()
    {
        // A sweep's next point starts from the last one's solution (its
        // semiconductor's values and contacts): from -10 V to -11 V in a few
        // steps, not from equilibrium in a dozen again - a solved field's
        // values, seven arrays by node, were compared with a fresh one's
        // room for its unknowns, and none was taken. A strip's right angles
        // across its boundaries (an edge's weight nought) are no edges left
        // out.
        const Run r = run(modelOf(diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), QString(),
                                        QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "-10, -11", "V"]]}, {"type": "stationary"})"),
                                        QStringLiteral("0.1"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.study.solutions.size()), 2);
        auto steps = [](const Solution& s) {
            static const QRegularExpression reached(QStringLiteral("reached in (\\d+) steps"));
            for (const QString& line : s.log)
                if (const QRegularExpressionMatch m = reached.match(line); m.hasMatch()) return m.captured(1).toInt();
            return 1;
        };
        const int first = steps(*r.study.solutions[0]), second = steps(*r.study.solutions[1]);
        qInfo("to -10 V from equilibrium in %d steps, then to -11 V in %d", first, second);
        QVERIFY(first >= 10);
        QVERIFY2(second <= 5, qPrintable(QString::number(second)));
        for (const auto& point : r.study.solutions)
            for (const QString& line : point->log) QVERIFY2(!line.contains(QLatin1String("not Delaunay")), qPrintable(line));
    }

    void aRightAngleIsNoEdgeLeftOut()
    {
        // An edge of a semiconductor's boundary with a right angle across it
        // weighs nought: no current along it, none left out. Its rounding -
        // -3e-17 of a cotangent on Linux's diode at 0.1 µm, and 11 of 18
        // meshes about that size here - was measured against the
        // cotangents alone, nought there too, and said "not Delaunay". A
        // node of the diode's mesh moved across from a boundary's edge:
        // to make the angle there 90° and 1e-12 rad nothing is said; to
        // make it 118° (its cotangent -0.6) the edge is left out, said.
        const Model m = modelOf(diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), QString(), QStringLiteral(R"({"type": "stationary"})"),
                                      QStringLiteral("0.1")));
        const auto ps = evaluateParameters(m);
        const GeometryBuild g = buildGeometry(m, *ps);
        QVERIFY(g.ok());
        const MeshBuild built = buildMesh(m, *ps, g.topology);
        QVERIFY2(built.mesh, qPrintable(built.error));
        const Mesh& base = *built.mesh;
        std::vector<char> onBoundary(base.nodes.size(), 0);
        for (const Mesh::Edge& e : base.edges) onBoundary[std::size_t(e.a)] = onBoundary[std::size_t(e.b)] = 1;
        auto cross = [](QPointF u, QPointF v) { return u.x() * v.y() - u.y() * v.x(); };
        // Each edge's cotangents opposite, summed (the box method's weight
        // over half the thickness).
        auto weights = [&](const Mesh& mesh) {
            std::map<std::pair<int, int>, double> w;
            for (const auto& t : mesh.triangles)
                for (int k = 0; k < 3; ++k) {
                    const int a = t[std::size_t(k)], b = t[std::size_t((k + 1) % 3)], o = t[std::size_t((k + 2) % 3)];
                    const QPointF u = mesh.nodes[std::size_t(a)] - mesh.nodes[std::size_t(o)], v = mesh.nodes[std::size_t(b)] - mesh.nodes[std::size_t(o)];
                    w[{std::min(a, b), std::max(a, b)}] += (u.x() * v.x() + u.y() * v.y()) / std::abs(cross(u, v));
                }
            return w;
        };
        // The mesh with the node across a boundary's edge moved to depth
        // f times the edge's half length from its middle: one whose other
        // edges stay Delaunay and triangles turned as they were.
        auto moved = [&](double f, std::pair<int, int>* target) -> std::shared_ptr<Mesh> {
            for (const Mesh::Edge& e : base.edges) {
                const int t = e.left >= 0 ? e.left : e.right;
                if (t < 0 || (e.left >= 0 && e.right >= 0)) continue;
                const auto& tri = base.triangles[std::size_t(t)];
                int o = -1;
                for (int c : tri)
                    if (c != e.a && c != e.b) o = c;
                if (o < 0 || onBoundary[std::size_t(o)]) continue;
                const QPointF a = base.nodes[std::size_t(e.a)], b = base.nodes[std::size_t(e.b)], mid = (a + b) / 2;
                const double half = std::hypot(b.x() - a.x(), b.y() - a.y()) / 2;
                QPointF nrm(-(b.y() - a.y()) / (2 * half), (b.x() - a.x()) / (2 * half));
                const QPointF to = base.nodes[std::size_t(o)] - mid;
                if (to.x() * nrm.x() + to.y() * nrm.y() < 0) nrm = -nrm;
                auto mesh = std::make_shared<Mesh>(base);
                mesh->nodes[std::size_t(o)] = mid + nrm * (half * f);
                bool fine = true;
                for (std::size_t k = 0; k < base.triangles.size() && fine; ++k) {
                    const auto& v = base.triangles[k];
                    const double before = cross(base.nodes[std::size_t(v[1])] - base.nodes[std::size_t(v[0])], base.nodes[std::size_t(v[2])] - base.nodes[std::size_t(v[0])]);
                    const double after = cross(mesh->nodes[std::size_t(v[1])] - mesh->nodes[std::size_t(v[0])], mesh->nodes[std::size_t(v[2])] - mesh->nodes[std::size_t(v[0])]);
                    fine = before * after > 0;
                }
                const std::pair<int, int> key(std::min(e.a, e.b), std::max(e.a, e.b));
                for (const auto& [edge, w] : weights(*mesh))
                    if (edge != key && w < -1e-9) fine = false;
                if (!fine) continue;
                *target = key;
                return mesh;
            }
            return nullptr;
        };
        for (const double f : {1 - 1e-12, 0.6}) {
            std::pair<int, int> key;
            const std::shared_ptr<Mesh> mesh = moved(f, &key);
            QVERIFY2(mesh, "no node to move");
            const double w = weights(*mesh)[key];
            const StudyResult r = solveStudy(m, ps, mesh, QString());
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QString said;
            for (const QString& line : r.solution->log)
                if (line.contains(QLatin1String("not Delaunay"))) said = line;
            qInfo("the angle across (%g, %g)-(%g, %g) %.12f°, its cotangent %.3g: %s", mesh->nodes[std::size_t(key.first)].x(), mesh->nodes[std::size_t(key.first)].y(),
                  mesh->nodes[std::size_t(key.second)].x(), mesh->nodes[std::size_t(key.second)].y(), std::atan2(1, w) * 180 / M_PI, w,
                  said.isEmpty() ? "nothing said" : qPrintable(said));
            QVERIFY(w < 0);
            if (f > 0.9) QVERIFY2(said.isEmpty(), qPrintable(said));
            else QVERIFY2(said.contains(QLatin1String(": 1 of ")), qPrintable(said));
        }
    }

    void aHeterojunctionsNodesWhateverTheirOrder()
    {
        // A node between two semiconductors takes the narrower gap's medium,
        // between equal gaps the lower domain's, whatever the order of its
        // triangles: a silicon-germanium diode's current - its germanium in
        // two domains, 1 ns lifetimes in its first 0.1 µm, germanium's own
        // beyond - the same on its mesh with its triangles reversed, and by
        // domain one way and the other (to 1e-9). The first triangle's
        // medium, as it was, made the interface's nodes now silicon, now
        // germanium as the mesh had them - a photodiode's step on CI's Linux
        // mesh with a slow part of 4.5 %.
        const QString json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "parameters": [{"name": "Va", "expression": "0.3[V]"}],
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "label": "si", "size": ["1", "0.2"]},
                         {"type": "rectangle", "label": "ge", "position": ["1", "0"], "size": ["0.1", "0.2"]},
                         {"type": "rectangle", "label": "ge2", "position": ["1.1", "0"], "size": ["0.9", "0.2"]}],
            "materials": [{"material": "Silicon", "selection": {"only": ["si"]}}, {"material": "Germanium", "selection": {"only": ["ge", "ge2"]}}],
            "physics": [{"type": "semiconductor", "tag": "semi", "features": [
              {"type": "doping", "dopant": "acceptor", "N0": "1e17[1/cm^3]", "selection": {"only": ["si"]}},
              {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"only": ["ge", "ge2"]}},
              {"type": "srh", "source": "user", "taun": "1[ns]", "taup": "1[ns]", "selection": {"only": ["ge"]}},
              {"type": "srh", "selection": {"only": ["si", "ge2"]}},
              {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["si"], "side": "left"}},
              {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["ge2"], "side": "right"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.05"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json");
        const Model m = modelOf(json.toUtf8());
        const auto ps = evaluateParameters(m);
        const GeometryBuild g = buildGeometry(m, *ps);
        QVERIFY(g.ok());
        const MeshBuild built = buildMesh(m, *ps, g.topology);
        QVERIFY2(built.mesh, qPrintable(built.error));
        const int nt = int(built.mesh->triangles.size());
        // The mesh with its triangles in another order (order[k]: the k-th's old index).
        auto reordered = [&](const std::vector<int>& order) {
            auto mesh = std::make_shared<Mesh>(*built.mesh);
            std::vector<int> to(static_cast<std::size_t>(nt));
            for (int k = 0; k < nt; ++k) {
                mesh->triangles[std::size_t(k)] = built.mesh->triangles[std::size_t(order[std::size_t(k)])];
                mesh->domain[std::size_t(k)] = built.mesh->domain[std::size_t(order[std::size_t(k)])];
                to[std::size_t(order[std::size_t(k)])] = k;
            }
            for (Mesh::Edge& e : mesh->edges) {
                if (e.left >= 0) e.left = to[std::size_t(e.left)];
                if (e.right >= 0) e.right = to[std::size_t(e.right)];
            }
            return mesh;
        };
        // Reversed; and by domain, one way and the other (the two
        // germaniums' nodes between them each taking the first triangle's
        // otherwise).
        std::vector<int> back(static_cast<std::size_t>(nt));
        for (int k = 0; k < nt; ++k) back[std::size_t(k)] = nt - 1 - k;
        std::vector<int> up = back;
        std::stable_sort(up.begin(), up.end(), [&](int a, int b) { return built.mesh->domain[std::size_t(a)] < built.mesh->domain[std::size_t(b)]; });
        std::vector<int> down = up;
        std::stable_sort(down.begin(), down.end(), [&](int a, int b) { return built.mesh->domain[std::size_t(a)] > built.mesh->domain[std::size_t(b)]; });
        const std::shared_ptr<const Mesh> meshes[] = {built.mesh, reordered(back), reordered(up), reordered(down)};
        // (Its interface's nodes.)
        std::map<int, std::set<int>> domains;
        for (int t = 0; t < nt; ++t)
            for (int v : built.mesh->triangles[std::size_t(t)]) domains[v].insert(built.mesh->domain[std::size_t(t)]);
        int between = 0;
        for (const auto& [node, ds] : domains) between += ds.size() > 1;
        double I[4];
        for (int k = 0; k < 4; ++k) {
            const StudyResult r = solveStudy(m, ps, meshes[k], QString());
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            I[k] = global(*r.solution, QStringLiteral("semi.I_k"));
        }
        qInfo("Si/Ge diode at 0.3 V, %d nodes between two domains: %.12g A; its triangles reversed %.12g A, by domain %.12g and %.12g A", between, I[0], I[1],
              I[2], I[3]);
        QVERIFY(between > 3);
        for (int k = 1; k < 4; ++k)
            QVERIFY2(std::abs(I[k] / I[0] - 1) < 1e-9, qPrintable(QStringLiteral("%1 %2 (%3)").arg(I[0], 0, 'g', 12).arg(I[k], 0, 'g', 12).arg(k)));
        // Each of those nodes germanium's: at rest (0 V) Vt ln n - V, its
        // electrons' band potential (the quasi-Fermi level nought), the
        // germanium's at each, not the silicon's.
        const Model rest = modelOf(QString(json).replace(QLatin1String("0.3[V]"), QLatin1String("0[V]")).toUtf8());
        const StudyResult r0 = solveStudy(rest, evaluateParameters(rest), built.mesh, QString());
        QVERIFY2(r0.error.isEmpty(), qPrintable(r0.error));
        QCOMPARE(global(*r0.solution, QStringLiteral("semi.V_a")), 0.0);
        const std::vector<double>& v = r0.solution->fields()[std::size_t(r0.solution->fieldIndex(QStringLiteral("semi")))].values;
        const std::size_t N = built.mesh->nodes.size();
        const double Vt = 1.380649e-23 * 300 / Q;
        auto band = [&](std::size_t i) { return Vt * std::log(v[N + i]) - v[i]; };
        auto nearest = [&](QPointF p) {
            std::size_t best = 0;
            for (std::size_t i = 1; i < N; ++i)
                if (std::hypot(built.mesh->nodes[i].x() - p.x(), built.mesh->nodes[i].y() - p.y())
                    < std::hypot(built.mesh->nodes[best].x() - p.x(), built.mesh->nodes[best].y() - p.y()))
                    best = i;
            return best;
        };
        const double ge = band(nearest({1.5, 0.1})), si = band(nearest({0.5, 0.1}));
        qInfo("at rest Vt ln n - V: germanium %.9f V, silicon %.9f V", ge, si);
        QVERIFY2(std::abs(ge - si) > 0.01, qPrintable(QStringLiteral("%1 %2").arg(ge).arg(si)));
        // (The silicon's domain: its triangles' left of the germanium.)
        const int siDomain = built.mesh->domain[std::size_t(std::find_if(built.mesh->triangles.begin(), built.mesh->triangles.end(), [&](const auto& t) {
                                                         return built.mesh->nodes[std::size_t(t[0])].x() < 0.9999 && built.mesh->nodes[std::size_t(t[1])].x() < 0.9999
                                                                && built.mesh->nodes[std::size_t(t[2])].x() < 0.9999;
                                                     }) - built.mesh->triangles.begin())];
        int checked = 0;
        for (const auto& [node, ds] : domains)
            if (ds.size() > 1 && ds.count(siDomain)) {
                ++checked;
                const double here = band(std::size_t(node));
                QVERIFY2(std::abs(here - ge) < 1e-6, qPrintable(QStringLiteral("%1 V at (%2, %3): germanium's %4, silicon's %5")
                                                                    .arg(here, 0, 'f', 9)
                                                                    .arg(built.mesh->nodes[std::size_t(node)].x())
                                                                    .arg(built.mesh->nodes[std::size_t(node)].y())
                                                                    .arg(ge, 0, 'f', 9)
                                                                    .arg(si, 0, 'f', 9)));
            }
        QVERIFY(checked > 3);
    }

    void aJunctionsBreakdown()
    {
        // An abrupt one-sided silicon junction breaks down where the
        // ionization integral along its field reaches 1 - silicon's α's (van
        // Overstraeten and de Man's), the line through the highest field.
        // Its breakdown the depletion approximation's - the field falling
        // straight from its highest, the triangle's integrals - to 2 %; the
        // two integrals reach 1 together (a breakdown is one). Against Sze
        // and Gibbons' universal
        // BV ≈ 60 (Eg/1.1 eV)^1.5 (N/1e16 cm⁻³)^-0.75 V - 61.6 V at 1e16,
        // 11.0 V at 1e17 -, fitted to older α's (Lee's): these α's give 16 %
        // less at 1e16, 26 % more at 1e17 (the same integrals of the
        // triangle find 51.7 and 13.9 V); within 30 %.
        const bool slow = slowBuild();
        struct Case {
            const char* N;
            const char* L;
            const char* volts;
            double sze;
            const char* hmax;
        };
        // (Its points about the breakdown; a sanitized build's mesh coarser.)
        const Case cases[] = {{"1e16[1/cm^3]", "4", "-46, -50, -54, -58", 61.6, slow ? "0.1" : "0.05"},
                              {"1e17[1/cm^3]", "1", "-12, -13, -14, -15", 11.0, slow ? "0.04" : "0.02"},
                              {"1e16[1/cm^3]", "4", "-46, -50, -54, -58", 61.6, "0.25"}};
        for (const Case& c : cases) {
            const QString ii = QStringLiteral(R"(, {"type": "impact", "currents": false, "selection": {"all": true}})");
            const QString steps = QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "%1", "V"]]}, {"type": "stationary"})").arg(QLatin1String(c.volts));
            const Run r = run(modelOf(diode(QLatin1String(c.N), QLatin1String(c.L), ii, steps, QLatin1String(c.hmax))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            std::vector<double> V, In, Ip;
            QStringList said;
            const double N = QString::fromLatin1(c.N).section(QLatin1Char('['), 0, 0).toDouble() * 1e6;
            for (const auto& point : r.study.solutions) {
                V.push_back(global(*point, QStringLiteral("semi.V_a")));
                In.push_back(global(*point, QStringLiteral("semi.In")));
                Ip.push_back(global(*point, QStringLiteral("semi.Ip")));
                said << QStringLiteral("%1 V: In %2, Ip %3, Emax %4 kV/cm over %5 µm")
                            .arg(V.back())
                            .arg(In.back(), 0, 'f', 4)
                            .arg(Ip.back(), 0, 'f', 4)
                            .arg(global(*point, QStringLiteral("semi.Emax")) / 1e5, 0, 'f', 1)
                            .arg(global(*point, QStringLiteral("semi.Lion")) * 1e6, 0, 'f', 2);
            }
            qInfo("%s: %s", c.N, qPrintable(said.join(QLatin1String("; "))));
            // Where In reaches 1 (in its logarithm, between the points).
            double BV = NAN, IpThere = NAN;
            for (std::size_t k = 1; k < V.size(); ++k)
                if (In[k - 1] < 1 && In[k] >= 1) {
                    const double f = (0 - std::log(In[k - 1])) / (std::log(In[k]) - std::log(In[k - 1]));
                    BV = -(V[k - 1] + f * (V[k] - V[k - 1]));
                    IpThere = std::exp(std::log(Ip[k - 1]) + f * (std::log(Ip[k]) - std::log(Ip[k - 1])));
                }
            const double analytic = triangleBreakdown(N);
            qInfo("%s: breakdown at %.2f V (the depletion approximation's %.2f; Sze and Gibbons' %.1f: %+.0f %%), Ip there %.4f", c.N, BV, analytic,
                  c.sze, 100 * (BV / c.sze - 1), IpThere);
            QVERIFY2(std::abs(BV / analytic - 1) < (slow ? 0.04 : 0.02), qPrintable(QString::number(BV / analytic)));
            QVERIFY2(std::abs(BV / c.sze - 1) < 0.3, qPrintable(QString::number(BV)));
            QVERIFY2(std::abs(IpThere - 1) < 0.02, qPrintable(QString::number(IpThere)));
        }
    }

    void anAvalancheGain()
    {
        // Light in the junction's n side, beyond its depletion: its holes
        // enter the field at its n end - the photocurrent multiplied as the
        // holes' integral says, 1/(1 - Ip), the ionization's pairs in the
        // currents (an APD's gain); without them, as it is. Lifetimes long
        // (1 µs): the light's holes reach the field or the cathode alike.
        // (A sanitized build: one voltage, a coarser mesh.)
        const bool slow = slowBuild();
        const QString hmax = slow ? QStringLiteral("0.12") : QStringLiteral("0.05");
        const QString light = QStringLiteral(R"x(, {"type": "generation", "G": "G0*(x > 3.1[um])*(x < 3.6[um])", "selection": {"all": true}},
          {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "selection": {"all": true}})x");
        QStringList said;
        const std::vector<const char*> biases = slow ? std::vector<const char*>{"-48"} : std::vector<const char*>{"-46", "-48"};
        for (const char* volts : biases) {
            double photo[2] = {0, 0}, Mp = NAN, Mion = NAN;
            for (int on = 0; on < 2; ++on) {
                const QString ii = QStringLiteral(R"(, {"type": "impact", "currents": %1, "selection": {"all": true}})").arg(on ? QStringLiteral("true") : QStringLiteral("false"));
                QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), ii + light,
                                        QStringLiteral(R"x({"type": "sweep", "parameters": [["G0", "0, 1e25", "1/(m^3*s)"]]}, {"type": "stationary"})x"), hmax);
                json.replace(R"("parameters": [{"name": "Va", "expression": "0[V]"}])",
                             QStringLiteral(R"x("parameters": [{"name": "Va", "expression": "%1[V]"}, {"name": "G0", "expression": "0[1/(m^3*s)]"}])x").arg(QLatin1String(volts)).toUtf8());
                const Run r = run(modelOf(json));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                QCOMPARE(int(r.study.solutions.size()), 2);
                const double dark = global(*r.study.solutions.front(), QStringLiteral("semi.I_k")), lit = global(*r.study.solutions.back(), QStringLiteral("semi.I_k"));
                photo[on] = lit - dark;
                if (!on) Mp = global(*r.study.solutions.back(), QStringLiteral("semi.Mp"));
                if (on) {
                    // Its multiplication from its own equations, 1 + Iion/Igen
                    // - the pairs of impact ionization against those made
                    // otherwise, the light's and the dark's -, the gain; and
                    // its pairs semi.Gion, q ∫ of which is Iion.
                    const Solution& s = *r.study.solutions.back();
                    Mion = global(s, QStringLiteral("semi.Mion"));
                    Node in;
                    in.type = QStringLiteral("integral");
                    in.props.insert(QStringLiteral("expression"), QStringLiteral("1.602176634e-19[C]*semi.Gion*1[m]"));
                    in.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
                    const DerivedResult d = evaluateDerived(s, in);
                    QVERIFY(!d.values.isEmpty());
                    const double Iion = global(s, QStringLiteral("semi.Iion"));
                    QVERIFY2(std::abs(d.values.front().value / Iion - 1) < 1e-9, qPrintable(QStringLiteral("%1 %2").arg(d.values.front().value).arg(Iion)));
                }
            }
            const double M = photo[1] / photo[0];
            // (Of all the pairs: the light's that reach the field multiplied,
            // M times - a share of them, its photocurrent unmultiplied over q
            // G0 of its 0.5 by 0.2 µm -, the others not: 1 + (M - 1) share.)
            const double share = photo[0] / (Q * 1e25 * 0.5e-6 * 0.2e-6);
            QVERIFY2(std::abs(Mion / (1 + (M - 1) * share) - 1) < 0.03, qPrintable(QStringLiteral("Mion %1, M %2, share %3").arg(Mion).arg(M).arg(share)));
            said << QStringLiteral("%1 V: photocurrent %2 A, multiplied %3 A - %4 times (1/(1 - Ip) %5; 1 - 1/M %6, Ip %7; Mion %8)")
                        .arg(QLatin1String(volts))
                        .arg(photo[0], 0, 'g', 5)
                        .arg(photo[1], 0, 'g', 5)
                        .arg(M, 0, 'f', 3)
                        .arg(Mp, 0, 'f', 3)
                        .arg(1 - 1 / M, 0, 'f', 4)
                        .arg(1 - 1 / Mp, 0, 'f', 4)
                        .arg(Mion, 0, 'f', 3);
            // (Near breakdown M = 1/(1 - Ip) magnifies: 1 % in Ip is 6 % in M
            // at 6. The ionization's probability, 1 - 1/M, to 2 %.)
            QVERIFY2(Mp > 1.5 && std::abs((1 - 1 / M) / (1 - 1 / Mp) - 1) < (slow ? 0.04 : 0.02), qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("avalanche: %s", qPrintable(said.join(QLatin1String("; "))));
        // Beyond breakdown (51.7 V): no solution - an error, not a study
        // gone on with nothing solved (a failure at rest was said as a
        // warning: its words "did not converge").
        QByteArray beyond = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), QStringLiteral(R"(, {"type": "impact", "selection": {"all": true}})"),
                                  QStringLiteral(R"({"type": "stationary"})"), hmax);
        beyond.replace(R"({"name": "Va", "expression": "0[V]"})", R"({"name": "Va", "expression": "-60[V]"})");
        const Run broken = run(modelOf(beyond));
        QVERIFY2(broken.error.contains(QLatin1String("no solution found")), qPrintable(broken.error));
    }

    // A study run with its progress told, each text kept; \a stop: the
    // text at which it answers false (cancels), empty: never.
    static StudyRun toldRun(const Model& model, QStringList* told, const QString& stop = {})
    {
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(model);
        const GeometryBuild g = buildGeometry(model, *ps);
        if (!g.ok()) {
            StudyRun r;
            r.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
            return r;
        }
        return runStudy(model, ps, g.topology, nullptr, QString(), [told, stop](double, const QString& w) {
            told->append(w);
            return stop.isEmpty() || !w.contains(stop);
        });
    }

    void aWalkStartsOnTheLine()
    {
        // The way to the contacts' voltages starts each step on the line of
        // the last two solutions - the potential on it, the carriers on
        // their logarithms' (a junction's go as e^(V/Vt)) -, a sweep's next
        // point on its last step's line, and tells where it is: its point,
        // its contact's voltage, its step, Newton's step and residual (the
        // Lumerical APD's review: "Solving Stationary" alone; zeroth-order
        // steps, 80 of them to -0.5 V, 1270 and 2519 s at its breakdown).
        // An avalanche diode (51.7 V) toward its breakdown, -40 to -51 V:
        // from the solution alone 1367 of Newton's steps to -40 V; each
        // point from the last's solution but on the line within it 74, 45
        // and 163 to -48, -50 and -51 V; on the lines 250, 96, 31, 50 and
        // none (one step) - since 19 October 223, 30, 15, 10 and
        // none: the second point on the first's line (its walk solved
        // again handed on a line of nought, 96), Newton's method no longer
        // cycling near breakdown (A1, A2: CI's mesh 227, 101, 69, 86, 76).
        // (A sanitized build: a coarser mesh.)
        const QString hmax = slowBuild() ? QStringLiteral("0.1") : QStringLiteral("0.05");
        QStringList told;
        const StudyRun r = toldRun(modelOf(diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"),
                                                 QStringLiteral(R"(, {"type": "impact", "selection": {"all": true}},
                                                                   {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "selection": {"all": true}})"),
                                                 QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "-40, -45, -48, -50, -51", "V"]]}, {"type": "stationary"})"),
                                                 hmax)),
                                   &told);
        QVERIFY2(r.ok(), qPrintable(r.error));
        QVERIFY2(r.solutions.size() == 5, qPrintable(r.stopped));
        // Each point's Newton's steps on its way (none said: one step).
        static const QRegularExpression reached(QStringLiteral("reached in \\d+ steps \\((\\d+) of Newton's"));
        std::vector<int> newton;
        for (const auto& point : r.solutions) {
            int n = 0;
            for (const QString& line : point->log)
                if (const QRegularExpressionMatch m = reached.match(line); m.hasMatch()) n = m.captured(1).toInt();
            newton.push_back(n);
        }
        qInfo("toward breakdown, Newton's steps on the way to each point: %d, %d, %d, %d, %d", newton[0], newton[1], newton[2], newton[3], newton[4]);
        // (On a sanitized build's coarser mesh 214, 25, 14, 8 and none - on
        // meshes of 0.09 to 0.11 µm 212 to 215, 25, 14 or 15, 8 to 10 -;
        // before 19 October 228, 48, 20, 21: from the solution
        // alone 480 to -40 V, from the last point's 43, 36 and 28 to -48,
        // -50 and -51 V.)
        const int first = slowBuild() ? 350 : 800;
        QVERIFY2(newton[0] < first, qPrintable(QString::number(newton[0])));
        QVERIFY2(newton[1] < (slowBuild() ? 40 : 45), qPrintable(QString::number(newton[1])));
        QVERIFY2(newton[2] + newton[3] + newton[4] < 60, qPrintable(QStringLiteral("%1 %2 %3").arg(newton[2]).arg(newton[3]).arg(newton[4])));
        // (The second point's first step on the first's line - its last
        // step's length four times, 1 V at most: the first point's walk,
        // solved again at its end, handed on a line of nought, the second's
        // first step 100 mV as from nothing.)
        const QStringList second = told.filter(QStringLiteral("(point 2 of 5)")).filter(QStringLiteral("(step 1, "));
        QVERIFY2(!second.isEmpty() && !second.front().contains(QLatin1String("(step 1, 100 mV)")), qPrintable(second.join(QLatin1Char('\n'))));
        // (Each point's walk's last line let go once the next has taken it:
        // the last's alone kept - every point kept one, 43 % more memory a
        // point.)
        for (std::size_t k = 0; k < r.solutions.size(); ++k)
            for (const Field& f : r.solutions[k]->fields())
                if (f.type == QLatin1String("semiconductor"))
                    QVERIFY2(bool(f.walkedFrom) == (k + 1 == r.solutions.size()), qPrintable(QString::number(k)));
        // Told as it went.
        bool where = false;
        for (const QString& w : told)
            where = where || (w.startsWith(QLatin1String("Va = -48 V (point 3 of 5): ")) && w.contains(QLatin1String(" - a at "))
                              && w.contains(QLatin1String(" of -48 V (step ")) && w.contains(QLatin1String("; Newton's step "))
                              && w.contains(QLatin1String(", its residual ")));
        QVERIFY2(where, qPrintable(told.filter(QStringLiteral("point 3 of 5")).join(QLatin1String("\n"))));
        // Without recombination, walked to -40 V and solved there again (its
        // step's own solve, as its setup walked it): its equations met
        // already, no step - Newton's from where it was took its forty and
        // failed, its own rounding some 1e-6 of the flows.
        QByteArray bare = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), QStringLiteral(R"(, {"type": "impact", "selection": {"all": true}})"),
                                QStringLiteral(R"({"type": "stationary"})"), hmax);
        bare.replace(R"({"name": "Va", "expression": "0[V]"})", R"({"name": "Va", "expression": "-40[V]"})");
        const Run solved = run(modelOf(bare));
        QVERIFY2(solved.error.isEmpty(), qPrintable(solved.error));
    }

    void aSweepStoppedKeepsItsPoints()
    {
        // A sweep cancelled, or a point of it without a solution, keeps the
        // points before, says where and why (the Lumerical APD's review: a
        // Cancel at -9.5 V lost the 20 points of 42 minutes before it).
        const QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("Ln"), QString(),
                                      QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "-1, -2, -3", "V"]]}, {"type": "stationary"})"),
                                      QStringLiteral("0.2"))
                                    .replace(R"("parameters": [{"name": "Va", "expression": "0[V]"}])",
                                             R"("parameters": [{"name": "Va", "expression": "0[V]"}, {"name": "Ln", "expression": "4"}])");
        QStringList told;
        const StudyRun cancelled = toldRun(modelOf(json), &told, QStringLiteral("(point 3 of 3)"));
        QVERIFY2(cancelled.ok(), qPrintable(cancelled.error));
        QCOMPARE(int(cancelled.solutions.size()), 2);
        QVERIFY2(cancelled.stopped.contains(QLatin1String("stopped at Va = -3 V (point 3 of 3): cancelled - its 2 points before kept")),
                 qPrintable(cancelled.stopped));
        QCOMPARE(global(*cancelled.solutions.back(), QStringLiteral("semi.V_a")), -2.0);
        // At its first point: nothing kept, an error as it was.
        told.clear();
        const StudyRun first = toldRun(modelOf(json), &told, QStringLiteral("(point 1 of 3)"));
        QVERIFY(!first.ok() && first.error.contains(QLatin1String("cancelled")) && first.stopped.isEmpty());
        // A point whose geometry is not made: the points before kept.
        QByteArray shaped = json;
        shaped.replace(R"(["Va", "-1, -2, -3", "V"])", R"(["Ln", "4, 3, -1", ""])");
        told.clear();
        const StudyRun broken = toldRun(modelOf(shaped), &told);
        QVERIFY2(broken.ok(), qPrintable(broken.error));
        QCOMPARE(int(broken.solutions.size()), 2);
        QVERIFY2(broken.stopped.contains(QLatin1String("(point 3 of 3): the geometry")) && broken.stopped.contains(QLatin1String("its 2 points before kept")),
                 qPrintable(broken.stopped));
    }

    void theMostOfTheFieldLines()
    {
        // The ionization integrals, the most of the field lines' from every
        // corner where it ionizes a thousandth of its most or more: two
        // junctions side by side (a gap between, not solved), one 1e16 cm⁻³
        // and 4 µm (silicon's α's), one 1e17 cm⁻³ of 0.1 µm, punched
        // through - its field and its α the highest, its line short, its In
        // some 0.4. The integrals the long one's, as it has them alone, and
        // where (the Lumerical APD's review: the line through the highest
        // field misses the path that breaks down).
        auto pair = [](bool both) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "parameters": [{"name": "Va", "expression": "-46[V]"}],
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "label": "pB", "position": ["-0.5", "0"], "size": ["0.5", "0.2"]},
                             {"type": "rectangle", "label": "nB", "position": ["0", "0"], "size": ["4", "0.2"]}%1],
                "materials": [{"material": "Silicon", "selection": {"all": true}}%2],
                "physics": [{"type": "semiconductor", "tag": "semi", "selection": {"only": ["pB", "nB"%7]}, "features": [
                  {"type": "doping", "dopant": "acceptor", "N0": "1e19[1/cm^3]", "selection": {"only": ["pB"%3]}},
                  {"type": "doping", "dopant": "donor", "N0": "1e16[1/cm^3]", "selection": {"only": ["nB"]}}%4,
                  {"type": "impact", "currents": false, "selection": {"only": ["pB", "nB"]}}%5,
                  {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["pB"%3], "side": "left"}},
                  {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["nB"%6], "side": "right"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "%8"}}],
              "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                .arg(both ? QStringLiteral(R"(, {"type": "rectangle", "label": "gap", "position": ["-0.5", "0.2"], "size": ["4.5", "0.2"]},
                                              {"type": "rectangle", "label": "pA", "position": ["-0.5", "0.4"], "size": ["0.5", "0.2"]},
                                              {"type": "rectangle", "label": "nA", "position": ["0", "0.4"], "size": ["0.1", "0.2"]})")
                            : QString(),
                     both ? QStringLiteral(R"(, {"material": "Silicon dioxide", "selection": {"only": ["gap"]}})") : QString(),
                     both ? QStringLiteral(R"(, "pA")") : QString(),
                     both ? QStringLiteral(R"(, {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"only": ["nA"]}})") : QString(),
                     both ? QStringLiteral(R"(, {"type": "impact", "currents": false, "model": "user", "an": "5e4[1/cm]", "bn": "1.231e6[V/cm]",
                                              "ap": "5e4[1/cm]", "bp": "1.231e6[V/cm]", "an2": "5e4[1/cm]", "bn2": "1.231e6[V/cm]", "ap2": "5e4[1/cm]",
                                              "bp2": "1.231e6[V/cm]", "selection": {"only": ["pA", "nA"]}})")
                          : QString(),
                     both ? QStringLiteral(R"(, "nA")") : QString(), both ? QStringLiteral(R"(, "pA", "nA")") : QString(),
                     slowBuild() ? QStringLiteral("0.1") : QStringLiteral("0.05"))   // (a sanitized build: coarser)
                .toUtf8();
        };
        const Run alone = run(modelOf(pair(false))), both = run(modelOf(pair(true)));
        QVERIFY2(alone.error.isEmpty() && both.error.isEmpty(), qPrintable(alone.error + both.error));
        const double In = global(*both.solution, QStringLiteral("semi.In")), Ip = global(*both.solution, QStringLiteral("semi.Ip"));
        const double InB = global(*alone.solution, QStringLiteral("semi.In")), IpB = global(*alone.solution, QStringLiteral("semi.Ip"));
        const double y = global(*both.solution, QStringLiteral("semi.yion")), Emax = global(*both.solution, QStringLiteral("semi.Emax"));
        qInfo("the most of the lines: In %.5f, Ip %.5f at y %.3g µm (the 1e16 junction alone: %.5f, %.5f); Emax %.4g MV/m (alone %.4g)", In, Ip, y * 1e6, InB,
              IpB, Emax / 1e6, global(*alone.solution, QStringLiteral("semi.Emax")) / 1e6);
        QVERIFY(Emax > 1.5 * global(*alone.solution, QStringLiteral("semi.Emax")));   // (the highest field the other's)
        QVERIFY2(InB > 0.3 && std::abs(In / InB - 1) < 1e-2 && std::abs(Ip / IpB - 1) < 1e-2, qPrintable(QStringLiteral("%1 %2").arg(In).arg(InB)));
        QVERIFY2(y >= 0 && y <= 0.2e-6, qPrintable(QString::number(y)));
    }

    void ionizationsDrivingField()
    {
        // Impact ionization driven by the field, each carrier's quasi-Fermi
        // gradient or the field along each carrier's current, by a steep
        // contact layer at rest: a p⁺⁺ Gaussian of 6.6 nm (the Lumerical
        // APD's p⁺⁺ Ge, its review), its field some 2e5 V/cm with no current
        // - germanium's α's (Selberherr's) there. Reversed and lit, its
        // current some 10 µA: the field makes pairs in that layer; the
        // quasi-Fermi gradient, all but flat there, a thousandth as many;
        // nor the field along the current, its holes' drift and diffusion
        // there balanced to some 1e-9. Dark, 3 nA: none of them - the
        // holes' current in the layer some 1e-13 of their drift and
        // diffusion, no more than their rounding (the field's pairs there,
        // that rounding's, a thousandth of all of them before 19 October).
        auto apd = [](const char* driving, bool lit) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "parameters": [{"name": "Va", "expression": "%4[V]"}],
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "label": "cap", "position": ["-0.55", "0"], "size": ["0.05", "0.02"]},
                             {"type": "rectangle", "label": "pplus", "position": ["-0.5", "0"], "size": ["0.5", "0.02"]},
                             {"type": "rectangle", "label": "nside", "position": ["0", "0"], "size": ["%5", "0.02"]}],
                "materials": [{"material": "Silicon", "selection": {"all": true}}],
                "physics": [{"type": "semiconductor", "tag": "semi", "features": [
                  {"type": "doping", "dopant": "acceptor", "N0": "1e18[1/cm^3]", "selection": {"only": ["cap", "pplus"]}},
                  {"type": "doping", "dopant": "acceptor", "profile": "expression", "N": "1e20[1/cm^3]*exp(-((x/1[um] + 0.55)/0.0066)^2)", "selection": {"only": ["cap"]}},
                  {"type": "doping", "dopant": "donor", "N0": "3e16[1/cm^3]", "selection": {"only": ["nside"]}},
                  {"type": "srh", "source": "user", "taun": "1[ns]", "taup": "1[ns]", "selection": {"all": true}}%6,
                  {"type": "impact", "model": "user", "driving": "%1", "an": "1.55e7[1/cm]", "bn": "1.557e6[V/cm]", "ap": "2.15e5[1/cm]", "bp": "7.1e5[V/cm]",
                   "an2": "1.55e7[1/cm]", "bn2": "1.557e6[V/cm]", "ap2": "2.15e5[1/cm]", "bp2": "7.1e5[V/cm]", "selection": {"all": true}},
                  {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["cap"], "side": "left"}},
                  {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["nside"], "side": "right"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "%2", "features": [{"type": "size", "level": "domain", "hmax": "%3", "selection": {"only": ["cap"]}}]}}],
              "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                .arg(QLatin1String(driving))
                .arg(slowBuild() ? QStringLiteral("0.04") : QStringLiteral("0.02"), slowBuild() ? QStringLiteral("0.002") : QStringLiteral("0.001"),
                     slowBuild() ? QStringLiteral("-1") : QStringLiteral("-3"), slowBuild() ? QStringLiteral("1") : QStringLiteral("2"))
                .arg(lit ? QStringLiteral(R"(, {"type": "generation", "G": "3e27[1/(m^3*s)]", "selection": {"only": ["nside"]}})") : QString())
                .toUtf8();
            // (0.02 µm high: along x alone - 0.1 took a sanitized build past
            // its 300 s; there, coarser, at -1 V, its n side 1 µm.)
        };
        auto inCap = [](const Solution& s) {
            Node in;
            in.type = QStringLiteral("integral");
            in.props.insert(QStringLiteral("expression"), QStringLiteral("1.602176634e-19[C]*semi.Gion*1[m]"));
            in.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("cap")}}});
            const DerivedResult d = evaluateDerived(s, in);
            return d.values.isEmpty() ? NAN : d.values.front().value;
        };
        double caps[2][3], ions[2][3], Is[2][3];
        const char* drivings[3] = {"field", "fermi", "current"};
        // (Lit on an optimized build alone: under the sanitizers its three
        // solves took it past 300 s - the Release jobs solve them.)
        const int lights = slowBuild() ? 1 : 2;
        for (int lit = 0; lit < lights; ++lit) {
            for (int k = 0; k < 3; ++k) {
                const Run r = run(modelOf(apd(drivings[k], lit)));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                caps[lit][k] = inCap(*r.solution);
                ions[lit][k] = global(*r.solution, QStringLiteral("semi.Iion"));
                Is[lit][k] = global(*r.solution, QStringLiteral("semi.I_a"));
            }
            qInfo("%s: its pairs' current in the contact layer by the field %.4g A, the quasi-Fermi gradient %.4g, along the current %.4g; in all "
                  "%.4g, %.4g, %.4g; the current %.4g, %.4g, %.4g A",
                  lit ? "lit" : "dark", caps[lit][0], caps[lit][1], caps[lit][2], ions[lit][0], ions[lit][1], ions[lit][2], Is[lit][0], Is[lit][1], Is[lit][2]);
        }
        for (int k = 0; k < 3; ++k) QVERIFY2(caps[0][k] < 1e-5 * ions[0][k], qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(drivings[k])).arg(caps[0][k] / ions[0][k])));
        if (lights > 1) {
            QVERIFY2(caps[1][0] > 3e-4 * ions[1][0], qPrintable(QString::number(caps[1][0] / ions[1][0])));
            QVERIFY2(caps[1][1] < 0.05 * caps[1][0] && caps[1][2] < 0.05 * caps[1][0],
                     qPrintable(QStringLiteral("%1 %2").arg(caps[1][1] / caps[1][0]).arg(caps[1][2] / caps[1][0])));
        }
        const double* cap = caps[0];
        const double* ion = ions[0];
        const double* I = Is[0];
        // (Dark, outside the layer, the field the most pairs, the gradient
        // the fewest, the field along the current between: where carriers
        // diffuse along the field it drives them, the gradient not.)
        const double outsideF = ion[1] - cap[1], outsideJ = ion[2] - cap[2], outsideE = ion[0] - cap[0];
        QVERIFY2(outsideF < outsideJ && outsideJ < outsideE,
                 qPrintable(QStringLiteral("%1 %2 %3").arg(outsideE).arg(outsideF).arg(outsideJ)));
        // (The current, all but the same.)
        QVERIFY(std::abs(I[1] / I[0] - 1) < 0.05 && std::abs(I[2] / I[0] - 1) < 0.05);
    }

    void aSmallSignalsFirstFrequency()
    {
        // A small signal's first frequency as its next: Fermi-Dirac's
        // degeneracy read by the mobilities saturated along the current
        // before its equations had set it - a fresh step's, Boltzmann's: the
        // Lumerical APD's response 4.44 at 100 MHz, 6.25 at 100 MHz again
        // (its review).
        QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"),
                                QStringLiteral(R"x(, {"type": "model", "fermi": true, "saturation": true, "driving": "current", "selection": {"all": true}},
                                                  {"type": "impact", "selection": {"all": true}},
                                                  {"type": "generation", "G": "1e24[1/(m^3*s)]*(x > 3[um])", "selection": {"all": true}})x"),
                                QStringLiteral(R"({"type": "stationary"}, {"type": "frequency", "frequencies": "1[MHz], 1[MHz], 10[MHz]"})"), QStringLiteral("0.1"));
        json.replace(R"({"name": "Va", "expression": "0[V]"})", R"({"name": "Va", "expression": "-15[V]"})");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 3);
        double h[3];
        for (int k = 0; k < 3; ++k) {
            s.select(k);
            h[k] = global(s, QStringLiteral("semi.Hop_k"));
        }
        qInfo("its light's response at 1 MHz %.8g, again %.8g, at 10 MHz %.8g", h[0], h[1], h[2]);
        QVERIFY2(h[0] == h[1], qPrintable(QStringLiteral("%1 %2").arg(h[0], 0, 'g', 12).arg(h[1], 0, 'g', 12)));
    }

    void aMosfetsMobility()
    {
        // An n-channel MOSFET (1 µm, 10 nm of oxide, p-type 1e17 cm⁻³; a
        // sanitized build's 0.5 µm, meshed more coarsely, at 1.5 V alone) at
        // Vd 0.1 V, in its linear range:
        // - Lombardi's surface scattering as solved: each triangle's mobility
        //   (semi.mun) the formula's at its field across the interface - the
        //   electrons' mean across the channel to 2 %;
        // - saturated by the force along the current, the drain current the
        //   unsaturated one's less the channel's own saturation, 1/√(1 + (µ
        //   F/vsat)²) at its middle's mobility and force, to 0.3 % - the
        //   gate's field across the channel (0.5 MV/cm, µE/vsat 20) heats
        //   nothing; saturated by the whole field, cut to a fraction (the
        //   review's run: some 20 times);
        // - the effective mobility Id/(W Qinv F) - Qinv by Gauss's law, the
        //   gate's charge less the depletion's, F the force along the
        //   channel - on the universal curve's scale, 300-600 cm²/Vs at 0.3
        //   to 0.7 MV/cm, falling as the effective field Eeff = (Qb +
        //   Qinv/2)/εs rises.
        const bool slow = slowBuild();
        const MosSizes g = slow ? MosSizes{0.4, 0.1, 0.25, 0.02, 0.006, 0.04, 0.1} : MosSizes{1, 0.3, 0.6, 0.03, 0.003, 0.02, 0.05};
        const double mid = g.w + g.L / 2, dx = g.L / 20;
        const double Na = 1e23, es = 11.7 * Eps0;
        const double bulk = 1e-4 * (68.5 + (1400 - 68.5) / (1 + std::pow(Na / 9.2e22, 0.711)));
        auto solve = [&](const QString& volts, const QString& model) {
            const QString sweep = QStringLiteral(R"({"type": "sweep", "parameters": [["Vg", "%1", "V"]]}, {"type": "stationary"})").arg(volts);
            Run r = run(modelOf(mosfet(QStringLiteral("1e17[1/cm^3]"), model, sweep, g)));
            if (!r.error.isEmpty()) qWarning("%s", qPrintable(r.error));
            return r;
        };
        // (A sanitized build: 1.5 V alone - each solve there some 40 s.)
        const Run lombardi = solve(slow ? QStringLiteral("1.5") : QStringLiteral("1.5, 3"), QStringLiteral(R"(, "surface": true, "saturation": true)"));
        QVERIFY2(lombardi.error.isEmpty(), qPrintable(lombardi.error));
        QCOMPARE(int(lombardi.study.solutions.size()), slow ? 1 : 2);
        QStringList said;
        double lastE = 0, lastMu = INFINITY, own = NAN;
        for (const auto& point : lombardi.study.solutions) {
            const Solution& s = *point;
            const Locator locator(s.mesh());
            auto at = [&](const QString& e, double x, double y) {
                const std::optional<double> v = evaluateAt(s, locator, e, QPointF(x, y));
                return v ? *v : NAN;
            };
            const double Id = std::abs(global(s, QStringLiteral("semi.I_d")));
            // Across the channel at its middle (x 0.8 µm): the electrons'
            // mobility as solved and as Lombardi's, by their numbers; the
            // depletion's charge.
            double stored = 0, formula = 0, weight = 0, Qb = 0;
            const int n = 200;
            for (int k = 0; k < n; ++k) {
                const double y = -(k + 0.5) * 0.02 / n;
                const double ne = at(QStringLiteral("semi.n"), mid, y);
                stored += ne * at(QStringLiteral("semi.mun"), mid, y);
                formula += ne * lombardiElectrons(bulk, std::abs(at(QStringLiteral("semi.Ey"), mid, y)), Na, -y * 1e-6);
                weight += ne;
            }
            for (int k = 0; k < n; ++k) {
                const double y = -(k + 0.5) * 0.25 / n;
                Qb += Q * (Na - at(QStringLiteral("semi.p"), mid, y)) * 0.25e-6 / n;
            }
            const double Es = 3.9 / 11.7 * std::abs(at(QStringLiteral("semi.Ey"), mid, 0.005));
            const double Qinv = es * Es - Qb, Eeff = (Qb + Qinv / 2) / es;
            const double F = std::abs(at(QStringLiteral("semi.phin"), mid + dx, -0.001) - at(QStringLiteral("semi.phin"), mid - dx, -0.001)) / (2 * dx * 1e-6);
            const double muEff = Id / (Qinv * F);
            said << QStringLiteral("Vg %1 V: Id %2 A/m, the channel's mobility %3 cm²/Vs (Lombardi's %4), Qinv %5 C/m², Eeff %6 MV/cm, µeff %7 cm²/Vs")
                        .arg(global(s, QStringLiteral("semi.V_g")))
                        .arg(Id, 0, 'g', 5)
                        .arg(stored / weight * 1e4, 0, 'f', 1)
                        .arg(formula / weight * 1e4, 0, 'f', 1)
                        .arg(Qinv, 0, 'g', 4)
                        .arg(Eeff / 1e8, 0, 'f', 3)
                        .arg(muEff * 1e4, 0, 'f', 1);
            QVERIFY2(std::abs(stored / formula - 1) < 0.02, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(Eeff > 0.3e8 && Eeff < 0.8e8 && muEff > 300e-4 && muEff < 600e-4, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(Eeff > lastE && muEff < lastMu, qPrintable(said.join(QLatin1String("; "))));
            lastE = Eeff;
            lastMu = muEff;
            // (The channel's own saturation at its mobility and force: 1/√(1 +
            // (µ F/vsat)²).)
            if (!std::isfinite(own)) own = 1 / std::sqrt(1 + std::pow(stored / weight * F / 1e5, 2));
        }
        // Saturation: by the force along the current, by the whole field.
        const double along = std::abs(global(*lombardi.study.solutions.front(), QStringLiteral("semi.I_d")));
        const Run unsaturated = solve(QStringLiteral("1.5"), QStringLiteral(R"(, "surface": true)"));
        const Run whole = solve(QStringLiteral("1.5"), QStringLiteral(R"(, "surface": true, "saturation": true, "driving": "field")"));
        QVERIFY2(unsaturated.error.isEmpty() && whole.error.isEmpty(), qPrintable(unsaturated.error + whole.error));
        const double free = std::abs(global(*unsaturated.solution, QStringLiteral("semi.I_d")));
        const double byField = std::abs(global(*whole.solution, QStringLiteral("semi.I_d")));
        said << QStringLiteral("at 1.5 V saturated along the current %1 of the unsaturated current (the channel's own %2), by the whole field %3")
                    .arg(along / free, 0, 'f', 4)
                    .arg(own, 0, 'f', 4)
                    .arg(byField / free, 0, 'f', 4);
        qInfo("MOSFET: %s", qPrintable(said.join(QLatin1String("; "))));
        QVERIFY2(std::abs(along / free - own) < 3e-3, qPrintable(said.join(QLatin1String("; "))));
        QVERIFY2(byField / free < 0.3, qPrintable(said.join(QLatin1String("; "))));
    }

    void aDegenerateStep()
    {
        // An n⁺ (1e20 cm⁻³) to n (1e17) step in silicon, 1.5 µm each, its
        // carriers Boltzmann's, Fermi-Dirac's, the gap narrowed (Slotboom's,
        // Klaassen's values), and both:
        // - the potential's step from the n⁺ side's middle to the n side's:
        //   Vt (η⁺ - η) - (ΔEg⁺ - ΔEg)/2q, η = ℱ⁻¹(N/Nc) (Boltzmann's ln(N/Nc))
        //   - to 10 µV;
        // - the n⁺ side's holes: p n/ni² = e^(ΔEg/kT) γ, γ = ℱ(η)/e^η (0.30 at
        //   1e20) - to 1e-4;
        // - at ±1 mV the currents opposite, to 1e-4 (the junction's own
        //   second order 3e-6): the contacts and the fluxes as the statistics
        //   (a contact's potential by Boltzmann's on Fermi-Dirac's carriers,
        //   Vt ln γ off - 31 mV at 1e20 -, would drive a current at nought);
        // - at 1 kHz its conductance the dc currents' slope, to 1e-6 (the
        //   small-signal carriers δn = n ℱ'/ℱ (δV - δφn)).
        constexpr double KB = 1.380649e-23;
        const double Vt = KB * 300 / Q, Nc = 2.8e25, Nv = 1.04e25, ni = std::sqrt(Nc * Nv) * std::exp(-1.12 / (2 * Vt));
        auto narrowing = [](double N) {   // eV
            const double l = std::log(N / 1.3e23);
            return 6.92e-3 * (l + std::sqrt(l * l + 0.5));
        };
        const QString geometry = QStringLiteral(R"({"type": "rectangle", "label": "left", "size": ["1.5", "0.2"]},
                     {"type": "rectangle", "label": "right", "position": ["1.5", "0"], "size": ["1.5", "0.2"]})");
        const QString doping = QStringLiteral(R"({"type": "doping", "dopant": "donor", "N0": "1e20[1/cm^3]", "selection": {"only": ["left"]}},
          {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"only": ["right"]}})");
        const QString steps = QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "0, -1e-3, 1e-3", "V"]]}, {"type": "stationary"},
          {"type": "frequency", "frequencies": "1[kHz]"})");
        QStringList said;
        for (const bool fd : {false, true})
            for (const bool bgn : {false, true}) {
                QString model;
                if (fd) model += QStringLiteral(R"(, "fermi": true)");
                if (bgn) model += QStringLiteral(R"(, "bgn": true)");
                Run r = run(modelOf(siliconBar(geometry, doping, model, steps, QStringLiteral("0.05"))));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                QCOMPARE(int(r.study.solutions.size()), 3);
                Solution& s = *r.study.solutions[0];
                s.select(0);
                const double G = global(s, QStringLiteral("semi.Gll"));
                s.select(-1);
                r.study.solutions[1]->select(-1);
                r.study.solutions[2]->select(-1);
                const Locator locator(s.mesh());
                auto at = [&](const QString& e, double x) {
                    const std::optional<double> v = evaluateAt(s, locator, e, QPointF(x, 0.1));
                    return v ? *v : NAN;
                };
                const double etaPlus = fd ? fermiHalfInverse(1e26 / Nc) : std::log(1e26 / Nc);
                const double eta = fd ? fermiHalfInverse(1e23 / Nc) : std::log(1e23 / Nc);
                const double gPlus = bgn ? narrowing(1e26) : 0, g = bgn ? narrowing(1e23) : 0;
                const double step = Vt * (etaPlus - eta) - (gPlus - g) / 2;
                const double gamma = fd ? fermiHalf(etaPlus) / std::exp(etaPlus) : 1;
                const double pn = std::exp(gPlus / Vt) * gamma;
                const double dV = at(QStringLiteral("semi.V"), 0.75) - at(QStringLiteral("semi.V"), 2.25);
                const double holes = at(QStringLiteral("semi.p"), 0.75) * at(QStringLiteral("semi.n"), 0.75) / (ni * ni);
                const double Iminus = global(*r.study.solutions[1], QStringLiteral("semi.I_l"));
                const double Iplus = global(*r.study.solutions[2], QStringLiteral("semi.I_l"));
                said << QStringLiteral("%1%2: the step %3 V (%4), p n/ni² %5 (%6), at ±1 mV %7 and %8 A, G %9 S (%10)")
                            .arg(fd ? QStringLiteral("Fermi-Dirac") : QStringLiteral("Boltzmann"), bgn ? QStringLiteral(" narrowed") : QString())
                            .arg(dV, 0, 'f', 6)
                            .arg(step, 0, 'f', 6)
                            .arg(holes, 0, 'g', 6)
                            .arg(pn, 0, 'g', 6)
                            .arg(Iminus, 0, 'g', 6)
                            .arg(Iplus, 0, 'g', 6)
                            .arg(G, 0, 'g', 8)
                            .arg((Iplus - Iminus) / 2e-3, 0, 'g', 8);
                QVERIFY2(std::abs(dV - step) < 1e-5, qPrintable(said.join(QLatin1String("; "))));
                QVERIFY2(std::abs(holes / pn - 1) < 1e-4, qPrintable(said.join(QLatin1String("; "))));
                QVERIFY2(Iplus > 0 && std::abs(Iplus + Iminus) < 1e-4 * Iplus, qPrintable(said.join(QLatin1String("; "))));
                QVERIFY2(std::abs(G / ((Iplus - Iminus) / 2e-3) - 1) < 1e-6, qPrintable(said.join(QLatin1String("; "))));
            }
        qInfo("degenerate step: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    void aDegenerateAccumulation()
    {
        // 10 nm of oxide on n-type 1e20 cm⁻³ silicon, the gate at 1 V: its
        // electrons accumulated at the surface, degenerate. Its small-signal
        // capacitance at 1 kHz the quasi-static one (dQ/dV at equilibrium)
        // to 1e-4, each carrier's change by Fermi-Dirac's - n ℱ'/ℱ in the
        // first, Nc ℱ' in the second; the substrate's current the gate's,
        // C_bg = -C_gg to 1e-4 (its carriers' change read back as the system
        // has it); and Fermi-Dirac's below Boltzmann's, the band filling as
        // the surface potential rises.
        QStringList said;
        double boltzmann = NAN;
        for (const bool fd : {false, true}) {
            const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "bulk", "position": ["0", "-0.2"], "size": ["0.1", "0.18"]},
                             {"type": "rectangle", "name": "surface", "position": ["0", "-0.02"], "size": ["0.1", "0.02"]},
                             {"type": "rectangle", "name": "oxide", "size": ["0.1", "0.01"]}],
                "materials": [{"material": "Silicon", "selection": {"only": ["bulk", "surface"]}},
                              {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
                "physics": [{"type": "semiconductor", "tag": "semi", "features": [
                  {"type": "doping", "dopant": "donor", "N0": "1e20[1/cm^3]", "selection": {"only": ["bulk", "surface"]}},
                  {"type": "model", "fermi": %1, "selection": {"all": true}},
                  {"type": "gate", "name": "g", "V0": "1[V]", "phim": "4.05[eV]", "selection": {"of": ["oxide"], "side": "top"}},
                  {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["bulk"], "side": "bottom"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "0.02", "features": [
                  {"type": "size", "level": "domain", "selection": {"only": ["surface", "oxide"]}, "hmax": "0.002"}]}}],
              "studies": [{"type": "study", "steps": [{"type": "stationary"}, {"type": "frequency", "frequencies": "1[kHz]"}]}]})json")
                                         .arg(fd ? QStringLiteral("true") : QStringLiteral("false"))
                                         .toUtf8();
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const double C = global(*r.solution, QStringLiteral("semi.Cgg")), C0 = global(*r.solution, QStringLiteral("semi.C0gg"));
            const double Cbg = global(*r.solution, QStringLiteral("semi.Cbg"));
            const double cox = 3.9 * Eps0 / 10e-9 * 0.1e-6;
            said << QStringLiteral("%1: C %2 of Cox at 1 kHz, %3 quasi-static, the substrate's %4")
                        .arg(fd ? QStringLiteral("Fermi-Dirac") : QStringLiteral("Boltzmann"))
                        .arg(C / cox, 0, 'f', 5)
                        .arg(C0 / cox, 0, 'f', 5)
                        .arg(Cbg / cox, 0, 'f', 5);
            QVERIFY2(std::abs(C / C0 - 1) < 1e-4, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(Cbg / C + 1) < 1e-4, qPrintable(said.join(QLatin1String("; "))));
            if (!fd) boltzmann = C;
            else QVERIFY2(C < boltzmann, qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("degenerate accumulation: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    void aDegenerateChannel()
    {
        // A gated film: 20 nm of n-type 1e19 cm⁻³ silicon, 0.2 µm long, under
        // 10 nm of oxide, the gate at 2 V accumulating it (degenerate at the surface),
        // the drain at 0.1 V. Its transconductance at 1 kHz the dc one, from
        // the gate ±10 mV, to 1e-5 - the small-signal currents along the
        // channel each step's change with the carriers', Fermi-Dirac's ln γ
        // in it. (A sanitized build: Fermi-Dirac's alone.)
        QStringList said;
        for (const bool fd : {false, true}) {
            if (slowBuild() && !fd) continue;
            const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "parameters": [{"name": "Vg", "expression": "2[V]"}],
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "film", "position": ["0", "-0.02"], "size": ["0.2", "0.02"]},
                             {"type": "rectangle", "name": "oxide", "size": ["0.2", "0.01"]}],
                "materials": [{"material": "Silicon", "selection": {"only": ["film"]}},
                              {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
                "physics": [{"type": "semiconductor", "tag": "semi", "features": [
                  {"type": "doping", "dopant": "donor", "N0": "1e19[1/cm^3]", "selection": {"only": ["film"]}},
                  {"type": "model", "fermi": %1, "selection": {"all": true}},
                  {"type": "gate", "name": "g", "V0": "Vg", "phim": "4.05[eV]", "selection": {"of": ["oxide"], "side": "top"}},
                  {"type": "ohmic", "name": "s", "V0": "0[V]", "selection": {"of": ["film"], "side": "left"}},
                  {"type": "ohmic", "name": "d", "V0": "0.1[V]", "selection": {"of": ["film"], "side": "right"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "0.003"}}],
              "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["Vg", "2, 1.99, 2.01", "V"]]},
                                                      {"type": "stationary"}, {"type": "frequency", "frequencies": "1[kHz]"}]}]})json")
                                         .arg(fd ? QStringLiteral("true") : QStringLiteral("false"))
                                         .toUtf8();
            Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QCOMPARE(int(r.study.solutions.size()), 3);
            Solution& s = *r.study.solutions[0];
            s.select(0);
            const double gm = global(s, QStringLiteral("semi.Gdg"));
            r.study.solutions[1]->select(-1);
            r.study.solutions[2]->select(-1);
            const double dc = (global(*r.study.solutions[2], QStringLiteral("semi.I_d")) - global(*r.study.solutions[1], QStringLiteral("semi.I_d"))) / 0.02;
            said << QStringLiteral("%1: gm %2 S at 1 kHz, %3 from the dc currents").arg(fd ? QStringLiteral("Fermi-Dirac") : QStringLiteral("Boltzmann")).arg(gm, 0, 'g', 7).arg(dc, 0, 'g', 7);
            QVERIFY2(std::abs(gm / dc - 1) < 1e-5, qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("degenerate channel: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    // A trap distribution's levels from 1 to 1000: 2147483647, made at
    // every node, took memory without end;
    // more, or none, refused at once, said.
    void trapLevelsAreBounded()
    {
        for (const char* n : {"2147483647", "1001", "0"}) {
            const QString traps = QStringLiteral(R"(, {"type": "traps", "kind": "acceptor", "distribution": "uniform", "Dit": "5e11[1/(cm^2*eV)]",
                "Elow": "0[eV]", "Ehigh": "0.5[eV]", "levels": %1, "selection": {"of": ["surface"], "side": "top"}})").arg(QLatin1String(n));
            const Run r = run(modelOf(mosCapacitor(traps, QStringLiteral(R"({"type": "stationary"})"))));
            QVERIFY2(r.error.contains(QStringLiteral("its levels from 1 to 1000, not %1").arg(QLatin1String(n))), qPrintable(r.error));
        }
    }

    void interfaceTrapsStretchOut()
    {
        // The MOS capacitor at rest from flat band to weak inversion, with
        // and without 5e11 cm⁻² eV⁻¹ of interface traps (acceptor-like above
        // the intrinsic level, donor-like below, ±0.5 eV): each gate voltage
        // Vfb + ψs - (Qs(ψs) + Qit(ψs))/Cox at the surface potential solved,
        // Qs the exact one-dimensional charge, Qit = -q² Dit (ψs - φB) (the
        // traps filled to the Fermi level, neutral where it meets the
        // intrinsic one) - to 2 mV; the quasi-static capacitance Cox in
        // series with Cs + q² Dit to 0.5 %. The C-V curve stretched: from
        // -0.9 to 0 V the gate carries ψs 0.504 V, not 0.565.
        constexpr double KB = 1.380649e-23;
        const double Vt = KB * 300 / Q, Na = 1e23, es = 11.7 * Eps0, cox = 3.9 * Eps0 / 10e-9;
        const double ni = std::sqrt(2.8e25 * 1.04e25) * std::exp(-1.12 / (2 * Vt));
        const double dEc = 1.12 / 2 + Vt / 2 * std::log(2.8 / 1.04), phiB = Vt * std::log(Na / ni), vfb = -dEc - phiB;
        const double Dit = 5e15 / Q;   // 1/(m² J)
        auto Qs = [&](double psi) {    // C/m², the semiconductor's (exact, Boltzmann's)
            const double b = psi / Vt, r = ni * ni / (Na * Na);
            const double F = std::sqrt(std::max(std::exp(-b) + b - 1 + r * (std::exp(b) - b - 1), 0.0));
            return -(psi >= 0 ? 1 : -1) * std::sqrt(2 * es * KB * 300 * Na) * F;
        };
        const QString traps = QStringLiteral(R"(, {"type": "traps", "kind": "acceptor", "distribution": "uniform", "Dit": "5e11[1/(cm^2*eV)]",
            "Elow": "0[eV]", "Ehigh": "0.5[eV]", "levels": 32, "selection": {"of": ["surface"], "side": "top"}},
          {"type": "traps", "kind": "donor", "distribution": "uniform", "Dit": "5e11[1/(cm^2*eV)]", "Elow": "-0.5[eV]", "Ehigh": "0[eV]",
            "levels": 32, "selection": {"of": ["surface"], "side": "top"}})");
        const QString steps = QStringLiteral(R"({"type": "sweep", "parameters": [["Vg", "-0.9, -0.6, -0.3, 0", "V"]]}, {"type": "stationary"},
          {"type": "frequency", "frequencies": "1[MHz]"})");
        QStringList said;
        double reach[2] = {0, 0};
        for (const bool with : {false, true}) {
            const Run r = run(modelOf(mosCapacitor(with ? traps : QString(), steps)));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QCOMPARE(int(r.study.solutions.size()), 4);
            for (std::size_t k = 0; k < r.study.solutions.size(); ++k) {
                Solution& s = *r.study.solutions[k];
                s.select(0);
                const double C0 = global(s, QStringLiteral("semi.C0gg")) / 0.1e-6;   // F/m²
                s.select(-1);
                const Locator locator(s.mesh());
                auto at = [&](double y) {
                    const std::optional<double> v = evaluateAt(s, locator, QStringLiteral("semi.V"), QPointF(0.05, y));
                    return v ? *v : NAN;
                };
                const double vg = std::vector<double>{-0.9, -0.6, -0.3, 0}[k];
                const double psi = at(-1e-7) - at(-0.399);
                const double Qit = with ? -Q * Dit * Q * (psi - phiB) : 0.0;
                const double expected = vfb + psi - (Qs(psi) + Qit) / cox;
                // Quasi-statically: Cox in series with Cs + Cit, Cs = -dQs/dψs,
                // Cit = q² Dit.
                const double Cs = -(Qs(psi + 1e-4) - Qs(psi - 1e-4)) / 2e-4, Cit = with ? Q * Q * Dit : 0.0;
                const double Clf = 1 / (1 / cox + 1 / (Cs + Cit));
                said << QStringLiteral("%1 at %2 V: ψs %3 V, the gate's %4 V by it; C0 %5 of Cox (%6)")
                            .arg(with ? QStringLiteral("traps") : QStringLiteral("none"))
                            .arg(vg)
                            .arg(psi, 0, 'f', 4)
                            .arg(expected, 0, 'f', 4)
                            .arg(C0 / cox, 0, 'f', 4)
                            .arg(Clf / cox, 0, 'f', 4);
                QVERIFY2(std::abs(expected - vg) < 2e-3, qPrintable(said.join(QLatin1String("; "))));
                QVERIFY2(std::abs(C0 / Clf - 1) < 5e-3, qPrintable(said.join(QLatin1String("; "))));
                if (k == 0) reach[with] -= psi;
                if (k == 3) reach[with] += psi;
            }
        }
        said << QStringLiteral("ψs from -0.9 to 0 V: %1 V without, %2 V with").arg(reach[0], 0, 'f', 3).arg(reach[1], 0, 'f', 3);
        qInfo("stretch-out: %s", qPrintable(said.join(QLatin1String("; "))));
        QVERIFY(reach[1] < 0.95 * reach[0]);
    }

    void interfaceTrapsConductance()
    {
        // The conductance method: one level at the intrinsic one, 1e11 cm⁻²,
        // σ 1e-16 cm², vth 1e7 cm/s, the MOS capacitor depleted at -0.5 V.
        // Gp/ω from the gate's admittance - ω Cox² G/(G² + ω² (Cox - C)²) -
        // the level's Cit ωτ/(1 + ω²τ²) at a tenth, a third, once, three and
        // ten times 1/2πτ: τ = 1/(cn (n + n1) + cp (p + p1)) and Cit = q N
        // (cn (1 - f) n + cp f p)/(Vt/τ) at the surface's carriers - to 0.5 %;
        // the substrate's admittance the gate's (the traps' charge in it); at
        // 1e-4 of it the quasi-static capacitance.
        constexpr double KB = 1.380649e-23;
        const double Vt = KB * 300 / Q, ni = std::sqrt(2.8e25 * 1.04e25) * std::exp(-1.12 / (2 * Vt));
        const double W = 0.1e-6, cox = 3.9 * Eps0 / 10e-9 * W, N = 1e15, c = 1e-20 * 1e5;
        const QString trap = QStringLiteral(R"(, {"type": "traps", "kind": "acceptor", "distribution": "level", "Nit": "1e11[1/cm^2]", "Et": "0[eV]",
            "sigman": "1e-16[cm^2]", "sigmap": "1e-16[cm^2]", "vth": "1e7[cm/s]", "selection": {"of": ["surface"], "side": "top"}})");
        // First its surface at rest, for τ; then the admittance about 1/2πτ.
        const Run rest = run(modelOf(mosCapacitor(trap, QStringLiteral(R"({"type": "stationary"})")).replace(R"("expression": "0[V]")", R"("expression": "-0.5[V]")")));
        QVERIFY2(rest.error.isEmpty(), qPrintable(rest.error));
        const Locator locator(rest.solution->mesh());
        auto at = [&](const QString& e) {
            const std::optional<double> v = evaluateAt(*rest.solution, locator, e, QPointF(0.05, -1e-7));
            return v ? *v : NAN;
        };
        const double n = at(QStringLiteral("semi.n")), p = at(QStringLiteral("semi.p"));
        const double D = c * (n + ni) + c * (p + ni), f = (c * n + c * ni) / D;
        const double tau = 1 / D, Cit = Q * N * (c * (1 - f) * n + c * f * p) / (Vt * D) * W;
        const double f0 = 1 / (2 * M_PI * tau);
        const std::vector<double> times = {1e-4, 0.1, 0.3, 1, 3, 10};
        QStringList list;
        for (double k : times) list << QString::number(k * f0, 'g', 10);
        const QString steps = QStringLiteral(R"({"type": "stationary"}, {"type": "frequency", "frequencies": "%1"})").arg(list.join(QLatin1String(", ")));
        Run r = run(modelOf(mosCapacitor(trap, steps).replace(R"("expression": "0[V]")", R"("expression": "-0.5[V]")")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QStringList said;
        said << QStringLiteral("surface n %1, p %2 m⁻³: τ %3 s (1/2πτ %4 Hz), Cit %5 F").arg(n, 0, 'g', 4).arg(p, 0, 'g', 4).arg(tau, 0, 'g', 4).arg(f0, 0, 'g', 4).arg(Cit, 0, 'g', 4);
        // (At 1e-4 of 1/2πτ the traps follow: C the quasi-static C0, to 1e-4.)
        s.select(0);
        said << QStringLiteral("C %1, C0 %2 F at %3 Hz").arg(global(s, QStringLiteral("semi.Cgg")), 0, 'g', 7).arg(global(s, QStringLiteral("semi.C0gg")), 0, 'g', 7).arg(s.snapshotValue(0), 0, 'g', 3);
        QVERIFY2(std::abs(global(s, QStringLiteral("semi.Cgg")) / global(s, QStringLiteral("semi.C0gg")) - 1) < 1e-4, qPrintable(said.join(QLatin1String("; "))));
        for (int k = 1; k < s.snapshotCount(); ++k) {
            s.select(k);
            const double w = 2 * M_PI * s.snapshotValue(k), wt = w * tau;
            const double C = global(s, QStringLiteral("semi.Cgg")), G = global(s, QStringLiteral("semi.Ggg"));
            const double Gp = w * cox * cox * G / (G * G + w * w * (cox - C) * (cox - C));
            const double expected = Cit * wt / (1 + wt * wt);
            said << QStringLiteral("%1 Hz: Gp/ω %2 F (%3)").arg(s.snapshotValue(k), 0, 'g', 4).arg(Gp, 0, 'g', 5).arg(expected, 0, 'g', 5);
            QVERIFY2(std::abs(Gp / expected - 1) < 5e-3, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(global(s, QStringLiteral("semi.Cbg")) / C + 1) < 1e-6 && std::abs(global(s, QStringLiteral("semi.Gbg")) / G + 1) < 1e-6,
                     qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("conductance method: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    void interfaceTrapsGenerate()
    {
        // A pn junction along a surface (1e17 cm⁻³ each side, 1 µm each),
        // under oxide, its surface's traps one level at the intrinsic one
        // (1e11 cm⁻², σ 1e-16 cm², vth 1e7 cm/s), none in its bulk; reversed
        // by 1 V. Its current all the traps' generation: q ∫ U along the
        // surface, U = N cn cp (n p - ni²)/(cn (n + n1) + cp (p + p1)) at the
        // carriers solved - to 1 %.
        constexpr double KB = 1.380649e-23;
        const double Vt = KB * 300 / Q, ni = std::sqrt(2.8e25 * 1.04e25) * std::exp(-1.12 / (2 * Vt)), N = 1e15, c = 1e-15;
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "p", "position": ["0", "-0.1"], "size": ["1", "0.1"]},
                         {"type": "rectangle", "name": "n", "position": ["1", "-0.1"], "size": ["1", "0.1"]},
                         {"type": "rectangle", "name": "oxide", "size": ["2", "0.01"]}],
            "materials": [{"material": "Silicon", "selection": {"only": ["p", "n"]}},
                          {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
            "physics": [{"type": "semiconductor", "tag": "semi", "features": [
              {"type": "doping", "dopant": "acceptor", "N0": "1e17[1/cm^3]", "selection": {"only": ["p"]}},
              {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"only": ["n"]}},
              {"type": "traps", "kind": "acceptor", "distribution": "level", "Nit": "1e11[1/cm^2]", "Et": "0[eV]", "sigman": "1e-16[cm^2]",
               "sigmap": "1e-16[cm^2]", "vth": "1e7[cm/s]", "selection": {"of": ["p", "n"], "side": "top"}},
              {"type": "ohmic", "name": "a", "V0": "-1[V]", "selection": {"of": ["p"], "side": "left"}},
              {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["n"], "side": "right"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.02"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                      .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const Solution& s = *r.solution;
        const Locator locator(s.mesh());
        auto at = [&](const QString& e, double x) {
            const std::optional<double> v = evaluateAt(s, locator, e, QPointF(x, -1e-7));
            return v ? *v : NAN;
        };
        // ∫ U dx along the surface, Simpson's at 5 nm.
        const int m = 400;
        double sum = 0;
        for (int k = 0; k <= m; ++k) {
            const double x = 2.0 * k / m, w = (k == 0 || k == m) ? 1 : (k % 2 ? 4 : 2);
            const double n = at(QStringLiteral("semi.n"), std::clamp(x, 1e-6, 2 - 1e-6)), p = at(QStringLiteral("semi.p"), std::clamp(x, 1e-6, 2 - 1e-6));
            sum += w * N * c * c * (n * p - ni * ni) / (c * (n + ni) + c * (p + ni));
        }
        const double generated = Q * sum * (2e-6 / m) / 3;   // A (a metre deep)
        const double Ia = global(s, QStringLiteral("semi.I_a")), Ik = global(s, QStringLiteral("semi.I_k"));
        qInfo("surface generation: I_a %.5g A, I_k %.5g A; q ∫ U along the surface %.5g A", Ia, Ik, generated);
        QVERIFY2(generated < 0 && std::abs(Ik / -generated - 1) < 0.01, qPrintable(QStringLiteral("%1 %2").arg(Ik).arg(generated)));
        QVERIFY(std::abs(Ia + Ik) < 1e-9 * std::abs(Ik));
    }

    void schrodingerPoisson()
    {
        // The MOS capacitor in strong inversion (2 V), its top 20 nm's
        // electrons a Schrödinger equation's (one mass, 0.916 m0; ψ nought at
        // the oxide and 20 nm down; its line's elements 0.1 nm, a sanitized
        // build's 0.2), the two solved in turn to rest:
        // - the semiconductor's electrons the states' (qw.n) to 1e-3;
        // - none at the oxide (ψ nought there), where the classical ones are
        //   most;
        // - their centroid Fang and Howard's 3/b, b = (12 m q² N*/(εs ħ²))^⅓,
        //   N* = Ndepl + 11/32 Ninv - to 15 % (theirs a variational ground
        //   state's);
        // - fewer of them than classically at the same gate voltage (the
        //   centroid's distance a capacitance in series).
        constexpr double Hbar = 1.054571817e-34, M0 = 9.1093837015e-31;
        const double Na = 1e23, es = 11.7 * Eps0, m = 0.916 * M0;
        const QString semi = QStringLiteral(R"(, {"type": "quantum", "electrons": true, "selection": {"only": ["surface"]}})");
        const QString qw = QStringLiteral(R"(,
          {"type": "quantum", "tag": "qw", "space": "1d", "axis": "y", "at": "0.005[um]", "h1d": "%1", "electrons": true, "heavy": false, "light": false,
           "V": "semi.V", "etan": "semi.Efn - semi.Ec", "selection": {"only": ["surface"]}, "features": [
            {"type": "material", "source": "user", "Ec": "0[eV]", "Ev": "-1.12[eV]", "me": "0.916", "selection": {"all": true}}]})")
                               .arg(slowBuild() ? QStringLiteral("0.2[nm]") : QStringLiteral("0.1[nm]"));
        QStringList said;
        double classical = NAN, quantum = NAN;
        for (const bool sp : {false, true}) {
            // (Narrow - it is one-dimensional -, its top meshed at 0.5 nm: the
            // states' carriers change over a nanometre at the oxide.)
            QByteArray json = mosCapacitor(sp ? semi : QString(),
                                           sp ? QStringLiteral(R"({"type": "states", "states": 6, "consistent": true})") : QStringLiteral(R"({"type": "stationary"})"),
                                           QStringLiteral("0.01"), QStringLiteral("0.0005"));
            json.replace(R"("expression": "0[V]")", R"("expression": "2[V]")");
            // (The quantum wells physics after the semiconductor's.)
            if (sp) json.replace(QByteArray("]}],\n        \"mesh\""), QByteArray("]}") + qw.toUtf8() + QByteArray("],\n        \"mesh\""));
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const Solution& s = *r.study.solutions.front();
            if (sp) {
                int turns = 0;
                static const QRegularExpression in(QStringLiteral("Schrödinger-Poisson in (\\d+) turns"));
                for (const QString& line : s.log)
                    if (const QRegularExpressionMatch mt = in.match(line); mt.hasMatch()) {
                        turns = mt.captured(1).toInt();
                        said << line;
                    }
                QVERIFY2(turns > 0 && turns <= 20, qPrintable(s.log.join(QLatin1String("; "))));
            }
            const Locator locator(s.mesh());
            auto at = [&](const QString& e, double y) {
                const std::optional<double> v = evaluateAt(s, locator, e, QPointF(0.005, y));
                return v ? *v : NAN;
            };
            // The semiconductor's electrons the states' at its nodes in the
            // region (each to 1e-3, above a thousandth of the most: between
            // them each is interpolated its own way).
            if (sp) {
                double most = 0;
                std::vector<std::pair<QPointF, double>> nodes;
                for (const QPointF& p : s.mesh().nodes)
                    if (p.y() < -1e-9 && p.y() > -0.02 + 1e-9) {
                        const std::optional<double> n = evaluateAt(s, locator, QStringLiteral("semi.n"), p);
                        if (n) {
                            nodes.emplace_back(p, *n);
                            most = std::max(most, *n);
                        }
                    }
                int compared = 0;
                for (const auto& [p, n] : nodes) {
                    if (n < 1e-3 * most) continue;
                    const double states = evaluateAt(s, locator, QStringLiteral("qw.n"), p).value_or(NAN);
                    QVERIFY2(std::abs(n / states - 1) < 1e-3, qPrintable(QStringLiteral("at (%1, %2): semi.n %3, qw.n %4").arg(p.x()).arg(p.y()).arg(n).arg(states)));
                    ++compared;
                }
                QVERIFY(compared > 20);
                // At rest its quasi-Fermi level flat through the region, the
                // quantum potential in its band (what the states read).
                const double top = evaluateAt(s, locator, QStringLiteral("semi.Efn"), QPointF(0.005, -0.001)).value_or(NAN);
                const double down = evaluateAt(s, locator, QStringLiteral("semi.Efn"), QPointF(0.005, -0.015)).value_or(NAN);
                QVERIFY2(std::abs(top - down) < 1e-6 * Q, qPrintable(QStringLiteral("Efn %1 and %2 eV").arg(top / Q).arg(down / Q)));
            }
            // Across the top 20 nm: the electrons (the states', smooth; the
            // classical ones), their centroid; the depletion's charge.
            const int k = slowBuild() ? 100 : 400;
            double ninv = 0, moment = 0, peak = 0, Qd = 0;
            for (int j = 0; j < k; ++j) {
                const double y = -(j + 0.5) * 0.02 / k, n = at(sp ? QStringLiteral("qw.n") : QStringLiteral("semi.n"), y);
                ninv += n * 0.02e-6 / k;
                moment += n * -y * 1e-6 * 0.02e-6 / k;
                peak = std::max(peak, n);
            }
            for (int j = 0; j < k; ++j) Qd += (Na - at(QStringLiteral("semi.p"), -(j + 0.5) * 0.3 / k)) * 0.3e-6 / k;
            const double zavg = moment / ninv, surface = at(sp ? QStringLiteral("qw.n") : QStringLiteral("semi.n"), -1e-5);
            const double Nstar = Qd + 11.0 / 32 * ninv, b = std::cbrt(12 * m * Q * Q * Nstar / (es * Hbar * Hbar));
            said << QStringLiteral("%1: Ninv %2 cm⁻², its centroid %3 nm (Fang and Howard's %4), at the oxide %5 of its most")
                        .arg(sp ? QStringLiteral("Schrödinger-Poisson") : QStringLiteral("classical"))
                        .arg(ninv * 1e-4, 0, 'g', 4)
                        .arg(zavg * 1e9, 0, 'f', 3)
                        .arg(3 / b * 1e9, 0, 'f', 3)
                        .arg(surface / peak, 0, 'g', 3);
            if (sp) {
                QVERIFY2(surface < 0.05 * peak, qPrintable(said.join(QLatin1String("; "))));
                QVERIFY2(std::abs(zavg / (3 / b) - 1) < 0.15, qPrintable(said.join(QLatin1String("; "))));
                quantum = ninv;
            } else {
                QVERIFY2(surface > 0.99 * peak, qPrintable(said.join(QLatin1String("; "))));
                classical = ninv;
            }
        }
        // 0.1 µm wide, meshed at 2 nm, the plain turns crawled at 0.96 a turn
        // (past 60): Anderson's mixing brings it to rest in 30. (Not on a
        // sanitized build: its 26 turns some 200 s there.)
        if (!slowBuild()) {
            QByteArray json = mosCapacitor(semi, QStringLiteral(R"({"type": "states", "states": 6, "consistent": true, "iterations": 30})"),
                                           QStringLiteral("0.1"), QStringLiteral("0.002"));
            json.replace(R"("expression": "0[V]")", R"("expression": "2[V]")");
            QString wide = qw;
            wide.replace(QStringLiteral(R"("at": "0.005[um]")"), QStringLiteral(R"("at": "0.05[um]")"));
            json.replace(QByteArray("]}],\n        \"mesh\""), QByteArray("]}") + wide.toUtf8() + QByteArray("],\n        \"mesh\""));
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            bool rested = false;
            for (const QString& line : r.study.solutions.front()->log)
                if (line.contains(QStringLiteral("Schrödinger-Poisson in"))) {
                    rested = true;
                    said << QStringLiteral("at 2 nm: ") + line;
                }
            QVERIFY2(rested, qPrintable(r.study.warnings.join(QLatin1String("; "))));
        }
        qInfo("Schrödinger-Poisson: %s", qPrintable(said.join(QLatin1String("; "))));
        QVERIFY(quantum < classical);
    }

    void schrodingerPoissonValleys()
    {
        // The same MOS capacitor at 2 V, its electrons silicon's on (100):
        // the two valleys 0.916 m0 along the axis (0.190 in the plane) and
        // the four 0.190 (0.417) - two ladders, solved in turn with the
        // semiconductor to rest:
        // - its electrons the states' at its nodes to 1e-3, the two sets'
        //   electrons per area their sum;
        // - each set's centroid Fang and Howard's 3/b of its own mass along
        //   the axis (the four valleys' lighter: farther out), and the
        //   layer's their mean by the sets' electrons, to 15 %;
        // - farther out than one valley of 0.916 makes it (the earlier
        //   test's) - by 10 % or more.
        constexpr double Hbar = 1.054571817e-34, M0 = 9.1093837015e-31;
        const double Na = 1e23, es = 11.7 * Eps0;
        const QString semi = QStringLiteral(R"(, {"type": "quantum", "electrons": true, "selection": {"only": ["surface"]}})");
        QStringList said;
        double centroid[2] = {NAN, NAN};
        for (const bool valleys : {false, true}) {
            const QString qw = QStringLiteral(R"(,
              {"type": "quantum", "tag": "qw", "space": "1d", "axis": "y", "at": "0.005[um]", "h1d": "%1", "electrons": true, "heavy": false, "light": false,
               "V": "semi.V", "etan": "semi.Efn - semi.Ec", "selection": {"only": ["surface"]}, "features": [
                {"type": "material", "source": "user", "Ec": "0[eV]", "Ev": "-1.12[eV]", "me": "0.916", "valleys": "%2", "selection": {"all": true}}]})")
                                   .arg(slowBuild() ? QStringLiteral("0.2[nm]") : QStringLiteral("0.1[nm]"), valleys ? QStringLiteral("Si(100)") : QString());
            QByteArray json = mosCapacitor(semi, QStringLiteral(R"({"type": "states", "states": 6, "consistent": true})"), QStringLiteral("0.01"),
                                           QStringLiteral("0.0005"));
            json.replace(R"("expression": "0[V]")", R"("expression": "2[V]")");
            json.replace(QByteArray("]}],\n        \"mesh\""), QByteArray("]}") + qw.toUtf8() + QByteArray("],\n        \"mesh\""));
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.study.solutions.front();
            QVERIFY2(s.log.join(QLatin1Char(' ')).contains(QStringLiteral("Schrödinger-Poisson in")), qPrintable(s.log.join(QLatin1String("; "))));
            const Locator locator(s.mesh());
            auto at = [&](const QString& e, double y) {
                const std::optional<double> v = evaluateAt(s, locator, e, QPointF(0.005, y));
                return v ? *v : NAN;
            };
            double most = 0;
            std::vector<std::pair<QPointF, double>> nodes;
            for (const QPointF& p : s.mesh().nodes)
                if (p.y() < -1e-9 && p.y() > -0.02 + 1e-9)
                    if (const std::optional<double> n = evaluateAt(s, locator, QStringLiteral("semi.n"), p)) {
                        nodes.emplace_back(p, *n);
                        most = std::max(most, *n);
                    }
            for (const auto& [p, n] : nodes) {
                if (n < 1e-3 * most) continue;
                const double states = evaluateAt(s, locator, QStringLiteral("qw.n"), p).value_or(NAN);
                QVERIFY2(std::abs(n / states - 1) < 1e-3, qPrintable(QStringLiteral("at (%1, %2): semi.n %3, qw.n %4").arg(p.x()).arg(p.y()).arg(n).arg(states)));
            }
            const int k = slowBuild() ? 100 : 400;
            double ninv = 0, moment = 0, Qd = 0;
            for (int j = 0; j < k; ++j) {
                const double y = -(j + 0.5) * 0.02 / k, n = at(QStringLiteral("qw.n"), y);
                ninv += n * 0.02e-6 / k;
                moment += n * -y * 1e-6 * 0.02e-6 / k;
            }
            for (int j = 0; j < k; ++j) Qd += (Na - at(QStringLiteral("semi.p"), -(j + 0.5) * 0.3 / k)) * 0.3e-6 / k;
            centroid[valleys] = moment / ninv;
            const double Nstar = Qd + 11.0 / 32 * ninv;
            auto fangHoward = [&](double mz) { return 3 / std::cbrt(12 * mz * M0 * Q * Q * Nstar / (es * Hbar * Hbar)); };
            s.select(0);
            const double Ns = s.global(QStringLiteral("qw.Ns")).value_or(NAN);
            if (!valleys) {
                said << QStringLiteral("one valley: Ninv %1 cm⁻² (qw.Ns %2), its centroid %3 nm").arg(ninv * 1e-4, 0, 'g', 4).arg(Ns * 1e-4, 0, 'g', 4).arg(centroid[0] * 1e9, 0, 'f', 3);
                continue;
            }
            const double N1 = s.global(QStringLiteral("qw.Nv1")).value_or(NAN), N2 = s.global(QStringLiteral("qw.Nv2")).value_or(NAN);
            const double expected = (N1 * fangHoward(0.916) + N2 * fangHoward(0.190)) / (N1 + N2);
            said << QStringLiteral("Si(100): Ninv %1 cm⁻² (qw.Ns %2), %3 % in the two valleys, %4 % in the four; its centroid %5 nm (Fang and Howard's "
                                   "%6 and %7 by the sets' electrons: %8)")
                        .arg(ninv * 1e-4, 0, 'g', 4)
                        .arg(Ns * 1e-4, 0, 'g', 4)
                        .arg(100 * N1 / Ns, 0, 'f', 1)
                        .arg(100 * N2 / Ns, 0, 'f', 1)
                        .arg(centroid[1] * 1e9, 0, 'f', 3)
                        .arg(fangHoward(0.916) * 1e9, 0, 'f', 3)
                        .arg(fangHoward(0.190) * 1e9, 0, 'f', 3)
                        .arg(expected * 1e9, 0, 'f', 3);
            QVERIFY2(std::abs((N1 + N2) / Ns - 1) < 1e-12, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(Ns / ninv - 1) < 0.02, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(N1 > N2 && N2 > 0.05 * Ns, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(centroid[1] / expected - 1) < 0.15, qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("Schrödinger-Poisson in valleys: %s", qPrintable(said.join(QLatin1String("; "))));
        QVERIFY2(centroid[1] > 1.1 * centroid[0], qPrintable(said.join(QLatin1String("; "))));
    }

    void schrodingerPoissonHoles()
    {
        // n-type silicon (1e17 cm⁻³) under the gate at -2.5 V: holes
        // inverted, its top 20 nm's heavy and light holes (0.49 and 0.16 m0)
        // a Schrödinger equation's, solved in turn with it to rest - its
        // holes the states' at its nodes to 1e-3, none at the oxide, fewer
        // than classically.
        const QString semi = QStringLiteral(R"(, {"type": "quantum", "electrons": false, "holes": true, "selection": {"only": ["surface"]}})");
        const QString qw = QStringLiteral(R"(,
          {"type": "quantum", "tag": "qw", "space": "1d", "axis": "y", "at": "0.005[um]", "h1d": "%1", "electrons": false, "heavy": true, "light": true,
           "V": "semi.V", "etap": "semi.Ev - semi.Efp", "selection": {"only": ["surface"]}, "features": [
            {"type": "material", "source": "user", "Ec": "1.12[eV]", "Ev": "0[eV]", "me": "0.26", "mhh": "0.49", "mlh": "0.16", "selection": {"all": true}}]})")
                               .arg(slowBuild() ? QStringLiteral("0.2[nm]") : QStringLiteral("0.1[nm]"));
        QStringList said;
        double sheet[2] = {NAN, NAN};
        for (const bool sp : {false, true}) {
            // (A sanitized build: meshed at 1 nm, 6 states of each.)
            const bool slow = slowBuild();
            QByteArray json = mosCapacitor(sp ? semi : QString(),
                                           sp ? QStringLiteral(R"({"type": "states", "states": %1, "consistent": true})").arg(slow ? 6 : 8) : QStringLiteral(R"({"type": "stationary"})"),
                                           QStringLiteral("0.01"), slow ? QStringLiteral("0.001") : QStringLiteral("0.0005"));
            json.replace(R"("expression": "0[V]")", R"("expression": "-2.5[V]")");
            json.replace(R"("dopant": "acceptor")", R"("dopant": "donor")");
            if (sp) json.replace(QByteArray("]}],\n        \"mesh\""), QByteArray("]}") + qw.toUtf8() + QByteArray("],\n        \"mesh\""));
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.study.solutions.front();
            const Locator locator(s.mesh());
            auto at = [&](const QString& e, double y) {
                const std::optional<double> v = evaluateAt(s, locator, e, QPointF(0.005, y));
                return v ? *v : NAN;
            };
            if (sp) {
                bool rested = false;
                for (const QString& line : s.log) rested = rested || line.contains(QStringLiteral("Schrödinger-Poisson in"));
                QVERIFY2(rested, qPrintable(s.log.join(QLatin1String("; "))));
                double most = 0;
                std::vector<std::pair<QPointF, double>> nodes;
                for (const QPointF& p : s.mesh().nodes)
                    if (p.y() < -1e-9 && p.y() > -0.02 + 1e-9)
                        if (const std::optional<double> h = evaluateAt(s, locator, QStringLiteral("semi.p"), p)) {
                            nodes.emplace_back(p, *h);
                            most = std::max(most, *h);
                        }
                int compared = 0;
                for (const auto& [p, h] : nodes) {
                    if (h < 1e-3 * most) continue;
                    const double states = evaluateAt(s, locator, QStringLiteral("qw.p"), p).value_or(NAN);
                    QVERIFY2(std::abs(h / states - 1) < 1e-3, qPrintable(QStringLiteral("at (%1, %2): semi.p %3, qw.p %4").arg(p.x()).arg(p.y()).arg(h).arg(states)));
                    ++compared;
                }
                QVERIFY(compared > 20);
            }
            double total = 0, peak = 0;
            const int k = slowBuild() ? 100 : 400;
            for (int j = 0; j < k; ++j) {
                const double h = at(sp ? QStringLiteral("qw.p") : QStringLiteral("semi.p"), -(j + 0.5) * 0.02 / k);
                total += h * 0.02e-6 / k;
                peak = std::max(peak, h);
            }
            const double surface = at(sp ? QStringLiteral("qw.p") : QStringLiteral("semi.p"), -1e-5);
            said << QStringLiteral("%1: %2 holes /cm², at the oxide %3 of their most").arg(sp ? QStringLiteral("Schrödinger-Poisson") : QStringLiteral("classical")).arg(total * 1e-4, 0, 'g', 4).arg(surface / peak, 0, 'g', 3);
            if (sp) {
                QVERIFY2(surface < 0.05 * peak, qPrintable(said.join(QLatin1String("; "))));
                // The wells' holes per area (qw.Ps, along its line) the same, to
                // 1 % (qw.p's interpolation on the mesh).
                s.select(0);
                const double Ps = global(s, QStringLiteral("qw.Ps"));
                said << QStringLiteral("qw.Ps %1 /cm²").arg(Ps * 1e-4, 0, 'g', 4);
                QVERIFY2(std::abs(Ps / total - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
            }
            sheet[sp] = total;
        }
        qInfo("Schrödinger-Poisson, holes: %s", qPrintable(said.join(QLatin1String("; "))));
        QVERIFY(sheet[1] < sheet[0] && sheet[1] > 0.5 * sheet[0]);
    }

    void densityGradientAtAWall()
    {
        // n-type silicon (1e13 cm⁻³) under an oxide with nothing on it, at
        // rest - its bands flat -, solved on a line (0.05 nm), its
        // electrons' density gradient (γ 1, m0): held off the oxide over
        // L = √(2b/Vt), 2b = ħ²/(6 q m0) (0.70 nm). Exact, of 2b (√n)'' =
        // Vt √n ln(n/n0): (√n)'² = (Vt/2b) n0 (s ln s - s + 1), s = n/n0 -
        // so the electrons it lacks, ∫(n0 - n), n0 L ∫ (1 - s) ds/(2√s √(s
        // ln s - s + 1)) from s at the oxide: 0 at a wall; at a barrier the
        // s0 of (L/δ)² s0 = s0 ln s0 - s0 + 1. Free: none lacking.
        constexpr double Hbar = 1.054571817e-34, M0 = 9.1093837015e-31, Kb = 1.380649e-23;
        const double Vt = Kb * 300 / Q, b2 = Hbar * Hbar / (6 * Q * M0), L = std::sqrt(b2 / Vt), delta = 0.3e-9;
        // (∫ from s0 to 1, s = t²: (1 - t²)/√(t² ln t² - t² + 1) dt.)
        auto lacking = [](double s0) {
            const int k = 200000;
            const double t0 = std::sqrt(s0);
            double sum = 0;
            for (int j = 0; j < k; ++j) {
                const double t = t0 + (j + 0.5) * (1 - t0) / k, s = t * t;
                sum += (1 - s) / std::sqrt(std::max(s * std::log(s) - s + 1, 1e-300)) * (1 - t0) / k;
            }
            return sum;
        };
        // (The barrier's s0, by bisection.)
        double s0 = 0;
        {
            double a = 1e-12, c = 1;
            for (int j = 0; j < 200; ++j) {
                const double m = 0.5 * (a + c);
                ((L / delta) * (L / delta) * m > m * std::log(m) - m + 1 ? c : a) = m;
            }
            s0 = 0.5 * (a + c);
        }
        for (const QString& insulators : {QStringLiteral("wall"), QStringLiteral("barrier"), QStringLiteral("free")}) {
            const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "si", "position": ["0", "-0.06"], "size": ["0.01", "0.06"]},
                     {"type": "rectangle", "name": "oxide", "size": ["0.01", "0.005"]}],
        "materials": [{"material": "Silicon", "selection": {"only": ["si"]}},
                      {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "space": "1d", "axis": "y", "h1d": "0.025[nm]", "features": [
          {"type": "doping", "dopant": "donor", "N0": "1e13[1/cm^3]", "selection": {"only": ["si"]}},
          {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["si"], "side": "bottom"}},
          {"type": "densitygradient", "holes": false, "gamman": "1", "mn": "1", "insulators": "%1", "deltan": "0.3[nm]",
           "selection": {"only": ["si"]}}]}],
        "mesh": {"size": "normal"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                     .arg(insulators)
                                     .toUtf8();
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const Solution& s = *r.study.solutions.front();
            const Locator locator(s.mesh());
            auto n = [&](double y) { return evaluateAt(s, locator, QStringLiteral("semi.n"), QPointF(0.005, y)).value_or(NAN); };
            const double n0 = n(-0.04);
            double D = 0;
            const int k = 8000;
            for (int j = 0; j < k; ++j) D += (n0 - n(-(j + 0.5) * 0.01 / k)) * 0.01e-6 / k;
            const double expected = insulators == QLatin1String("free") ? 0.0 : n0 * L * lacking(insulators == QLatin1String("wall") ? 0.0 : s0);
            const double atOxide = n(-1e-7) / n0;
            const QString said = QStringLiteral("%1: %2 lacking, %3 exactly; at the oxide %4 of n0").arg(insulators).arg(D).arg(expected).arg(atOxide);
            if (insulators == QLatin1String("free")) {
                QVERIFY2(std::abs(D) < 1e-6 * n0 * L, qPrintable(said));
                QVERIFY2(std::abs(atOxide - 1) < 1e-6, qPrintable(said));
                continue;
            }
            QVERIFY2(std::abs(D / expected - 1) < 5e-3, qPrintable(said));
            QVERIFY2(insulators == QLatin1String("wall") ? atOxide < 1e-4 : std::abs(atOxide / s0 - 1) < 5e-3, qPrintable(said));
            // (Its profile the exact one's: at L, (√n)' from 0 to there.)
            if (insulators == QLatin1String("wall")) {
                double x = 0;
                const int steps = 20000;
                for (int j = 0; j < steps; ++j) {
                    const double t = (j + 0.5) / steps * std::sqrt(n(-L * 1e6) / n0);
                    x += 1 / std::sqrt(t * t * std::log(t * t) - t * t + 1) * std::sqrt(n(-L * 1e6) / n0) / steps;
                }
                QVERIFY2(std::abs(x - 1) < 5e-3, qPrintable(QStringLiteral("n(L) %1 of n0 lies at %2 L exactly").arg(n(-L * 1e6) / n0).arg(x)));
            }
        }
    }

    void densityGradientAgainstStates()
    {
        // The MOS capacitor's inversion layers on one mesh (0.2 nm at the
        // oxide): silicon's electrons at 2 V (Schrödinger-Poisson's two sets
        // of valleys) and its holes at -2.5 V, n-type (heavy and light,
        // 0.49 and 0.16 m0) - a density gradient of its defaults (γ 5 and
        // 2.6, the density of states' masses) the states' carriers per area
        // to 1.5 % and their centroid to 2.5 % (1.3 % and 0.3 %; γ 4, -4 %),
        // both fewer than classically
        // and farther out; at rest its quasi-Fermi level flat with the
        // quantum potential in its band; at rest in a few turns (the
        // set-up's own walk to its voltages first, then the step's).
        for (const bool holes : {false, true}) {
            const QString what = holes ? QStringLiteral("holes") : QStringLiteral("electrons");
            const QString carrier = holes ? QStringLiteral("p") : QStringLiteral("n");
            const QString semi = holes ? QStringLiteral(R"(, {"type": "quantum", "electrons": false, "holes": true, "selection": {"only": ["surface"]}})")
                                       : QStringLiteral(R"(, {"type": "quantum", "electrons": true, "selection": {"only": ["surface"]}})");
            const QString qw = holes ? QStringLiteral(R"(,
          {"type": "quantum", "tag": "qw", "space": "1d", "axis": "y", "at": "0.002[um]", "h1d": "0.1[nm]", "electrons": false, "heavy": true, "light": true,
           "V": "semi.V", "etap": "semi.Ev - semi.Efp", "selection": {"only": ["surface"]}, "features": [
            {"type": "material", "source": "user", "Ec": "1.12[eV]", "Ev": "0[eV]", "me": "0.26", "mhh": "0.49", "mlh": "0.16", "selection": {"all": true}}]})")
                                     : QStringLiteral(R"(,
          {"type": "quantum", "tag": "qw", "space": "1d", "axis": "y", "at": "0.002[um]", "h1d": "0.1[nm]", "electrons": true, "heavy": false, "light": false,
           "V": "semi.V", "etan": "semi.Efn - semi.Ec", "selection": {"only": ["surface"]}, "features": [
            {"type": "material", "source": "user", "Ec": "0[eV]", "Ev": "-1.12[eV]", "me": "0.916", "valleys": "%1", "selection": {"all": true}}]})")
                                           .arg(QStringLiteral("Si(100)"));
            const QString dg = QStringLiteral(R"(, {"type": "densitygradient", "electrons": %1, "holes": %2, "selection": {"only": ["bulk", "surface"]}})")
                                   .arg(holes ? QStringLiteral("false") : QStringLiteral("true"), holes ? QStringLiteral("true") : QStringLiteral("false"));
            double sheet[3] = {NAN, NAN, NAN}, centroid[3] = {NAN, NAN, NAN};
            QStringList said;
            for (int way = 0; way < 3; ++way) {   // classical, the states', the density gradient's
                QByteArray json = mosCapacitor(way == 1 ? semi : way == 2 ? dg : QString(),
                                               way == 1 ? QStringLiteral(R"({"type": "states", "states": 8, "consistent": true})") : QStringLiteral(R"({"type": "stationary"})"),
                                               QStringLiteral("0.004"), QStringLiteral("0.0002"));
                json.replace(R"("expression": "0[V]")", holes ? QByteArray(R"("expression": "-2.5[V]")") : QByteArray(R"("expression": "2[V]")"));
                if (holes) json.replace(R"("dopant": "acceptor")", R"("dopant": "donor")");
                if (way == 1) json.replace(QByteArray("]}],\n        \"mesh\""), QByteArray("]}") + qw.toUtf8() + QByteArray("],\n        \"mesh\""));
                const Run r = run(modelOf(json));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                const Solution& s = *r.study.solutions.front();
                const Locator locator(s.mesh());
                auto at = [&](const QString& e, double y) { return evaluateAt(s, locator, e, QPointF(0.002, y)).value_or(NAN); };
                const QString density = way == 1 ? QStringLiteral("qw.") + carrier : QStringLiteral("semi.") + carrier;
                const int k = 2000;
                double sum = 0, moment = 0;
                for (int j = 0; j < k; ++j) {
                    const double y = -(j + 0.5) * 0.02 / k, c = at(density, y);
                    sum += c * 0.02e-6 / k;
                    moment += c * -y * 1e-6 * 0.02e-6 / k;
                }
                sheet[way] = sum;
                centroid[way] = moment / sum;
                said << QStringLiteral("%1: %2 cm⁻², centroid %3 nm").arg(way == 0 ? QStringLiteral("classical") : way == 1 ? QStringLiteral("states") : QStringLiteral("density gradient")).arg(sum * 1e-4, 0, 'g', 4).arg(centroid[way] * 1e9, 0, 'f', 3);
                if (way == 2) {
                    int turns = 0;
                    static const QRegularExpression in(QStringLiteral("density gradient at rest in (\\d+) turns"));
                    for (const QString& line : s.log)
                        if (const QRegularExpressionMatch mt = in.match(line); mt.hasMatch()) turns = mt.captured(1).toInt();
                    QVERIFY2(turns >= 1 && turns <= 15, qPrintable(s.log.join(QLatin1String("; "))));
                    // (From the classical carriers in 7 and 8 turns - 11
                    // were its depleted nodes' moves counted too.)
                    static const QRegularExpression walk(QStringLiteral("density gradient at rest from the classical carriers in (\\d+) turns"));
                    int walked = 0;
                    for (const QString& line : s.log)
                        if (const QRegularExpressionMatch mt = walk.match(line); mt.hasMatch()) walked = mt.captured(1).toInt();
                    QVERIFY2(walked >= 2 && walked <= 9, qPrintable(s.log.join(QLatin1String("; "))));
                    const QString level = holes ? QStringLiteral("semi.Efp") : QStringLiteral("semi.Efn");
                    const double top = at(level, -0.0002), down = at(level, -0.015);
                    QVERIFY2(std::abs(top - down) < 1e-6 * Q, qPrintable(QStringLiteral("%1 %2 and %3 eV").arg(level).arg(top / Q).arg(down / Q)));
                }
            }
            const QString all = what + QStringLiteral(": ") + said.join(QLatin1String("; "));
            QVERIFY2(std::abs(sheet[2] / sheet[1] - 1) < 0.015, qPrintable(all));
            QVERIFY2(std::abs(centroid[2] / centroid[1] - 1) < 0.025, qPrintable(all));
            QVERIFY2(sheet[2] < 0.97 * sheet[0] && centroid[2] > 1.5 * centroid[0], qPrintable(all));
        }
    }

    void densityGradientSwept()
    {
        // The MOS capacitor's electrons swept from 1.5 V to 2 V: its second
        // point started from the first's quantum potentials, at rest in a
        // few turns - 4: more than one, Anderson's mixing at work (6
        // without) - and the same as 2 V solved alone to 1e-4 (3.9e-5).
        const QString dg = QStringLiteral(R"(, {"type": "densitygradient", "holes": false, "selection": {"only": ["bulk", "surface"]}})");
        auto sheetOf = [](const Solution& s) {
            const Locator locator(s.mesh());
            const int k = 2000;
            double sum = 0;
            for (int j = 0; j < k; ++j) sum += evaluateAt(s, locator, QStringLiteral("semi.n"), QPointF(0.002, -(j + 0.5) * 0.02 / k)).value_or(NAN) * 0.02e-6 / k;
            return sum;
        };
        auto turnsOf = [](const Solution& s) {
            static const QRegularExpression in(QStringLiteral("density gradient at rest in (\\d+) turns"));
            QList<int> turns;
            for (const QString& line : s.log)
                if (const QRegularExpressionMatch mt = in.match(line); mt.hasMatch()) turns << mt.captured(1).toInt();
            return turns;
        };
        const Run swept = run(modelOf(mosCapacitor(dg, QStringLiteral(R"({"type": "sweep", "parameters": [["Vg", "1.5, 2", "V"]]}, {"type": "stationary"})"),
                                                   QStringLiteral("0.004"), QStringLiteral("0.0002"))));
        QVERIFY2(swept.error.isEmpty(), qPrintable(swept.error));
        QCOMPARE(int(swept.study.solutions.size()), 2);
        QByteArray json = mosCapacitor(dg, QStringLiteral(R"({"type": "stationary"})"), QStringLiteral("0.004"), QStringLiteral("0.0002"));
        json.replace(R"("expression": "0[V]")", R"("expression": "2[V]")");
        const Run alone = run(modelOf(json));
        QVERIFY2(alone.error.isEmpty(), qPrintable(alone.error));
        const double a = sheetOf(*swept.study.solutions.back()), b = sheetOf(*alone.study.solutions.front());
        const QList<int> turns = turnsOf(*swept.study.solutions.back());
        QStringList words;
        for (int t : turns) words << QString::number(t);
        const QString said = QStringLiteral("swept %1 cm⁻², alone %2 (%3); its turns %4").arg(a * 1e-4).arg(b * 1e-4).arg(a / b - 1).arg(words.join(QLatin1String(", ")));
        QVERIFY2(std::abs(a / b - 1) < 1e-4, qPrintable(said));
        QVERIFY2(!turns.isEmpty() && turns.back() >= 2 && turns.back() <= 5, qPrintable(said));
    }

    void densityGradientAtASchottkyContact()
    {
        // n-type silicon (1e17 cm⁻³) on a line, a Schottky contact (0.6 eV)
        // at its top, at rest: its electrons' density gradient classical at
        // the contact (Λ nought, as at an ohmic one) - the electrons there
        // the classical ones, though depleted beside it.
        auto line = [](const QString& dg) {
            return modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "si", "position": ["0", "-0.1"], "size": ["0.01", "0.1"]}],
        "materials": [{"material": "Silicon", "selection": {"only": ["si"]}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "space": "1d", "axis": "y", "h1d": "0.05[nm]", "features": [
          {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"only": ["si"]}},
          {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["si"], "side": "bottom"}},
          {"type": "schottky", "name": "a", "V0": "0[V]", "phiB": "0.6[eV]", "selection": {"of": ["si"], "side": "top"}} %1]}],
        "mesh": {"size": "normal"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                 .arg(dg)
                                 .toUtf8());
        };
        const Run classical = run(line(QString()));
        QVERIFY2(classical.error.isEmpty(), qPrintable(classical.error));
        const Run quantum = run(line(QStringLiteral(R"(, {"type": "densitygradient", "holes": false, "gamman": "1", "mn": "1", "selection": {"only": ["si"]}})")));
        QVERIFY2(quantum.error.isEmpty(), qPrintable(quantum.error));
        auto n = [](const Run& r, double y) {
            const Solution& s = *r.study.solutions.front();
            return evaluateAt(s, Locator(s.mesh()), QStringLiteral("semi.n"), QPointF(0.005, y)).value_or(NAN);
        };
        const QString said = QStringLiteral("at the contact %1 against classically %2; 2 nm in %3 against %4")
                                 .arg(n(quantum, -1e-7)).arg(n(classical, -1e-7)).arg(n(quantum, -0.002)).arg(n(classical, -0.002));
        QVERIFY2(std::abs(n(quantum, -1e-7) / n(classical, -1e-7) - 1) < 1e-3, qPrintable(said));
        QVERIFY2(std::abs(n(quantum, -0.002) / n(classical, -0.002) - 1) > 1e-2, qPrintable(said));
    }

    void densityGradientUnderBias()
    {
        // A bar of n-type silicon (1e18 cm⁻³) 50 nm by 20 under an oxide,
        // 50 mV across it: its electrons held off the oxide, it passes less
        // than classically - free, as much (√n flat but where the current
        // bends it, by its contacts: 4e-6 of it). In frequency its
        // conductance at 1 kHz its I/V; in time, a gate on its oxide
        // stepped to 1 V, each step's own quantum potentials (not the
        // start's): at 0.5 ps the current at rest at 1 V.
        auto bar = [](const QString& dg, const QString& steps, const QString& gate = QString()) {
            return modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "bar", "position": ["0", "-0.02"], "size": ["0.05", "0.02"]},
                     {"type": "rectangle", "name": "oxide", "size": ["0.05", "0.005"]}],
        "materials": [{"material": "Silicon", "selection": {"only": ["bar"]}},
                      {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "donor", "N0": "1e18[1/cm^3]", "selection": {"only": ["bar"]}},
          {"type": "ohmic", "name": "a", "V0": "0.05[V]", "selection": {"of": ["bar"], "side": "left"}},
          {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["bar"], "side": "right"}} %3 %1]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.002"}}],
      "studies": [{"type": "study", "steps": [%2]}]})json")
                                 .arg(dg, steps,
                                      gate.isEmpty() ? QString()
                                                     : QStringLiteral(R"(, {"type": "gate", "name": "g", "V0": "%1", "phim": "4.05[eV]", "selection": {"of": ["oxide"], "side": "top"}})").arg(gate))
                                 .toUtf8());
        };
        const QString wall = QStringLiteral(R"(, {"type": "densitygradient", "holes": false, "selection": {"only": ["bar"]}})");
        const QString free = QStringLiteral(R"(, {"type": "densitygradient", "holes": false, "insulators": "free", "selection": {"only": ["bar"]}})");
        const QString atRest = QStringLiteral(R"({"type": "stationary"})");
        const Run classical = run(bar(QString(), atRest));
        QVERIFY2(classical.error.isEmpty(), qPrintable(classical.error));
        const double I0 = global(*classical.solution, QStringLiteral("semi.I_a"));
        const Run loose = run(bar(free, atRest));
        QVERIFY2(loose.error.isEmpty(), qPrintable(loose.error));
        const double Ifree = global(*loose.solution, QStringLiteral("semi.I_a"));
        QVERIFY2(std::abs(Ifree / I0 - 1) < 2e-5, qPrintable(QStringLiteral("free %1 A against classically %2 (%3)").arg(Ifree).arg(I0).arg(Ifree / I0 - 1)));
        const Run held = run(bar(wall, atRest + QStringLiteral(R"(, {"type": "frequency", "frequencies": "1[kHz]"})")));
        QVERIFY2(held.error.isEmpty(), qPrintable(held.error));
        const double I = global(*held.study.solutions.front(), QStringLiteral("semi.I_a"));
        QVERIFY2(I > 0 && I < 0.995 * I0 && I > 0.8 * I0, qPrintable(QStringLiteral("held off the oxide %1 A against classically %2").arg(I).arg(I0)));
        const double G = global(*held.study.solutions.back(), QStringLiteral("semi.Gaa"));
        QVERIFY2(std::abs(G * 0.05 / I - 1) < 0.01, qPrintable(QStringLiteral("G %1 S, I/V %2").arg(G).arg(I / 0.05)));
        const Run on = run(bar(wall, atRest, QStringLiteral("1[V]")));
        QVERIFY2(on.error.isEmpty(), qPrintable(on.error));
        const double Ion = global(*on.solution, QStringLiteral("semi.I_a"));
        const Run inTime = run(bar(wall, QStringLiteral(R"({"type": "transient", "times": "0, 0.5[ps]", "rtol": "1e-3"})"), QStringLiteral("1[V]*(t > 0)")));
        QVERIFY2(inTime.error.isEmpty(), qPrintable(inTime.error));
        const double It = global(*inTime.study.solutions.back(), QStringLiteral("semi.I_a"));
        // (In about as many steps as classically - 212 to 182 -, from a
        // start at rest and each step from its own start, a step taken
        // again not from the one given up: 264 and 284 without.)
        auto stepsOf = [](const Run& r) {
            static const QRegularExpression taken(QStringLiteral("(\\d+) steps taken, (\\d+) taken again"));
            for (const QString& line : r.solution->log)
                if (const QRegularExpressionMatch mt = taken.match(line); mt.hasMatch()) return mt.captured(1).toInt() + mt.captured(2).toInt();
            return -1;
        };
        const Run plain = run(bar(QString(), QStringLiteral(R"({"type": "transient", "times": "0, 0.5[ps]", "rtol": "1e-3"})"), QStringLiteral("1[V]*(t > 0)")));
        QVERIFY2(plain.error.isEmpty(), qPrintable(plain.error));
        QVERIFY2(stepsOf(plain) > 0 && stepsOf(inTime) > 0 && stepsOf(inTime) < 1.3 * stepsOf(plain),
                 qPrintable(QStringLiteral("%1 steps (and taken again), classically %2").arg(stepsOf(inTime)).arg(stepsOf(plain))));
        QVERIFY2(std::abs(It / Ion - 1) < 1e-3 && Ion > 1.05 * I,
                 qPrintable(QStringLiteral("at 0.5 ps %1 A, at rest at 1 V %2 (without the gate %3)").arg(It).arg(Ion).arg(I)));
        // Not at rest in its turns: said as not converged.
        QString few = wall;
        few.replace(QStringLiteral(R"("holes": false)"), QStringLiteral(R"("holes": false, "dgiterations": 1)"));
        const Run cut = run(bar(few, atRest));
        const QString words = cut.error + cut.study.warnings.join(QLatin1String("; "));
        QVERIFY2(words.contains(QLatin1String("its density gradient did not converge in 1 turns")), qPrintable(words));
    }

    void densityGradientRefused()
    {
        // Its domains a semiconductor's, one material's, without
        // Schrödinger-Poisson; its γ, mass and decay lengths more than 0;
        // two of them the same at the insulators.
        auto refused = [](const QString& dg, const QString& extra = QString()) {
            const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "a", "position": ["0", "-0.02"], "size": ["0.02", "0.01"]},
                     {"type": "rectangle", "name": "b", "position": ["0", "-0.01"], "size": ["0.02", "0.01"]},
                     {"type": "rectangle", "name": "oxide", "size": ["0.02", "0.005"]}],
        "materials": [{"material": "Silicon", "selection": {"only": ["a"]}},
                      {"material": "%2", "selection": {"only": ["b"]}},
                      {"material": "Silicon dioxide", "selection": {"only": ["oxide"]}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "donor", "N0": "1e18[1/cm^3]", "selection": {"only": ["a", "b"]}},
          {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["a"], "side": "bottom"}},
          {"type": "densitygradient" %1}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.002"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                                .arg(dg, extra.isEmpty() ? QStringLiteral("Silicon") : extra)
                                                .toUtf8()));
            return r.error + r.study.warnings.join(QLatin1String("; "));
        };
        const QString ok = refused(QStringLiteral(R"(, "selection": {"only": ["a", "b"]})"));
        QVERIFY2(!ok.contains(QLatin1String("Density Gradient")) && !ok.contains(QLatin1String("density gradient did not")), qPrintable(ok));
        QVERIFY2(refused(QStringLiteral(R"(, "selection": {"only": ["a", "b"]})"), QStringLiteral("Germanium")).contains(QLatin1String("a heterojunction meets the domains of its Density Gradient")),
                 qPrintable(refused(QStringLiteral(R"(, "selection": {"only": ["a", "b"]})"), QStringLiteral("Germanium"))));
        const QString oxide = refused(QStringLiteral(R"(, "selection": {"only": ["a", "oxide"]})"));
        QVERIFY2(oxide.contains(QLatin1String("domain 3 is no semiconductor")), qPrintable(oxide));
        for (const QString& bad : {QStringLiteral(R"(, "gamman": "0")"), QStringLiteral(R"(, "mp": "-1")")}) {
            const QString why = refused(bad + QStringLiteral(R"(, "selection": {"only": ["a"]})"));
            QVERIFY2(why.contains(QStringLiteral("its γ and mass must be more than 0")), qPrintable(why));
        }
        const QString delta = refused(QStringLiteral(R"(, "insulators": "barrier", "deltap": "0[nm]", "selection": {"only": ["a"]})"));
        QVERIFY2(delta.contains(QLatin1String("its decay lengths must be more than 0")), qPrintable(delta));
        // (Two: their own γ by domain, the rest shared.)
        const QString two = refused(QStringLiteral(R"(, "selection": {"only": ["a"]}}, {"type": "densitygradient", "gamman": "3", "selection": {"only": ["b"]})"));
        QVERIFY2(!two.contains(QLatin1String("Density Gradient")), qPrintable(two));
        // (Their tolerance a number: 1e-4 and 0.0001 the same.)
        const QString same = refused(QStringLiteral(R"(, "dgtolerance": "1e-4", "selection": {"only": ["a"]}}, {"type": "densitygradient", "dgtolerance": "0.0001", "selection": {"only": ["b"]})"));
        QVERIFY2(!same.contains(QLatin1String("Density Gradient")), qPrintable(same));
        const QString apart = refused(QStringLiteral(R"(, "selection": {"only": ["a"]}}, {"type": "densitygradient", "insulators": "free", "selection": {"only": ["b"]})"));
        QVERIFY2(apart.contains(QLatin1String("its insulators, tolerance and iterations another Density Gradient's")), qPrintable(apart));
        const QString lengths = refused(QStringLiteral(R"(, "insulators": "barrier", "selection": {"only": ["a"]}}, {"type": "densitygradient", "insulators": "barrier", "deltan": "0.2[nm]", "selection": {"only": ["b"]})"));
        QVERIFY2(lengths.contains(QLatin1String("its electrons' decay length another Density Gradient's")), qPrintable(lengths));
        const QString both = refused(QStringLiteral(R"(, "selection": {"only": ["a"]}}, {"type": "quantum", "selection": {"only": ["a"]})"));
        QVERIFY2(both.contains(QStringLiteral("has Schrödinger-Poisson's quantum potential already")), qPrintable(both));
    }

    void theCarriersHeat()
    {
        // A pn junction (p 1e18 cm⁻³, n 1e16, 1 µm each, mobilities by doping,
        // lifetimes 10 ns) forward at 0.6 V: the heat its carriers leave, ∫
        // semi.H - their Joule heat, each edge's currents through their
        // quasi-Fermi potentials' drop, and the pairs' q R (φp - φn) -, the
        // power it takes, I V, to 1e-3.
        // (A sanitized build's mesh 20 nm, not 10.)
        const Run r = run(modelOf(diodeHeat(QStringLiteral("0.6[V]"), slowBuild() ? QStringLiteral("0.02") : QStringLiteral("0.01"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        Node heat;
        heat.type = QStringLiteral("integral");
        heat.props.insert(QStringLiteral("expression"), QStringLiteral("semi.H*1[m]"));
        heat.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
        const DerivedResult d = evaluateDerived(s, heat);
        QVERIFY2(!d.values.isEmpty(), qPrintable(d.error));
        const double H = d.values.front().value, IV = global(s, QStringLiteral("semi.I_a")) * 0.6;
        qInfo("the carriers' heat %.6g W, I V %.6g W", H, IV);
        QVERIFY2(IV > 0 && std::abs(H / IV - 1) < 1e-3, qPrintable(QStringLiteral("%1 %2").arg(H).arg(IV)));
    }

    void selfHeating()
    {
        // A bar of n-type silicon (1e17 cm⁻³), 20 µm by 1 µm, 4 V across it,
        // its ends held at 300 K; its heat (semi.H) a heat physics' source,
        // its mobility at that one's temperature (TL = ht.T: (T/300 K)^-2.5)
        // - the two solved in turn. Its current the one-dimensional
        // problem's, -(k(T) T')' = J² ρ(T), ρ = ρ300 (T/300 K)^2.5, k the
        // library's silicon's (130 W/(m K) (T/300 K)^-1.65), V = J ∫ρ dx -
        // to 0.02 % (its middle's warming to 0.2 %); some 16 % below the bar's
        // at 300 K.
        const double L = 20e-6, A = 1e-6, V = 4, rho0 = 1 / (Q * 1e23 * 0.14);
        double peak = NAN;
        const double expected = selfHeated(L, V, &peak) * A, cold = V / (rho0 * L) * A;
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "left", "size": ["10", "1"]},
                         {"type": "rectangle", "name": "right", "position": ["10", "0"], "size": ["10", "1"]}],
            "materials": [{"material": "Silicon", "selection": {"all": true}}],
            "physics": [{"type": "semiconductor", "tag": "semi", "TL": "ht.T", "features": [
              {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"all": true}},
              {"type": "ohmic", "name": "1", "V0": "0[V]", "selection": {"of": ["left"], "side": "left"}},
              {"type": "ohmic", "name": "2", "V0": "4[V]", "selection": {"of": ["right"], "side": "right"}}]},
             {"type": "heat", "tag": "ht", "features": [
              {"type": "source", "Q0": "semi.H", "selection": {"all": true}},
              {"type": "init", "T0": "300[K]", "selection": {"all": true}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["left"], "side": "left"}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["right"], "side": "right"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                      .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double I = std::abs(global(*r.solution, QStringLiteral("semi.I_2")));
        const double Tmid = at1(*r.solution, QStringLiteral("ht.T"), 10, 0.5);
        qInfo("self-heating: %.6g A (the one-dimensional problem's %.6g, at 300 K %.6g); %.2f K at its middle (%.2f)", I, expected, cold, Tmid, peak);
        QVERIFY2(std::abs(I / expected - 1) < 2e-4, qPrintable(QStringLiteral("%1 %2").arg(I).arg(expected)));
        QVERIFY2(std::abs(Tmid - peak) < 0.002 * (peak - 300), qPrintable(QStringLiteral("%1 %2").arg(Tmid).arg(peak)));
    }

    void latticeTemperatureOneWay()
    {
        // The bar at 0.1 V, warmed by a heat source of its own (1e14 W/m³,
        // its ends at 300 K: Kirchhoff's U = Q x (L - x)/2k, its conductivity
        // of heat the library's silicon's, of T), its mobility at
        // that temperature - the semiconductor reading the heat physics,
        // not read by it: solved after it all the same. Its current V/∫ρ,
        // ρ = ρ300 (T/300 K)^2.5, to 0.02 %.
        const double L = 20e-6, A = 1e-6, k = 130, n = 1e23, mu = 0.14, V = 0.1, Qh = 1e14;
        const double rho0 = 1 / (Q * n * mu);
        double sum = 0;
        const int m = 4000;
        for (int i = 0; i < m; ++i) {
            const double x = (i + 0.5) * L / m, T = kirchhoffTemperature(Qh * x * (L - x) / (2 * k));
            sum += rho0 * std::pow(T / 300, 2.5) * L / m;
        }
        const double expected = V / sum * A;
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "left", "size": ["10", "1"]},
                         {"type": "rectangle", "name": "right", "position": ["10", "0"], "size": ["10", "1"]}],
            "materials": [{"material": "Silicon", "selection": {"all": true}}],
            "physics": [{"type": "semiconductor", "tag": "semi", "TL": "ht.T", "features": [
              {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"all": true}},
              {"type": "ohmic", "name": "1", "V0": "0[V]", "selection": {"of": ["left"], "side": "left"}},
              {"type": "ohmic", "name": "2", "V0": "0.1[V]", "selection": {"of": ["right"], "side": "right"}}]},
             {"type": "heat", "tag": "ht", "features": [
              {"type": "source", "Q0": "1e14[W/m^3]", "selection": {"all": true}},
              {"type": "init", "T0": "300[K]", "selection": {"all": true}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["left"], "side": "left"}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["right"], "side": "right"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                      .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double I = std::abs(global(*r.solution, QStringLiteral("semi.I_2")));
        qInfo("one way: %.6g A (∫ρ's %.6g; at 300 K %.6g)", I, expected, V / (rho0 * L) * A);
        QVERIFY2(std::abs(I / expected - 1) < 2e-4, qPrintable(QStringLiteral("%1 %2").arg(I).arg(expected)));
    }

    void bandToBandTunnelling()
    {
        // A p⁺-i-n⁺ diode (1e20 cm⁻³, 50 nm of 1e15, 1e20; meshed at 2 nm, a
        // sanitized build's 4), reversed by 2 and
        // 2.3 V, its pairs made by band-to-band tunnelling alone (silicon's:
        // A 4e14 cm^-1/2 V^-5/2 s^-1, B 1.9e7 V/cm, γ 2.5). Generation alone:
        // - its current q Σ A E^γ e^(-B/E) over its triangles, each at its
        //   field (0.63 MV/cm through its i layer, a little more at its edges:
        //   24 % more current than the i layer's middle's alone), to 1 %;
        // Hurkx's:
        // - its current q ∫ G, G = -semi.R, to 1 %; 0.64 of generation
        //   alone's (the junctions' carriers spilling some 10 nm into the
        //   field: there (n p - ni²)/((n + ni)(p + ni)) about -ni/p);
        // - none at 0 V; without the feature only the diode's own (its
        //   contacts' minority carriers diffusing, 7e-17 A), under a
        //   hundredth of it.
        const double A = 4e14 * 1e6 * std::pow(1e-2, 2.5), B = 1.9e9, gamma = 2.5, W = 50e-9;
        auto G = [&](double E) { return A * std::pow(E, gamma) * std::exp(-B / E); };
        auto pin = [&](const QString& kind) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "parameters": [{"name": "Va", "expression": "0[V]"}],
              "components": [{"unit": "nm",
                "geometry": [{"type": "rectangle", "name": "p", "position": ["-100", "0"], "size": ["100", "20"]},
                             {"type": "rectangle", "name": "i", "size": ["50", "20"]},
                             {"type": "rectangle", "name": "n", "position": ["50", "0"], "size": ["100", "20"]}],
                "materials": [{"material": "Silicon", "selection": {"all": true}}],
                "physics": [{"type": "semiconductor", "tag": "semi", "features": [
                  {"type": "doping", "dopant": "acceptor", "N0": "1e20[1/cm^3]", "selection": {"only": ["p"]}},
                  {"type": "doping", "dopant": "donor", "N0": "1e15[1/cm^3]", "selection": {"only": ["i"]}},
                  {"type": "doping", "dopant": "donor", "N0": "1e20[1/cm^3]", "selection": {"only": ["n"]}} %1,
                  {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["p"], "side": "left"}},
                  {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["n"], "side": "right"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "%2"}}],
              "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["Va", "0, -2, -2.3", "V"]]}, {"type": "stationary"}]}]})json")
                .arg(kind.isEmpty() ? QString() : QStringLiteral(R"(, {"type": "btbt", "kind": "%1", "selection": {"all": true}})").arg(kind))
                .arg(slowBuild() ? QStringLiteral("4") : QStringLiteral("2"))
                .toUtf8();
        };
        QStringList said;
        double alone[3] = {0, 0, 0};
        for (const QString& kind : {QStringLiteral("generation"), QStringLiteral("hurkx")}) {
            const bool hurkx = kind == QLatin1String("hurkx");
            const Run r = run(modelOf(pin(kind)));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            QCOMPARE(int(r.study.solutions.size()), 3);
            double I[3], Emid[3];
            for (int k = 0; k < 3; ++k) {
                Solution& s = *r.study.solutions[std::size_t(k)];
                I[k] = global(s, QStringLiteral("semi.I_k"));
                Emid[k] = at1(s, QStringLiteral("semi.normE"), 25, 10);
                if (k == 0) continue;
                Node gen;
                gen.type = QStringLiteral("integral");
                gen.props.insert(QStringLiteral("expression"), QStringLiteral("-1.602176634e-19[C]*semi.R*1[m]"));
                gen.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
                const DerivedResult d = evaluateDerived(s, gen);
                QVERIFY2(!d.values.isEmpty(), qPrintable(d.error));
                // (Its own G over the triangles, each at its field - the
                // potential's linear in each: the field its own throughout.)
                double along = 0;
                const Locator locator(s.mesh());
                for (const auto& tri : s.mesh().triangles) {
                    if (hurkx) break;
                    const QPointF a = s.mesh().nodes[std::size_t(tri[0])], b = s.mesh().nodes[std::size_t(tri[1])], c = s.mesh().nodes[std::size_t(tri[2])];
                    const double area = std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y())) / 2 * 1e-18;
                    const std::optional<double> E = evaluateAt(s, locator, QStringLiteral("semi.normE"), (a + b + c) / 3.0);
                    if (E) along += G(*E) * area;
                }
                const double qG = d.values.front().value, own = hurkx ? NAN : Q * along, middle = Q * G(Emid[k]) * W * 20e-9;
                said << QStringLiteral("%1 at %2 V: %3 A (q ∫ G %4; its own G by triangle %5; the i layer's middle's, %6 MV/cm, %7)")
                            .arg(kind)
                            .arg(k == 1 ? -2 : -2.3)
                            .arg(I[k], 0, 'g', 5)
                            .arg(qG, 0, 'g', 5)
                            .arg(own, 0, 'g', 5)
                            .arg(Emid[k] / 1e8, 0, 'f', 3)
                            .arg(middle, 0, 'g', 5);
                QVERIFY2(I[k] > 0 && std::abs(I[k] / qG - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
                if (!hurkx) {
                    QVERIFY2(std::abs(I[k] / own - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
                    alone[k] = I[k];
                } else
                    QVERIFY2(I[k] < 0.8 * alone[k] && I[k] > 0.5 * alone[k], qPrintable(said.join(QLatin1String("; "))));
            }
            if (hurkx) QCOMPARE(I[0], 0.0);
        }
        qInfo("band-to-band tunnelling: %s", qPrintable(said.join(QLatin1String("; "))));
        const Run off = run(modelOf(pin(QString())));
        QVERIFY2(off.error.isEmpty(), qPrintable(off.error));
        const double without = std::abs(global(*off.study.solutions.back(), QStringLiteral("semi.I_k")));
        qInfo("without tunnelling at -2.3 V: %.4g A", without);
        QVERIFY(without < 0.01 * alone[2]);
    }

    void newtonStopsNotShortOfTheSolution()
    {
        // Newton's method on a Jacobian not its equations' own - band-to-band
        // tunnelling's derivative by the field dropped (the tests' fault) -
        // took steps grown small short of the solution for one: a p⁺-i-n⁺
        // diode's reverse current at 2 V 2.36e-8 A where it is 1.85e-12. Its
        // equations asked too - each node's imbalance against the flows
        // through it, to 1e-6 -, it goes on to the solution (or finds none):
        // never a wrong current. Its Jacobian whole, the same.
        const QByteArray pin = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "parameters": [{"name": "Va", "expression": "0[V]"}],
          "components": [{"unit": "nm",
            "geometry": [{"type": "rectangle", "name": "p", "position": ["-100", "0"], "size": ["100", "20"]},
                         {"type": "rectangle", "name": "i", "size": ["50", "20"]},
                         {"type": "rectangle", "name": "n", "position": ["50", "0"], "size": ["100", "20"]}],
            "materials": [{"material": "Silicon", "selection": {"all": true}}],
            "physics": [{"type": "semiconductor", "tag": "semi", "features": [
              {"type": "doping", "dopant": "acceptor", "N0": "1e20[1/cm^3]", "selection": {"only": ["p"]}},
              {"type": "doping", "dopant": "donor", "N0": "1e15[1/cm^3]", "selection": {"only": ["i"]}},
              {"type": "doping", "dopant": "donor", "N0": "1e20[1/cm^3]", "selection": {"only": ["n"]}},
              {"type": "btbt", "kind": "generation", "selection": {"all": true}},
              {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["p"], "side": "left"}},
              {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["n"], "side": "right"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "2"}}],
          "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["Va", "0, -2", "V"]]}, {"type": "stationary"}]}]})json")
                                   .toUtf8();
        // The current at -2 V and q ∫ G there (none: no solution found); its
        // way to -2 V's steps in \a steps.
        auto solve = [&pin](bool fault, QString* said, int* steps) -> std::pair<double, double> {
            setSemiconductorJacobianFault(fault);
            const auto back = qScopeGuard([] { setSemiconductorJacobianFault(false); });
            QStringList told;
            Run r;
            r.study = toldRun(modelOf(pin), &told);
            r.error = r.study.ok() ? QString() : r.study.error;
            // (Newton's steps of its first step, from rest - the way's after
            // it each started on the line of the last two since, the fault's
            // all but none: 19 of Newton's both ways, its first 6 against 4;
            // on a sanitized build's coarser mesh, 4 and 4: its mesh the
            // same on every build.)
            static const QRegularExpression first(QStringLiteral("\\(point 2 of 2\\): .* \\(step 1, .*Newton's step (\\d+),"));
            *steps = 0;
            for (const QString& w : told)
                if (const QRegularExpressionMatch m = first.match(w); m.hasMatch()) *steps = std::max(*steps, m.captured(1).toInt());
            if (!r.error.isEmpty()) {
                *said = r.error;
                return {NAN, NAN};
            }
            Solution& s = *r.study.solutions.back();
            Node gen;
            gen.type = QStringLiteral("integral");
            gen.props.insert(QStringLiteral("expression"), QStringLiteral("-1.602176634e-19[C]*semi.R*1[m]"));
            gen.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
            const DerivedResult d = evaluateDerived(s, gen);
            const double I = global(s, QStringLiteral("semi.I_k")), qG = d.values.isEmpty() ? NAN : d.values.front().value;
            *said = QStringLiteral("%1 A at -2 V (q ∫ G %2), its first step in %3 of Newton's steps").arg(I, 0, 'g', 6).arg(qG, 0, 'g', 6).arg(*steps);
            return {I, qG};
        };
        QString said;
        int brokenSteps = 0, wholeSteps = 0;
        const auto [broken, brokenG] = solve(true, &said, &brokenSteps);
        qInfo("its Jacobian without the field's term: %s", qPrintable(said));
        const bool noSolution = std::isnan(broken) && said.contains(QLatin1String("no solution found"));
        QVERIFY2(noSolution || std::abs(broken / brokenG - 1) < 0.01, qPrintable(said));
        const auto [whole, wholeG] = solve(false, &said, &wholeSteps);
        qInfo("its Jacobian whole: %s", qPrintable(said));
        QVERIFY2(std::abs(whole / wholeG - 1) < 0.01, qPrintable(said));
        if (!noSolution) {
            QVERIFY2(std::abs(broken / whole - 1) < 1e-3, qPrintable(QStringLiteral("%1 %2").arg(broken).arg(whole)));
            // (The fault at work: its way there harder - its Newton's slower.)
            QVERIFY2(brokenSteps > wholeSteps, qPrintable(QStringLiteral("%1 and %2 of Newton's steps").arg(brokenSteps).arg(wholeSteps)));
        }
    }

    void fowlerNordheim()
    {
        // The MOS capacitor (10 nm of oxide) at 10 V, its oxide's field some
        // 10 MV/cm: the electrons tunnelling through it, semi.Ifn, J W at
        // that field, J = A E² e^(-B/E), A = q³ m0/(8π h φB m_ox) and B = 8π
        // √(2 m_ox) φB^(3/2)/(3 q h) (φB 3.1 eV, m_ox 0.42: 1.18e-6 A/V²,
        // 242 MV/cm), to 0.3 % - a few mA/cm² at 10 MV/cm, as measured gate
        // oxides have it. The field the oxide's along its middle (J 2 + B/E
        // times as sensitive: at one point, 0.04 % from the next, 1 % in
        // J). The inversion layer, thinner than the mesh, moves the
        // interface's nodes' potentials 25 mV from node to node, the first
        // triangles' fields ±1 %: the current through them was 1.5 % low and
        // ±1.2 % from mesh to mesh (Linux's 3.8 % low), over the barrier
        // (where the potential has moved by φB) within 0.07 % of 21 meshes'.
        constexpr double H = 6.62607015e-34, M0 = 9.1093837015e-31;
        const double phiB = 3.1 * Q, mox = 0.42;
        const double A = Q * Q * Q / (8 * M_PI * H * phiB * mox), B = 8 * M_PI * std::sqrt(2 * mox * M0) * std::pow(phiB, 1.5) / (3 * Q * H);
        QByteArray json = mosCapacitor(QStringLiteral(R"(, {"type": "fn", "selection": {"of": ["surface"], "side": "top"}})"),
                                       QStringLiteral(R"({"type": "stationary"})"));
        json.replace(R"("expression": "0[V]")", R"("expression": "10[V]")");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double Eox = meanAlong(*r.solution, QStringLiteral("semi.normE"), 0, 0.1, 0.005);
        const double J = A * Eox * Eox * std::exp(-B / Eox), I = global(*r.solution, QStringLiteral("semi.Ifn"));
        qInfo("Fowler-Nordheim: A %.4g A/V², B %.4g MV/cm; the oxide at %.4f MV/cm, %.4g A/cm²: semi.Ifn %.6g A (J W %.6g)", A, B / 1e8, Eox / 1e8,
              J * 1e-4, I, J * 0.1e-6);
        QVERIFY(std::abs(A / 1.18e-6 - 1) < 0.01 && std::abs(B / 2.42e10 - 1) < 0.01);
        QVERIFY2(Eox > 0.8e9 && std::abs(I / (J * 0.1e-6) - 1) < 0.003, qPrintable(QStringLiteral("%1 %2").arg(I).arg(J * 0.1e-6)));
        // 2 nm of oxide at 2 V and -3 V (accumulated): the barrier (3.1 V)
        // wider than it - the tunnelling direct -, each edge's field the
        // potential's change across the oxide over its thickness, from its
        // middle to the gate.
        for (const char* volts : {"2", "-3"}) {
            QByteArray thin = mosCapacitor(QStringLiteral(R"(, {"type": "fn", "selection": {"of": ["surface"], "side": "top"}})"),
                                           QStringLiteral(R"({"type": "stationary"})"), QStringLiteral("0.02"), QStringLiteral("0.001"));
            QVERIFY(thin.contains(R"("name": "oxide", "size": ["0.02", "0.01"])"));
            thin.replace(R"("name": "oxide", "size": ["0.02", "0.01"])", R"("name": "oxide", "size": ["0.02", "0.002"])");
            thin.replace(R"("expression": "0[V]")", QStringLiteral(R"("expression": "%1[V]")").arg(QLatin1String(volts)).toUtf8());
            const Run d = run(modelOf(thin));
            QVERIFY2(d.error.isEmpty(), qPrintable(d.error));
            const Mesh& mesh = d.solution->mesh();
            const Locator locator(mesh);
            auto V = [&](double x, double y) { return evaluateAt(*d.solution, locator, QStringLiteral("semi.V"), QPointF(x, y)).value_or(NAN); };
            double across = 0, most = 0;
            int edges = 0;
            for (const Mesh::Edge& e : mesh.edges) {
                const QPointF a = mesh.nodes[std::size_t(e.a)], b = mesh.nodes[std::size_t(e.b)];
                if (std::abs(a.y()) > 1e-12 || std::abs(b.y()) > 1e-12) continue;
                const double xm = (a.x() + b.x()) / 2, E = std::abs(V(xm, 0.002 * (1 - 1e-9)) - V(xm, 0)) / 2e-9;
                across += A * E * E * std::exp(-B / E) * std::abs(b.x() - a.x()) * 1e-6;
                most = std::max(most, E);
                ++edges;
            }
            const double Ithin = global(*d.solution, QStringLiteral("semi.Ifn"));
            qInfo("2 nm at %s V: semi.Ifn %.6g A, its %d edges' fields across the oxide (to %.3f MV/cm, the barrier %.2f nm wide there) %.6g", volts, Ithin, edges,
                  most / 1e8, 3.1 / most * 1e9, across);
            QVERIFY2(edges > 10 && most > 5e8 && most * 2e-9 < 3.1 && std::abs(Ithin / across - 1) < 1e-6, qPrintable(QStringLiteral("%1 %2").arg(Ithin).arg(across)));
        }
    }

    void implantAndAnneal()
    {
        // Boron implanted, 1e14 cm⁻² at a range of 0.1 µm (straggles 30 nm),
        // into n-type silicon (1e15 cm⁻³); then annealed at 1000 °C for 30
        // minutes (D 1.5e-14 cm²/s, boron's intrinsic: 2 D t's root 74 nm):
        // - down a column (0.02 µm wide, meshed at 5 nm), the Implant
        //   profile's acceptors the formula's - dose/(√(2π) σ) (e^(-(d -
        //   Rp)²/2σ²) + e^(-(d + Rp)²/2σ²)), σ² = ΔRp² + 2 D t -: their sum
        //   the dose to 1e-3, at the range to 1 %, the junction where the
        //   background is to 5 nm;
        // - through a mask's window (0.3 to 0.7 µm) its edges erf's: at an
        //   edge, annealed, half the middle's, to 1 %;
        // - a PDE diffusing the implant as implanted (∂u/∂t = ∇·(D ∇u), no
        //   flux at the surface) for those 30 minutes the annealed formula's,
        //   to 0.5 % - the formula's image a reflecting surface's.
        constexpr double KB_eV = 8.617333262e-5;
        const double dose = 1e18, Rp = 1e-7, dRp = 3e-8, D = 0.76e-4 * std::exp(-3.46 / (KB_eV * 1273.15)), t = 1800;
        const double sd = std::sqrt(dRp * dRp + 2 * D * t);
        auto depth = [&](double d, double sigma) {
            return d < 0 ? 0.0 : dose / (std::sqrt(2 * M_PI) * sigma)
                                   * (std::exp(-(d - Rp) * (d - Rp) / (2 * sigma * sigma)) + std::exp(-(d + Rp) * (d + Rp) / (2 * sigma * sigma)));
        };
        auto across = [&](double x, double sigma) { return 0.5 * (std::erf((x - 0.3e-6) / (std::sqrt(2.0) * sigma)) - std::erf((x - 0.7e-6) / (std::sqrt(2.0) * sigma))); };
        // A block of silicon (µm): \a width wide, \a deep deep, meshed at \a h; the implant annealed for \a time, through \a window.
        auto implant = [&](const QString& width, const QString& deep, const QString& h, const QString& time, const QString& window) {
            return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "name": "si", "position": ["0", "-%5"], "size": ["%4", "%5"]}],
                "materials": [{"material": "Silicon", "selection": {"all": true}}],
                "physics": [{"type": "semiconductor", "tag": "semi", "features": [
                  {"type": "doping", "dopant": "donor", "N0": "1e15[1/cm^3]", "selection": {"all": true}},
                  {"type": "doping", "dopant": "acceptor", "profile": "implant", "dose": "1e14[1/cm^2]", "Rp": "0.1[um]", "dRp": "30[nm]",
                   "dRl": "30[nm]" %2, "ta": "%1", "selection": {"all": true}},
                  {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["si"], "side": "bottom"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "%3"}}],
              "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                .arg(time, window, h, width, deep)
                .toUtf8();
        };
        QStringList said;
        for (const bool annealed : {false, true}) {
            const double sigma = annealed ? sd : dRp;
            const Run r = run(modelOf(implant(QStringLiteral("0.02"), QStringLiteral("1"), QStringLiteral("0.005"),
                                              annealed ? QStringLiteral("30[min]") : QStringLiteral("0[s]"), QString())));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            Node sum;
            sum.type = QStringLiteral("integral");
            sum.props.insert(QStringLiteral("expression"), QStringLiteral("semi.Na*1[m]"));
            sum.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
            const DerivedResult d = evaluateDerived(s, sum);
            QVERIFY2(!d.values.isEmpty(), qPrintable(d.error));
            const double total = d.values.front().value / 0.02e-6, peak = at1(s, QStringLiteral("semi.Na"), 0.01, -0.1), expected = depth(Rp, sigma);
            // The junction: where the acceptors fall to the donors, halved.
            const Locator locator(s.mesh());
            double lo = 0.1, hi = 0.99;
            for (int k = 0; k < 40; ++k) {
                const double mid = (lo + hi) / 2;
                (evaluateAt(s, locator, QStringLiteral("semi.Na"), QPointF(0.01, -mid)).value_or(0) > 1e21 ? lo : hi) = mid;
            }
            double jlo = Rp, jhi = 1e-6;
            for (int k = 0; k < 100; ++k) {
                const double mid = (jlo + jhi) / 2;
                (depth(mid, sigma) > 1e21 ? jlo : jhi) = mid;
            }
            said << QStringLiteral("%1: dose %2 /m² (%3), at the range %4 /m³ (%5), the junction %6 µm deep (%7)")
                        .arg(annealed ? QStringLiteral("annealed") : QStringLiteral("implanted"))
                        .arg(total, 0, 'g', 6)
                        .arg(dose, 0, 'g', 6)
                        .arg(peak, 0, 'g', 5)
                        .arg(expected, 0, 'g', 5)
                        .arg((lo + hi) / 2, 0, 'f', 4)
                        .arg((jlo + jhi) / 2 * 1e6, 0, 'f', 4);
            QVERIFY2(std::abs(total / dose - 1) < 1e-3, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(peak / expected - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs((lo + hi) / 2 - (jlo + jhi) / 2 * 1e6) < 0.005, qPrintable(said.join(QLatin1String("; "))));
        }
        {
            const Run r = run(modelOf(implant(QStringLiteral("1"), QStringLiteral("0.3"), QStringLiteral("0.01"), QStringLiteral("30[min]"),
                                              QStringLiteral(R"(, "x1": "0.3", "x2": "0.7")"))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const double edge = at1(*r.solution, QStringLiteral("semi.Na"), 0.3, -0.1), middle = at1(*r.solution, QStringLiteral("semi.Na"), 0.5, -0.1);
            const double expected = across(0.3e-6, sd) / across(0.5e-6, sd);
            said << QStringLiteral("at the window's edge %1 of its middle (%2)").arg(edge / middle, 0, 'f', 4).arg(expected, 0, 'f', 4);
            QVERIFY2(std::abs(edge / middle / expected - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
        }
        // The anneal solved: a PDE along the depth (x, from the surface at 0).
        const QString u0 = QStringLiteral("1e18/(sqrt(2*pi)*3e-8)*(exp(-(X - 1e-7)*(X - 1e-7)/(2*9e-16)) + exp(-(X + 1e-7)*(X + 1e-7)/(2*9e-16)))");
        const Run line = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "si", "size": ["1", "0.01"]}],
            "physics": [{"type": "pde", "tag": "c", "space": "1d", "elements": 400, "features": [
              {"type": "coefficient", "c": "%1", "f": "0", "selection": {"all": true}},
              {"type": "init", "u0": "%2", "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.01"}}],
          "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 300, 1800)", "rtol": "1e-6"}]}]})json")
                                         .arg(QString::number(D, 'g', 12), QString(u0).replace(QStringLiteral("X"), QStringLiteral("(x/1[m])")))
                                         .toUtf8()));
        QVERIFY2(line.error.isEmpty(), qPrintable(line.error));
        Solution& ls = *line.solution;
        ls.select(ls.snapshotCount() - 1);
        for (double d : {0.0, 0.05, 0.1, 0.2, 0.3}) {
            const double u = at1(ls, QStringLiteral("u"), d, 0.005), expected = depth(d * 1e-6, sd);
            said << QStringLiteral("solved at %1 µm %2 (%3)").arg(d).arg(u, 0, 'g', 6).arg(expected, 0, 'g', 6);
            QVERIFY2(std::abs(u / expected - 1) < 5e-3, qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("implant and anneal: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    void annealedDopingRead()
    {
        // The implant of implantAndAnneal as implanted, diffused by a PDE in
        // a step in time (30 minutes at boron's 1000 °C diffusivity), the
        // semiconductor's doping that PDE's u read as an expression in the
        // next step: the Implant profile's, annealed, to 1 %. (A column 0.02
        // µm wide, meshed at 5 nm, a sanitized build's 10.)
        constexpr double KB_eV = 8.617333262e-5;
        const double D = 0.76e-4 * std::exp(-3.46 / (KB_eV * 1273.15));
        const QString h = slowBuild() ? QStringLiteral("0.01") : QStringLiteral("0.005");
        const QString u0 = QStringLiteral("1e18/(sqrt(2*pi)*3e-8)*(exp(-(X - 1e-7)*(X - 1e-7)/(2*9e-16)) + exp(-(X + 1e-7)*(X + 1e-7)/(2*9e-16)))");
        QStringList said;
        // The semiconductor's doping that diffusion's, read as an expression.
        const Run both = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "si", "position": ["0", "-0.6"], "size": ["0.02", "0.6"]}],
            "materials": [{"material": "Silicon", "selection": {"all": true}}],
            "physics": [{"type": "pde", "tag": "c", "features": [
              {"type": "coefficient", "c": "%1", "f": "0", "selection": {"all": true}},
              {"type": "init", "u0": "%2", "selection": {"all": true}}]},
             {"type": "semiconductor", "tag": "semi", "features": [
              {"type": "doping", "dopant": "donor", "N0": "1e15[1/cm^3]", "selection": {"all": true}},
              {"type": "doping", "dopant": "acceptor", "profile": "expression", "N": "c.u*1[1/m^3]", "selection": {"all": true}},
              {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["si"], "side": "bottom"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "%3"}}],
          "studies": [{"type": "study", "steps": [{"type": "transient", "physics": ["c"], "times": "0, 1800", "rtol": "1e-4"},
                                                  {"type": "stationary", "physics": ["semi"]}]}]})json")
                                         .arg(QString::number(D, 'g', 12), QString(u0).replace(QStringLiteral("X"), QStringLiteral("(-y/1[m])")), h)
                                         .toUtf8()));
        QVERIFY2(both.error.isEmpty(), qPrintable(both.error));
        const Run feature = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "um",
            "geometry": [{"type": "rectangle", "name": "si", "position": ["0", "-0.6"], "size": ["0.02", "0.6"]}],
            "materials": [{"material": "Silicon", "selection": {"all": true}}],
            "physics": [{"type": "semiconductor", "tag": "semi", "features": [
              {"type": "doping", "dopant": "donor", "N0": "1e15[1/cm^3]", "selection": {"all": true}},
              {"type": "doping", "dopant": "acceptor", "profile": "implant", "dose": "1e14[1/cm^2]", "Rp": "0.1[um]", "dRp": "30[nm]",
               "ta": "30[min]", "selection": {"all": true}},
              {"type": "ohmic", "name": "b", "V0": "0[V]", "selection": {"of": ["si"], "side": "bottom"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "%1"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                            .arg(h)
                                            .toUtf8()));
        QVERIFY2(feature.error.isEmpty(), qPrintable(feature.error));
        for (double d : {0.1, 0.25}) {
            const double fromPde = at1(*both.solution, QStringLiteral("semi.Na"), 0.01, -d), fromFeature = at1(*feature.solution, QStringLiteral("semi.Na"), 0.01, -d);
            said << QStringLiteral("at %1 µm the PDE's doping %2, the Implant profile's %3").arg(d).arg(fromPde, 0, 'g', 6).arg(fromFeature, 0, 'g', 6);
            QVERIFY2(std::abs(fromPde / fromFeature - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("the annealed doping read: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    void quantumCarriers()
    {
        // A flat well 10 nm wide (one material, ψ nought at its ends: an
        // infinite one), its electrons' Fermi level 50 meV above the
        // conduction band, its holes' 20 meV into the valence band (electrons 0.1 m0, heavy holes 0.5,
        // light 0.2), 12 states each: its carriers per area Σ (m kT/πħ²)
        // ln(1 + e^((Ef - Ei)/kT)), Ei = ħ²(iπ/L)²/2m - each carrier's - and
        // at its middle Σ (2/L) sin²(iπ/2) of each, to 1e-3.
        constexpr double Hbar = 1.054571817e-34, M0 = 9.1093837015e-31, KB = 1.380649e-23;
        const double L = 10e-9, kT = KB * 300;
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "nm",
            "geometry": [{"type": "rectangle", "name": "well", "size": ["2", "10"]}],
            "physics": [{"type": "quantum", "tag": "qw", "space": "1d", "axis": "y", "at": "1[nm]", "h1d": "0.2[nm]",
              "etan": "0.05[eV]", "etap": "0.02[eV]", "selection": {"all": true}, "features": [
              {"type": "material", "source": "user", "Ec": "1[eV]", "Ev": "0[eV]", "me": "0.1", "mhh": "0.5", "mlh": "0.2", "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.5"}}],
          "studies": [{"type": "study", "steps": [{"type": "states", "states": 12}]}]})json")
                                      .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const Solution& s = *r.study.solutions.front();
        const Locator locator(s.mesh());
        double sheet[2] = {0, 0};
        const int k = 2000;
        for (int j = 0; j < k; ++j) {
            const double y = (j + 0.5) * 10.0 / k;
            sheet[0] += evaluateAt(s, locator, QStringLiteral("qw.n"), QPointF(1, y)).value_or(NAN) * L / k;
            sheet[1] += evaluateAt(s, locator, QStringLiteral("qw.p"), QPointF(1, y)).value_or(NAN) * L / k;
        }
        const double middle[2] = {evaluateAt(s, locator, QStringLiteral("qw.n"), QPointF(1, 5)).value_or(NAN),
                                  evaluateAt(s, locator, QStringLiteral("qw.p"), QPointF(1, 5)).value_or(NAN)};
        double expected[2] = {0, 0}, atMiddle[2] = {0, 0};
        auto add = [&](int c, double m, double eta0) {
            for (int i = 1; i <= 12; ++i) {
                const double Ei = Hbar * Hbar * (i * M_PI / L) * (i * M_PI / L) / (2 * m * M0);
                const double e = eta0 - Ei / kT, per = m * M0 * kT / (M_PI * Hbar * Hbar) * (e > 30 ? e : std::log1p(std::exp(e)));
                expected[c] += per;
                atMiddle[c] += per * 2 / L * std::pow(std::sin(i * M_PI / 2), 2);
            }
        };
        add(0, 0.1, 0.05 * Q / kT);
        add(1, 0.5, 0.02 * Q / kT);
        add(1, 0.2, 0.02 * Q / kT);
        qInfo("a well's carriers: electrons %.6g /m² (%.6g), at its middle %.6g /m³ (%.6g); holes %.6g /m² (%.6g), %.6g /m³ (%.6g)", sheet[0],
              expected[0], middle[0], atMiddle[0], sheet[1], expected[1], middle[1], atMiddle[1]);
        for (int c = 0; c < 2; ++c) {
            QVERIFY2(std::abs(sheet[c] / expected[c] - 1) < 1e-3, qPrintable(QString::number(sheet[c] / expected[c])));
            QVERIFY2(std::abs(middle[c] / atMiddle[c] - 1) < 1e-3, qPrintable(QString::number(middle[c] / atMiddle[c])));
        }
    }

    // The semiconductor features' examples (B4 of the MQW and semiconductor
    // review), each solved as it comes - fewer points, a coarser mesh or
    // coarser times in a sanitized build - against what its description
    // says.
    // Avalanche breakdown: where the ionization integral reaches 1 the
    // depletion approximation's 51.7 V, to 2 % (4 a sanitized build's,
    // its mesh coarser); the holes' integral 1 there too.
    void exampleBreakdown()
    {
        const bool slow = slowBuild();
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("avalanche_breakdown.qfem"));
        if (slow) {
            sweepOnly(m, QStringLiteral("Vr"), QStringLiteral("46, 50, 52, 54"), QStringLiteral("V"));
            m.find(m.mesh().tag)->props.insert(QStringLiteral("hmax"), QStringLiteral("0.1"));
        }
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        std::vector<double> V, In, Ip;
        for (const auto& point : r.study.solutions) {
            V.push_back(-global(*point, QStringLiteral("semi.V_a")));
            In.push_back(global(*point, QStringLiteral("semi.In")));
            Ip.push_back(global(*point, QStringLiteral("semi.Ip")));
        }
        double BV = NAN, IpThere = NAN;
        for (std::size_t k = 1; k < V.size(); ++k)
            if (In[k - 1] < 1 && In[k] >= 1) {
                const double f = -std::log(In[k - 1]) / (std::log(In[k]) - std::log(In[k - 1]));
                BV = V[k - 1] + f * (V[k] - V[k - 1]);
                IpThere = std::exp(std::log(Ip[k - 1]) + f * (std::log(Ip[k]) - std::log(Ip[k - 1])));
            }
        const double analytic = triangleBreakdown(1e22);
        said << QStringLiteral("avalanche: breaks down at %1 V (the triangle's %2), Ip there %3; %4 ms")
                    .arg(BV, 0, 'f', 2)
                    .arg(analytic, 0, 'f', 2)
                    .arg(IpThere, 0, 'f', 4)
                    .arg(timer.elapsed());
        QVERIFY2(std::abs(BV / analytic - 1) < (slow ? 0.04 : 0.02) && std::abs(IpThere - 1) < 0.02, qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    // Zener tunnelling (Hurkx's): from 2 V its current q ∫ G to 1 %
    // and between 0.45 and 0.8 of Kane's generation alone at each
    // triangle's field; nought at 0 V; five decades from 1.5 to 2.5 V.
    void exampleZenerTunnelling()
    {
        const bool slow = slowBuild();
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("zener_tunnelling.qfem"));
        if (slow) m.find(m.mesh().tag)->props.insert(QStringLiteral("hmax"), QStringLiteral("4"));
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.study.solutions.size()), 6);
        const double A = 4e14 * 1e6 * std::pow(1e-2, 2.5), B = 1.9e9, depth = 1e-6;
        QCOMPARE(global(*r.study.solutions.front(), QStringLiteral("semi.I_k")), 0.0);
        std::vector<double> I;
        for (std::size_t k = 1; k < r.study.solutions.size(); ++k) {
            Solution& s = *r.study.solutions[k];
            I.push_back(global(s, QStringLiteral("semi.I_k")));
            Node gen;
            gen.type = QStringLiteral("integral");
            gen.props.insert(QStringLiteral("expression"), QStringLiteral("-1.602176634e-19[C]*semi.R*1[um]"));
            gen.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
            const DerivedResult d = evaluateDerived(s, gen);
            QVERIFY2(!d.values.isEmpty(), qPrintable(d.error));
            double kane = 0;
            const Locator locator(s.mesh());
            for (const auto& tri : s.mesh().triangles) {
                const QPointF a = s.mesh().nodes[std::size_t(tri[0])], b = s.mesh().nodes[std::size_t(tri[1])], c = s.mesh().nodes[std::size_t(tri[2])];
                const double area = std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y())) / 2 * 1e-18;
                if (const std::optional<double> E = evaluateAt(s, locator, QStringLiteral("semi.normE"), (a + b + c) / 3.0); E && *E > 0)
                    kane += A * std::pow(*E, 2.5) * std::exp(-B / *E) * area;
            }
            kane *= Q * depth;
            said << QStringLiteral("zener at %1 V: %2 A (q ∫ G %3; %4 of Kane's alone)")
                        .arg(-0.5 * double(k))
                        .arg(I.back(), 0, 'g', 4)
                        .arg(d.values.front().value, 0, 'g', 4)
                        .arg(I.back() / kane, 0, 'f', 3);
            // (Below 1.5 V the diode's own leakage, 1e-22 A, more than its
            // tunnelling; at 1.5 V 4 % of it.)
            if (k < 4) continue;
            QVERIFY2(I.back() > 0 && std::abs(I.back() / d.values.front().value - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(I.back() / kane > 0.45 && I.back() / kane < 0.8, qPrintable(said.join(QLatin1String("; "))));
        }
        said << QStringLiteral("zener: from 1.5 to 2.5 V %1 times; %2 ms").arg(I[4] / I[2], 0, 'g', 3).arg(timer.elapsed());
        QVERIFY2(I[4] / I[2] > 1e4 && I[4] / I[2] < 1e6, qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    // Fowler-Nordheim: at each gate voltage semi.Ifn the oxide's
    // J = A E² e^(-B/E) over the gate (0.1 µm by 100 µm) to 1 %, its
    // Fowler-Nordheim plot's slope -B to 1 %.
    void exampleFowlerNordheim()
    {
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("fowler_nordheim_oxide.qfem"));
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        constexpr double H = 6.62607015e-34, M0 = 9.1093837015e-31;
        const double phiB = 3.1 * Q, mox = 0.42, area = 0.1e-6 * 100e-6;
        const double A = Q * Q * Q / (8 * M_PI * H * phiB * mox), B = 8 * M_PI * std::sqrt(2 * mox * M0) * std::pow(phiB, 1.5) / (3 * Q * H);
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        int n = 0;
        for (const auto& point : r.study.solutions) {
            // (The oxide's field along its middle, as fowlerNordheim's.)
            const double E = meanAlong(*point, QStringLiteral("semi.normE"), 0, 0.1, 0.005), I = global(*point, QStringLiteral("semi.Ifn"));
            const double J = A * E * E * std::exp(-B / E);
            said << QStringLiteral("FN at %1 MV/cm: %2 A/cm² (%3)").arg(E / 1e8, 0, 'f', 2).arg(I / area * 1e-4, 0, 'g', 4).arg(J * 1e-4, 0, 'g', 4);
            QVERIFY2(std::abs(I / (J * area) - 1) < 0.003, qPrintable(said.join(QLatin1String("; "))));
            const double x = 1 / E, y = std::log(I / (E * E));
            sx += x;
            sy += y;
            sxx += x * x;
            sxy += x * y;
            ++n;
        }
        const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
        said << QStringLiteral("FN plot's slope %1 MV/cm (B %2); %3 ms").arg(-slope / 1e8, 0, 'f', 1).arg(B / 1e8, 0, 'f', 1).arg(timer.elapsed());
        QVERIFY2(n == 7 && std::abs(-slope / B - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    // Interface traps' C-V: through depletion each gate voltage Vfb +
    // ψs - (Qs + Qit)/Cox at the surface potential solved, to 2 mV;
    // quasi-statically Cox in series with Cs + q² Dit to 0.5 %; from
    // -0.9 to 0 V ψs 0.504 V (without traps 0.565).
    void exampleInterfaceTraps()
    {
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("interface_traps_cv.qfem"));
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double Vt = 1.380649e-23 * 300 / Q, Na = 1e23, es = 11.7 * Eps0, cox = 3.9 * Eps0 / 10e-9;
        const double ni = std::sqrt(2.8e25 * 1.04e25) * std::exp(-1.12 / (2 * Vt));
        const double dEc = 1.12 / 2 + Vt / 2 * std::log(2.8 / 1.04), phiB = Vt * std::log(Na / ni), vfb = -dEc - phiB;
        const double Dit = 5e15 / Q;
        auto Qs = [&](double psi) {
            const double b = psi / Vt, ratio = ni * ni / (Na * Na);
            const double F = std::sqrt(std::max(std::exp(-b) + b - 1 + ratio * (std::exp(b) - b - 1), 0.0));
            return -(psi >= 0 ? 1 : -1) * std::sqrt(2 * es * 1.380649e-23 * 300 * Na) * F;
        };
        double from = NAN, to = NAN;
        for (const auto& point : r.study.solutions) {
            Solution& s = *point;
            const double vg = s.sweptValues.value(QStringLiteral("Vg"));
            s.select(0);
            const double C0 = global(s, QStringLiteral("semi.C0gg")) / (0.1e-6 * 100e-6);
            s.select(-1);
            const double psi = at1(s, QStringLiteral("semi.V"), 0.05, -1e-7) - at1(s, QStringLiteral("semi.V"), 0.05, -0.399);
            if (std::abs(vg + 0.9) < 1e-9) from = psi;
            if (std::abs(vg) < 1e-9) to = psi;
            if (vg < -0.8 || vg > 0.01) continue;
            const double expected = vfb + psi - (Qs(psi) - Q * Dit * Q * (psi - phiB)) / cox;
            const double Cs = -(Qs(psi + 1e-4) - Qs(psi - 1e-4)) / 2e-4, Clf = 1 / (1 / cox + 1 / (Cs + Q * Q * Dit));
            said << QStringLiteral("traps at %1 V: ψs %2 V, the gate's %3 V by it; C0 %4 of Cox (%5)")
                        .arg(vg)
                        .arg(psi, 0, 'f', 4)
                        .arg(expected, 0, 'f', 4)
                        .arg(C0 / cox, 0, 'f', 4)
                        .arg(Clf / cox, 0, 'f', 4);
            QVERIFY2(std::abs(expected - vg) < 2e-3 && std::abs(C0 / Clf - 1) < 5e-3, qPrintable(said.join(QLatin1String("; "))));
        }
        said << QStringLiteral("traps: ψs from -0.9 to 0 V %1 V; %2 ms").arg(to - from, 0, 'f', 3).arg(timer.elapsed());
        QVERIFY2(std::abs(to - from - 0.504) < 0.01, qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    // Silicon's inversion layer in its two valley sets at 2 V: the
    // semiconductor's electrons the states' to 1e-3; some two thirds
    // in the lower ladder; their centroid each set's Fang and Howard's
    // by their electrons, to 15 %.
    void exampleInversionInValleys()
    {
        const bool slow = slowBuild();
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("si_inversion_valleys.qfem"));
        sweepOnly(m, QStringLiteral("Vg"), QStringLiteral("2"), QStringLiteral("V"));
        if (slow) setAll(m, QStringLiteral("quantum"), QStringLiteral("h1d"), QStringLiteral("0.2[nm]"));
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        // (Its states enough: "its highest e state found holds 0.1 % of its
        // carriers: ask for more states" with 6.)
        QVERIFY2(!(r.study.warnings + r.study.solutions.back()->log).join(QLatin1Char(' ')).contains(QLatin1String("ask for more states")),
                 qPrintable((r.study.warnings + r.study.solutions.back()->log).join(QLatin1String("; "))));
        Solution& s = *r.study.solutions.back();
        const Locator locator(s.mesh());
        double most = 0, worst = 0;
        std::vector<std::pair<QPointF, double>> nodes;
        for (const QPointF& p : s.mesh().nodes)
            if (p.y() < -1e-9 && p.y() > -0.02 + 1e-9)
                if (const std::optional<double> n = evaluateAt(s, locator, QStringLiteral("semi.n"), p)) {
                    nodes.emplace_back(p, *n);
                    most = std::max(most, *n);
                }
        for (const auto& [p, n] : nodes)
            if (n > 1e-3 * most) worst = std::max(worst, std::abs(n / evaluateAt(s, locator, QStringLiteral("qw.n"), p).value_or(NAN) - 1));
        double ninv = 0, moment = 0, Qd = 0;
        const int k = 400;
        for (int j = 0; j < k; ++j) {
            const double y = -(j + 0.5) * 0.02 / k, n = at1(s, QStringLiteral("qw.n"), 0.005, y);
            ninv += n * 0.02e-6 / k;
            moment += n * -y * 1e-6 * 0.02e-6 / k;
        }
        for (int j = 0; j < k; ++j) Qd += (1e23 - at1(s, QStringLiteral("semi.p"), 0.005, -(j + 0.5) * 0.3 / k)) * 0.3e-6 / k;
        constexpr double Hbar = 1.054571817e-34, M0 = 9.1093837015e-31;
        const double Nstar = Qd + 11.0 / 32 * ninv, es = 11.7 * Eps0;
        auto fangHoward = [&](double mz) { return 3 / std::cbrt(12 * mz * M0 * Q * Q * Nstar / (es * Hbar * Hbar)); };
        s.select(0);
        const double N1 = global(s, QStringLiteral("qw.Nv1")), N2 = global(s, QStringLiteral("qw.Nv2"));
        const double centroid = moment / ninv, expected = (N1 * fangHoward(0.916) + N2 * fangHoward(0.190)) / (N1 + N2);
        said << QStringLiteral("valleys: semi.n the states' to %1; %2 % in the two valleys; centroid %3 nm (Fang and Howard's %4); %5 ms")
                    .arg(worst, 0, 'g', 2)
                    .arg(100 * N1 / (N1 + N2), 0, 'f', 1)
                    .arg(centroid * 1e9, 0, 'f', 2)
                    .arg(expected * 1e9, 0, 'f', 2)
                    .arg(timer.elapsed());
        QVERIFY2(worst < 1e-3 && N1 / (N1 + N2) > 0.6 && N1 / (N1 + N2) < 0.72 && std::abs(centroid / expected - 1) < 0.15,
                 qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    // Boron implanted and annealed through a window (0.3 to 0.7 µm):
    // its dose 1e14 cm⁻² to 1e-3; down the window's middle at the range
    // dose/(√(2π) σ) (1 + e^(-2Rp²/σ²)) times the window's erf's, to 1
    // %; at an edge half the middle's, to 1 %; the junction there to 5
    // nm.
    void exampleImplantThroughAMask()
    {
        const bool slow = slowBuild();
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("boron_implant_anneal.qfem"));
        if (slow) m.find(m.mesh().tag)->props.insert(QStringLiteral("hmax"), QStringLiteral("0.02"));
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        constexpr double KB_eV = 8.617333262e-5;
        const double dose = 1e18, Rp = 1e-7, D = 0.76e-4 * std::exp(-3.46 / (KB_eV * 1273.15)), sd = std::sqrt(9e-16 + 2 * D * 1800);
        auto across = [&](double x) { return 0.5 * (std::erf((x - 0.3e-6) / (std::sqrt(2.0) * sd)) - std::erf((x - 0.7e-6) / (std::sqrt(2.0) * sd))); };
        auto depth = [&](double d) {
            return dose / (std::sqrt(2 * M_PI) * sd) * (std::exp(-(d - Rp) * (d - Rp) / (2 * sd * sd)) + std::exp(-(d + Rp) * (d + Rp) / (2 * sd * sd)));
        };
        const DerivedResult total = evaluateDerived(s, m.results().child(QStringLiteral("derived"))->children.front());
        QVERIFY2(!total.values.isEmpty(), qPrintable(total.error));
        const double middle = at1(s, QStringLiteral("semi.Na"), 0.5, -0.1), edge = at1(s, QStringLiteral("semi.Na"), 0.3, -0.1);
        const Locator locator(s.mesh());
        double lo = 0.1, hi = 0.79;
        for (int k = 0; k < 40; ++k) {
            const double mid = (lo + hi) / 2;
            (evaluateAt(s, locator, QStringLiteral("semi.Na"), QPointF(0.5, -mid)).value_or(0) > 1e21 ? lo : hi) = mid;
        }
        double jlo = Rp, jhi = 0.79e-6;
        for (int k = 0; k < 100; ++k) {
            const double mid = (jlo + jhi) / 2;
            (depth(mid) * across(0.5e-6) > 1e21 ? jlo : jhi) = mid;
        }
        said << QStringLiteral("implant: dose %1 /cm² (1e14); at the range %2 /cm³ (%3); at the edge %4 of the middle (%5); junction %6 µm (%7); %8 ms")
                    .arg(total.values.front().value * 1e-4, 0, 'g', 6)
                    .arg(middle * 1e-6, 0, 'g', 5)
                    .arg(depth(Rp) * across(0.5e-6) * 1e-6, 0, 'g', 5)
                    .arg(edge / middle, 0, 'f', 4)
                    .arg(across(0.3e-6) / across(0.5e-6), 0, 'f', 4)
                    .arg((lo + hi) / 2, 0, 'f', 4)
                    .arg((jlo + jhi) / 2 * 1e6, 0, 'f', 4)
                    .arg(timer.elapsed());
        QVERIFY2(std::abs(total.values.front().value / dose - 1) < 1e-3, qPrintable(said.join(QLatin1String("; "))));
        QVERIFY2(std::abs(middle / (depth(Rp) * across(0.5e-6)) - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
        QVERIFY2(std::abs(edge / middle / (across(0.3e-6) / across(0.5e-6)) - 1) < 0.01, qPrintable(said.join(QLatin1String("; "))));
        QVERIFY2(std::abs((lo + hi) / 2 - (jlo + jhi) / 2 * 1e6) < 0.005, qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    // The resistor heating itself: at each voltage the one-dimensional
    // problem's current to 0.5 %, its middle's temperature to 1 % of
    // its rise.
    void exampleSelfHeating()
    {
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        const Run r = run(exampleModel(QStringLiteral("self_heating_resistor.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.study.solutions.size()), 4);
        for (const auto& point : r.study.solutions) {
            const double V = point->sweptValues.value(QStringLiteral("V0"));
            double Tmid = NAN;
            const double expected = selfHeated(20e-6, V, &Tmid) * 1e-12, I = std::abs(global(*point, QStringLiteral("semi.I_2")));
            const double T = at1(*point, QStringLiteral("ht.T"), 10, 0.5), cold = V * Q * 1e23 * 0.14 / 20e-6 * 1e-12;
            said << QStringLiteral("heating at %1 V: %2 mA (%3; %4 % below Ohm's), its middle %5 K (%6)")
                        .arg(V)
                        .arg(I * 1e3, 0, 'g', 5)
                        .arg(expected * 1e3, 0, 'g', 5)
                        .arg(100 * (1 - I / cold), 0, 'f', 1)
                        .arg(T, 0, 'f', 2)
                        .arg(Tmid, 0, 'f', 2);
            QVERIFY2(std::abs(I / expected - 1) < 5e-3 && std::abs(T - Tmid) < 0.01 * (Tmid - 300) + 1e-6, qPrintable(said.join(QLatin1String("; "))));
        }
        said << QStringLiteral("heating: %1 ms").arg(timer.elapsed());
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    void aRecoverysCurrentToItsTolerance()
    {
        // A p 1e16 | n⁺ 1e18 silicon bar switched from 0.7 V to -2 V in 1 ns:
        // its reverse current, through its stored charge's seven decades of
        // tail, to the steps' tolerance. The steps' error was the field's
        // alone, against its largest change - the majority carriers moving
        // at the depletion's edges, which hid the stored charge: against
        // fixed steps of 10 ps, 71, 35 and 12 % short at 3 ns at rtol 1e-3,
        // 1e-4 and 1e-5, 97 % at 70 ns. The contacts' currents measured too:
        // 1.7, 0.3 and 0.0 % at 3 ns; 8.9, 3.7 and 2.9 % at 70 ns, its tail
        // 1e-9 of its peak - there the currents' rounding, not rtol, says.
        // (A sanitized build: to 5 ns, a coarser mesh.)
        const bool slow = slowBuild();
        auto recovery = [slow](const char* rtol, bool itsOwn = true, const char* until = nullptr) {
            const QByteArray json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
              "components": [{"unit": "um",
                "geometry": [{"type": "rectangle", "label": "pfar", "position": ["0", "0"], "size": ["4", "0.2"]},
                             {"type": "rectangle", "label": "pnear", "position": ["4", "0"], "size": ["1", "0.2"]},
                             {"type": "rectangle", "label": "nnear", "position": ["5", "0"], "size": ["0.2", "0.2"]},
                             {"type": "rectangle", "label": "nfar", "position": ["5.2", "0"], "size": ["4.8", "0.2"]}],
                "materials": [{"material": "Silicon", "selection": {"all": true}}],
                "physics": [{"type": "semiconductor", "tag": "semi", "features": [
                  %6
                  {"type": "doping", "dopant": "acceptor", "N0": "1e16[1/cm^3]", "selection": {"only": ["pfar", "pnear"]}},
                  {"type": "doping", "dopant": "donor", "N0": "1e18[1/cm^3]", "selection": {"only": ["nnear", "nfar"]}},
                  {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "Et": "0[eV]", "dependence": "none", "selection": {"all": true}},
                  {"type": "ohmic", "name": "a", "V0": "0.7[V] - 2.7[V]*min(time/1[ns], 1)", "selection": {"of": ["pfar"], "side": "left"}},
                  {"type": "ohmic", "name": "c", "V0": "0[V]", "selection": {"of": ["nfar"], "side": "right"}}]}],
                "mesh": {"size": "normal", "custom": true, "hmax": "%3", "features": [
                  {"type": "size", "level": "domain", "hmax": "%4", "selection": {"only": ["pnear"]}},
                  {"type": "size", "level": "domain", "hmax": "%5", "selection": {"only": ["nnear"]}}]}}],
              "studies": [{"type": "study", "steps": [{"type": "transient", "rtol": "%1", "times": "%2"}]}]})json")
                                         .arg(QLatin1String(rtol),
                                              until ? QString::fromLatin1(until)
                                              : slow ? QStringLiteral("0, 1[ns], 3[ns], 5[ns]")
                                                     : QStringLiteral("0, 1[ns], 3[ns], 5[ns], 10[ns], 30[ns], 50[ns], 70[ns]"),
                                              slow ? QStringLiteral("0.2") : QStringLiteral("0.1"), slow ? QStringLiteral("0.05") : QStringLiteral("0.02"),
                                              slow ? QStringLiteral("0.02") : QStringLiteral("0.01"),
                                              itsOwn ? QStringLiteral(R"x({"type": "model", "source": "user", "epsilonr": "11.7", "Eg": "1.12[eV]", "chi": "4.05[eV]", "Nc": "2.8e19[1/cm^3]",
                   "Nv": "1.04e19[1/cm^3]", "mobility": "masetti", "mmaxn": "1417[cm^2/(V*s)]", "mmaxp": "470.5[cm^2/(V*s)]", "selection": {"all": true}},)x")
                                                     : QString())
                                         .toUtf8();
            const Run r = run(modelOf(json));
            std::map<double, double> I;
            int steps = 0;
            if (!r.error.isEmpty() || r.study.solutions.empty()) {
                qWarning("recovery at rtol %s: %s", rtol, qPrintable(r.error));
                return std::pair{I, steps};
            }
            Solution& s = *r.study.solutions.front();
            for (int k = 0; k < s.snapshotCount(); ++k) {
                s.select(k);
                I[std::round(s.snapshotTime(k) * 1e12) / 1e12] = global(s, QStringLiteral("semi.I_a"));
            }
            for (const QString& line : s.log)
                if (line.contains(QLatin1String(" steps taken"))) steps = line.section(QLatin1String(": "), 1).section(QLatin1Char(' '), 0, 0).toInt();
            return std::pair{I, steps};
        };
        QElapsedTimer clock;
        clock.start();
        const auto [byDefault, defaultSteps] = recovery("1e-3");
        const auto [fine, fineSteps] = recovery("1e-4");
        QVERIFY(!byDefault.empty() && byDefault.size() == fine.size());
        // Each against fixed steps of 10 ps on this mesh (20 ps within 0.3 %
        // at 3 ns, 0.1 % at 70 ns) - not the two runs against each other
        // alone, which share a bias: a rounding a thousand times as large
        // left the tail at 70 ns 63 % short at both, the two within 2 %.
        // (A sanitized build's coarser mesh: the two against each other.)
        const std::map<double, double> fixed{{3e-9, -7.855051445e-4}, {5e-9, -9.530375461e-5}, {10e-9, -2.620518603e-5},
                                             {30e-9, -9.571219891e-7}, {50e-9, -3.527761525e-8}, {70e-9, -1.334898614e-9}};
        QStringList said;
        for (const auto& [t, I] : byDefault) {
            if (t < 2e-9) continue;
            const double off = I / fine.at(t) - 1;
            const double wrong = slow ? 0 : I / fixed.at(t) - 1, fineWrong = slow ? 0 : fine.at(t) / fixed.at(t) - 1;
            said << QStringLiteral("%1 ns: %2 A, %3 % from rtol 1e-4's; %4 % and %5 % from fixed steps'")
                        .arg(t * 1e9)
                        .arg(I, 0, 'g', 5)
                        .arg(100 * off, 0, 'f', 2)
                        .arg(100 * wrong, 0, 'f', 2)
                        .arg(100 * fineWrong, 0, 'f', 2);
            const QByteArray what = said.join(QLatin1String("; ")).toUtf8();
            QVERIFY2(std::abs(off) < (t < 20e-9 ? 0.03 : t < 40e-9 ? 0.04 : t < 60e-9 ? 0.07 : 0.12), what.constData());
            QVERIFY2(std::abs(wrong) < (t < 20e-9 ? 0.03 : t < 40e-9 ? 0.05 : t < 60e-9 ? 0.08 : 0.15), what.constData());
            QVERIFY2(std::abs(fineWrong) < (t < 20e-9 ? 0.01 : t < 40e-9 ? 0.02 : t < 60e-9 ? 0.04 : 0.07), what.constData());
        }
        qInfo("recovery at rtol 1e-3 and 1e-4 (%d and %d steps, %lld ms): %s", defaultSteps, fineSteps, clock.elapsed(),
              qPrintable(said.join(QLatin1String("; "))));
        QVERIFY(fineSteps > defaultSteps && defaultSteps > 0);
        // Never measured past its rounding: the library's silicon (its tail
        // under 1e-10 A by 27 ns) at rtol 1e-4 - without, the step made
        // smaller till it was too small at 27.4 ns.
        if (!slow) {
            const auto [library, librarySteps] = recovery("1e-4", false, "0, 1[ns], 30[ns]");
            QVERIFY2(library.size() == 3 && librarySteps > 0, "a recovery measured past its rounding: its step became too small");
        }
    }

    // The diode's reverse recovery at two lifetimes: its reverse current
    // some 120 to 180 times the forward one; between the lifetimes the charge
    // out (beyond the steady reverse current) differs as the charge
    // stored at rest does - the depletion layer's change the same for
    // both -, 0.85 to 1.02 of it (a sanitized build's, coarser, 0.8 to
    // 1.05).
    void exampleReverseRecovery()
    {
        const bool slow = slowBuild();
        QElapsedTimer timer;
        QStringList said;
        timer.start();
        Model m = exampleModel(QStringLiteral("diode_reverse_recovery.qfem"));
        if (slow) {
            m.find(m.mesh().tag)->props.insert(QStringLiteral("hmax"), QStringLiteral("0.25"));
            setAll(m, QStringLiteral("transient"), QStringLiteral("times"),
                QStringLiteral("range(0, 1[ps], 5[ps]), range(7[ps], 2[ps], 25[ps]), range(30[ps], 10[ps], 100[ps]), range(150[ps], 50[ps], 1.2[ns])"));
            setAll(m, QStringLiteral("transient"), QStringLiteral("rtol"), QStringLiteral("3e-3"));
        }
        const Run r = run(m);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.study.solutions.size()), 2);
        double stored[2] = {0, 0}, moved[2] = {0, 0};
        for (int which = 0; which < 2; ++which) {
            Solution& s = *r.study.solutions[std::size_t(which)];
            s.select(0);
            const double forward = global(s, QStringLiteral("semi.I_a"));
            for (const auto& [side, expression] : {std::pair{"pside", "1.602176634e-19[C]*(semi.n - semi.ni^2/1e22[1/m^3])*100[um]"},
                                                   std::pair{"nside", "1.602176634e-19[C]*(semi.p - semi.ni^2/1e22[1/m^3])*100[um]"}}) {
                Node integral;
                integral.type = QStringLiteral("integral");
                integral.props.insert(QStringLiteral("expression"), QString::fromLatin1(expression));
                integral.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QString::fromLatin1(side)}}});
                const DerivedResult d = evaluateDerived(s, integral);
                QVERIFY2(d.error.isEmpty() && d.values.size() == 1, qPrintable(d.error));
                stored[which] += d.values[0].value;
            }
            const int last = s.snapshotCount() - 1;
            s.select(last);
            const double reverse = global(s, QStringLiteral("semi.I_a"));
            double peak = 0, before = 0, tb = 0;
            for (int k = 0; k <= last; ++k) {
                s.select(k);
                const double t = s.snapshotTime(k), I = global(s, QStringLiteral("semi.I_a")) - reverse;
                if (k > 0) moved[which] -= 0.5 * (I + before) * (t - tb);
                peak = std::min(peak, I + reverse);
                before = I;
                tb = t;
            }
            said << QStringLiteral("recovery at τ %1 ns: forward %2 mA, its reverse at most %3 mA (%4 times; steady %5 mA); stored %6 pC, out %7 pC")
                        .arg(which ? 0.3 : 0.1)
                        .arg(forward * 1e3, 0, 'g', 4)
                        .arg(peak * 1e3, 0, 'g', 4)
                        .arg(-peak / forward, 0, 'f', 0)
                        .arg(reverse * 1e3, 0, 'g', 3)
                        .arg(stored[which] * 1e12, 0, 'g', 4)
                        .arg(moved[which] * 1e12, 0, 'g', 4);
            QVERIFY2(peak < -100 * forward, qPrintable(said.join(QLatin1String("; "))));
        }
        const double k = (moved[1] - moved[0]) / (stored[1] - stored[0]);
        said << QStringLiteral("recovery: the charge out between the lifetimes %1 of the charge stored's; %2 ms").arg(k, 0, 'f', 4).arg(timer.elapsed());
        QVERIFY2(k > (slow ? 0.8 : 0.85) && k < (slow ? 1.05 : 1.02), qPrintable(said.join(QLatin1String("; "))));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
    }

    void dopantsIonizedInPart()
    {
        // Uniform silicon bars at equilibrium, their dopants ionized in part
        // (45 meV, gd 2 for phosphorus and ga 4 for boron):
        // - 1e18 cm⁻³ of phosphorus: n = Nd/(1 + 2 n/n1), n1 = Nc e^(-45 meV/kT)
        //   - 0.763 of the donors;
        // - 1e18 cm⁻³ of boron: p = Na/(1 + 4 p/p1) - 0.485;
        // - 1e19 cm⁻³ of phosphorus, Fermi-Dirac's too: n = Nc ℱ(η), Nd⁺ =
        //   Nd/(1 + 2 e^(η + ΔEd/kT)) - the donors filled by the Fermi level,
        //   not by n.
        // Each to 1e-6, semi.Ndi or semi.Nai the carriers, the charge nought.
        constexpr double KB = 1.380649e-23;
        const double Vt = KB * 300 / Q, Nc = 2.8e25, Nv = 1.04e25, n1 = Nc * std::exp(-0.045 / Vt), p1 = Nv * std::exp(-0.045 / Vt);
        struct Case {
            const char* dopant;
            double N;
            bool fd;
        };
        QStringList said;
        for (const Case& c : {Case{"donor", 1e24, false}, Case{"acceptor", 1e24, false}, Case{"donor", 1e25, true}}) {
            const bool donor = QLatin1String(c.dopant) == QLatin1String("donor");
            double expected = 0;
            if (!c.fd) {
                // g x²/x1 + x - N = 0.
                const double a = (donor ? 2 / n1 : 4 / p1);
                expected = (-1 + std::sqrt(1 + 4 * a * c.N)) / (2 * a);
            } else {
                // Nc ℱ(η) = N/(1 + 2 e^η Nc/n1), halved in η.
                double lo = -10, hi = 10;
                for (int k = 0; k < 100; ++k) {
                    const double mid = (lo + hi) / 2;
                    (Nc * fermiHalf(mid) < c.N / (1 + 2 * std::exp(mid) * Nc / n1) ? lo : hi) = mid;
                }
                expected = Nc * fermiHalf((lo + hi) / 2);
            }
            const QString geometry = QStringLiteral(R"({"type": "rectangle", "label": "left", "size": ["1", "0.2"]},
                     {"type": "rectangle", "label": "right", "position": ["1", "0"], "size": ["1", "0.2"]})");
            const QString doping = QStringLiteral(R"({"type": "doping", "dopant": "%1", "N0": "%2", "selection": {"all": true}})")
                                       .arg(QLatin1String(c.dopant), QString::number(c.N, 'g', 6));
            const QString model = c.fd ? QStringLiteral(R"(, "incomplete": true, "fermi": true)") : QStringLiteral(R"(, "incomplete": true)");
            const Run r = run(modelOf(siliconBar(geometry, doping, model, QStringLiteral(R"({"type": "stationary"})"), QStringLiteral("0.1"))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const Solution& s = *r.solution;
            const Locator locator(s.mesh());
            auto at = [&](const QString& e) {
                const std::optional<double> v = evaluateAt(s, locator, e, QPointF(1, 0.1));
                return v ? *v : NAN;
            };
            const double carriers = at(donor ? QStringLiteral("semi.n") : QStringLiteral("semi.p"));
            const double ions = at(donor ? QStringLiteral("semi.Ndi") : QStringLiteral("semi.Nai"));
            const double rho = at(QStringLiteral("semi.rho"));
            said << QStringLiteral("%1 %2 m⁻³%3: %4 (%5, %6 of them), ionized %7, ρ %8 C/m³")
                        .arg(QLatin1String(c.dopant))
                        .arg(c.N, 0, 'g', 3)
                        .arg(c.fd ? QStringLiteral(" Fermi-Dirac's") : QString())
                        .arg(carriers, 0, 'g', 7)
                        .arg(expected, 0, 'g', 7)
                        .arg(expected / c.N, 0, 'f', 3)
                        .arg(ions, 0, 'g', 7)
                        .arg(rho, 0, 'g', 3);
            QVERIFY2(std::abs(carriers / expected - 1) < 1e-6, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(ions / carriers - 1) < 1e-6, qPrintable(said.join(QLatin1String("; "))));
            QVERIFY2(std::abs(rho) < 1e-6 * Q * carriers, qPrintable(said.join(QLatin1String("; "))));
        }
        qInfo("ionized in part: %s", qPrintable(said.join(QLatin1String("; "))));
    }

    void theFieldsPairsAreItsCurrents()
    {
        // Driven by the field, impact ionization's pairs are the current
        // they add, and its multiplication the same on any mesh: the holes'
        // current at a junction's p⁺ edge, the difference of drift and
        // diffusion of some 10¹² A/m², was their rounding, ten thousand
        // times the current there - its pairs counted 99 times without
        // recombination (semi.Iion 3.18e-12 A where they added 3.2e-14),
        // Newton's method cycling at the minority carriers beside them near
        // breakdown. Each edge's current
        // weighed by how far it stands above its rounding; what is no more
        // than that, nought - a triangle's density for the rounding took the
        // junction's genuine current with it: the multiplication at -40 V
        // 1.431 on a mesh of 0.1 µm, 1.521 on 0.05.
        auto diodeAt = [](bool pairs, bool srh, const char* h) {
            QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"),
                                    QStringLiteral(R"(, {"type": "impact", "currents": %1, "selection": {"all": true}}%2)")
                                        .arg(pairs ? QStringLiteral("true") : QStringLiteral("false"),
                                             srh ? QStringLiteral(R"(, {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "selection": {"all": true}})") : QString()),
                                    QStringLiteral(R"({"type": "stationary"})"), QLatin1String(h));
            json.replace(R"({"name": "Va", "expression": "0[V]"})", R"({"name": "Va", "expression": "-40[V]"})");
            return modelOf(json);
        };
        const bool slow = slowBuild();
        const char* fine = slow ? "0.1" : "0.05";
        const Run off = run(diodeAt(false, false, fine)), on = run(diodeAt(true, false, fine));
        QVERIFY2(off.error.isEmpty() && on.error.isEmpty(), qPrintable(off.error + on.error));
        const double added = global(*on.solution, QStringLiteral("semi.I_k")) - global(*off.solution, QStringLiteral("semi.I_k"));
        const double ion = global(*on.solution, QStringLiteral("semi.Iion"));
        // (The short diode's diffusion current times Mp - 1: 0.368 of 9.88e-14 A.)
        QVERIFY2(std::abs(ion / added - 1) < 0.02 && std::abs(added / (0.368 * global(*off.solution, QStringLiteral("semi.I_k"))) - 1) < 0.1,
                 qPrintable(QStringLiteral("Iion %1 A, added %2 A").arg(ion).arg(added)));
        double M[2] = {0, 0};
        const char* meshes[2] = {"0.1", "0.05"};
        for (int k = 0; k < (slow ? 1 : 2); ++k) {
            const Run d = run(diodeAt(false, true, meshes[k])), l = run(diodeAt(true, true, meshes[k]));
            QVERIFY2(d.error.isEmpty() && l.error.isEmpty(), qPrintable(d.error + l.error));
            M[k] = global(*l.solution, QStringLiteral("semi.I_k")) / global(*d.solution, QStringLiteral("semi.I_k"));
            QVERIFY2(std::abs(global(*l.solution, QStringLiteral("semi.Iion")) / (global(*l.solution, QStringLiteral("semi.I_k")) - global(*d.solution, QStringLiteral("semi.I_k"))) - 1) < 0.01,
                     qPrintable(QString::number(M[k])));
        }
        qInfo("without recombination at -40 V: Iion %.4g A, the pairs added %.4g A; with it, M %.5f on 0.1 µm, %.5f on 0.05", ion, added, M[0], M[1]);
        QVERIFY2(M[0] > 1.55 && M[0] < 1.65, qPrintable(QString::number(M[0])));
        if (!slow) QVERIFY2(std::abs(M[0] / M[1] - 1) < 0.02, qPrintable(QStringLiteral("%1 %2").arg(M[0]).arg(M[1])));
    }

    void aSweepReachesBreakdownsEdge()
    {
        // Toward an avalanche breakdown (51.6 V) a sweep reaches its points:
        // on a mesh of 0.04 µm one stopped at -50 V, on one of 0.098 at
        // -50.7 and -50.8 V - Newton's method cycling at a p⁺ corner's
        // electrons, its equations met.
        const QString hmax = slowBuild() ? QStringLiteral("0.098") : QStringLiteral("0.04");
        const QString points = slowBuild() ? QStringLiteral("-50, -50.6, -50.7, -50.8, -51") : QStringLiteral("-49, -50, -50.5, -50.8, -51, -51.4");
        const Run r = run(modelOf(diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"),
                                        QStringLiteral(R"(, {"type": "impact", "selection": {"all": true}}, {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "selection": {"all": true}})"),
                                        QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "%1", "V"]]}, {"type": "stationary"})").arg(points), hmax)));
        QVERIFY2(r.error.isEmpty() && r.study.stopped.isEmpty(), qPrintable(r.error + r.study.stopped));
        QCOMPARE(int(r.study.solutions.size()), int(points.count(QLatin1Char(',')) + 1));
        const double In = global(*r.study.solutions.back(), QStringLiteral("semi.In"));
        qInfo("on %s µm to %s, In there %.4f", qPrintable(hmax), qPrintable(r.study.solutions.back()->label), In);
        QVERIFY(In > 0.98 && In < 1);
    }

    void aMultiplicationWithoutOtherPairs()
    {
        // semi.Mion, 1 + Iion/Igen, where no pairs are made otherwise - no
        // recombination model, or a forward bias, Igen nought or a rounding
        // -: not a number. It was infinite for a resistor of 10 A and a
        // diode without recombination, 2.75e18 for a diode at 0.7 V;
        // at rest 1; with recombination reversed,
        // its multiplication.
        auto mion = [](const char* volts, bool srh, bool uniform) {
            QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"),
                                    QStringLiteral(R"(, {"type": "impact", "selection": {"all": true}}%1)")
                                        .arg(srh ? QStringLiteral(R"(, {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "selection": {"all": true}})") : QString()),
                                    QStringLiteral(R"({"type": "stationary"})"), QStringLiteral("0.1"));
            if (uniform)
                json.replace(R"({"type": "doping", "dopant": "acceptor", "N0": "1e19[1/cm^3]", "selection": {"only": ["pplus"]}})",
                             R"({"type": "doping", "dopant": "donor", "N0": "1e16[1/cm^3]", "selection": {"only": ["pplus"]}})");
            json.replace(R"({"name": "Va", "expression": "0[V]"})", QStringLiteral(R"({"name": "Va", "expression": "%1[V]"})").arg(QLatin1String(volts)).toUtf8());
            const Run r = run(modelOf(json));
            return r.solution ? global(*r.solution, QStringLiteral("semi.Mion")) : -1.0;
        };
        const double bar = mion("1", false, true), bare = mion("-40", false, false), forward = mion("0.7", true, false), rest = mion("0", true, false),
                     reversed = mion("-40", true, false);
        qInfo("Mion: a bar at 1 V %g, a diode without recombination at -40 V %g, at 0.7 V %g, at rest %g, reversed %g", bar, bare, forward, rest, reversed);
        QVERIFY(std::isnan(bar) && std::isnan(bare) && std::isnan(forward));
        QCOMPARE(rest, 1.0);
        QVERIFY(reversed > 1.3 && reversed < 1.8);
    }

    void aTemperatureSweep()
    {
        // A sweep of a forward-biased diode's temperature: each point as a
        // solve alone - from 300 K, at 400 K no solution found (steps down to
        // 10 µV), its voltages there already, no step to halve; from rest it
        // solved.
        QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"),
                                QStringLiteral(R"(, {"type": "srh", "source": "user", "taun": "1[us]", "taup": "1[us]", "selection": {"all": true}})"),
                                QStringLiteral(R"({"type": "sweep", "parameters": [["Tk", "300, 400", "K"]]}, {"type": "stationary"})"), QStringLiteral("0.1"));
        json.replace(R"("tag": "semi", "features")", R"("tag": "semi", "T": "Tk", "features")");
        json.replace(R"("parameters": [{"name": "Va", "expression": "0[V]"}])", R"("parameters": [{"name": "Va", "expression": "0.7[V]"}, {"name": "Tk", "expression": "300[K]"}])");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty() && r.study.stopped.isEmpty(), qPrintable(r.error + r.study.stopped));
        QCOMPARE(int(r.study.solutions.size()), 2);
        QByteArray alone = json;
        alone.replace(R"({"type": "sweep", "parameters": [["Tk", "300, 400", "K"]]}, )", "");
        alone.replace(R"({"name": "Tk", "expression": "300[K]"})", R"({"name": "Tk", "expression": "400[K]"})");
        const Run one = run(modelOf(alone));
        QVERIFY2(one.error.isEmpty(), qPrintable(one.error));
        const double swept = global(*r.study.solutions.back(), QStringLiteral("semi.I_k")), single = global(*one.solution, QStringLiteral("semi.I_k"));
        qInfo("at 400 K: swept %.6g A, alone %.6g A; %s", swept, single, qPrintable(r.study.solutions.back()->log.filter(QStringLiteral("from rest")).join(QLatin1Char(' '))));
        QVERIFY(std::abs(swept / single - 1) < 1e-4);
        QVERIFY(r.study.solutions.back()->log.join(QLatin1Char(' ')).contains(QLatin1String("solved from rest")));
    }

    void aStoppedSweepGoesOn()
    {
        // Solved again, a sweep stopped before goes on from its next point,
        // its points kept as they were (it began
        // at its first again).
        const QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), QString(),
                                      QStringLiteral(R"({"type": "sweep", "parameters": [["Va", "-1, -2, -3, -4", "V"]]}, {"type": "stationary"})"), QStringLiteral("0.2"));
        const Model model = modelOf(json);
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(model);
        const GeometryBuild g = buildGeometry(model, *ps);
        QVERIFY(g.ok());
        const StudyRun whole = runStudy(model, ps, g.topology, nullptr, QString());
        QVERIFY2(whole.ok() && whole.solutions.size() == 4, qPrintable(whole.error));
        const std::vector<std::shared_ptr<Solution>> kept(whole.solutions.begin(), whole.solutions.begin() + 2);
        const StudyRun on = runStudy(model, ps, g.topology, whole.solutions.front()->meshPtr(), QString(), {}, kept);
        QVERIFY2(on.ok() && on.solutions.size() == 4, qPrintable(on.error));
        QVERIFY(on.solutions[0] == kept[0] && on.solutions[1] == kept[1]);
        QVERIFY2(on.log.join(QLatin1Char(' ')).contains(QLatin1String("on from point 3 of 4, its 2 points before kept")), qPrintable(on.log.join(QLatin1String("; "))));
        QVERIFY(std::abs(global(*on.solutions[3], QStringLiteral("semi.I_k")) / global(*whole.solutions[3], QStringLiteral("semi.I_k")) - 1) < 1e-6);
        // (Kept points of other values: from the first.)
        const StudyRun other = runStudy(model, ps, g.topology, whole.solutions.front()->meshPtr(), QString(), {}, {whole.solutions[1]});
        QVERIFY(other.ok() && other.solutions.size() == 4 && other.solutions[0] != whole.solutions[1]);
    }

    void aSweepsNamesAndValues()
    {
        // Its points named in the unit it was given where SI says them only
        // with an exponent, or nought: "L = 0 m" in a sweep of mm, a doping
        // in 1/cm³ "1e+22 1/m³"; one point kept is one point (N4). A value
        // not finite refused at once - a sweep's point of 0/0 failed as
        // "'nan' is not a parameter", a transient's output time of it ran a
        // million steps.
        QByteArray json = diode(QStringLiteral("Nd"), QStringLiteral("4"), QString(),
                                QStringLiteral(R"({"type": "sweep", "parameters": [["Nd", "1e16, 1e17", "1/cm^3"]]}, {"type": "stationary"})"), QStringLiteral("0.2"));
        json.replace(R"("parameters": [{"name": "Va", "expression": "0[V]"}])", R"("parameters": [{"name": "Va", "expression": "-1[V]"}, {"name": "Nd", "expression": "1e16[1/cm^3]"}])");
        const Run doped = run(modelOf(json));
        QVERIFY2(doped.error.isEmpty(), qPrintable(doped.error));
        QCOMPARE(doped.study.solutions.front()->label, QStringLiteral("Nd = 1e+16 1/cm^3"));
        QByteArray zero = json;
        zero.replace(R"([["Nd", "1e16, 1e17", "1/cm^3"]])", R"([["Va", "-1, 0", "V"]])");
        const Run atZero = run(modelOf(zero));
        QVERIFY2(atZero.error.isEmpty(), qPrintable(atZero.error));
        QCOMPARE(atZero.study.solutions.back()->label, QStringLiteral("Va = 0 V"));
        QByteArray nan = json;
        nan.replace(R"([["Nd", "1e16, 1e17", "1/cm^3"]])", R"([["Va", "-1, 0/0, -2", "V"]])");
        const Run notANumber = run(modelOf(nan));
        QVERIFY2(notANumber.error.contains(QLatin1String("0/0 is not a finite number")), qPrintable(notANumber.error));
        QByteArray times = json;
        times.replace(R"({"type": "sweep", "parameters": [["Nd", "1e16, 1e17", "1/cm^3"]]}, {"type": "stationary"})",
                      R"({"type": "transient", "times": "0, 1e-9, 0/0", "rtol": "1e-4"})");
        QElapsedTimer t;
        t.start();
        const Run timed = run(modelOf(times));
        QVERIFY2(timed.error.contains(QLatin1String("0/0 is not a finite number")) && t.elapsed() < 20000, qPrintable(timed.error));
    }

    void aSolveStopsWhileItSetsUp()
    {
        // Asked to stop while it sets up - a semiconductor's doping, edges and
        // contacts, its equilibrium -, it stops: told "Setting up", the
        // problems asked; a model closed then waited for them, its progress
        // the mesh's "Done".
        const QByteArray json = diode(QStringLiteral("1e16[1/cm^3]"), QStringLiteral("4"), QString(), QStringLiteral(R"({"type": "stationary"})"), QStringLiteral("0.2"));
        QStringList told;
        const StudyRun r = toldRun(modelOf(json), &told, QStringLiteral("Setting up"));
        QVERIFY2(r.error.contains(QLatin1String("cancelled")), qPrintable(r.error));
        QVERIFY2(!told.filter(QStringLiteral("Setting up Stationary")).isEmpty(), qPrintable(told.join(QLatin1String("\n"))));
    }
};

QTEST_GUILESS_MAIN(TestFemDevices)
#include "test_fem_devices.moc"
