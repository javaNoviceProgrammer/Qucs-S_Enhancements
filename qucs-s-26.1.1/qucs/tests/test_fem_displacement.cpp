/*
 * test_fem_displacement.cpp - 2D electric currents with their displacement
 *                             current against what is known: a leaky
 *                             capacitor's admittance (σ + jωε) A/d, its
 *                             conductance and capacitance matrices, its
 *                             fields, current and heat; two layers in series
 *                             (Maxwell and Wagner's), at a frequency and in
 *                             time, the charge at their interface relaxing;
 *                             a terminal fed a current; at rest as without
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
#include <complex>

using namespace qucs_s::fem;
using cd = std::complex<double>;

namespace {

constexpr double Eps0 = 8.8541878188e-12;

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

/// Two layers 10 mm wide, l1 below (0 to 0.5 mm) and l2 above (to 1 mm), each
/// of its σ and εr; grounded below, terminal a above (\a top: its feature's
/// properties); \a displacement the physics' choice; the steps.
QByteArray layers(const QString& s1, const QString& e1, const QString& s2, const QString& e2, const QString& top, const QString& steps,
                  bool displacement = true)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
      "geometry": [{"type": "rectangle", "name": "l1", "size": ["10", "0.5"]}, {"type": "rectangle", "name": "l2", "position": ["0", "0.5"], "size": ["10", "0.5"]}],
      "physics": [{"type": "currents", "tag": "ec", "displacement": %7, "features": [
        {"type": "conservation", "source": "user", "sigma": "%1", "epsilonr": "%2", "selection": {"only": ["l1"]}},
        {"type": "conservation", "source": "user", "sigma": "%3", "epsilonr": "%4", "selection": {"only": ["l2"]}},
        {"type": "ground", "selection": {"of": ["l1"], "side": "bottom"}},
        {"type": "terminal", "name": "a", %5, "selection": {"of": ["l2"], "side": "top"}}]}],
      "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
      "studies": [{"type": "study", "steps": [%6]}]})json")
        .arg(s1, e1, s2, e2, top, steps, displacement ? QStringLiteral("true") : QStringLiteral("false"))
        .toUtf8();
}

} // namespace

class TestFemDisplacement : public QObject
{
    Q_OBJECT

private slots:
    void leakyCapacitor();
    void twoLayersAtAFrequency();
    void twoLayersInTime();
    void fedACurrent();
    void atRestAsWithout();
    void fromItsMaterial();
    void dielectrics();
    void atZeroHertz();
    void threeTerminals();
};

void TestFemDisplacement::leakyCapacitor()
{
    // One medium, σ 1e-6 S/m, εr 4, between plates 1 mm apart, 10 mm wide
    // (per metre out of the plane), at 10 kHz: Y = (σ + jωε) A/d - its G
    // and C; the field 1 kV/m down, J = (σ + jωε) E, ½ σ |E|² of heat.
    const double sigma = 1e-6, eps = 4 * Eps0, f = 1e4, w = 2 * M_PI * f, A = 0.01, d = 1e-3;
    const Run r = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("4"), QStringLiteral("1e-6[S/m]"), QStringLiteral("4"),
                                     QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "frequency", "frequencies": "10[kHz]"})x"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const Solution& s = *r.solution;
    const cd Y(sigma * A / d, w * eps * A / d);
    const cd got(global(s, QStringLiteral("ec.Y_a")), global(s, QStringLiteral("ec.Y_a_im")));
    const cd matrix(global(s, QStringLiteral("ec.Y_a_a")), global(s, QStringLiteral("ec.Y_a_a_im")));
    const double G = global(s, QStringLiteral("ec.G_a_a")), C = global(s, QStringLiteral("ec.C_a_a"));
    qInfo("a leaky capacitor: Y %.6e%+.6ej S (exactly %.6e%+.6ej), its matrix's %.6e%+.6ej; G %.6e S, C %.6e F", got.real(), got.imag(), Y.real(),
          Y.imag(), matrix.real(), matrix.imag(), G, C);
    QVERIFY2(std::abs(got - Y) < 1e-9 * std::abs(Y), qPrintable(QString::number(std::abs(got / Y - 1.0))));
    QVERIFY2(std::abs(matrix - Y) < 1e-9 * std::abs(Y), qPrintable(QString::number(std::abs(matrix / Y - 1.0))));
    QVERIFY2(std::abs(G / (sigma * A / d) - 1) < 1e-9 && std::abs(C / (eps * A / d) - 1) < 1e-9, qPrintable(QStringLiteral("%1, %2").arg(G).arg(C)));
    // Its field and current: E = -1 kV/m along y, real.
    const QPointF p(3, 0.7);
    QVERIFY2(std::abs(at(s, QStringLiteral("ec.Ey"), p) + 1e3) < 1e-6 && std::abs(at(s, QStringLiteral("ec.Ey_im"), p)) < 1e-6,
             qPrintable(QStringLiteral("%1 %2").arg(at(s, QStringLiteral("ec.Ey"), p)).arg(at(s, QStringLiteral("ec.Ey_im"), p))));
    const double Jy = at(s, QStringLiteral("ec.Jy"), p), Jyi = at(s, QStringLiteral("ec.Jy_im"), p);
    QVERIFY2(std::abs(Jy + sigma * 1e3) < 1e-9 * sigma * 1e3 && std::abs(Jyi + w * eps * 1e3) < 1e-9 * w * eps * 1e3,
             qPrintable(QStringLiteral("%1%2j").arg(Jy).arg(Jyi)));
    // Its heat, its time average ½ σ |E|², and its power ½ G |V|².
    QVERIFY2(std::abs(at(s, QStringLiteral("ec.Qrh"), p) / (0.5 * sigma * 1e6) - 1) < 1e-9, qPrintable(QString::number(at(s, QStringLiteral("ec.Qrh"), p))));
    QVERIFY2(std::abs(global(s, QStringLiteral("ec.P")) / (0.5 * sigma * A / d) - 1) < 1e-9, qPrintable(QString::number(global(s, QStringLiteral("ec.P")))));
}

void TestFemDisplacement::twoLayersAtAFrequency()
{
    // Two layers in series, each Yi = (σi + jωεi) A/di: Y = Y1 Y2/(Y1 + Y2);
    // the interface's potential V Y2/(Y1 + Y2).
    const double f = 1e3, w = 2 * M_PI * f, A = 0.01, d = 0.5e-3;
    const cd Y1(1e-6 * A / d, w * 2 * Eps0 * A / d), Y2(1e-8 * A / d, w * 10 * Eps0 * A / d), Y = Y1 * Y2 / (Y1 + Y2), Vi = Y2 / (Y1 + Y2);
    const Run r = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("1e-8[S/m]"), QStringLiteral("10"),
                                     QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "frequency", "frequencies": "1[kHz]"})x"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const Solution& s = *r.solution;
    const cd got(global(s, QStringLiteral("ec.Y_a_a")), global(s, QStringLiteral("ec.Y_a_a_im")));
    const cd vi(at(s, QStringLiteral("ec.V"), {5, 0.5}), at(s, QStringLiteral("ec.V_im"), {5, 0.5}));
    qInfo("two layers at 1 kHz: Y %.6e%+.6ej S (exactly %.6e%+.6ej); the interface at %.6f%+.6fj V (%.6f%+.6fj)", got.real(), got.imag(), Y.real(),
          Y.imag(), vi.real(), vi.imag(), Vi.real(), Vi.imag());
    QVERIFY2(std::abs(got - Y) < 1e-9 * std::abs(Y), qPrintable(QString::number(std::abs(got / Y - 1.0))));
    QVERIFY2(std::abs(vi - Vi) < 1e-9, qPrintable(QString::number(std::abs(vi - Vi))));
}

void TestFemDisplacement::twoLayersInTime()
{
    // The two layers driven from rest by V(t) = V0 (1 - e^(-t/a)): the
    // interface's potential x, (C1 + C2) x' + (G1 + G2) x = G2 V + C2 V',
    // x(0) = 0 - capacitively divided at first, resistively at last, its
    // charge relaxing in τ = (C1 + C2)/(G1 + G2); the current into the top
    // G2 (V - x) + C2 (V' - x').
    const double A = 0.01, d = 0.5e-3, G1 = 1e-6 * A / d, C1 = 2 * Eps0 * A / d, G2 = 1e-8 * A / d, C2 = 10 * Eps0 * A / d;
    const double tau = (C1 + C2) / (G1 + G2), a = tau / 5, k = 1 / tau, V0 = 1;
    const double Ax = G2 * V0 / (G1 + G2), Bx = V0 * (C2 / a - G2) / ((C1 + C2) * (k - 1 / a)), Dx = -Ax - Bx;
    auto x = [&](double t) { return Ax + Bx * std::exp(-t / a) + Dx * std::exp(-k * t); };
    auto xdot = [&](double t) { return -Bx / a * std::exp(-t / a) - k * Dx * std::exp(-k * t); };
    auto V = [&](double t) { return V0 * (1 - std::exp(-t / a)); };
    auto Vdot = [&](double t) { return V0 / a * std::exp(-t / a); };
    const QString drive = QStringLiteral(R"x("V0": "1[V]*(1-exp(-t/%1[s]))")x").arg(a, 0, 'g', 17);
    const QString steps = QStringLiteral(R"x({"type": "transient", "times": "0, %1, %2, %3", "rtol": "1e-6"})x")
                              .arg(0.5 * tau, 0, 'g', 17)
                              .arg(tau, 0, 'g', 17)
                              .arg(3 * tau, 0, 'g', 17);
    const Run r = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("1e-8[S/m]"), QStringLiteral("10"), drive, steps)));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(s.snapshotCount(), 4);
    double worst = 0, current = 0, density = 0;
    for (int i = 1; i < 4; ++i) {
        s.select(i);
        const double t = s.snapshotTime(i);
        worst = std::max(worst, std::abs(at(s, QStringLiteral("ec.V"), {5, 0.5}) - x(t)));
        const double I = G2 * (V(t) - x(t)) + C2 * (Vdot(t) - xdot(t));
        current = std::max(current, std::abs(global(s, QStringLiteral("ec.I_a")) / I - 1));
        // (In the lower layer J = -(σ1 x + ε1 x')/d1 along y, per area.)
        density = std::max(density, std::abs(at(s, QStringLiteral("ec.Jy"), {5, 0.25}) * A / -(G1 * x(t) + C1 * xdot(t)) - 1));
    }
    qInfo("two layers in time (τ %.4e s): the interface within %.2e V, the current into the top within %.2e, J below within %.2e; %s", tau, worst,
          current, density, qPrintable(s.log.filter(QStringLiteral("steps taken")).join(QLatin1String("; "))));
    QVERIFY2(worst < 1e-4, qPrintable(QString::number(worst)));
    QVERIFY2(current < 1e-3, qPrintable(QString::number(current)));
    QVERIFY2(density < 1e-3, qPrintable(QString::number(density)));
}

void TestFemDisplacement::fedACurrent()
{
    // The top a terminal fed 1 µA at 1 kHz, the two layers below: its
    // potential I/Y.
    const double f = 1e3, w = 2 * M_PI * f, A = 0.01, d = 0.5e-3;
    const cd Y1(1e-6 * A / d, w * 2 * Eps0 * A / d), Y2(1e-8 * A / d, w * 10 * Eps0 * A / d), Y = Y1 * Y2 / (Y1 + Y2), V = 1e-6 / Y;
    const Run r = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("1e-8[S/m]"), QStringLiteral("10"),
                                     QStringLiteral(R"x("drive": "current", "I0": "1[uA]")x"),
                                     QStringLiteral(R"x({"type": "frequency", "frequencies": "1[kHz]"})x"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const cd got(global(*r.solution, QStringLiteral("ec.V_a")), global(*r.solution, QStringLiteral("ec.V_a_im")));
    qInfo("fed 1 µA: its potential %.6e%+.6ej V (exactly %.6e%+.6ej)", got.real(), got.imag(), V.real(), V.imag());
    QVERIFY2(std::abs(got - V) < 1e-9 * std::abs(V), qPrintable(QString::number(std::abs(got / V - 1.0))));
}

void TestFemDisplacement::atRestAsWithout()
{
    // At rest the displacement current is nothing: its conductance and
    // potential as without it.
    // (Without it its εr not read: one of nothing, one of nought - as before.)
    for (const bool displacement : {false, true}) {
        const Run r = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), displacement ? QStringLiteral("2") : QStringLiteral("2*nosuchname"),
                                         QStringLiteral("1e-8[S/m]"), displacement ? QStringLiteral("10") : QStringLiteral("0"),
                                         QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "stationary"})x"), displacement)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double G = 1 / (0.5e-3 / (1e-6 * 0.01) + 0.5e-3 / (1e-8 * 0.01));
        const double got = global(*r.solution, QStringLiteral("ec.G_a_a"));
        QVERIFY2(std::abs(got / G - 1) < 1e-9, qPrintable(QStringLiteral("%1 against %2").arg(got).arg(G)));
        // (The interface divided as the layers conduct: σ2/(σ1 + σ2) of it.)
        QVERIFY2(std::abs(at(*r.solution, QStringLiteral("ec.V"), {5, 0.5}) - 1e-8 / (1e-6 + 1e-8)) < 1e-9,
                 qPrintable(QString::number(at(*r.solution, QStringLiteral("ec.V"), {5, 0.5}))));
    }
    // In time, held at 1 V from its start: at rest there, nothing to relax.
    const Run held = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("1e-8[S/m]"), QStringLiteral("10"),
                                        QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "transient", "times": "0, 1e-4, 3e-4"})x"))));
    QVERIFY2(held.error.isEmpty(), qPrintable(held.error));
    Solution& s = *held.solution;
    for (int i = 0; i < s.snapshotCount(); ++i) {
        s.select(i);
        QVERIFY2(std::abs(at(s, QStringLiteral("ec.V"), {5, 0.5}) - 1e-8 / (1e-6 + 1e-8)) < 1e-9,
                 qPrintable(QStringLiteral("at %1 s: %2").arg(s.snapshotTime(i)).arg(at(s, QStringLiteral("ec.V"), {5, 0.5}))));
    }
}

void TestFemDisplacement::fromItsMaterial()
{
    // Its σ and εr its material's; a material with no εr (a metal's) 1.
    for (const bool permittivity : {true, false}) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
          "geometry": [{"type": "rectangle", "name": "gap", "size": ["10", "1"]}],
          "materials": [{"label": "m", "sigma": "1e-6[S/m]"%1, "selection": {"all": true}}],
          "physics": [{"type": "currents", "tag": "ec", "displacement": true, "features": [
            {"type": "conservation", "selection": {"all": true}},
            {"type": "ground", "selection": {"of": ["gap"], "side": "bottom"}},
            {"type": "terminal", "name": "a", "V0": "1[V]", "selection": {"of": ["gap"], "side": "top"}}]}],
          "mesh": {"size": "coarse"}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "10[kHz]"}]}]})json")
                                    .arg(permittivity ? QStringLiteral(R"x(, "epsilonr": "4")x") : QString())
                                    .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double C = global(*r.solution, QStringLiteral("ec.C_a_a")), exact = (permittivity ? 4 : 1) * Eps0 * 0.01 / 1e-3;
        QVERIFY2(std::abs(C / exact - 1) < 1e-9, qPrintable(QStringLiteral("%1 against %2").arg(C).arg(exact)));
        QVERIFY2(std::abs(global(*r.solution, QStringLiteral("ec.G_a_a")) / (1e-6 * 0.01 / 1e-3) - 1) < 1e-9,
                 qPrintable(QString::number(global(*r.solution, QStringLiteral("ec.G_a_a")))));
    }
    // A crystal's εr its tensor's in the plane, not their mean: 9.4, 11.6,
    // 9.4 - across the plates (y) 11.6, as electrostatics has it.
    const QByteArray crystal = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
          "geometry": [{"type": "rectangle", "name": "gap", "size": ["10", "1"]}],
          "materials": [{"label": "m", "sigma": "1e-6[S/m]", "epsilonr": "9.4; 11.6; 9.4", "selection": {"all": true}}],
          "physics": [{"type": "currents", "tag": "ec", "displacement": true, "features": [
            {"type": "conservation", "selection": {"all": true}},
            {"type": "ground", "selection": {"of": ["gap"], "side": "bottom"}},
            {"type": "terminal", "name": "a", "V0": "1[V]", "selection": {"of": ["gap"], "side": "top"}}]},
            {"type": "electrostatics", "tag": "es", "features": [
            {"type": "ground", "selection": {"of": ["gap"], "side": "bottom"}},
            {"type": "terminal", "name": "a", "V0": "1[V]", "selection": {"of": ["gap"], "side": "top"}}]}],
          "mesh": {"size": "coarse"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}, {"type": "frequency", "frequencies": "10[kHz]"}]}]})json")
                                   .toUtf8();
    const Run r = run(modelOf(crystal));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double C = global(*r.solution, QStringLiteral("ec.C_a_a")) / (Eps0 * 0.01 / 1e-3);
    const double Ces = r.study.solutions.front()->global(QStringLiteral("es.C_a_a")).value_or(NAN) / (Eps0 * 0.01 / 1e-3);
    qInfo("a crystal: C over ε0 A/d %.6f, electrostatics' %.6f", C, Ces);
    QVERIFY2(std::abs(C - 11.6) < 1e-9 && std::abs(C - Ces) < 1e-9, qPrintable(QStringLiteral("%1, %2").arg(C).arg(Ces)));
}

void TestFemDisplacement::dielectrics()
{
    // Layers that do not conduct (σ 0), εr 2 below and 10 above: at rest the
    // interface capacitively divided, 10/12 V, no current; at a frequency Y =
    // jω C1 C2/(C1 + C2). One conducting (1e-6 S/m, grounded) under one that
    // does not: at rest the conductor all at 0 V, the dielectric 0 to 1 V.
    const double f = 1e3, w = 2 * M_PI * f, A = 0.01, d = 0.5e-3, C1 = 2 * Eps0 * A / d, C2 = 10 * Eps0 * A / d;
    const QString steps = QStringLiteral(R"x({"type": "stationary"}, {"type": "frequency", "frequencies": "1[kHz]"})x");
    const Run r = run(modelOf(layers(QStringLiteral("0[S/m]"), QStringLiteral("2"), QStringLiteral("0[S/m]"), QStringLiteral("10"),
                                     QStringLiteral(R"x("V0": "1[V]")x"), steps)));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const Solution& rest = *r.study.solutions.front();
    const double vi = at(rest, QStringLiteral("ec.V"), {5, 0.5}), I = rest.global(QStringLiteral("ec.I_a")).value_or(NAN);
    const cd Y(global(*r.solution, QStringLiteral("ec.Y_a_a")), global(*r.solution, QStringLiteral("ec.Y_a_a_im")));
    const double exactY = w * C1 * C2 / (C1 + C2);
    qInfo("two dielectrics: at rest the interface %.9f V (10/12), I %.3e A; at 1 kHz Y %.6e%+.6ej S (j%.6e)", vi, I, Y.real(), Y.imag(), exactY);
    QVERIFY2(std::abs(vi - 10.0 / 12) < 1e-9, qPrintable(QString::number(vi)));
    QVERIFY2(I == 0, qPrintable(QString::number(I)));
    QVERIFY2(std::abs(Y.real()) < 1e-12 * exactY && std::abs(Y.imag() / exactY - 1) < 1e-9, qPrintable(QStringLiteral("%1%2j").arg(Y.real()).arg(Y.imag())));
    // (0 Hz after 1 kHz in one step: at rest again, its dielectrics in K.)
    {
        const Run back = run(modelOf(layers(QStringLiteral("0[S/m]"), QStringLiteral("2"), QStringLiteral("0[S/m]"), QStringLiteral("10"),
                                            QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "frequency", "frequencies": "1[kHz], 0"})x"))));
        QVERIFY2(back.error.isEmpty(), qPrintable(back.error));
        Solution& b = *back.solution;
        int zero = -1;
        for (int i = 0; i < b.snapshotCount(); ++i)
            if (b.snapshotFrequency(i) == 0) zero = i;
        QVERIFY(zero >= 0);
        b.select(zero);
        QVERIFY2(std::abs(at(b, QStringLiteral("ec.V"), {5, 0.5}) - 10.0 / 12) < 1e-9, qPrintable(QString::number(at(b, QStringLiteral("ec.V"), {5, 0.5}))));
    }
    const Run mixed = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("0[S/m]"), QStringLiteral("10"),
                                         QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "stationary"})x"))));
    QVERIFY2(mixed.error.isEmpty(), qPrintable(mixed.error));
    const double vm = at(*mixed.solution, QStringLiteral("ec.V"), {5, 0.5}), half = at(*mixed.solution, QStringLiteral("ec.V"), {5, 0.75});
    qInfo("a conductor under a dielectric: the interface %.3e V, halfway up the dielectric %.9f V", vm, half);
    QVERIFY2(std::abs(vm) < 1e-8 && std::abs(half - 0.5) < 1e-8, qPrintable(QStringLiteral("%1, %2").arg(vm).arg(half)));
    QVERIFY2(std::abs(global(*mixed.solution, QStringLiteral("ec.I_a"))) < 1e-15, qPrintable(QString::number(global(*mixed.solution, QStringLiteral("ec.I_a")))));
}

void TestFemDisplacement::atZeroHertz()
{
    // 0 Hz among its frequencies: there the solution at rest's - Y its
    // conductance, real; no C - and 1 kHz's its own.
    const Run r = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("1e-8[S/m]"), QStringLiteral("10"),
                                     QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "frequency", "frequencies": "0, 1[kHz]"})x"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(s.snapshotCount(), 2);
    s.select(0);
    const double G = 1 / (0.5e-3 / (1e-6 * 0.01) + 0.5e-3 / (1e-8 * 0.01));
    for (const char* name : {"ec.Y_a_a", "ec.G_a_a", "ec.Y_a"})
        QVERIFY2(std::abs(global(s, QString::fromLatin1(name)) / G - 1) < 1e-9, qPrintable(QStringLiteral("%1 %2").arg(QString::fromLatin1(name)).arg(global(s, QString::fromLatin1(name)))));
    for (const char* name : {"ec.Y_a_a_im", "ec.Y_a_im", "ec.I_a_im", "ec.V_a_im"})
        QVERIFY2(global(s, QString::fromLatin1(name)) == 0, qPrintable(QStringLiteral("%1 %2").arg(QString::fromLatin1(name)).arg(global(s, QString::fromLatin1(name)))));
    QVERIFY2(std::isnan(global(s, QStringLiteral("ec.C_a_a"))), qPrintable(QString::number(global(s, QStringLiteral("ec.C_a_a")))));
    s.select(1);
    QVERIFY2(global(s, QStringLiteral("ec.Y_a_a_im")) > 0 && std::isfinite(global(s, QStringLiteral("ec.C_a_a"))), "1 kHz's own");
}

void TestFemDisplacement::threeTerminals()
{
    // Three electrodes on two layers: a on top, b at the upper one's left, c
    // below fed 0.1 µA (listed first), the lower one's right grounded, a
    // current source in the lower layer.
    // The sweep's matrix of the voltage terminals alone, the rest at 0 V,
    // no sources: Y symmetric, each column its own terminal's, the same with
    // the sources as without; with nothing fed, the currents Y (1 V, 0.5 V).
    // Then where V is complex: the power, J and the heat.
    const double f = 1e3, w = 2 * M_PI * f;
    const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
      "geometry": [{"type": "rectangle", "name": "l1", "size": ["10", "0.5"]}, {"type": "rectangle", "name": "l2", "position": ["0", "0.5"], "size": ["10", "0.5"]}],
      "physics": [{"type": "currents", "tag": "ec", "displacement": true, "features": [
        {"type": "conservation", "source": "user", "sigma": "1e-6[S/m]", "epsilonr": "2", "selection": {"only": ["l1"]}},
        {"type": "conservation", "source": "user", "sigma": "1e-8[S/m]", "epsilonr": "10", "selection": {"only": ["l2"]}},
        {"type": "source", "Qj": "1[A/m^3]", "selection": {"only": ["l1"]}},
        {"type": "terminal", "name": "c", "drive": "current", "I0": "0.1[uA]", "selection": {"of": ["l1"], "side": "bottom"}},
        {"type": "ground", "selection": {"of": ["l1"], "side": "right"}},
        {"type": "terminal", "name": "b", "V0": "0.5[V]", "selection": {"of": ["l2"], "side": "left"}},
        {"type": "terminal", "name": "a", "V0": "1[V]", "selection": {"of": ["l2"], "side": "top"}}]}],
      "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
      "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "1[kHz]"}]}]})json")
                                .toUtf8();
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const Solution& s = *r.solution;
    auto Y = [&](const char* a, const char* b) {
        const QString n = QStringLiteral("ec.Y_%1_%2").arg(QString::fromLatin1(a), QString::fromLatin1(b));
        return cd(global(s, n), global(s, n + QStringLiteral("_im")));
    };
    const cd Yab = Y("a", "b"), Yba = Y("b", "a"), Yaa = Y("a", "a"), Ybb = Y("b", "b");
    qInfo("three terminals: Yaa %.6e%+.6ej, Ybb %.6e%+.6ej, Yab %.6e%+.6ej, Yba %.6e%+.6ej S", Yaa.real(), Yaa.imag(), Ybb.real(), Ybb.imag(), Yab.real(),
          Yab.imag(), Yba.real(), Yba.imag());
    QVERIFY2(std::abs(Yab - Yba) < 1e-9 * std::abs(Yaa), qPrintable(QString::number(std::abs(Yab - Yba))));
    QVERIFY2(std::abs(Yaa) > 0 && std::abs(Ybb) > 0 && std::abs(Yaa - Ybb) > 1e-3 * std::abs(Yaa), "each column its own terminal's");
    QVERIFY2(Yab.real() < 0, qPrintable(QString::number(Yab.real())));
    // (No c in the matrix: fed, not at a voltage.)
    QVERIFY(!s.global(QStringLiteral("ec.Y_c_c")).has_value());
    // The same without the fed current and the source: the currents Y V.
    QByteArray plain = json;
    plain.replace(R"json(        {"type": "source", "Qj": "1[A/m^3]", "selection": {"only": ["l1"]}},
)json", "");
    plain.replace(R"json("drive": "current", "I0": "0.1[uA]")json", R"json("drive": "current", "I0": "0[A]")json");
    const Run p = run(modelOf(plain));
    QVERIFY2(p.error.isEmpty(), qPrintable(p.error));
    const cd Ia(global(*p.solution, QStringLiteral("ec.I_a")), global(*p.solution, QStringLiteral("ec.I_a_im")));
    const cd want = Yaa * 1.0 + Yab * 0.5;
    qInfo("I_a %.6e%+.6ej A, Y V %.6e%+.6ej", Ia.real(), Ia.imag(), want.real(), want.imag());
    QVERIFY2(std::abs(Ia - want) < 1e-9 * std::abs(want), qPrintable(QString::number(std::abs(Ia / want - 1.0))));
    // The sweep's matrix the same with the sources as without.
    QVERIFY2(std::abs(Y("a", "a") - cd(global(*p.solution, QStringLiteral("ec.Y_a_a")), global(*p.solution, QStringLiteral("ec.Y_a_a_im")))) < 1e-12 * std::abs(Yaa),
             "the sweep without sources");
    // Where V is complex (two layers, one terminal): ec.P ½ Re(V I*), the
    // lower layer's J (σ1 + jωε1)(-Vi/d1) along y, its heat ½ σ1 |Vi/d1|².
    const Run two = run(modelOf(layers(QStringLiteral("1e-6[S/m]"), QStringLiteral("2"), QStringLiteral("1e-8[S/m]"), QStringLiteral("10"),
                                       QStringLiteral(R"x("V0": "1[V]")x"), QStringLiteral(R"x({"type": "frequency", "frequencies": "1[kHz]"})x"))));
    QVERIFY2(two.error.isEmpty(), qPrintable(two.error));
    const Solution& t = *two.solution;
    const cd I(global(t, QStringLiteral("ec.I_a")), global(t, QStringLiteral("ec.I_a_im")));
    const cd vi(at(t, QStringLiteral("ec.V"), {5, 0.5}), at(t, QStringLiteral("ec.V_im"), {5, 0.5}));
    const cd E1 = -vi / 0.5e-3, J1 = cd(1e-6, w * 2 * Eps0) * E1;
    const double P = global(t, QStringLiteral("ec.P"));
    const cd J(at(t, QStringLiteral("ec.Jy"), {5, 0.25}), at(t, QStringLiteral("ec.Jy_im"), {5, 0.25}));
    const double Q = at(t, QStringLiteral("ec.Qrh"), {5, 0.25});
    qInfo("two layers' P %.6e W (½ Re V I* %.6e), J %.6e%+.6ej (%.6e%+.6ej), heat %.6e (%.6e)", P, 0.5 * I.real(), J.real(), J.imag(), J1.real(), J1.imag(), Q,
          0.5 * 1e-6 * std::norm(E1));
    QVERIFY2(std::abs(P / (0.5 * I.real()) - 1) < 1e-9, qPrintable(QString::number(P)));
    QVERIFY2(std::abs(J - J1) < 1e-9 * std::abs(J1), qPrintable(QString::number(std::abs(J / J1 - 1.0))));
    QVERIFY2(std::abs(Q / (0.5 * 1e-6 * std::norm(E1)) - 1) < 1e-9, qPrintable(QString::number(Q)));
}

QTEST_GUILESS_MAIN(TestFemDisplacement)
#include "test_fem_displacement.moc"
