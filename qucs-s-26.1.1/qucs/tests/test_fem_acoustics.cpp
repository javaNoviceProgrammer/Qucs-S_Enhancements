/*
 * test_fem_acoustics.cpp - 2D pressure acoustics in time against what is
 *                          known: a duct's standing wave (its pressure,
 *                          velocity and energy, the midpoint rule keeping
 *                          it), a piston's plane wave going out unreflected,
 *                          a pulse at an impedance reflecting (Z - ρc)/(Z +
 *                          ρc) of it, a plane wave coming in doubled at a
 *                          wall, a closed duct filled at a steady rate, a
 *                          pulsating sphere's spherical wave about the
 *                          axis, a cylinder's as in the frequency domain;
 *                          what is left out in time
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

constexpr double Rho = 1.2, C = 340;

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

/// A duct \a length x \a height mm of a fluid of ρ 1.2 kg/m³ and c 340 m/s:
/// its features at its left and right ends (each one's type and properties,
/// its selection added), others, its steps, its elements' size (mm).
QByteArray duct(const QString& length, const QString& height, const QString& left, const QString& right, const QString& others,
                const QString& steps, const QString& hmax)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm",
        "geometry": [{"type": "rectangle", "name": "duct", "size": ["%1", "%2"]}],
        "physics": [{"type": "acoustics", "tag": "acpr", "features": [
          {"type": "model", "source": "user", "rho": "1.2[kg/m^3]", "cs": "340[m/s]", "selection": {"all": true}}%3%4%5]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%7"}}],
      "studies": [{"type": "study", "steps": [%6]}]})json")
        .arg(length, height,
             left.isEmpty() ? QString() : QStringLiteral(", %1, \"selection\": {\"of\": [\"duct\"], \"side\": \"left\"}}").arg(left),
             right.isEmpty() ? QString() : QStringLiteral(", %1, \"selection\": {\"of\": [\"duct\"], \"side\": \"right\"}}").arg(right),
             others.isEmpty() ? QString() : QStringLiteral(", ") + others, steps, hmax)
        .toUtf8();
}

} // namespace

class TestFemAcoustics : public QObject
{
    Q_OBJECT

private slots:
    void standingWave();
    void planeWaveOut();
    void impedanceReflects();
    void incidentWaveAtAWall();
    void filledAtASteadyRate();
    void pulsatingSphere();
    void cylindricalWave();
    void leftOutInTime();
};

void TestFemAcoustics::standingWave()
{
    // A closed duct of 1 m from p = cos(πx/L), at rest: p = cos(πx/L) cos
    // ωt, ω = πc/L; its velocity sin(πx/L) sin(ωt)/(ρc); its energy kept by
    // the midpoint rule exactly, by BDF2 damped a little.
    const double L = 1, w = M_PI * C / L, T = 2 * M_PI / w;
    for (const bool midpoint : {true, false}) {
        const QString steps = midpoint ? QStringLiteral(R"x({"type": "transient", "times": "0, %1, %2, %3", "method": "midpoint", "stepping": "fixed", "dt": "%4[s]"})x")
                                             .arg(T / 4, 0, 'g', 17)
                                             .arg(T / 2, 0, 'g', 17)
                                             .arg(T, 0, 'g', 17)
                                             .arg(T / 200, 0, 'g', 17)
                                       : QStringLiteral(R"x({"type": "transient", "times": "0, %1, %2, %3", "rtol": "1e-5"})x")
                                             .arg(T / 4, 0, 'g', 17)
                                             .arg(T / 2, 0, 'g', 17)
                                             .arg(T, 0, 'g', 17);
        const Run r = run(modelOf(duct(QStringLiteral("1000"), QStringLiteral("50"), QString(), QString(),
                                       QStringLiteral(R"x({"type": "init", "p0": "1[Pa]*cos(pi*x/1[m])", "selection": {"all": true}})x"), steps,
                                       QStringLiteral("25"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 4);
        s.select(0);
        const double W0 = global(s, QStringLiteral("acpr.W")), exactW = 0.25 * L * 0.05 / (Rho * C * C);
        double worst = 0, drift = 0, velocity = 0;
        for (int i = 1; i < 4; ++i) {
            s.select(i);
            const double t = s.snapshotTime(i);
            for (double x : {100.0, 300.0, 700.0}) worst = std::max(worst, std::abs(at(s, QStringLiteral("acpr.p"), {x, 25}) - std::cos(M_PI * x / 1000) * std::cos(w * t)));
            for (double x : {250.0, 500.0})
                velocity = std::max(velocity, std::abs(at(s, QStringLiteral("acpr.vx"), {x, 25}) * Rho * C - std::sin(M_PI * x / 1000) * std::sin(w * t)));
            drift = std::max(drift, std::abs(global(s, QStringLiteral("acpr.W")) / W0 - 1));
        }
        qInfo("%s: p within %.2e Pa, ρc vx within %.2e; W %.6e J (½ ∫ p²/ρc² of the start %.6e), kept within %.2e", midpoint ? "midpoint" : "BDF2",
              worst, velocity, W0, exactW, drift);
        QVERIFY2(std::abs(W0 / exactW - 1) < 1e-6, qPrintable(QString::number(W0)));
        QVERIFY2(worst < (midpoint ? 2e-3 : 2e-2), qPrintable(QString::number(worst)));
        QVERIFY2(velocity < (midpoint ? 2e-3 : 2e-2), qPrintable(QString::number(velocity)));
        if (midpoint) QVERIFY2(drift < 1e-9, qPrintable(QString::number(drift)));
        else QVERIFY2(drift > 1e-6 && drift < 5e-2, qPrintable(QString::number(drift)));
    }
}

void TestFemAcoustics::planeWaveOut()
{
    // A piston at the left end, vn = v0 sin ωt at 1 kHz, the right end's
    // plane waves going out: p = ρ c v0 sin ω(t - x/c) behind the front,
    // nought ahead of it, nothing back from the end; out through it p²/(ρc)
    // over its 50 mm.
    const double v0 = 1e-3, f = 1000, w = 2 * M_PI * f, T = 1 / f;
    const QString steps = QStringLiteral(R"x({"type": "transient", "times": "0, 2e-3, 4e-3", "method": "midpoint", "stepping": "fixed", "dt": "%1[s]"})x")
                              .arg(T / 100, 0, 'g', 17);
    const Run r = run(modelOf(duct(QStringLiteral("1000"), QStringLiteral("50"), QStringLiteral(R"x({"type": "velocity", "vn": "1[mm/s]*sin(2*pi*1[kHz]*t)")x"),
                                   QStringLiteral(R"x({"type": "radiation")x"), QString(), steps, QStringLiteral("10"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    double worst = 0;
    for (int i = 1; i < 3; ++i) {
        s.select(i);
        const double t = s.snapshotTime(i);
        for (double x : {100.0, 350.0, 500.0, 900.0}) {
            const double tau = t - x * 1e-3 / C;
            const double exact = tau > 0 ? Rho * C * v0 * std::sin(w * tau) : 0.0;
            worst = std::max(worst, std::abs(at(s, QStringLiteral("acpr.p"), {x, 25}) - exact));
        }
    }
    const double pEnd = at(s, QStringLiteral("acpr.p"), {1000, 25}), out = pEnd * pEnd / (Rho * C) * 0.05;
    const double Pout = global(s, QStringLiteral("acpr.Pout"));
    qInfo("a plane wave out: p within %.2e of ρcv0 (%.4f Pa); Pout %.6e W, p²/ρc at the end %.6e", worst / (Rho * C * v0), Rho * C * v0, Pout, out);
    QVERIFY2(worst < 1e-2 * Rho * C * v0, qPrintable(QString::number(worst)));
    QVERIFY2(std::abs(Pout - out) < 1e-3 * Rho * C * v0 * v0 * 0.05, qPrintable(QStringLiteral("%1 against %2").arg(Pout).arg(out)));
    // Its intensity now p vx, a plane wave's p²/(ρc).
    double off = 0, most = 0;
    for (double x : {100.0, 180.0, 260.0, 340.0, 420.0, 500.0}) {
        const double p = at(s, QStringLiteral("acpr.p"), {x, 25});
        off = std::max(off, std::abs(at(s, QStringLiteral("acpr.Ix"), {x, 25}) - p * p / (Rho * C)));
        most = std::max(most, p * p / (Rho * C));
    }
    QVERIFY2(off < 2e-2 * most, qPrintable(QStringLiteral("%1 of %2").arg(off).arg(most)));
}

void TestFemAcoustics::impedanceReflects()
{
    // A pulse held at the left end, an impedance of 3ρc at the right, 0.5 m
    // on: there p = (1 + R) of it, R = (Z - ρc)/(Z + ρc) = ½; R of it back
    // halfway.
    const double t0 = 0.3e-3, tau = 0.1e-3, L = 0.5;
    const QString held = QStringLiteral(R"x({"type": "pressure", "p0": "1[Pa]*exp(-((t-%1[s])/%2[s])^2)")x").arg(t0).arg(tau);
    const QString steps = QStringLiteral(R"x({"type": "transient", "times": "0, %1, %2", "method": "midpoint", "stepping": "fixed", "dt": "1e-6[s]"})x")
                              .arg(t0 + L / C, 0, 'g', 17)
                              .arg(t0 + 1.5 * L / C, 0, 'g', 17);
    const Run r = run(modelOf(duct(QStringLiteral("500"), QStringLiteral("20"), held, QStringLiteral(R"x({"type": "impedance", "Z": "1224[Pa*s/m]")x"), QString(),
                                   steps, QStringLiteral("4"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    s.select(1);
    const double end = at(s, QStringLiteral("acpr.p"), {500, 10});
    s.select(2);
    const double middle = at(s, QStringLiteral("acpr.p"), {250, 10});
    qInfo("an impedance of 3ρc: at it %.5f Pa (1 + R = 1.5), back halfway %.5f Pa (R = 0.5)", end, middle);
    QVERIFY2(std::abs(end - 1.5) < 1e-2, qPrintable(QString::number(end)));
    QVERIFY2(std::abs(middle - 0.5) < 1e-2, qPrintable(QString::number(middle)));
}

void TestFemAcoustics::incidentWaveAtAWall()
{
    // A plane pulse coming in at the right end (its pressure there pin(t)),
    // a hard wall 0.5 m on: there it is doubled, 2 pin(t - L/c). As it
    // comes in, out through the end -pin²/(ρc) over its 20 mm.
    const double t0 = 0.3e-3, tau = 0.1e-3, L = 0.5;
    const QString in = QStringLiteral(R"x({"type": "radiation", "pin": "1[Pa]*exp(-((t-%1[s])/%2[s])^2)")x").arg(t0).arg(tau);
    const QString steps = QStringLiteral(R"x({"type": "transient", "times": "0, %1, %2", "method": "midpoint", "stepping": "fixed", "dt": "1e-6[s]"})x")
                              .arg(t0, 0, 'g', 17)
                              .arg(t0 + L / C, 0, 'g', 17);
    const Run r = run(modelOf(duct(QStringLiteral("500"), QStringLiteral("20"), QStringLiteral(R"x({"type": "hard")x"), in, QString(), steps, QStringLiteral("4"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    s.select(1);
    const double Pin = global(s, QStringLiteral("acpr.Pout")), exactIn = -0.02 / (Rho * C);
    s.select(2);
    const double wall = at(s, QStringLiteral("acpr.p"), {0, 10});
    qInfo("a plane wave in: at the wall %.5f Pa (2); as it came in Pout %.6e W (%.6e)", wall, Pin, exactIn);
    QVERIFY2(std::abs(Pin / exactIn - 1) < 1e-2, qPrintable(QString::number(Pin)));
    QVERIFY2(std::abs(wall - 2) < 1e-2, qPrintable(QString::number(wall)));
}

void TestFemAcoustics::filledAtASteadyRate()
{
    // A closed duct of 0.5 m, its left end moving in at a steady 1 mm/s
    // from the start (the velocity as given, not differentiated): its mean
    // pressure ρ c² v0 t / L - at t = 2L/c, a front gone there and back, 2ρc
    // v0 everywhere.
    const double v0 = 1e-3, L = 0.5, t = 2 * L / C;
    const QString steps = QStringLiteral(R"x({"type": "transient", "times": "0, %1", "method": "midpoint", "stepping": "fixed", "dt": "%2[s]"})x")
                              .arg(t, 0, 'g', 17)
                              .arg(t / 1000, 0, 'g', 17);
    const Run r = run(modelOf(duct(QStringLiteral("500"), QStringLiteral("20"), QStringLiteral(R"x({"type": "velocity", "vn": "1[mm/s]")x"), QString(), QString(),
                                   steps, QStringLiteral("4"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    s.select(1);
    double mean = 0;
    const int count = 200;
    for (int i = 0; i < count; ++i) mean += at(s, QStringLiteral("acpr.p"), {(i + 0.5) * 500.0 / count, 10}) / count;
    qInfo("filled at a steady rate: its mean pressure %.6f Pa, ρc²v0t/L %.6f", mean, 2 * Rho * C * v0);
    QVERIFY2(std::abs(mean / (2 * Rho * C * v0) - 1) < 1e-3, qPrintable(QString::number(mean)));
}

void TestFemAcoustics::pulsatingSphere()
{
    // About the axis, a sphere of 50 mm moving out from rest at u = v0 (1 -
    // cos ωt), ka = 1, its spherical waves going out at 200 mm: p = f(t - (r
    // - a)/c)/r, f' + (c/a) f = ρ c a u' from f(0) = 0. (Its acceleration
    // from nought: a jump in it left the elements' ringing behind its front,
    // 1.4 % of the wave.)
    const double a = 0.05, v0 = 1e-3, w = C / a, alpha = C / a, T = 2 * M_PI / w;
    auto f = [&](double t) {
        if (t <= 0) return 0.0;
        return Rho * C * a * v0 * w * (alpha * std::sin(w * t) - w * std::cos(w * t) + w * std::exp(-alpha * t)) / (alpha * alpha + w * w);
    };
    const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
            {"type": "circle", "name": "outer", "radius": "200", "sector": "180", "rotation": "-90"},
            {"type": "circle", "name": "inner", "radius": "50", "sector": "180", "rotation": "-90"},
            {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
            "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
              {"type": "model", "source": "user", "rho": "1.2[kg/m^3]", "cs": "340[m/s]", "selection": {"all": true}},
              {"type": "velocity", "vn": "1[mm/s]*(1-cos(%1[1/s]*t))", "selection": {"between": [["air"], ["inner"]]}},
              {"type": "radiation", "wave": "spherical", "center": ["0", "0"], "selection": {"of": ["outer"], "except": {"box": [-0.001, -300, 0.001, 300]}}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "6"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "transient", "times": "0, %2, %3", "method": "midpoint", "stepping": "fixed", "dt": "%4[s]"}]}]})json")
                                    .arg(w, 0, 'g', 17)
                                    .arg(1.5 * T, 0, 'g', 17)
                                    .arg(2.2 * T, 0, 'g', 17)
                                    .arg(T / 200, 0, 'g', 17)
                                    .toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    const double scale = Rho * C * v0 * (a / 0.1) / std::sqrt(2.0);
    double worst = 0;
    for (int i = 1; i < 3; ++i) {
        s.select(i);
        const double t = s.snapshotTime(i);
        for (const QPointF& pt : {QPointF(70.7107, 70.7107), QPointF(0, 120), QPointF(140, -60), QPointF(180, 0)}) {
            const double rr = std::hypot(pt.x(), pt.y()) * 1e-3;
            worst = std::max(worst, std::abs(at(s, QStringLiteral("acpr.p"), pt) - f(t - (rr - a) / C) / rr));
        }
    }
    qInfo("a pulsating sphere: p within %.2e of its amplitude at 100 mm", worst / scale);
    QVERIFY2(worst < 2e-3 * scale, qPrintable(QString::number(worst / scale)));
}

void TestFemAcoustics::cylindricalWave()
{
    // In the plane a cylinder of 50 mm pulsating, ka = 1, its cylindrical
    // waves going out at 300 mm: driven at vn = v0 sin ωt, brought up over a
    // period, the same in time as its response in the frequency domain, p =
    // Re(-j p̂ e^{jωt}) - the radiation condition's 1/(2r) its own in each.
    const double a = 0.05, w = C / a, T = 2 * M_PI / w;
    auto model = [&](const QString& vn, const QString& step) {
        return modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
            {"type": "circle", "name": "outer", "radius": "300"},
            {"type": "circle", "name": "inner", "radius": "50"},
            {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
            "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
              {"type": "model", "source": "user", "rho": "1.2[kg/m^3]", "cs": "340[m/s]", "selection": {"all": true}},
              {"type": "velocity", "vn": "%1", "selection": {"between": [["air"], ["inner"]]}},
              {"type": "radiation", "wave": "cylindrical", "center": ["0", "0"], "selection": {"of": ["outer"]}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "10"}]}}],
          "studies": [{"type": "study", "steps": [%2]}]})json")
                               .arg(vn, step)
                               .toUtf8());
    };
    const Run harmonic = run(model(QStringLiteral("1[mm/s]"), QStringLiteral(R"x({"type": "frequency", "frequencies": "%1[Hz]"})x").arg(w / (2 * M_PI), 0, 'g', 17)));
    QVERIFY2(harmonic.error.isEmpty(), qPrintable(harmonic.error));
    const Run timed = run(model(QStringLiteral("1[mm/s]*sin(%1[1/s]*t)*(1-exp(-(t/%2[s])^2))").arg(w, 0, 'g', 17).arg(T, 0, 'g', 17),
                                QStringLiteral(R"x({"type": "transient", "times": "0, %1, %2", "method": "midpoint", "stepping": "fixed", "dt": "%3[s]"})x")
                                    .arg(8 * T, 0, 'g', 17)
                                    .arg(8.25 * T, 0, 'g', 17)
                                    .arg(T / 100, 0, 'g', 17)));
    QVERIFY2(timed.error.isEmpty(), qPrintable(timed.error));
    Solution& s = *timed.solution;
    double worst = 0, largest = 0;
    for (int i = 1; i < 3; ++i) {
        s.select(i);
        const double t = s.snapshotTime(i);
        for (const QPointF& pt : {QPointF(100, 0), QPointF(0, 180), QPointF(-150, -150), QPointF(280, 0)}) {
            const double pr = at(*harmonic.solution, QStringLiteral("acpr.p"), pt), pi = at(*harmonic.solution, QStringLiteral("acpr.p_im"), pt);
            const double want = pi * std::cos(w * t) + pr * std::sin(w * t);
            worst = std::max(worst, std::abs(at(s, QStringLiteral("acpr.p"), pt) - want));
            largest = std::max(largest, std::hypot(pr, pi));
        }
    }
    qInfo("a pulsating cylinder: in time within %.2e of its response in the frequency domain (its largest %.4f Pa)", worst / largest, largest);
    QVERIFY2(worst < 5e-3 * largest, qPrintable(QString::number(worst / largest)));
}

void TestFemAcoustics::leftOutInTime()
{
    // A loss factor and an impedance's imaginary part are the frequency
    // domain's: said, left out.
    const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm",
        "geometry": [{"type": "rectangle", "name": "duct", "size": ["100", "20"]}],
        "physics": [{"type": "acoustics", "tag": "acpr", "features": [
          {"type": "model", "source": "user", "rho": "1.2[kg/m^3]", "cs": "340[m/s]", "eta": "0.01", "selection": {"all": true}},
          {"type": "init", "p0": "1[Pa]", "selection": {"all": true}},
          {"type": "impedance", "Z": "408[Pa*s/m]", "Zim": "100[Pa*s/m]", "selection": {"of": ["duct"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "10"}}],
      "studies": [{"type": "study", "steps": [{"type": "transient", "times": "0, 1e-4"}]}]})json")
                                    .toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const QStringList& log = r.solution->log;
    QVERIFY2(!log.filter(QStringLiteral("a loss factor η is the frequency domain's - left out in time")).isEmpty(), qPrintable(log.join(QLatin1Char('\n'))));
    QVERIFY2(!log.filter(QStringLiteral("an impedance's imaginary part is the frequency domain's - left out in time")).isEmpty(),
             qPrintable(log.join(QLatin1Char('\n'))));
}

QTEST_GUILESS_MAIN(TestFemAcoustics)
#include "test_fem_acoustics.moc"
