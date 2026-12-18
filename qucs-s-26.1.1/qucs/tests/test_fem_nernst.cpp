/*
 * test_fem_nernst.cpp - the Nernst-Planck physics against what is known:
 *                       drift and diffusion in a given field and with a
 *                       velocity (exponential profiles), Gouy and
 *                       Chapman's double layer at a wall held at a
 *                       potential and at one charged (Grahame's equation),
 *                       a salt's ambipolar diffusion in time and its
 *                       liquid junction's potential, an obtuse
 *                       triangle's edge coupling nothing, a reaction's
 *                       decay and against diffusion, an inward flux, the
 *                       species each Concentration holds; an electrode's
 *                       Butler-Volmer kinetics at a potential and at a
 *                       current, to the limiting current, two electrodes
 *                       across a salt; what is refused
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_results.h"

#include <QtTest>

#include <cmath>

using namespace qucs_s::fem;

namespace {

constexpr double Faraday = 96485.33212, GasR = 8.314462618, Eps0 = 8.8541878188e-12;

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

Run run(const Model& model)
{
    Run r;
    r.parameters = evaluateParameters(model);
    const GeometryBuild g = buildGeometry(model, *r.parameters);
    if (!g.ok()) {
        r.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
        return r;
    }
    r.study = runStudy(model, r.parameters, g.topology, nullptr, QString());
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

double at(const Solution& s, const QString& expression, QPointF p)
{
    const Locator locator(s.mesh());
    const std::optional<double> v = evaluateAt(s, locator, expression, p);
    return v ? *v : NAN;
}

/// A strip \a length x \a height (in \a unit) of electrolyte: the physics'
/// properties, its features, the study's steps, its elements' size.
QByteArray strip(const QString& unit, const QString& length, const QString& height, const QString& physics, const QString& features,
                 const QString& steps, const QString& hmax)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "%1",
        "geometry": [{"type": "rectangle", "name": "box", "size": ["%2", "%3"]}],
        "physics": [{"type": "nernstplanck", "tag": "np" %4, "features": [%5]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%7"}}],
      "studies": [{"type": "study", "steps": [%6]}]})json")
        .arg(unit, length, height, physics, features, steps, hmax)
        .toUtf8();
}

QString side(const QString& which)
{
    return QStringLiteral(R"x({"of": ["box"], "side": "%1"})x").arg(which);
}

} // namespace

class TestFemNernst : public QObject
{
    Q_OBJECT

private slots:
    void driftAndDiffusion();
    void doubleLayer();
    void ambipolarDiffusion();
    void anObtuseTriangle();
    void reactionAndFlux();
    void whichHeld();
    void electrodeKinetics();
    void electrodeAtACurrent();
    void twoElectrodes();
    void refused();
};

void TestFemNernst::driftAndDiffusion()
{
    // One species (z = 1) across 1 µm, held at 1 and 0 mol/m³ at its ends,
    // in a field of 0.1 V/µm - or carried by a velocity u instead: J
    // constant, c = (e^(αL) - e^(αx))/(e^(αL) - 1), α = 0.1 V/(VT L) or u/D.
    const double T = 293.15, VT = GasR * T / Faraday, L = 1e-6, D = 1e-9;
    const QString ends = QStringLiteral(R"x({"type": "concentration", "c0": "1[mol/m^3]", "selection": %1},
        {"type": "concentration", "c0": "0[mol/m^3]", "selection": %2})x")
                             .arg(side(QStringLiteral("left")), side(QStringLiteral("right")));
    for (const bool field : {true, false}) {
        const double alpha = field ? 0.1 / (VT * L) : 4e-3 / D;
        const QString electrolyte = field ? QStringLiteral(R"x({"type": "electrolyte", "z": "1", "D": "1e-9[m^2/s]", "selection": {"all": true}})x")
                                          : QStringLiteral(R"x({"type": "electrolyte", "z": "0", "D": "1e-9[m^2/s]", "ux": "4e-3[m/s]", "selection": {"all": true}})x");
        const QByteArray json = strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("0.1"),
                                      QStringLiteral(R"x(, "species": "c", "potential": "given", "Vgiven": "-0.1[V]*x/1[um]")x"),
                                      electrolyte + QStringLiteral(R"x(, {"type": "init", "c0": "0.5[mol/m^3]", "selection": {"all": true}}, )x") + ends,
                                      QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.02"));
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        double worst = 0;
        for (double x : {0.1, 0.3, 0.5, 0.7, 0.9}) {
            const double exact = (std::exp(alpha * L) - std::exp(alpha * x * L)) / (std::exp(alpha * L) - 1);
            const double got = at(*r.solution, QStringLiteral("np.c"), {x, 0.05});
            worst = std::max(worst, std::abs(got - exact));
        }
        // (Its flux the same everywhere: D α / (e^(αL) - 1) e^(αL).)
        const double J = D * alpha * std::exp(alpha * L) / (std::exp(alpha * L) - 1);
        const double Jx = at(*r.solution, QStringLiteral("np.Jx_c"), {0.5, 0.05});
        qInfo("%s: within %.2e of the exponential profile, its flux %.4e (exactly %.4e)", field ? "a field" : "a velocity", worst, Jx, J);
        QVERIFY2(worst < 2e-3, qPrintable(QString::number(worst)));
        // (Its elements' edges' fluxes: exact where they agree.)
        QVERIFY2(std::abs(Jx / J - 1) < 1e-3, qPrintable(QString::number(Jx)));
        // (Along the strip: none across it.)
        const double Jy = at(*r.solution, QStringLiteral("np.Jy_c"), {0.5, 0.05});
        QVERIFY2(std::abs(Jy) < 1e-3 * J, qPrintable(QString::number(Jy)));
        // Read as a reaction's derivative reads it, c taken h more
        // everywhere: in the field, its drift D α h more.
        if (field) {
            const Solution& s = *r.solution;
            int t = -1;
            double xi = 0, eta = 0;
            QVERIFY(Locator(s.mesh()).locate({0.5, 0.05}, &t, &xi, &eta));
            PointEvaluator ev(s);
            ev.moveTo(t, xi, eta);
            const Expression jx = Expression::compile(QStringLiteral("np.Jx_c"), s.pointScope());
            const double before = ev.eval(jx), h = 0.01;
            PointEvaluator shifted(s);
            shifted.moveTo(t, xi, eta);
            shifted.shift(s.fieldIndex(QStringLiteral("np")), 0, 0, h);
            const double more = shifted.eval(jx) - before;
            QVERIFY2(std::abs(more / (D * alpha * h) - 1) < 1e-9, qPrintable(QStringLiteral("%1 against %2").arg(more).arg(D * alpha * h)));
        }
        // Its current F z J: along the flux where z is 1, none where it is 0.
        const double Ix = at(*r.solution, QStringLiteral("np.Ix"), {0.5, 0.05});
        QVERIFY2(field ? std::abs(Ix / (Faraday * Jx) - 1) < 1e-9 : Ix == 0, qPrintable(QString::number(Ix)));
    }
}

void TestFemNernst::doubleLayer()
{
    // A 1:1 electrolyte of 1 mol/m³ (λD 9.6 nm) at a wall held at 50 mV, its
    // bulk 200 nm away: tanh(ψ/4VT) = tanh(ψ0/4VT) e^(-x/λD), the ions
    // Boltzmann's c0 e^(∓ψ/VT). The wall charged instead by Grahame's σ =
    // √(8 ε RT c0) sinh(ψ0/2VT): its potential ψ0.
    const double T = 293.15, VT = GasR * T / Faraday, c0 = 1, epsr = 80, psi0 = 0.05;
    const double eps = Eps0 * epsr, lambda = std::sqrt(eps * VT / (2 * Faraday * c0));
    const double sigma = std::sqrt(8 * eps * GasR * T * c0) * std::sinh(psi0 / (2 * VT));
    const QString common = QStringLiteral(R"x({"type": "electrolyte", "z": "1; -1", "D": "1e-9[m^2/s]", "epsr": "80", "selection": {"all": true}},
        {"type": "init", "c0": "1[mol/m^3]", "selection": {"all": true}},
        {"type": "concentration", "c0": "1[mol/m^3]", "selection": %1}, {"type": "ground", "selection": %1})x")
                               .arg(side(QStringLiteral("right")));
    for (const bool charged : {false, true}) {
        const QString wall = charged ? QStringLiteral(R"x(, {"type": "surfacecharge", "sigma": "%1[C/m^2]", "selection": %2})x").arg(sigma, 0, 'g', 17).arg(side(QStringLiteral("left")))
                                     : QStringLiteral(R"x(, {"type": "potential", "V0": "50[mV]", "selection": %1})x").arg(side(QStringLiteral("left")));
        const Run r = run(modelOf(strip(QStringLiteral("nm"), QStringLiteral("200"), QStringLiteral("10"), QString(), common + wall,
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("1"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const Solution& s = *r.solution;
        if (charged) {
            const double wallV = at(s, QStringLiteral("np.V"), {0, 5});
            qInfo("charged wall: σ %.4e C/m², its potential %.3f mV (Grahame's %.1f mV)", sigma, wallV * 1e3, psi0 * 1e3);
            QVERIFY2(std::abs(wallV / psi0 - 1) < 1e-2, qPrintable(QString::number(wallV)));
            continue;
        }
        double worst = 0, boltzmann = 0;
        for (double x : {2.0, 5.0, 10.0, 20.0, 40.0}) {
            const double exact = 4 * VT * std::atanh(std::tanh(psi0 / (4 * VT)) * std::exp(-x * 1e-9 / lambda));
            const double V = at(s, QStringLiteral("np.V"), {x, 5});
            worst = std::max(worst, std::abs(V - exact) / psi0);
            const double cp = at(s, QStringLiteral("np.cp"), {x, 5}), cn = at(s, QStringLiteral("np.cn"), {x, 5});
            boltzmann = std::max({boltzmann, std::abs(cp / (c0 * std::exp(-V / VT)) - 1), std::abs(cn / (c0 * std::exp(V / VT)) - 1)});
        }
        qInfo("double layer: λD %.2f nm; the potential within %.2e of ψ0 of Gouy and Chapman's, the ions within %.2e of Boltzmann's",
              lambda * 1e9, worst, boltzmann);
        QVERIFY2(worst < 1e-2, qPrintable(QString::number(worst)));
        QVERIFY2(boltzmann < 2e-2, qPrintable(QString::number(boltzmann)));
        // Its charge density F (c+ - c-); at equilibrium no flux, no current
        // (each edge's nought: of the nodes' gradients pointwise, some
        // percent of D c0/λD, F D c0/λD).
        double rho = 0, flux = 0, current = 0;
        for (double x : {0.5, 2.0, 5.0, 10.0, 20.0})
            for (double y : {1.3, 5.0}) {
                const QPointF p(x, y);
                const double cp = at(s, QStringLiteral("np.cp"), p), cn = at(s, QStringLiteral("np.cn"), p);
                rho = std::max(rho, std::abs(at(s, QStringLiteral("np.rho"), p) / (Faraday * (cp - cn)) - 1));
                for (const char* v : {"np.Jx_cp", "np.Jy_cp", "np.Jx_cn", "np.normJ_cn"})
                    flux = std::max(flux, std::abs(at(s, QString::fromLatin1(v), p)) / (1e-9 * c0 / lambda));
                current = std::max(current, std::abs(at(s, QStringLiteral("np.normI"), p)) / (Faraday * 1e-9 * c0 / lambda));
            }
        qInfo("double layer: ρ within %.1e of F (c+ - c-); fluxes %.1e of D c0/λD, current %.1e of F D c0/λD", rho, flux, current);
        QVERIFY2(rho < 1e-12, qPrintable(QString::number(rho)));
        QVERIFY2(flux < 1e-6, qPrintable(QString::number(flux)));
        QVERIFY2(current < 1e-6, qPrintable(QString::number(current)));
        // Its charge: the wall's -σ, in the layer.
        const double Q = global(s, QStringLiteral("np.Q"));
        QVERIFY2(std::abs(Q / (-sigma * 10e-9) - 1) < 2e-2, qPrintable(QStringLiteral("%1 against %2").arg(Q).arg(-sigma * 10e-9)));
    }
}

void TestFemNernst::ambipolarDiffusion()
{
    // NaCl at 10 mol/m³ from a reservoir (its potential the reference) into
    // 1 mol/m³ in a strip of 200 µm, closed at its far end: the salt
    // diffuses as one, with D = 2 D+ D- / (D+ + D-), neutral; across it a
    // liquid junction's potential of no current, V(0) - V(L) = VT (D+ -
    // D-)/(D+ + D-) ln(c(L)/c(0)) - 12.1 mV.
    const double T = 293.15, VT = GasR * T / Faraday, Dp = 1.33e-9, Dn = 2.03e-9, Da = 2 * Dp * Dn / (Dp + Dn);
    const QString features = QStringLiteral(R"x({"type": "electrolyte", "z": "1; -1", "D": "1.33e-9[m^2/s]; 2.03e-9[m^2/s]", "selection": {"all": true}},
        {"type": "init", "c0": "1[mol/m^3]", "selection": {"all": true}},
        {"type": "concentration", "c0": "10[mol/m^3]", "selection": %1}, {"type": "ground", "selection": %1})x")
                                 .arg(side(QStringLiteral("left")));
    const Run r = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("200"), QStringLiteral("10"), QStringLiteral(R"x(, "species": "Na, Cl")x"),
                                    features, QStringLiteral(R"x({"type": "transient", "times": "0, 0.25, 0.5", "rtol": "1e-4"})x"),
                                    QStringLiteral("2"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(s.snapshotCount(), 3);
    s.select(2);
    double worst = 0, charge = 0;
    for (double x : {10.0, 20.0, 40.0, 60.0}) {
        const double exact = 1 + 9 * std::erfc(x * 1e-6 / (2 * std::sqrt(Da * 0.5)));
        const double na = at(s, QStringLiteral("np.Na"), {x, 5}), cl = at(s, QStringLiteral("np.Cl"), {x, 5});
        worst = std::max(worst, std::abs(na / exact - 1));
        charge = std::max(charge, std::abs(na - cl) / na);
    }
    const double junction = at(s, QStringLiteral("np.V"), {0, 5}) - at(s, QStringLiteral("np.V"), {200, 5});
    const double exact = VT * (Dp - Dn) / (Dp + Dn) * std::log(1.0 / 10.0);
    qInfo("ambipolar: the salt within %.2e of erfc's with D %.4e, neutral within %.1e; the junction %.3f mV (Planck's %.3f mV); %s", worst, Da,
          charge, junction * 1e3, exact * 1e3, qPrintable(s.log.filter(QStringLiteral("steps taken")).join(QLatin1String("; "))));
    QVERIFY2(worst < 2e-2, qPrintable(QString::number(worst)));
    QVERIFY2(charge < 1e-3, qPrintable(QString::number(charge)));
    QVERIFY2(std::abs(junction / exact - 1) < 2e-2, qPrintable(QString::number(junction)));
    // (No current: the species' fluxes F (J+ - J-) all but nought - 4e-5 of
    // F J+ left; of the nodes' gradients pointwise it had been 1.4e-3.)
    double current = 0;
    for (double x : {5.0, 15.0, 30.0, 60.0})
        current = std::max(current, std::abs(at(s, QStringLiteral("np.Ix"), {x, 5}) / (Faraday * at(s, QStringLiteral("np.Jx_Na"), {x, 5}))));
    qInfo("ambipolar: the current %.1e of F J+", current);
    QVERIFY2(current < 5e-4, qPrintable(QString::number(current)));
}

void TestFemNernst::anObtuseTriangle()
{
    // One triangle, (0, 0), (10, 0), (5, 1) µm - its angle at (5, 1) 157°,
    // the weight of its edge along y = 0 (cot 157° / 2) below nought: a
    // species there from (0, 0) alone, not moving across it, would be
    // driven below nought at (10, 0) and Newton's method could not follow
    // it. That edge couples nothing: solved, every concentration at or above
    // nought, the amount kept. (Its sizes over the triangle's: meshed as it
    // is, alike everywhere.)
    const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "polygon", "name": "tri", "points": [["0", "0"], ["10", "0"], ["5", "1"]]}],
        "physics": [{"type": "nernstplanck", "tag": "np", "species": "c", "potential": "given", "features": [
          {"type": "electrolyte", "z": "0", "D": "1e-9[m^2/s]", "selection": {"all": true}},
          {"type": "init", "c0": "1[mol/m^3]*(1-x/10[um])^8", "selection": {"all": true}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "100", "hmin": "100"}}],
      "studies": [{"type": "study", "steps": [{"type": "transient", "times": "0, 0.01, 0.1", "rtol": "1e-4"}]}]})json";
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(int(s.mesh().triangles.size()), 1);
    QCOMPARE(s.snapshotCount(), 3);
    s.select(0);
    const double before = global(s, QStringLiteral("np.N_c"));
    double least = 1e300;
    for (int i = 1; i < 3; ++i) {
        s.select(i);
        for (const QPointF& p : {QPointF(0, 0), QPointF(10, 0), QPointF(5, 1)}) least = std::min(least, at(s, QStringLiteral("np.c"), p));
    }
    const double after = global(s, QStringLiteral("np.N_c"));
    qInfo("an obtuse triangle: the least concentration %.4e mol/m³, its amount %.6e of %.6e mol; %s", least, after, before,
          qPrintable(s.log.filter(QStringLiteral("couple nothing")).join(QLatin1String("; "))));
    QVERIFY2(least >= 0, qPrintable(QString::number(least)));
    QVERIFY2(std::abs(after / before - 1) < 1e-9, qPrintable(QString::number(after / before - 1)));
    QVERIFY2(!s.log.filter(QStringLiteral("1 of its mesh's 3 edges couple nothing")).isEmpty(), qPrintable(s.log.join(QLatin1Char('\n'))));
}

void TestFemNernst::reactionAndFlux()
{
    // A neutral species decaying, R = -k c, everywhere: c0 e^(-kt), its
    // amount c times the strip's area times the thickness. A flux N0 into
    // one end, held at nought at the other: c = N0 (L - x)/D, linear.
    {
        const Run r = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("10"), QStringLiteral("2"),
                                        QStringLiteral(R"x(, "species": "c", "potential": "given")x"),
                                        QStringLiteral(R"x({"type": "electrolyte", "z": "0", "selection": {"all": true}},
            {"type": "init", "c0": "3[mol/m^3]", "selection": {"all": true}},
            {"type": "reaction", "R": "-2[1/s]*np.c", "selection": {"all": true}})x"),
                                        QStringLiteral(R"x({"type": "transient", "times": "0, 0.5, 1", "rtol": "1e-6"})x"), QStringLiteral("1"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        s.select(2);
        const double c = at(s, QStringLiteral("np.c"), {5, 1}), exact = 3 * std::exp(-2.0);
        qInfo("decay: c(1 s) %.6f, exactly %.6f", c, exact);
        QVERIFY2(std::abs(c / exact - 1) < 1e-3, qPrintable(QString::number(c)));
        QVERIFY(std::abs(global(s, QStringLiteral("np.N_c")) / (c * 10e-6 * 2e-6 * 1) - 1) < 1e-6);
    }
    // At rest, a reaction against diffusion: R = -k c into 10 µm from c = 1
    // held at one end, closed at the other, φ = L √(k/D) = 3 - c =
    // cosh(φ (1 - x/L))/cosh φ, by Newton's steps with R's derivative (a
    // step taking R as it was would not converge at φ above 1).
    {
        const Run r = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("10"), QStringLiteral("2"),
                                        QStringLiteral(R"x(, "species": "c", "potential": "given")x"),
                                        QStringLiteral(R"x({"type": "electrolyte", "z": "0", "D": "1e-9[m^2/s]", "selection": {"all": true}},
            {"type": "reaction", "R": "-9e1[1/s]*np.c", "selection": {"all": true}},
            {"type": "concentration", "c0": "1[mol/m^3]", "selection": %1})x").arg(side(QStringLiteral("left"))),
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.25"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double phi = 3;
        double worst = 0;
        for (double x : {2.0, 5.0, 8.0, 10.0}) {
            const double exact = std::cosh(phi * (1 - x / 10)) / std::cosh(phi);
            worst = std::max(worst, std::abs(at(*r.solution, QStringLiteral("np.c"), {x, 1}) / exact - 1));
        }
        int steps = -1;
        for (const QString& line : r.solution->log)
            if (line.contains(QStringLiteral("Newton converged in"))) steps = line.section(QLatin1Char(' '), -2, -2).toInt();
        qInfo("reaction and diffusion: within %.2e of the cosh profile, Newton in %d steps", worst, steps);
        QVERIFY2(worst < 5e-3, qPrintable(QString::number(worst)));
        QVERIFY2(steps >= 1 && steps <= 8, qPrintable(r.solution->log.join(QLatin1Char('\n'))));
    }
    // (A Concentration before the Flux on its boundary: the Flux's - the
    // later feature's. After it: the Concentration's, c from 1 to 0.)
    for (const bool fluxLast : {true, false}) {
        const QString held = QStringLiteral(R"x({"type": "concentration", "c0": "1[mol/m^3]", "selection": %1})x").arg(side(QStringLiteral("left")));
        const QString in = QStringLiteral(R"x({"type": "flux", "N0": "1e-6[mol/(m^2*s)]", "selection": %1})x").arg(side(QStringLiteral("left")));
        const Run r = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("10"), QStringLiteral("2"),
                                        QStringLiteral(R"x(, "species": "c", "potential": "given")x"),
                                        QStringLiteral(R"x({"type": "electrolyte", "z": "0", "D": "2e-9[m^2/s]", "selection": {"all": true}},
            %1, %2, {"type": "concentration", "c0": "0[mol/m^3]", "selection": %3})x")
                                            .arg(fluxLast ? held : in, fluxLast ? in : held, side(QStringLiteral("right"))),
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("1"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double c = at(*r.solution, QStringLiteral("np.c"), {2.5, 1}), exact = fluxLast ? 1e-6 * 7.5e-6 / 2e-9 : 0.75;
        qInfo("%s: c %.6e, exactly %.6e", fluxLast ? "an inward flux" : "a concentration over it", c, exact);
        QVERIFY2(std::abs(c / exact - 1) < 1e-6, qPrintable(QString::number(c)));
    }
}

void TestFemNernst::whichHeld()
{
    // Two neutral species, a held at 2 mol/m³ at the left end alone, b at 3
    // at the right alone (each Concentration's "which"), nothing crossing
    // the strip's other sides: each the same everywhere.
    const Run r = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("10"), QStringLiteral("2"),
                                    QStringLiteral(R"x(, "species": "a, b", "potential": "given")x"),
                                    QStringLiteral(R"x({"type": "electrolyte", "z": "0", "selection": {"all": true}},
            {"type": "concentration", "c0": "2[mol/m^3]", "which": "a", "selection": %1},
            {"type": "concentration", "c0": "3[mol/m^3]", "which": "b", "selection": %2})x")
                                        .arg(side(QStringLiteral("left")), side(QStringLiteral("right"))),
                                    QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("1"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    double worst = 0;
    for (double x : {0.0, 5.0, 10.0}) {
        worst = std::max(worst, std::abs(at(*r.solution, QStringLiteral("np.a"), {x, 1}) / 2 - 1));
        worst = std::max(worst, std::abs(at(*r.solution, QStringLiteral("np.b"), {x, 1}) / 3 - 1));
    }
    QVERIFY2(worst < 1e-9, qPrintable(QString::number(worst)));
}

namespace {

/// A strip 100 x 10 µm of two neutral species R and O (D 1e-9 m²/s), the
/// potential given (0): an Electrode at its left end (its properties), both
/// held at 1 mol/m³ at its right.
QByteArray redox(const QString& electrode)
{
    return strip(QStringLiteral("um"), QStringLiteral("100"), QStringLiteral("10"), QStringLiteral(R"x(, "species": "R, O", "potential": "given")x"),
                 QStringLiteral(R"x({"type": "electrolyte", "z": "0", "D": "1e-9[m^2/s]", "selection": {"all": true}},
            {"type": "init", "c0": "1[mol/m^3]", "selection": {"all": true}},
            {"type": "concentration", "c0": "1[mol/m^3]", "selection": %1},
            {"type": "electrode", "name": "e1", "nu": "-1; 1", "i0": "0.1[A/m^2]", %2, "selection": %3})x")
                     .arg(side(QStringLiteral("right")), electrode, side(QStringLiteral("left"))),
                 QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("5"));
}

} // namespace

void TestFemNernst::electrodeKinetics()
{
    // R -> O + e- at the left end, its overpotential η = φs: R falls there and
    // O rises, linearly, as much as the current takes away (i L/(F D)) - so
    // i = i0 (e^(η/2VT) - e^(-η/2VT)) / (1 + (i0/il)(e^(η/2VT) + e^(-η/2VT))), il
    // = F D c0/L the limiting current; of η alone, i0 (e^(η/2VT) - e^(-η/2VT))
    // exactly. (The strip's mesh drops four boundary edges of negative
    // weight: its profiles within some 1e-3 of linear.)
    const double T = 293.15, VT = GasR * T / Faraday, i0 = 0.1, il = Faraday * 1e-9 * 1 / 100e-6, A = 10e-6;
    double worst = 0, alone = 0;
    // (Each: of the concentrations, φs, Eeq, n - its η φs - Eeq; n
    // electrons' il n F D c0/L.)
    struct Case {
        bool concentrations;
        double phis, Eeq, n;
    };
    const Case cases[] = {{true, 0.005, 0, 1}, {true, 0.05, 0, 1}, {true, 0.2, 0, 1}, {true, -0.1, 0, 1}, {true, 0.15, 0.1, 1}, {true, 0.05, 0, 2},
                          {false, 0.005, 0, 1}, {false, 0.05, 0, 1}, {false, 0.2, 0, 1}, {false, -0.1, 0, 1}, {false, 0.03, -0.02, 1}};
    for (const Case& k : cases) {
        const Run r = run(modelOf(redox(QStringLiteral(R"x("phis": "%1[V]", "Eeq": "%2[V]", "n": "%3", "kinetics": "%4")x")
                                            .arg(k.phis)
                                            .arg(k.Eeq)
                                            .arg(k.n)
                                            .arg(k.concentrations ? QStringLiteral("concentration") : QStringLiteral("bv")))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double eta = k.phis - k.Eeq, ea = std::exp(eta / (2 * VT)), ec = std::exp(-eta / (2 * VT)), iln = k.n * il;
        const double exact = k.concentrations ? i0 * (ea - ec) / (1 + i0 / iln * (ea + ec)) : i0 * (ea - ec);
        const double got = global(*r.solution, QStringLiteral("np.I_e1")) / A;
        qInfo("η %+.3f V, n %g, %s: i %.6e A/m² (exactly %.6e; il %.4f)", eta, k.n, k.concentrations ? "of the concentrations" : "of η alone", got, exact, iln);
        (k.concentrations ? worst : alone) = std::max(k.concentrations ? worst : alone, std::abs(got / exact - 1));
        QVERIFY2(global(*r.solution, QStringLiteral("np.phis_e1")) == k.phis, qPrintable(QString::number(global(*r.solution, QStringLiteral("np.phis_e1")))));
    }
    // An electrode a later No Flux on its boundary takes over: no current.
    {
        const QByteArray json = strip(QStringLiteral("um"), QStringLiteral("100"), QStringLiteral("10"), QStringLiteral(R"x(, "species": "R, O", "potential": "given")x"),
                                      QStringLiteral(R"x({"type": "electrolyte", "z": "0", "D": "1e-9[m^2/s]", "selection": {"all": true}},
            {"type": "init", "c0": "1[mol/m^3]", "selection": {"all": true}},
            {"type": "concentration", "c0": "1[mol/m^3]", "selection": %1},
            {"type": "electrode", "name": "e1", "nu": "-1; 1", "i0": "0.1[A/m^2]", "phis": "0.1[V]", "selection": %2},
            {"type": "noflux", "selection": %2})x")
                                          .arg(side(QStringLiteral("right")), side(QStringLiteral("left"))),
                                      QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("5"));
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY2(global(*r.solution, QStringLiteral("np.I_e1")) == 0 && std::abs(at(*r.solution, QStringLiteral("np.R"), {0, 5}) - 1) < 1e-9,
                 qPrintable(QString::number(global(*r.solution, QStringLiteral("np.I_e1")))));
    }
    QVERIFY2(worst < 3e-3, qPrintable(QString::number(worst)));
    QVERIFY2(alone < 1e-9, qPrintable(QString::number(alone)));
}

void TestFemNernst::electrodeAtACurrent()
{
    // The same driven at a total current, half the limiting one: its
    // potential found - the η whose current that is; of η alone 2 VT
    // asinh(i/(2 i0)) exactly.
    const double T = 293.15, VT = GasR * T / Faraday, i0 = 0.1, il = Faraday * 1e-9 * 1 / 100e-6, A = 10e-6, i = 0.5 * il;
    auto current = [&](double eta) {
        const double ea = std::exp(eta / (2 * VT)), ec = std::exp(-eta / (2 * VT));
        return i0 * (ea - ec) / (1 + i0 / il * (ea + ec));
    };
    double lo = 0, hi = 1;
    for (int k = 0; k < 200; ++k) (current(0.5 * (lo + hi)) < i ? lo : hi) = 0.5 * (lo + hi);
    const Run r = run(modelOf(redox(QStringLiteral(R"x("drive": "current", "I0": "%1[A]", "kinetics": "concentration")x").arg(i * A, 0, 'g', 17))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double phi = global(*r.solution, QStringLiteral("np.phis_e1")), I = global(*r.solution, QStringLiteral("np.I_e1"));
    int steps = -1;
    for (const QString& line : r.solution->log)
        if (line.contains(QStringLiteral("Newton converged in"))) steps = line.section(QLatin1Char(' '), -2, -2).toInt();
    qInfo("at %.4e A: φs %.6f V (exactly %.6f), its current %.6e A; Newton in %d steps", i * A, phi, lo, I, steps);
    QVERIFY2(std::abs(phi - lo) < 3e-4, qPrintable(QString::number(phi)));
    // (By Newton's steps with its φs among the unknowns, its derivatives.)
    QVERIFY2(steps >= 1 && steps <= 8, qPrintable(r.solution->log.join(QLatin1Char('\n'))));
    QVERIFY2(std::abs(I / (i * A) - 1) < 1e-9, qPrintable(QString::number(I)));
    const Run alone = run(modelOf(redox(QStringLiteral(R"x("drive": "current", "I0": "%1[A]")x").arg(i * A, 0, 'g', 17))));
    QVERIFY2(alone.error.isEmpty(), qPrintable(alone.error));
    const double phiAlone = global(*alone.solution, QStringLiteral("np.phis_e1")), exactAlone = 2 * VT * std::asinh(i / (2 * i0));
    qInfo("of η alone: φs %.9f V (exactly %.9f)", phiAlone, exactAlone);
    QVERIFY2(std::abs(phiAlone - exactAlone) < 1e-9, qPrintable(QString::number(phiAlone - exactAlone)));
}

void TestFemNernst::twoElectrodes()
{
    // A metal dissolving at one end (M -> M+ + e-, φs 1 mV) and plated at the
    // other (φs 0) across 100 µm of a 1:1 salt of 1 mol/m³ (D+ 1e-9, D- 2e-9
    // m²/s), its potential solved, run to its steady state: the currents
    // alike, I (2 VT/i0 + VT L/(2 F D+ c0)) = ΔΦ A - each electrode's charge
    // transfer, and the salt's resistance with its anion still (its
    // concentration's gradient carrying half the current).
    const double T = 293.15, VT = GasR * T / Faraday, i0 = 1, L = 100e-6, A = 10e-6, Dp = 1e-9;
    const QString electrode = QStringLiteral(R"x({"type": "electrode", "name": "%1", "nu": "1; 0", "i0": "1[A/m^2]", "phis": "%2", "selection": %3})x");
    const Run r = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("100"), QStringLiteral("10"), QStringLiteral(R"x(, "species": "M, X")x"),
                                    QStringLiteral(R"x({"type": "electrolyte", "z": "1; -1", "D": "1e-9[m^2/s]; 2e-9[m^2/s]", "selection": {"all": true}},
            {"type": "init", "c0": "1[mol/m^3]", "selection": {"all": true}}, %1, %2)x")
                                        .arg(electrode.arg(QStringLiteral("a"), QStringLiteral("1[mV]"), side(QStringLiteral("left"))),
                                             electrode.arg(QStringLiteral("c"), QStringLiteral("0[V]"), side(QStringLiteral("right")))),
                                    QStringLiteral(R"x({"type": "transient", "times": "0, 20, 40", "rtol": "1e-5"})x"), QStringLiteral("4"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    s.select(2);
    const double Ia = global(s, QStringLiteral("np.I_a")), Ic = global(s, QStringLiteral("np.I_c"));
    const double R = 2 * VT / i0 + VT * L / (2 * Faraday * Dp * 1);
    const double exact = 1e-3 * A / R;
    qInfo("two electrodes: I %.6e A in, %.6e A out (exactly %.6e A, 1 mV over %.5f Ω·m²)", Ia, Ic, exact, R);
    QVERIFY2(std::abs(Ia + Ic) < 1e-6 * std::abs(Ia), qPrintable(QStringLiteral("%1 and %2").arg(Ia).arg(Ic)));
    QVERIFY2(std::abs(Ia / exact - 1) < 2e-3, qPrintable(QString::number(Ia / exact - 1)));
}

void TestFemNernst::refused()
{
    // The potential solved, held nowhere; a feature's items not one per
    // species; a concentration held of a species not there.
    const QString electrolyte = QStringLiteral(R"x({"type": "electrolyte", "z": "1; -1", "selection": {"all": true}})x");
    const Run noGround = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("1"), QString(), electrolyte,
                                           QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.2"))));
    QVERIFY2(noGround.error.contains(QStringLiteral("nothing sets the potential")), qPrintable(noGround.error));
    const Run items = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("1"), QString(),
                                        QStringLiteral(R"x({"type": "electrolyte", "z": "1; -1; 2", "selection": {"all": true}},
            {"type": "ground", "selection": %1})x").arg(side(QStringLiteral("left"))),
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.2"))));
    QVERIFY2(items.error.contains(QStringLiteral("has 3 items, for 2 species")), qPrintable(items.error));
    const Run which = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("1"), QString(),
                                        electrolyte + QStringLiteral(R"x(, {"type": "ground", "selection": %1},
            {"type": "concentration", "which": "K", "selection": %1})x").arg(side(QStringLiteral("left"))),
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.2"))));
    QVERIFY2(which.error.contains(QStringLiteral("there is no species K")), qPrintable(which.error));
    // A species that does not move (its matrix singular); names the
    // physics' own variables' (or another species') would be, or not names.
    const Run still = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("1"), QString(),
                                        QStringLiteral(R"x({"type": "electrolyte", "z": "1; -1", "D": "1e-9[m^2/s]; 0[m^2/s]", "selection": {"all": true}},
            {"type": "ground", "selection": %1})x").arg(side(QStringLiteral("left"))),
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.2"))));
    QVERIFY2(still.error.contains(QStringLiteral("species cn's diffusion coefficient is 0 in domain 1")), qPrintable(still.error));
    const Run names = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("1"),
                                        QStringLiteral(R"x(, "species": "a, epsr, Jx_a, N_a, 2b, a, rho")x"), electrolyte,
                                        QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.2"))));
    for (const char* said : {"epsr is the physics' own", "Jx_a begins as", "N_a begins as", "2b is not a name", "a is named twice",
                             "rho is the physics' own"})
        QVERIFY2(names.error.contains(QString::fromUtf8(said)), qPrintable(names.error));
    // An electrode no species reacts at; two of one name.
    const QString inert = QStringLiteral(R"x({"type": "electrode", "name": "e", "nu": "0", "selection": %1})x");
    const Run electrodes = run(modelOf(strip(QStringLiteral("um"), QStringLiteral("1"), QStringLiteral("1"), QString(),
                                             electrolyte + QStringLiteral(", ") + inert.arg(side(QStringLiteral("left"))) + QStringLiteral(", ")
                                                 + inert.arg(side(QStringLiteral("right"))),
                                             QStringLiteral(R"x({"type": "stationary"})x"), QStringLiteral("0.2"))));
    QVERIFY2(electrodes.error.contains(QStringLiteral("no species takes part in its reaction")), qPrintable(electrodes.error));
    QVERIFY2(electrodes.error.contains(QStringLiteral("another electrode is named e")), qPrintable(electrodes.error));
}

QTEST_GUILESS_MAIN(TestFemNernst)
#include "test_fem_nernst.moc"
