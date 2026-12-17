/*
 * test_fem_physics.cpp - the multiphysics solver's second phase against what
 *                        is known: heat in time (a slab's mode as it decays,
 *                        BDF2's and Euler's orders), Newton's method (k(T)
 *                        by Kirchhoff's transform, radiation), solid
 *                        mechanics (a cantilever, Lamé's thick cylinder
 *                        about its axis, thermal expansion free and held;
 *                        natural frequencies of a cantilever, a free beam
 *                        and a rod about its axis, prestressed - a beam
 *                        pulled, pushed and buckled, a rod stretched, a
 *                        ring under pressure; a bar's harmonic response,
 *                        damped three ways; the bar in time, let go and
 *                        driven, damped by mass and by stiffness),
 *                        a spherical capacitor about its axis, sweeps that
 *                        mesh again or not, cut lines, DXF and SVG drawings
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_import.h"
#include "fem_problem.h"
#include "fem_results.h"

#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include <cmath>
#include <complex>
#include <functional>

using namespace qucs_s::fem;

namespace {

constexpr double Eps0 = 8.8541878188e-12;
constexpr double Sigma = 5.670374419e-8;

bool slowBuild()
{
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
#ifndef NDEBUG
    return true;
#else
    return false;
#endif
}

Model modelOf(const QByteArray& json, const QString& file = {})
{
    QString why;
    std::optional<Model> m = Model::fromJson(json, &why);
    if (!m) qFatal("not a model: %s", qPrintable(why));
    if (!why.isEmpty()) qWarning("%s", qPrintable(why));
    m->fileName = file;
    return *m;
}

struct Run {
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<const Mesh> mesh;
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
    r.mesh = r.solution->meshPtr();
    return r;
}

double at(const Run& r, const QString& expression, QPointF p)
{
    const Locator locator(*r.mesh);
    QString why;
    const std::optional<double> v = evaluateAt(*r.solution, locator, expression, p, &why);
    if (!v) qWarning("%s at (%g, %g): %s", qPrintable(expression), p.x(), p.y(), qPrintable(why));
    return v ? *v : NAN;
}

double global(const Run& r, const QString& name)
{
    const std::optional<double> v = r.solution ? r.solution->global(name) : std::nullopt;
    return v ? *v : NAN;
}

/// A slab 0 < x < L (mm) of k 1, ρCp 1e6: T = 300 K at x = 0, insulated
/// elsewhere, starting at 300 + 10 sin(π x / 2L).
QByteArray slab(const QString& step)
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "parameters": [{"name": "L", "expression": "10[mm]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "slab", "size": ["L", "2"]}],
        "materials": [{"label": "m", "k": "1[W/(m*K)]", "rho": "1000[kg/m^3]", "Cp": "1000[J/(kg*K)]", "selection": {"all": true}}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "init", "T0": "300[K] + 10[K]*sin(pi*x/(2*L))", "selection": {"all": true}},
          {"type": "temperature", "T0": "300[K]", "selection": {"of": ["slab"], "side": "left"}}]}],
        "mesh": {"size": "fine"}}],
      "studies": [{"type": "study", "steps": [%1]}]})json")
        .arg(step)
        .toUtf8();
}

} // namespace

class TestFemPhysics : public QObject
{
    Q_OBJECT

private slots:
    void valueLists();
    void slabInTime();
    void timeOrders();
    void newtonConductivity();
    void radiation();
    void cantilever();
    void solidEigenfrequencies();
    void solidPrestress();
    void solidHarmonic();
    void solidResonance();
    void solidMassNeeded();
    void solidInTime();
    void acousticDuct();
    void pulsatingSphere();
    void pulsatingCylinder();
    void losslessResonance();
    void electrostaticForce();
    void thermoelectric();
    void solvedInTheOrderOfWhatTheyRead();
    void coupledRunaway();
    void solidInWater();
    void thickCylinder();
    void thermalExpansion();
    void sphericalCapacitor();
    void sweeps();
    void sweepPointsAtOnce();
    void aSweepsPointsAtOnceCompileDeepExpressions();
    void aPartLeftFloating();
    void cutLines();
    void dxfImport();
    void svgImport();
    void importedGeometry();
    void theExamples();
    void flagsOfTheParametersBuild();
};

// A flag given as an expression of the parameters, read where it is used:
// the mesh's Customize, a polygon's Closed, a boolean's Keep - as true or
// false at once; one not a constant fails, said. (Read for a solve alone,
// it was false to the mesh and the geometry: "custom": "c" at c = 1 made
// 717 triangles for 8746, its warning saying Customize was off.
// A number 1 was false, "True" refused.)
void TestFemPhysics::flagsOfTheParametersBuild()
{
    auto model = [](const QString& custom, const QString& closed, const QString& c) {
        return modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "parameters": [{"name": "c", "expression": "%3"}],
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "box", "size": ["10", "10"]},
              {"type": "polygon", "name": "tri", "points": [["12", "0"], ["16", "0"], ["14", "3"]], "closed": %2}],
            "materials": [{"label": "m", "k": "1[W/(m*K)]", "selection": {"all": true}}],
            "physics": [{"type": "heat", "tag": "ht"}],
            "mesh": {"size": "normal", "custom": %1, "hmax": "0.2"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                           .arg(custom, closed, c)
                           .toUtf8());
    };
    auto built = [](const Model& m, int* triangles, int* domains, QString* error) {
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
        const GeometryBuild g = buildGeometry(m, *ps);
        *error = g.ok() ? QString() : QStringList(g.errors.values()).join(QLatin1String("; "));
        if (!g.ok()) return;
        *domains = int(g.topology->domains.size());
        const MeshBuild mb = buildMesh(m, *ps, g.topology);
        *triangles = mb.mesh ? int(mb.mesh->triangles.size()) : -1;
        if (!mb.warnings.isEmpty() || !mb.error.isEmpty()) *error = mb.warnings.join(QLatin1String("; ")) + mb.error;
    };
    int fineT = 0, fineD = 0, coarseT = 0, coarseD = 0;
    QString why;
    built(model(QStringLiteral("true"), QStringLiteral("true"), QStringLiteral("1")), &fineT, &fineD, &why);
    QVERIFY2(why.isEmpty() && fineD == 2, qPrintable(why));
    built(model(QStringLiteral("false"), QStringLiteral("false"), QStringLiteral("1")), &coarseT, &coarseD, &why);
    QVERIFY2(coarseD == 1 && coarseT < fineT / 2, qPrintable(QStringLiteral("%1 %2: %3").arg(coarseT).arg(fineT).arg(why)));
    for (const char* on : {R"("c")", R"("c > 0")", "1", R"("True")", R"("TRUE")"}) {
        int t = 0, d = 0;
        built(model(QString::fromLatin1(on), QString::fromLatin1(on), QStringLiteral("1")), &t, &d, &why);
        QVERIFY2(why.isEmpty() && t == fineT && d == 2, qPrintable(QStringLiteral("%1: %2 triangles, %3 domains %4").arg(on).arg(t).arg(d).arg(why)));
    }
    for (const char* off : {R"("c")", "0", R"("False")"}) {
        int t = 0, d = 0;
        built(model(QString::fromLatin1(off), QString::fromLatin1(off), QStringLiteral("0")), &t, &d, &why);
        QVERIFY2(t == coarseT && d == 1, qPrintable(QStringLiteral("%1: %2 triangles, %3 domains").arg(off).arg(t).arg(d)));
    }
    int t = 0, d = 0;
    built(model(QStringLiteral("true"), QStringLiteral(R"("maybe")"), QStringLiteral("1")), &t, &d, &why);
    QVERIFY2(why.contains(QLatin1String(R"(its "closed" is "maybe" - true, false or an expression of the parameters)")), qPrintable(why));
}

void TestFemPhysics::valueLists()
{
    const Scope& scope = Scope::builtins();
    Dim dim;
    QString why;
    std::optional<std::vector<double>> v = valueList(QStringLiteral("range(0, 0.25, 1)"), scope, &dim, &why);
    QVERIFY2(v, qPrintable(why));
    QCOMPARE(int(v->size()), 5);
    QCOMPARE(v->back(), 1.0);
    v = valueList(QStringLiteral("1[mm], 2[mm], linspace(3[mm], 5[mm], 3)"), scope, &dim, &why);
    QVERIFY2(v, qPrintable(why));
    QCOMPARE(int(v->size()), 5);
    QVERIFY(std::abs((*v)[4] - 5e-3) < 1e-15);
    QVERIFY(dim == Dim::length());
    QVERIFY(!valueList(QStringLiteral("1[mm], 2[s]"), scope, &dim, &why));
    QVERIFY(why.contains(QLatin1String("where the others are")));
    QVERIFY(!valueList(QStringLiteral("range(0, -1, 5)"), scope, &dim, &why));
}

void TestFemPhysics::slabInTime()
{
    // The mode decays as exp(-(π/2L)² α t), α = k/(ρCp) = 1e-6 m²/s: at
    // x = L its amplitude 10 K times that.
    const Run r = run(modelOf(slab(QString::fromUtf8(R"json({"type": "transient", "times": "range(0, 10, 100)", "rtol": "1e-4"})json"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(s.snapshotCount(), 11);
    QVERIFY(s.timeDependent);
    const double rate = std::pow(M_PI / (2 * 0.01), 2) * 1e-6;
    double worst = 0;
    for (int k = 0; k < s.snapshotCount(); ++k) {
        s.select(k);
        const double t = s.snapshotTime(k);
        const double exact = 300 + 10 * std::exp(-rate * t);
        const double got = at(r, QStringLiteral("T"), {10, 1});
        worst = std::max(worst, std::abs(got - exact));
        // Its globals at that time too.
        QVERIFY(std::abs(global(r, QStringLiteral("ht.Tmax")) - got) < 1e-6);
    }
    qInfo("slab in time: worst error %.2e K of 10 K (%s)", worst, qPrintable(s.log.join(QLatin1String("; "))));
    QVERIFY2(worst < 1e-2, qPrintable(QString::number(worst)));
    // A tighter tolerance: more steps, a smaller error (about as rtol^(2/3)
    // for a method of order 2 whose steps' errors are held).
    const Run tight = run(modelOf(slab(QStringLiteral("{\"type\": \"transient\", \"times\": \"range(0, 10, 100)\", \"rtol\": \"1e-6\"}"))));
    QVERIFY2(tight.error.isEmpty(), qPrintable(tight.error));
    double finer = 0;
    for (int k = 0; k < tight.solution->snapshotCount(); ++k) {
        tight.solution->select(k);
        finer = std::max(finer, std::abs(at(tight, QStringLiteral("T"), {10, 1}) - (300 + 10 * std::exp(-rate * tight.solution->snapshotTime(k)))));
    }
    qInfo("rtol 1e-6: worst error %.2e K", finer);
    QVERIFY2(finer < worst / 5, qPrintable(QStringLiteral("%1 against %2").arg(finer).arg(worst)));
    // t is a variable: an expression of it, at the selected snapshot.
    s.select(5);
    QVERIFY(std::abs(at(r, QStringLiteral("t"), {5, 1}) - 50) < 1e-12);
    QVERIFY(std::abs(at(r, QStringLiteral("time"), {5, 1}) - 50) < 1e-12);
}

void TestFemPhysics::timeOrders()
{
    // Fixed steps: halved, BDF2's error 4 times smaller, Euler's 2 times.
    const double rate = std::pow(M_PI / (2 * 0.01), 2) * 1e-6;
    const double exact = 300 + 10 * std::exp(-rate * 40);
    for (const QString& method : {QStringLiteral("bdf2"), QStringLiteral("euler")}) {
        double errors[2];
        for (int i = 0; i < 2; ++i) {
            const QString dt = i == 0 ? QStringLiteral("4") : QStringLiteral("2");
            const Run r = run(modelOf(slab(QString::fromUtf8(R"json({"type": "transient", "times": "0, 40", "stepping": "fixed", "dt": "%1[s]", "method": "%2"})json")
                                               .arg(dt, method))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            errors[i] = std::abs(at(r, QStringLiteral("T"), {10, 1}) - exact);
        }
        const double ratio = errors[0] / errors[1];
        qInfo("%s: errors %.3e, %.3e: ratio %.2f", qPrintable(method), errors[0], errors[1], ratio);
        if (method == QLatin1String("bdf2")) QVERIFY2(ratio > 3.2 && ratio < 5, qPrintable(QString::number(ratio)));
        else QVERIFY2(ratio > 1.7 && ratio < 2.3, qPrintable(QString::number(ratio)));
    }
}

void TestFemPhysics::newtonConductivity()
{
    // k = k0 (1 + b (T - 300)), 400 K at x = 0, 300 K at x = L: Kirchhoff's
    // θ = (T - 300) + b/2 (T - 300)² is linear in x.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
        {"type": "rectangle", "name": "slab", "size": ["10", "2"]}],
        "materials": [{"label": "m", "k": "2[W/(m*K)]*(1 + 0.01[1/K]*(T - 300[K]))", "selection": {"all": true}}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "temperature", "T0": "400[K]", "selection": {"of": ["slab"], "side": "left"}},
          {"type": "temperature", "T0": "300[K]", "selection": {"of": ["slab"], "side": "right"}}]}],
        "mesh": {"size": "normal"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-10"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double b = 0.01, thetaLeft = 100 + b / 2 * 100 * 100;
    for (double x : {2.5, 5.0, 7.5}) {
        const double theta = thetaLeft * (1 - x / 10);
        const double exact = 300 + (-1 + std::sqrt(1 + 2 * b * theta)) / b;
        const double got = at(r, QStringLiteral("T"), {x, 1});
        QVERIFY2(std::abs(got - exact) < 5e-4, qPrintable(QStringLiteral("x %1: %2, exactly %3").arg(x).arg(got).arg(exact)));
    }
    // The same discrete solution as Picard's iterations (to their tolerance).
    QByteArray picard = R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
        {"type": "rectangle", "name": "slab", "size": ["10", "2"]}],
        "materials": [{"label": "m", "k": "2[W/(m*K)]*(1 + 0.01[1/K]*(T - 300[K]))", "selection": {"all": true}}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "temperature", "T0": "400[K]", "selection": {"of": ["slab"], "side": "left"}},
          {"type": "temperature", "T0": "300[K]", "selection": {"of": ["slab"], "side": "right"}}]}],
        "mesh": {"size": "normal"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary", "nonlinear": "picard", "tolerance": "1e-12", "maxiter": 200}]}]})json";
    const Run p = run(modelOf(picard));
    QVERIFY2(p.error.isEmpty(), qPrintable(p.error));
    for (double x : {2.5, 5.0, 7.5}) {
        const double a = at(r, QStringLiteral("T"), {x, 1}), b2 = at(p, QStringLiteral("T"), {x, 1});
        QVERIFY2(std::abs(a - b2) < 1e-8, qPrintable(QStringLiteral("x %1: Newton %2, Picard %3").arg(x).arg(a, 0, 'g', 12).arg(b2, 0, 'g', 12)));
    }
    QVERIFY(p.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("iteration 10")));
    // Newton's: a few steps, not Picard's dozens.
    const QString log = r.solution->log.join(QLatin1Char('\n'));
    static const QRegularExpression steps(QStringLiteral("Newton converged in (\\d+) steps"));
    const QRegularExpressionMatch m = steps.match(log);
    QVERIFY2(m.hasMatch(), qPrintable(log));
    QVERIFY2(m.captured(1).toInt() <= 6, qPrintable(log));
}

void TestFemPhysics::radiation()
{
    // 1000 K at x = 0, radiating at x = L to 300 K: k (1000 - T) / L =
    // εσ (T⁴ - 300⁴).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
        {"type": "rectangle", "name": "slab", "size": ["10", "2"]}],
        "materials": [{"label": "m", "k": "5[W/(m*K)]", "selection": {"all": true}}],
        "physics": [{"type": "heat", "tag": "ht", "order": "1", "features": [
          {"type": "temperature", "T0": "1000[K]", "selection": {"of": ["slab"], "side": "left"}},
          {"type": "radiation", "epsilon": "0.8", "Tamb": "300[K]", "selection": {"of": ["slab"], "side": "right"}}]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-11"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    double lo = 300, hi = 1000;
    for (int i = 0; i < 200; ++i) {
        const double t = (lo + hi) / 2;
        (5 * (1000 - t) / 0.01 > 0.8 * Sigma * (std::pow(t, 4) - std::pow(300.0, 4)) ? lo : hi) = t;
    }
    const double got = at(r, QStringLiteral("T"), {10, 1});
    QVERIFY2(std::abs(got - lo) < 1e-5, qPrintable(QStringLiteral("%1, exactly %2").arg(got).arg(lo)));
}

void TestFemPhysics::cantilever()
{
    // Plane stress, 100 x 10 mm, 1 mm thick, held at x = 0, 100 N down at its
    // end: Timoshenko's δ = P L³/(3EI) + P L/(κ G A).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
        {"type": "rectangle", "name": "beam", "size": ["100", "10"]}],
        "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "selection": {"all": true}}],
        "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
          {"type": "fixed", "selection": {"of": ["beam"], "side": "left"}},
          {"type": "load", "Fy": "-100[N]/(10[mm]*1[mm])", "selection": {"of": ["beam"], "side": "right"}}]}],
        "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "2.5"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double E = 200e9, nu = 0.3, L = 0.1, h = 0.01, t = 0.001, P = 100;
    const double I = t * h * h * h / 12, G = E / (2 * (1 + nu)), A = h * t;
    const double exact = P * L * L * L / (3 * E * I) + P * L / (5.0 / 6 * G * A);
    const double got = -at(r, QStringLiteral("solid.v"), {100, 5});
    qInfo("cantilever: tip %.6e m, Timoshenko %.6e m (%.2f %%)", got, exact, 100 * (got - exact) / exact);
    QVERIFY2(std::abs(got - exact) / exact < 0.015, qPrintable(QStringLiteral("%1, exactly %2").arg(got).arg(exact)));
    // What holds it carries the load.
    QVERIFY2(std::abs(global(r, QStringLiteral("solid.Ry")) - P) < 1e-6 * P, qPrintable(QString::number(global(r, QStringLiteral("solid.Ry")))));
    QVERIFY(std::abs(global(r, QStringLiteral("solid.Rx"))) < 1e-6 * P);
    // The bending stress at the root, top fibre, mid-way: M c / I.
    const double sx = at(r, QStringLiteral("solid.sx"), {50, 10});
    const double bending = P * 0.05 * (h / 2) / I;
    QVERIFY2(std::abs(sx - bending) / bending < 0.02, qPrintable(QStringLiteral("%1, beam theory %2").arg(sx).arg(bending)));
    // Its strain energy: half the load's work.
    QVERIFY2(std::abs(global(r, QStringLiteral("solid.W")) - 0.5 * P * got) / (0.5 * P * got) < 0.02,
             qPrintable(QString::number(global(r, QStringLiteral("solid.W")))));
}

void TestFemPhysics::solidEigenfrequencies()
{
    // A slender steel beam, 100 x 2 mm, in plane stress: Euler and
    // Bernoulli's f = βn² / (2π) √(EI / (ρA L⁴)) - held at x = 0, β 1.875104,
    // 4.694091, 7.854757 (Timoshenko's shear and rotary inertia 0.02 %,
    // 0.15 % and 0.4 % below them at L/h 50); free, three rigid motions at
    // nought, then β 4.730041.
    const double E = 200e9, rho = 7850, L = 0.1, h = 0.002;
    const double scale = std::sqrt(E * h * h / (12 * rho)) / (L * L) / (2 * M_PI);
    for (const bool held : {true, false}) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "beam", "size": ["100", "2"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [%1]}],
            "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": %2}]}]})json")
                                    .arg(held ? QStringLiteral(R"json({"type": "fixed", "selection": {"of": ["beam"], "side": "left"}})json") : QString())
                                    .arg(held ? 3 : 4)
                                    .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY(r.solution->frequencyDomain && r.solution->eigenfrequencies);
        QCOMPARE(r.solution->snapshotCount(), held ? 3 : 4);
        std::vector<double> f;
        for (int k = 0; k < r.solution->snapshotCount(); ++k) {
            r.solution->select(k);
            f.push_back(global(r, QStringLiteral("solid.freq")));
            QCOMPARE(global(r, QStringLiteral("solid.mode")), double(k + 1));
            QVERIFY(std::abs(r.solution->snapshotFrequency(k) - f.back()) <= 1e-9 * std::max(1.0, f.back()));
        }
        if (held) {
            const double beta[3] = {1.875104, 4.694091, 7.854757}, tolerance[3] = {0.003, 0.005, 0.012};
            for (int k = 0; k < 3; ++k) {
                const double exact = beta[k] * beta[k] * scale;
                qInfo("cantilever mode %d: %.3f Hz, Euler-Bernoulli %.3f Hz (%.3f %%)", k + 1, f[std::size_t(k)], exact, 100 * (f[std::size_t(k)] - exact) / exact);
                QVERIFY2(std::abs(f[std::size_t(k)] - exact) / exact < tolerance[k], qPrintable(QStringLiteral("mode %1: %2, beam theory %3").arg(k + 1).arg(f[std::size_t(k)]).arg(exact)));
                // (Shear and rotary inertia lower them, never raise them.)
                QVERIFY(f[std::size_t(k)] < exact * 1.0005);
            }
            // The first mode's largest displacement its tip's, scaled to 1.
            r.solution->select(0);
            QVERIFY2(std::abs(std::abs(at(r, QStringLiteral("solid.v"), {100, 1})) - 1) < 0.01, qPrintable(QString::number(at(r, QStringLiteral("solid.v"), {100, 1}))));
            QVERIFY2(std::abs(global(r, QStringLiteral("solid.dmax")) - 1) < 0.01, qPrintable(QString::number(global(r, QStringLiteral("solid.dmax")))));
            QVERIFY(global(r, QStringLiteral("solid.W")) > 0);
        } else {
            for (int k = 0; k < 3; ++k) QVERIFY2(f[std::size_t(k)] < 1, qPrintable(QStringLiteral("rigid motion %1 at %2 Hz").arg(k + 1).arg(f[std::size_t(k)])));
            const double exact = 4.730041 * 4.730041 * scale;
            qInfo("free beam: %.3f Hz, Euler-Bernoulli %.3f Hz (%.3f %%)", f[3], exact, 100 * (f[3] - exact) / exact);
            QVERIFY2(std::abs(f[3] - exact) / exact < 0.003, qPrintable(QStringLiteral("%1, beam theory %2").arg(f[3]).arg(exact)));
        }
    }
    // The free beam scaled to 10 mm and to 100 µm: its rigid motions'
    // ω² at rounding's size (shifted by 1 s⁻², -1.6 and -2e4 s⁻², 1e-10 of
    // the first elastic one) - nought, none said to have buckled; its first
    // bending mode the beam's, scaled.
    for (const char* unit : {"mm", "um"}) {
        const bool um = QByteArray(unit) == "um";
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "%1", "thickness": "1[%1]", "geometry": [
            {"type": "rectangle", "name": "beam", "size": ["%2", "%3"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": []}],
            "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "%4"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 4}]}]})json")
                                    .arg(QString::fromUtf8(unit), um ? QStringLiteral("100") : QStringLiteral("10"), um ? QStringLiteral("2") : QStringLiteral("0.2"),
                                         um ? QStringLiteral("0.5") : QStringLiteral("0.05"))
                                    .toUtf8();
        const Run q = run(modelOf(json));
        QVERIFY2(q.error.isEmpty(), qPrintable(q.error));
        QVERIFY2(q.study.warnings.isEmpty(), qPrintable(q.study.warnings.join(QLatin1Char('\n'))));
        QCOMPARE(q.solution->snapshotCount(), 4);
        for (int k = 0; k < 3; ++k) {
            q.solution->select(k);
            QCOMPARE(global(q, QStringLiteral("solid.omega2")), 0.0);
        }
        q.solution->select(3);
        const double exact = 4.730041 * 4.730041 * scale * (um ? 1000 : 10), got = global(q, QStringLiteral("solid.freq"));
        QVERIFY2(std::abs(got - exact) / exact < 0.003, qPrintable(QStringLiteral("%1 Hz, beam theory %2").arg(got).arg(exact)));
    }
    // A free square of quadratic elements, 1 m across, its K singular: with
    // no shift its LU finds a spurious mode at -2.6e8 s⁻². Its rigid
    // motions at 0 Hz, within K's rounding, none said to have buckled. The
    // same square 2⁻²⁰ m across (K and M scaled exactly): a fixed shift of
    // 1 s⁻² is below K's rounding there, as if none; one scaled to K and M
    // is not.
    for (const double side : {1.0, std::ldexp(1.0, -20)}) {
        const Run q = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "m", "thickness": "1[m]", "geometry": [
            {"type": "rectangle", "name": "sq", "size": ["%1", "%1"]}],
            "materials": [{"label": "m", "E": "1[MPa]", "nu": "0", "rho": "1[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "order": "2", "features": []}],
            "mesh": {"size": "coarse"}}],
          "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 4}]}]})json")
                                      .arg(side, 0, 'g', 17)
                                      .toUtf8()));
        QVERIFY2(q.error.isEmpty(), qPrintable(q.error));
        QVERIFY2(q.study.warnings.isEmpty(), qPrintable(q.study.warnings.join(QLatin1Char('\n'))));
        QCOMPARE(q.solution->snapshotCount(), 4);
        for (int k = 0; k < 4; ++k) {
            q.solution->select(k);
            const double w2 = global(q, QStringLiteral("solid.omega2"));
            if (k < 3) QCOMPARE(w2, 0.0);
            // (Its first shape's ω² of the order of E/(ρ a²), 1e6 s⁻² at 1 m.)
            else QVERIFY2(w2 * side * side > 1e5 && w2 * side * side < 1e8, qPrintable(QString::number(w2)));
        }
    }
    // About the axis, a rod 1 mm in radius, 100 mm long, held at z = 0: with
    // ν 0 its longitudinal waves are exact, f = (2k - 1) c / (4L), c = √(E/ρ).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
        {"type": "rectangle", "name": "rod", "size": ["1", "100"]}],
        "materials": [{"label": "m", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
        "physics": [{"type": "solid", "tag": "solid", "features": [
          {"type": "fixed", "selection": {"of": ["rod"], "side": "bottom"}}]}],
        "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 2, "fshift": "1[kHz]"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QCOMPARE(r.solution->snapshotCount(), 2);
    const double c = std::sqrt(E / rho);
    for (int k = 0; k < 2; ++k) {
        r.solution->select(k);
        const double got = global(r, QStringLiteral("solid.freq")), exact = (2 * k + 1) * c / (4 * L);
        QVERIFY2(std::abs(got - exact) / exact < 1e-3, qPrintable(QStringLiteral("mode %1: %2, exactly %3").arg(k + 1).arg(got).arg(exact)));
        // (Along the axis: no radial motion with ν 0.)
        QVERIFY(std::abs(at(r, QStringLiteral("solid.u"), {0.5, 50})) < 1e-6);
    }
    // The steps after see the lowest.
    QVERIFY(r.solution->snapshotChosen(0));
    // An Eigenfrequency step, then a Stationary one: a bar warmed 100 K,
    // ν 0, held at both ends (rollers) - its stress at rest the thermal
    // one, -E α ΔT, not a mode's (no free strain).
    const Run warmed = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
        {"type": "rectangle", "name": "bar", "size": ["100", "5"]}],
        "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "alpha": "1e-5[1/K]", "selection": {"all": true}}],
        "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
          {"type": "elastic", "default": true, "thermal": true, "T": "393.15[K]", "selection": {"all": true}},
          {"type": "roller", "selection": {"of": ["bar"], "side": "left"}},
          {"type": "roller", "selection": {"of": ["bar"], "side": "right"}},
          {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}}]}],
        "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "2.5"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 1}, {"type": "stationary"}]}]})json"));
    QVERIFY2(warmed.error.isEmpty(), qPrintable(warmed.error));
    const double sx = at(warmed, QStringLiteral("solid.sx"), {50, 2.5});
    QVERIFY2(std::abs(sx + E * 1e-5 * 100) < 1e-6 * E * 1e-5 * 100, qPrintable(QString::number(sx)));
}

void TestFemPhysics::solidPrestress()
{
    // A beam 20 mm long, 1 mm deep, in plane stress, ν 0, clamped at both
    // ends and its right end pulled (or pushed) 2 µm - σ0 = ±20 MPa along
    // it. Each bending mode's ω² moves by σ0/ρ ∫φ'²/∫φ², φ the clamped
    // beam's mode (Euler-Bernoulli): the half-difference of the tension's
    // and the compression's (its second order gone) to 1 %, the tension's
    // up and the compression's down. Not prestressed, the same pull leaves
    // its frequencies as they are. Turned 30° and pulled along itself, its
    // stress in the model's axes has a shear - the same shift. Pushed past
    // its buckling (2 GPa, its Euler stress 1.6 GPa) its first mode's ω² is
    // below 0: at 0 Hz, said.
    const double L = 20e-3, E = 200e9, rho = 7850, s0 = 20e6;
    double shift[2];
    for (int k = 0; k < 2; ++k) {
        const double bL = k == 0 ? 4.730040744862704 : 7.853204624095838, b = bL / L;
        const double sg = (std::cosh(bL) - std::cos(bL)) / (std::sinh(bL) - std::sin(bL));
        auto phi = [&](double x) { return std::cosh(b * x) - std::cos(b * x) - sg * (std::sinh(b * x) - std::sin(b * x)); };
        auto dphi = [&](double x) { return b * (std::sinh(b * x) + std::sin(b * x) - sg * (std::cosh(b * x) - std::cos(b * x))); };
        double i1 = 0, i0 = 0;
        const int N = 2000;
        for (int j = 0; j <= N; ++j) {
            const double x = L * j / N, w = (j == 0 || j == N) ? 1 : (j % 2 ? 4 : 2);
            i1 += w * dphi(x) * dphi(x);
            i0 += w * phi(x) * phi(x);
        }
        shift[k] = s0 / rho * i1 / i0;
    }
    struct Modes {
        std::vector<double> w2;
        QStringList warnings;
        double omega2 = NAN, freq = NAN;
    };
    auto beam = [&](double u0, bool prestress, double turned = 0) {
        const double c = std::cos(turned * M_PI / 180), sn = std::sin(turned * M_PI / 180);
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "beam", "size": ["20", "1"], "rotation": "%3"}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
              {"type": "fixed", "selection": {"of": ["beam"], "side": "left"}},
              {"type": "displacement", "x": true, "y": true, "u0": "%1[um]", "v0": "%4[um]", "selection": {"of": ["beam"], "side": "right"}}]}],
            "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.25"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 2, "prestress": %2}]}]})json")
                                    .arg(c * u0 * 1e6, 0, 'g', 17)
                                    .arg(prestress ? QStringLiteral("true") : QStringLiteral("false"))
                                    .arg(turned, 0, 'g', 17)
                                    .arg(sn * u0 * 1e6, 0, 'g', 17)
                                    .toUtf8();
        const Run r = run(modelOf(json));
        Modes out;
        if (!r.error.isEmpty()) {
            qWarning("%s", qPrintable(r.error));
            return out;
        }
        for (int k = 0; k < r.solution->snapshotCount(); ++k) {
            r.solution->select(k);
            if (k == 0) {
                out.omega2 = global(r, QStringLiteral("solid.omega2"));
                out.freq = global(r, QStringLiteral("solid.freq"));
            }
            out.w2.push_back(global(r, QStringLiteral("solid.omega2")));
        }
        out.warnings = r.study.warnings;
        return out;
    };
    const double u0 = s0 * L / E;
    const Modes rest = beam(0, true), pulled = beam(u0, true), pushed = beam(-u0, true), plain = beam(u0, false);
    QVERIFY(rest.w2.size() == 2 && pulled.w2.size() == 2 && pushed.w2.size() == 2 && plain.w2.size() == 2);
    for (int k = 0; k < 2; ++k) {
        const double up = pulled.w2[std::size_t(k)] - rest.w2[std::size_t(k)], down = pushed.w2[std::size_t(k)] - rest.w2[std::size_t(k)];
        const double first = 0.5 * (up - down);
        const QString said = QStringLiteral("mode %1: ω² %2 at rest, %3 pulled, %4 pushed; first order %5 against %6 (%7)")
                                 .arg(k + 1).arg(rest.w2[std::size_t(k)]).arg(pulled.w2[std::size_t(k)]).arg(pushed.w2[std::size_t(k)]).arg(first)
                                 .arg(shift[k]).arg(first / shift[k] - 1);
        qInfo("%s", qPrintable(said));
        QVERIFY2(up > 0 && down < 0 && std::abs(first - shift[k]) < 1e-2 * shift[k], qPrintable(said));
        QVERIFY2(std::abs(plain.w2[std::size_t(k)] - rest.w2[std::size_t(k)]) < 1e-8 * rest.w2[std::size_t(k)], qPrintable(said));
    }
    {
        const Modes still = beam(0, true, 30), along = beam(u0, true, 30), against = beam(-u0, true, 30);
        QVERIFY(still.w2.size() == 2 && along.w2.size() == 2 && against.w2.size() == 2);
        const double first = 0.5 * (along.w2[0] - against.w2[0]);
        const QString said = QStringLiteral("turned 30°: ω² %1 at rest (unturned %2), first order %3 against %4 (%5)")
                                 .arg(still.w2[0]).arg(rest.w2[0]).arg(first).arg(shift[0]).arg(first / shift[0] - 1);
        qInfo("%s", qPrintable(said));
        QVERIFY2(std::abs(still.w2[0] - rest.w2[0]) < 1e-2 * rest.w2[0] && std::abs(first - shift[0]) < 1e-2 * shift[0], qPrintable(said));
    }
    const Modes buckled = beam(-2e9 * L / E, true);
    QVERIFY(!buckled.w2.empty());
    QVERIFY2(buckled.omega2 < 0 && buckled.freq == 0, qPrintable(QStringLiteral("ω² %1, f %2").arg(buckled.omega2).arg(buckled.freq)));
    QVERIFY2(buckled.warnings.join(QLatin1Char('\n')).contains(QLatin1String("buckled")), qPrintable(buckled.warnings.join(QLatin1Char('\n'))));

    // About the axis, a rod (ν 0) held at z = 0 and its top stretched by a
    // tenth: σ0 = E/10 along it, its longitudinal modes (top and bottom held)
    // √(1 + σ0/E) times those at rest - exactly, on any mesh.
    auto rod = [&](double stretch) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
            {"type": "rectangle", "name": "rod", "size": ["1", "100"]}],
            "materials": [{"label": "m", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "features": [
              {"type": "fixed", "selection": {"of": ["rod"], "side": "bottom"}},
              {"type": "displacement", "x": false, "y": true, "v0": "%1[mm]", "selection": {"of": ["rod"], "side": "top"}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "1"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 2, "prestress": true}]}]})json")
                                    .arg(stretch * 100, 0, 'g', 17)
                                    .toUtf8();
        const Run r = run(modelOf(json));
        std::vector<double> f;
        if (!r.error.isEmpty()) qWarning("%s", qPrintable(r.error));
        else
            for (int k = 0; k < r.solution->snapshotCount(); ++k) f.push_back(r.solution->snapshotFrequency(k));
        return f;
    };
    const std::vector<double> still = rod(0), stretched = rod(0.1);
    QVERIFY(still.size() == 2 && stretched.size() == 2);
    for (int k = 0; k < 2; ++k)
        QVERIFY2(std::abs(stretched[std::size_t(k)] / still[std::size_t(k)] - std::sqrt(1.1)) < 1e-6,
                 qPrintable(QStringLiteral("mode %1: %2 Hz stretched, %3 Hz at rest").arg(k + 1).arg(stretched[std::size_t(k)]).arg(still[std::size_t(k)])));

    // About the axis, a ring 10 to 10.5 mm, 1 mm tall, ν 0, under ±100 MPa
    // inside: its breathing mode's ω² moves by its hoop stress's ∫σθ/r² r dr
    // over ρ ∫r dr - Lamé's σθ = p a²/(b² - a²) (1 + b²/r²) -, its radial
    // motion nearly the same across its wall: the hoop term σθ (u/r)² of
    // the strain's second order. The half-difference to 1 %.
    const double a = 0.01, b = 0.0105, pin = 100e6;
    double num = 0, den = 0;
    {
        const int N = 2000;
        for (int j = 0; j <= N; ++j) {
            const double r = a + (b - a) * j / N, w = (j == 0 || j == N) ? 1 : (j % 2 ? 4 : 2);
            const double hoop = pin * a * a / (b * b - a * a) * (1 + b * b / (r * r));
            num += w * hoop / r;
            den += w * rho * r;
        }
    }
    const double ringShift = num / den;
    auto ring = [&](double p) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
            {"type": "rectangle", "name": "ring", "position": ["10", "0"], "size": ["0.5", "1"]}],
            "materials": [{"label": "m", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "features": [
              {"type": "roller", "selection": {"of": ["ring"], "side": "bottom"}},
              {"type": "load", "kind": "pressure", "p": "%1[MPa]", "selection": {"of": ["ring"], "side": "left"}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.1"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "eigenfrequency", "count": 1, "prestress": true}]}]})json")
                                    .arg(p / 1e6, 0, 'g', 17)
                                    .toUtf8();
        const Run r = run(modelOf(json));
        if (!r.error.isEmpty()) {
            qWarning("%s", qPrintable(r.error));
            return double(NAN);
        }
        return std::pow(2 * M_PI * r.solution->snapshotFrequency(0), 2);
    };
    const double w0 = ring(0), wp = ring(pin), wm = ring(-pin);
    const double firstRing = 0.5 * (wp - wm);
    const QString said = QStringLiteral("ring: ω² %1 at rest (%2 Hz, E/ρR² %3 Hz), first order %4 against %5 (%6)")
                             .arg(w0).arg(std::sqrt(w0) / (2 * M_PI)).arg(std::sqrt(E / rho) / (2 * M_PI * 0.01025)).arg(firstRing).arg(ringShift)
                             .arg(firstRing / ringShift - 1);
    qInfo("%s", qPrintable(said));
    QVERIFY2(wp > w0 && wm < w0 && std::abs(firstRing - ringShift) < 1e-2 * ringShift, qPrintable(said));
}

void TestFemPhysics::solidHarmonic()
{
    // A steel bar, 100 x 5 mm, 1 mm thick, ν 0 (uniaxial, exactly), held at
    // x = 0 and pulled at x = L by F0 cos ωt: u(x) = F0 sin(kx) / (E* A k
    // cos kL), k = ω √(ρ*/E*) - its stress F0 cos(kx) / (A cos kL), its
    // reaction -F0 / cos kL. Damped by a loss factor (E* = E (1 + jη)),
    // by Rayleigh's βdK (η = ωβ) or αdM (ρ* = ρ (1 - jα/ω)), below its first
    // resonance (12.6 kHz), at it - its stress there mostly in quadrature,
    // the peak over a cycle its modulus, not its real part - and above it.
    // A thermal strain the state at rest has is no load here, nor in its
    // stress.
    using cd = std::complex<double>;
    const double E = 200e9, rho = 7850, L = 0.1, A = 0.005 * 0.001, F0 = 100;
    const char* dampings[3] = {R"("kind": "loss", "eta": "0.02")", R"("kind": "rayleigh", "betadK": "2e-7[s]")",
                               R"("kind": "rayleigh", "alphadM": "300[1/s]")"};
    for (int which = 0; which < 3; ++which) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "bar", "size": ["100", "5"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "alpha": "1e-5[1/K]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
              {"type": "elastic", "default": true, "thermal": true, "T": "393.15[K]", "selection": {"all": true}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "left"}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}},
              {"type": "load", "Fx": "100[N]/(5[mm]*1[mm])", "selection": {"of": ["bar"], "side": "right"}},
              {"type": "damping", %1, "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "2.5"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "5[kHz], 12.6[kHz], 20[kHz]"}]}]})json")
                                    .arg(QString::fromUtf8(dampings[which]))
                                    .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(r.solution->snapshotCount(), 3);
        for (int k = 0; k < 3; ++k) {
            r.solution->select(k);
            const double f = r.solution->snapshotFrequency(k), w = 2 * M_PI * f;
            const cd Es = which == 0 ? cd(E, E * 0.02) : which == 1 ? cd(E, E * w * 2e-7) : cd(E, 0);
            const cd rhos = which == 2 ? cd(rho, -rho * 300 / w) : cd(rho, 0);
            const cd kk = w * std::sqrt(rhos / Es);
            const cd tip = F0 * std::tan(kk * L) / (Es * A * kk);
            const cd got(at(r, QStringLiteral("solid.u"), {100, 2.5}), at(r, QStringLiteral("solid.u_im"), {100, 2.5}));
            qInfo("damping %d at %g kHz: tip %.6e%+.6ej m, exactly %.6e%+.6ej m", which, f / 1e3, got.real(), got.imag(), tip.real(), tip.imag());
            QVERIFY2(std::abs(got - tip) < 2e-3 * std::abs(tip),
                     qPrintable(QStringLiteral("%1 Hz: %2%3j, exactly %4%5j").arg(f).arg(got.real()).arg(got.imag()).arg(tip.real()).arg(tip.imag())));
            // Its stress at the middle: no thermal stress (-200 MPa) in it;
            // its peak over a cycle the stress's modulus.
            const cd stress = F0 * std::cos(kk * 0.05) / (A * std::cos(kk * L));
            const double sx = at(r, QStringLiteral("solid.sx"), {50, 2.5});
            QVERIFY2(std::abs(sx - stress.real()) < 3e-3 * std::abs(stress), qPrintable(QStringLiteral("%1 Hz: sx %2, exactly %3").arg(f).arg(sx).arg(stress.real())));
            const double peak = at(r, QStringLiteral("solid.misespeak"), {50, 2.5});
            QVERIFY2(std::abs(peak - std::abs(stress)) < 3e-3 * std::abs(stress), qPrintable(QStringLiteral("%1 Hz: peak %2, exactly %3").arg(f).arg(peak).arg(std::abs(stress))));
            QVERIFY(std::abs(at(r, QStringLiteral("solid.disp"), {100, 2.5}) - std::abs(got)) < 1e-9 * std::abs(got));
            // What holds it, in phase and in quadrature.
            const cd reaction = -F0 / std::cos(kk * L);
            const cd R(global(r, QStringLiteral("solid.Rx")), global(r, QStringLiteral("solid.Rx_im")));
            QVERIFY2(std::abs(R - reaction) < 3e-3 * std::abs(reaction),
                     qPrintable(QStringLiteral("%1 Hz: %2%3j, exactly %4%5j").arg(f).arg(R.real()).arg(R.imag()).arg(reaction.real()).arg(reaction.imag())));
        }
    }
    // Its base shaken instead: u0 = 1 µm at x = 0, its far end free -
    // u(x) = u0 cos k(L - x) / cos kL, its tip u0 / cos kL, what shakes it
    // -E* A u0 k tan kL (the held end's neighbours' inertia in it).
    {
        const double u0 = 1e-6;
        const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "bar", "size": ["100", "5"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
              {"type": "displacement", "x": true, "y": false, "u0": "1[um]", "selection": {"of": ["bar"], "side": "left"}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}},
              {"type": "damping", "kind": "loss", "eta": "0.02", "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "2.5"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "5[kHz], 20[kHz]"}]}]})json"));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(r.solution->snapshotCount(), 2);
        for (int k = 0; k < 2; ++k) {
            r.solution->select(k);
            const double f = r.solution->snapshotFrequency(k), w = 2 * M_PI * f;
            const cd Es(E, E * 0.02), kk = w * std::sqrt(rho / Es);
            const cd tip = u0 / std::cos(kk * L);
            const cd got(at(r, QStringLiteral("solid.u"), {100, 2.5}), at(r, QStringLiteral("solid.u_im"), {100, 2.5}));
            qInfo("shaken at %g kHz: tip %.6e%+.6ej m, exactly %.6e%+.6ej m", f / 1e3, got.real(), got.imag(), tip.real(), tip.imag());
            QVERIFY2(std::abs(got - tip) < 1e-3 * std::abs(tip), qPrintable(QStringLiteral("%1 Hz: %2%3j, exactly %4%5j").arg(f).arg(got.real()).arg(got.imag()).arg(tip.real()).arg(tip.imag())));
            const cd reaction = -Es * A * u0 * kk * std::tan(kk * L);
            const cd R(global(r, QStringLiteral("solid.Rx")), global(r, QStringLiteral("solid.Rx_im")));
            qInfo("shaken at %g kHz: Rx %.6e%+.6ej N, exactly %.6e%+.6ej N", f / 1e3, R.real(), R.imag(), reaction.real(), reaction.imag());
            QVERIFY2(std::abs(R - reaction) < 1e-3 * std::abs(reaction),
                     qPrintable(QStringLiteral("%1 Hz: %2%3j, exactly %4%5j").arg(f).arg(R.real()).arg(R.imag()).arg(reaction.real()).arg(reaction.imag())));
        }
    }
    // About the axis, a rod 1 mm in radius, 100 mm long, ν 0, held along
    // the axis at z = 0 and pulled at z = L: the bar's answer, its reaction
    // along the axis Rz, in phase and in quadrature.
    {
        const double a = 1e-3, Ar = M_PI * a * a, F = 10;
        const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
            {"type": "rectangle", "name": "rod", "size": ["1", "100"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "features": [
              {"type": "roller", "selection": {"of": ["rod"], "side": "bottom"}},
              {"type": "load", "Fy": "10[N]/(pi*1[mm]^2)", "selection": {"of": ["rod"], "side": "top"}},
              {"type": "damping", "kind": "loss", "eta": "0.02", "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "5[kHz]"}]}]})json"));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double w = 2 * M_PI * 5e3;
        const cd Es(E, E * 0.02), kk = w * std::sqrt(rho / Es);
        const cd tip = F * std::tan(kk * L) / (Es * Ar * kk);
        const cd got(at(r, QStringLiteral("solid.v"), {0.5, 100}), at(r, QStringLiteral("solid.v_im"), {0.5, 100}));
        QVERIFY2(std::abs(got - tip) < 2e-3 * std::abs(tip), qPrintable(QStringLiteral("%1%2j, exactly %3%4j").arg(got.real()).arg(got.imag()).arg(tip.real()).arg(tip.imag())));
        const cd reaction = -F / std::cos(kk * L);
        const cd R(global(r, QStringLiteral("solid.Rz")), global(r, QStringLiteral("solid.Rz_im")));
        qInfo("rod about the axis at 5 kHz: Rz %.6e%+.6ej N, exactly %.6e%+.6ej N", R.real(), R.imag(), reaction.real(), reaction.imag());
        QVERIFY2(std::abs(R - reaction) < 3e-3 * std::abs(reaction),
                 qPrintable(QStringLiteral("%1%2j, exactly %3%4j").arg(R.real()).arg(R.imag()).arg(reaction.real()).arg(reaction.imag())));
        QVERIFY(std::isnan(global(r, QStringLiteral("solid.Ry_im"))));
    }
}

void TestFemPhysics::solidResonance()
{
    using cd = std::complex<double>;
    // A cantilever, 100 x 2 mm, its first eigenfrequency found, then
    // driven there through its tip: with no damping its system is singular
    // to rounding - refused, the domain without a damping named; with a
    // loss factor of 0.01 (Q 100) solved, though |A||x|/|b| is about 1e13,
    // its tip a hundred times its static deflection's modal part, in
    // quadrature.
    const QString cantilever = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
        {"type": "rectangle", "name": "beam", "size": ["100", "2"]}],
        "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
        "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
          {"type": "fixed", "selection": {"of": ["beam"], "side": "left"}},
          {"type": "load", "Fy": "1[N]/(2[mm]*1[mm])", "selection": {"of": ["beam"], "side": "right"}} %1]}],
        "mesh": {"size": "fine", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
      "studies": [{"type": "study", "steps": [%2]}]})json");
    const Run modes = run(modelOf(cantilever.arg(QString(), QStringLiteral(R"({"type": "eigenfrequency", "count": 1})")).toUtf8()));
    QVERIFY2(modes.error.isEmpty(), qPrintable(modes.error));
    const double f1 = global(modes, QStringLiteral("solid.freq"));
    const QString at1 = QStringLiteral(R"({"type": "frequency", "frequencies": "%1[Hz]"})").arg(f1, 0, 'g', 17);
    const Run undamped = run(modelOf(cantilever.arg(QString(), at1).toUtf8()));
    qInfo("undamped at %.12g Hz: %s", f1, qPrintable(undamped.error));
    QVERIFY(undamped.error.contains(QLatin1String("singular")));
    QVERIFY2(undamped.error.contains(QLatin1String("no damping in domain 1")), qPrintable(undamped.error));
    const Run damped = run(modelOf(cantilever.arg(QStringLiteral(R"(, {"type": "damping", "kind": "loss", "eta": "0.01", "selection": {"all": true}})"), at1).toUtf8()));
    QVERIFY2(damped.error.isEmpty(), qPrintable(damped.error));
    const cd tip(at(damped, QStringLiteral("solid.v"), {100, 1}), at(damped, QStringLiteral("solid.v_im"), {100, 1}));
    // Euler and Bernoulli's: the static tip F L³/(3EI), its first mode's
    // part 0.97 of it; at the resonance that over jη.
    const double I = 1e-3 * std::pow(2e-3, 3) / 12, statik = 1.0 * std::pow(0.1, 3) / (3 * 200e9 * I);
    qInfo("damped at %.12g Hz: tip %.6e%+.6ej m, static %.6e m", f1, tip.real(), tip.imag(), statik);
    QVERIFY2(std::abs(tip.real()) < 0.05 * std::abs(tip.imag()), qPrintable(QStringLiteral("%1%2j").arg(tip.real()).arg(tip.imag())));
    QVERIFY2(std::abs(std::abs(tip) / (0.97 * statik / 0.01) - 1) < 0.03, qPrintable(QStringLiteral("|tip| %1, against %2").arg(std::abs(tip)).arg(0.97 * statik / 0.01)));
    // Q 1e5 (η 1e-5) solved, as rounding leaves it right: the same modal
    // tip, |tip| η, as at η 1e-4, to 1e-4, in quadrature to 0.5° - its
    // residual |r|/|b| about 4e-3. At η 1e-7 rounding's error passes 10 %
    // (its residual about 0.4, the response 47 % off): refused, the damping
    // said too small; at 1e-9, the response rounding's alone, too.
    auto atEta = [&](const char* eta) {
        return run(modelOf(cantilever.arg(QStringLiteral(R"(, {"type": "damping", "kind": "loss", "eta": "%1", "selection": {"all": true}})").arg(QLatin1String(eta)), at1)
                               .toUtf8()));
    };
    const Run q4 = atEta("1e-4"), q5 = atEta("1e-5");
    QVERIFY2(q4.error.isEmpty() && q5.error.isEmpty(), qPrintable(q4.error + q5.error));
    const cd t4(at(q4, QStringLiteral("solid.v"), {100, 1}), at(q4, QStringLiteral("solid.v_im"), {100, 1}));
    const cd t5(at(q5, QStringLiteral("solid.v"), {100, 1}), at(q5, QStringLiteral("solid.v_im"), {100, 1}));
    qInfo("Q 1e4: |tip| η %.9e m at %.4f°; Q 1e5: %.9e m at %.4f°", std::abs(t4) * 1e-4, std::arg(t4) * 180 / M_PI, std::abs(t5) * 1e-5, std::arg(t5) * 180 / M_PI);
    QVERIFY2(std::abs(std::abs(t5) * 1e-5 / (std::abs(t4) * 1e-4) - 1) < 1e-4, qPrintable(QStringLiteral("%1 against %2").arg(std::abs(t5) * 1e-5).arg(std::abs(t4) * 1e-4)));
    QVERIFY2(std::abs(std::arg(t5) * 180 / M_PI + 90) < 0.5, qPrintable(QString::number(std::arg(t5) * 180 / M_PI)));
    for (const char* eta : {"1e-7", "1e-9"}) {
        const Run slight = atEta(eta);
        QVERIFY2(slight.error.contains(QLatin1String("singular to rounding")) && slight.error.contains(QLatin1String("damping is too small to bound")),
                 qPrintable(QStringLiteral("η %1: %2").arg(QLatin1String(eta), slight.error)));
    }
}

// A duct of air 500 mm long, 20 mm across (its walls hard), at 1 kHz: a
// plane wave along it, p = a e^{-jkx} + b e^{jkx}, its ends' conditions
// fixing a and b - a velocity, a pressure or a hard wall at x = 0; a
// radiation (with a wave coming in, or not), an impedance, a hard or soft
// wall at x = L, (1/ρ) p' = -α p + β pin there. Lossy too (η: k = ω/(c
// √(1 + jη))).
void TestFemPhysics::acousticDuct()
{
    using cd = std::complex<double>;
    const double rho = 1.204, c0 = 343.2, L = 0.5, f = 1000, w = 2 * M_PI * f, v0 = 1e-3, area = 0.02;
    struct Case {
        const char* name;
        const char *left, *right;
        int leftKind;    // 0 a velocity v0 in, 1 a pressure of 1 Pa, 2 hard
        int rightKind;   // 0 radiation, 1 impedance, 2 hard, 3 soft
        cd Z;
        double pin, eta;
    };
    const Case cases[] = {
        {"radiation", R"({"type": "velocity", "vn": "1[mm/s]")", R"({"type": "radiation")", 0, 0, 0, 0, 0},
         {"impedance", R"({"type": "velocity", "vn": "1[mm/s]")", R"({"type": "impedance", "Z": "826.4[Pa*s/m]", "Zim": "413.2[Pa*s/m]")", 0, 1,
          cd(826.4, 413.2), 0, 0},
         {"lossy impedance", R"({"type": "velocity", "vn": "1[mm/s]")", R"({"type": "impedance", "Z": "826.4[Pa*s/m]", "Zim": "413.2[Pa*s/m]")", 0,
          1, cd(826.4, 413.2), 0, 0.05},
         {"lossy radiation", R"({"type": "velocity", "vn": "1[mm/s]")", R"({"type": "radiation")", 0, 0, 0, 0, 0.05},
        {"hard end", R"({"type": "velocity", "vn": "1[mm/s]")", R"({"type": "hard")", 0, 2, 0, 0, 0},
         {"soft end", R"({"type": "pressure", "p0": "1[Pa]")", R"({"type": "soft")", 1, 3, 0, 0, 0},
         {"incident", R"({"type": "hard")", R"({"type": "radiation", "pin": "1[Pa]")", 2, 0, 0, 1, 0},
    };
    for (const Case& k : cases) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
          "geometry": [{"type": "rectangle", "name": "duct", "size": ["500", "20"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
          "physics": [{"type": "acoustics", "tag": "acpr", "features": [
            {"type": "model", "eta": "%3", "selection": {"all": true}},
            %1, "selection": {"of": ["duct"], "side": "left"}},
            %2, "selection": {"of": ["duct"], "side": "right"}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "10"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "1[kHz]"}]}]})json")
                                .arg(QString::fromLatin1(k.left), QString::fromLatin1(k.right))
                                .arg(k.eta)
                                .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(QStringLiteral("%1: %2").arg(QString::fromLatin1(k.name), r.error)));
        const cd kw = w / (c0 * std::sqrt(cd(1, k.eta))), j(0, 1);
        // p = a e^{-jkx} + b e^{jkx}: [row0; row1] [a; b] = [r0; r1].
        cd m[2][2], rhs[2];
        if (k.leftKind == 0) {   // -(1/ρ) p'(0) = jω v0
            m[0][0] = j * kw / rho;
            m[0][1] = -j * kw / rho;
            rhs[0] = j * w * v0;
        } else if (k.leftKind == 1) {
            m[0][0] = m[0][1] = 1;
            rhs[0] = 1;
        } else {
            m[0][0] = 1;
            m[0][1] = -1;
            rhs[0] = 0;
        }
        const cd ea = std::exp(-j * kw * L), eb = std::exp(j * kw * L);
        if (k.rightKind == 3) {
            m[1][0] = ea;
            m[1][1] = eb;
            rhs[1] = 0;
        } else {
            const cd alpha = k.rightKind == 0 ? j * kw / rho : k.rightKind == 1 ? j * w / k.Z : cd(0);
            const cd beta = k.rightKind == 0 ? 2.0 * j * kw / rho : cd(0);
            // (1/ρ) p'(L) + α p(L) = β pin
            m[1][0] = (-j * kw / rho + alpha) * ea;
            m[1][1] = (j * kw / rho + alpha) * eb;
            rhs[1] = beta * k.pin;
        }
        const cd det = m[0][0] * m[1][1] - m[0][1] * m[1][0];
        const cd a = (rhs[0] * m[1][1] - m[0][1] * rhs[1]) / det, b = (m[0][0] * rhs[1] - m[1][0] * rhs[0]) / det;
        double scale = 0;
        for (double x = 0; x <= L + 1e-9; x += L / 50) scale = std::max(scale, std::abs(a * std::exp(-j * kw * x) + b * std::exp(j * kw * x)));
        for (const double x : {0.002, 0.1, 0.25, 0.4, 0.498}) {
            const cd exact = a * std::exp(-j * kw * x) + b * std::exp(j * kw * x);
            const QPointF pt(x * 1e3, 10);
            const cd got(at(r, QStringLiteral("acpr.p"), pt), at(r, QStringLiteral("acpr.p_im"), pt));
            qInfo("%s at x = %g m: p %.6e%+.6ej Pa, exactly %.6e%+.6ej", k.name, x, got.real(), got.imag(), exact.real(), exact.imag());
            QVERIFY2(std::abs(got - exact) < 1e-4 * scale,
                     qPrintable(QStringLiteral("%1 at %2: %3%4j, exactly %5%6j").arg(QString::fromLatin1(k.name)).arg(x).arg(got.real()).arg(got.imag()).arg(exact.real()).arg(exact.imag())));
            // Its velocity -p'/(jωρ), its level 20 log(|p|/√2/20 µPa).
            const cd vex = -(-j * kw * a * std::exp(-j * kw * x) + j * kw * b * std::exp(j * kw * x)) / (j * w * rho);
            const cd vx(at(r, QStringLiteral("acpr.vx"), pt), at(r, QStringLiteral("acpr.vx_im"), pt));
            QVERIFY2(std::abs(vx - vex) < 1e-3 * scale / (rho * c0), qPrintable(QStringLiteral("%1 at %2: vx %3%4j, exactly %5%6j").arg(QString::fromLatin1(k.name)).arg(x).arg(vx.real()).arg(vx.imag()).arg(vex.real()).arg(vex.imag())));
            QVERIFY(std::abs(at(r, QStringLiteral("acpr.vy"), pt)) < 1e-3 * scale / (rho * c0));
            if (std::abs(exact) > 0.1 * scale) {
                const double Lp = 20 * std::log10(std::abs(exact) / std::sqrt(2.0) / 20e-6);
                QVERIFY(std::abs(at(r, QStringLiteral("acpr.Lp"), pt) - Lp) < 1e-3);
            }
        }
        // What goes out of its end: ½ Re(p v*) across it (thickness 1 m).
        const cd pL = a * ea + b * eb, vL = -(-j * kw * a * ea + j * kw * b * eb) / (j * w * rho);
        const double Pout = k.rightKind <= 1 ? 0.5 * (pL * std::conj(vL)).real() * area : 0.0;
        const double Pgot = global(r, QStringLiteral("acpr.Pout"));
        qInfo("%s: Pout %.6e W, exactly %.6e", k.name, Pgot, Pout);
        QVERIFY2(std::abs(Pgot - Pout) < 1e-4 * std::max(std::abs(Pout), 0.5 * scale * scale / (rho * c0) * area),
                 qPrintable(QStringLiteral("%1: Pout %2, exactly %3").arg(QString::fromLatin1(k.name)).arg(Pgot).arg(Pout)));
        QVERIFY(std::abs(global(r, QStringLiteral("acpr.pmax")) / scale - 1) < 1e-2);
    }
    // At rest: said.
    const Run still = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
      "geometry": [{"type": "rectangle", "name": "duct", "size": ["500", "20"]}],
      "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
      "physics": [{"type": "acoustics", "tag": "acpr", "features": [{"type": "model", "selection": {"all": true}}]}],
      "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(still.error.contains(QLatin1String("Frequency Domain")), qPrintable(still.error));
}

// About the axis, a sphere of 50 mm pulsating at 1 mm/s in air, ka = 1, in
// a sphere of 200 mm whose spherical waves go out, then in a box: the
// monopole's p = ρ c v0 jka/(1 + jka) (a/r) e^{-jk(r - a)} exactly, its
// power 2π a² ρ c v0² (ka)²/(1 + (ka)²).
void TestFemPhysics::pulsatingSphere()
{
    using cd = std::complex<double>;
    const double rho = 1.204, c0 = 343.2, a = 0.05, v0 = 1e-3, k = 1 / a, f = k * c0 / (2 * M_PI);
    // (In a box, its walls not across r: their condition n·r̂ of the
    // sphere's, the same field.)
    for (const bool box : {false, true}) {
        const QString outer = box ? QStringLiteral(R"({"type": "rectangle", "name": "outer", "position": ["0", "-150"], "size": ["150", "300"]})")
                                  : QStringLiteral(R"({"type": "circle", "name": "outer", "radius": "200", "sector": "180", "rotation": "-90"})");
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
            %2,
            {"type": "circle", "name": "inner", "radius": "50", "sector": "180", "rotation": "-90"},
            {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
            "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
            "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
              {"type": "model", "selection": {"all": true}},
              {"type": "velocity", "vn": "1[mm/s]", "selection": {"between": [["air"], ["inner"]]}},
              {"type": "radiation", "wave": "spherical", "center": ["0", "0"], "selection": {"of": ["outer"], "except": {"box": [-0.001, -300, 0.001, 300]}}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "8"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                                          .arg(f, 0, 'g', 17)
                                          .arg(outer)
                                          .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const cd j(0, 1), pa = rho * c0 * v0 * j * k * a / (1.0 + j * k * a);
        for (const QPointF& pt : {QPointF(70.7107, 70.7107), QPointF(0, 120), QPointF(140, -60), QPointF(120, 0), QPointF(100, 140)}) {
            const double rr = std::hypot(pt.x(), pt.y()) * 1e-3;
            const cd exact = pa * (a / rr) * std::exp(-j * k * (rr - a));
            const cd got(at(r, QStringLiteral("acpr.p"), pt), at(r, QStringLiteral("acpr.p_im"), pt));
            qInfo("%s at r = %.4g m: p %.6e%+.6ej Pa, exactly %.6e%+.6ej", box ? "box" : "sphere", rr, got.real(), got.imag(), exact.real(), exact.imag());
            QVERIFY2(std::abs(got - exact) < 1e-3 * std::abs(pa),
                     qPrintable(QStringLiteral("at %1: %2%3j, exactly %4%5j").arg(rr).arg(got.real()).arg(got.imag()).arg(exact.real()).arg(exact.imag())));
        }
        const double P = 2 * M_PI * a * a * rho * c0 * v0 * v0 * (k * a) * (k * a) / (1 + (k * a) * (k * a));
        const double Pgot = global(r, QStringLiteral("acpr.Pout"));
        qInfo("%s: Pout %.6e W, exactly %.6e", box ? "box" : "sphere", Pgot, P);
        QVERIFY2(std::abs(Pgot / P - 1) < 1e-3, qPrintable(QStringLiteral("%1, exactly %2").arg(Pgot).arg(P)));
    }
    // Spherical waves in the plane: said.
    const Run plane = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
      "geometry": [{"type": "rectangle", "name": "duct", "size": ["500", "20"]}],
      "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
      "physics": [{"type": "acoustics", "tag": "acpr", "features": [{"type": "model", "selection": {"all": true}},
        {"type": "radiation", "wave": "spherical", "selection": {"of": ["duct"], "side": "right"}}]}],
      "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "1[kHz]"}]}]})json"));
    QVERIFY2(plane.error.contains(QLatin1String("spherical")), qPrintable(plane.error));
}

// A steel slab 10 mm thick, its base shaken 1 nm along its normal, under
// water 30 mm deep whose top lets the waves out; held across (rollers on the
// slab's sides, the water's hard): one dimension. u = u0 cos ks y + B sin ks
// y in the steel (M = E (1 - ν)/((1 + ν)(1 - 2ν)), ks = ω √(ρs/M)); at its
// face M u' = -p, p = jω Zf u (Zf = ρf cf), the wave going up. In the plane,
// then about the axis (a disk of 2 mm in radius): the same.
void TestFemPhysics::solidInWater()
{
    using cd = std::complex<double>;
    const double E = 200e9, nu = 0.3, rhos = 7850, rhof = 998, cf = 1481, t = 0.01, u0 = 1e-9, f = 100e3, w = 2 * M_PI * f;
    const double M = E * (1 - nu) / ((1 + nu) * (1 - 2 * nu)), ks = w * std::sqrt(rhos / M), kf = w / cf, Zf = rhof * cf;
    const cd j(0, 1);
    const cd B = u0 * (M * ks * std::sin(ks * t) - j * w * Zf * std::cos(ks * t)) / (M * ks * std::cos(ks * t) + j * w * Zf * std::sin(ks * t));
    const cd face = u0 * std::cos(ks * t) + B * std::sin(ks * t), pface = j * w * Zf * face;
    for (const bool axi : {false, true}) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", %1
          "geometry": [{"type": "rectangle", "name": "slab", "size": ["2", "10"]},
                       {"type": "rectangle", "name": "water", "position": ["0", "10"], "size": ["2", "30"]}],
          "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "rho": "7850[kg/m^3]", "selection": {"only": ["slab"]}},
                        {"label": "water", "material": "Water", "selection": {"only": ["water"]}}],
          "physics": [{"type": "solid", "tag": "solid", "selection": {"only": ["slab"]}, "features": [
                         {"type": "displacement", "x": false, "v0": "1[nm]", "selection": {"of": ["slab"], "side": "bottom"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "%2"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "right"}}]},
                      {"type": "acoustics", "tag": "acpr", "selection": {"only": ["water"]}, "features": [
                         {"type": "model", "selection": {"all": true}},
                         {"type": "structure", "solid": "solid", "selection": {"between": [["slab"], ["water"]]}},
                         {"type": "radiation", "selection": {"of": ["water"], "side": "top"}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "100[kHz]"}]}]})json")
                                    .arg(axi ? QStringLiteral(R"("space": "axisymmetric",)") : QString(), axi ? QStringLiteral("right") : QStringLiteral("left"))
                                    .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY2(r.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("with acpr")), qPrintable(r.solution->log.join(QLatin1Char('\n'))));
        const cd v(at(r, QStringLiteral("solid.v"), {1, 10}), at(r, QStringLiteral("solid.v_im"), {1, 10}));
        qInfo("%s: its face %.6e%+.6ej m, exactly %.6e%+.6ej", axi ? "disk" : "slab", v.real(), v.imag(), face.real(), face.imag());
        QVERIFY2(std::abs(v - face) < 1e-3 * std::abs(face), qPrintable(QStringLiteral("face %1%2j, exactly %3%4j").arg(v.real()).arg(v.imag()).arg(face.real()).arg(face.imag())));
        for (const double y : {10.01, 15.0, 25.0, 39.99}) {
            const cd exact = pface * std::exp(-j * kf * (y - 10) * 1e-3);
            const cd got(at(r, QStringLiteral("acpr.p"), {1, y}), at(r, QStringLiteral("acpr.p_im"), {1, y}));
            qInfo("  y = %g mm: p %.6e%+.6ej Pa, exactly %.6e%+.6ej", y, got.real(), got.imag(), exact.real(), exact.imag());
            QVERIFY2(std::abs(got - exact) < 1e-3 * std::abs(pface), qPrintable(QStringLiteral("at %1: %2%3j, exactly %4%5j").arg(y).arg(got.real()).arg(got.imag()).arg(exact.real()).arg(exact.imag())));
        }
        // The steel's stress at its face, -p (its scale inside M ks u0, ten
        // times p's); its power out.
        const double sy = at(r, axi ? QStringLiteral("solid.sz") : QStringLiteral("solid.sy"), {1, 9.99});
        QVERIFY2(std::abs(sy + pface.real()) < 1e-2 * M * ks * u0, qPrintable(QStringLiteral("sy %1, -p %2").arg(sy).arg(-pface.real())));
        const double area = axi ? M_PI * 2e-3 * 2e-3 : 2e-3;
        const double P = 0.5 * std::norm(pface) / Zf * area;
        QVERIFY2(std::abs(global(r, QStringLiteral("acpr.Pout")) / P - 1) < 1e-3, qPrintable(QString::number(global(r, QStringLiteral("acpr.Pout")))));
        // The fluid alone, the solid not solved: its Acoustic-Structure
        // Boundary a hard wall, said - no sound.
        if (axi) continue;
        QByteArray alone = json;
        alone.replace(R"({"type": "frequency", "frequencies": "100[kHz]"})", R"({"type": "frequency", "frequencies": "100[kHz]", "physics": ["acpr"]})");
        const Run a = run(modelOf(alone));
        QVERIFY2(a.error.isEmpty(), qPrintable(a.error));
        QVERIFY2(a.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("solid is not solved with it here")), qPrintable(a.solution->log.join(QLatin1Char('\n'))));
        QCOMPARE(global(a, QStringLiteral("acpr.pmax")), 0.0);
    }
}

namespace {

/// Bessel's J0, J1, Y0 and Y1 by their series (|x| up to about 8; macOS's
/// library has no std::cyl_neumann).
void bessel01(double x, double* j0, double* j1, double* y0, double* y1)
{
    const double h = x / 2, g = 0.57721566490153286, l = std::log(h) + g;
    double J0 = 0, J1 = 0, S0 = 0, S1 = 0, t0 = 1, t1 = h, H = 0;
    for (int m = 0; m < 60; ++m) {
        // (t0 = (-1)^m h^2m/m!², t1 = (-1)^m h^(2m+1)/(m!(m+1)!), H = H_m.)
        J0 += t0;
        J1 += t1;
        if (m > 0) S0 -= t0 * H;
        S1 += t1 * (2 * H + 1.0 / (m + 1));
        t0 *= -h * h / ((m + 1.0) * (m + 1.0));
        t1 *= -h * h / ((m + 1.0) * (m + 2.0));
        H += 1.0 / (m + 1);
    }
    *j0 = J0;
    *j1 = J1;
    *y0 = 2 / M_PI * (l * J0 + S0);
    *y1 = 2 / M_PI * l * J1 - 2 / (M_PI * x) - S1 / M_PI;
}

} // namespace

// A cylinder 50 mm in radius pulsating at 1 mm/s in air, at ka = 1, in a
// circle of 200 mm whose cylindrical wave goes out from its centre: p =
// j ρ c v0 H0(kr) / H1(ka) (Hankel's second kind, e^(jωt)), to the first
// order condition's own error at kR = 4 (0.7 %); its power per metre
// ½ Re p(a) v0 2πa. About the origin, about (300, 100) mm, and in cm about
// (30, 10) and (-20, 40) - the centre in the geometry's unit. Then the
// pulsating sphere about the axis centred at z = 100 mm: the monopole's,
// exactly.
void TestFemPhysics::pulsatingCylinder()
{
    using cd = std::complex<double>;
    const double rho = 1.204, c0 = 343.2, a = 0.05, v0 = 1e-3, k = 1 / a, f = k * c0 / (2 * M_PI);
    const cd j(0, 1);
    auto hankel = [](double x, cd* h0, cd* h1) {
        double j0, j1, y0, y1;
        bessel01(x, &j0, &j1, &y0, &y1);
        *h0 = cd(j0, -y0);
        *h1 = cd(j1, -y1);
    };
    cd h0a, h1a;
    hankel(k * a, &h0a, &h1a);
    const cd pa = j * rho * c0 * v0 * h0a / h1a;
    struct Case { const char* unit; double scale, cx, cy; } cases[] = {{"mm", 1e-3, 0, 0}, {"mm", 1e-3, 300, 100}, {"cm", 1e-2, 30, 10}, {"cm", 1e-2, -20, 40}};
    for (const Case& c : cases) {
        const double R = 0.2 / c.scale, r0 = a / c.scale;
        const QString x = QString::number(c.cx), y = QString::number(c.cy);
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "%1", "geometry": [
            {"type": "circle", "name": "outer", "center": ["%2", "%3"], "radius": "%4"},
            {"type": "circle", "name": "inner", "center": ["%2", "%3"], "radius": "%5"},
            {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
            "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
            "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
              {"type": "model", "selection": {"all": true}},
              {"type": "velocity", "vn": "1[mm/s]", "selection": {"between": [["air"], ["inner"]]}},
              {"type": "radiation", "wave": "cylindrical", "center": ["%2", "%3"], "selection": {"of": ["outer"]}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "%6"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%7[Hz]"}]}]})json")
                                          .arg(QString::fromLatin1(c.unit), x, y, QString::number(R), QString::number(r0), QString::number(0.008 / c.scale))
                                          .arg(f, 0, 'g', 17)
                                          .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        for (int i = 0; i < 8; ++i) {
            const double rr = 0.07 + 0.017 * i, th = 0.7 * i;
            const QPointF pt(c.cx + rr * std::cos(th) / c.scale, c.cy + rr * std::sin(th) / c.scale);
            cd h0, h1;
            hankel(k * rr, &h0, &h1);
            const cd exact = j * rho * c0 * v0 * h0 / h1a;
            const cd got(at(r, QStringLiteral("acpr.p"), pt), at(r, QStringLiteral("acpr.p_im"), pt));
            qInfo("cylinder about (%g, %g) %s, r = %.3f m: p %.6e%+.6ej Pa, exactly %.6e%+.6ej", c.cx, c.cy, c.unit, rr, got.real(), got.imag(),
                  exact.real(), exact.imag());
            QVERIFY2(std::abs(got - exact) < 1e-2 * std::abs(pa),
                     qPrintable(QStringLiteral("at r %1: %2%3j, exactly %4%5j").arg(rr).arg(got.real()).arg(got.imag()).arg(exact.real()).arg(exact.imag())));
        }
        const double P = 0.5 * pa.real() * v0 * 2 * M_PI * a, Pgot = global(r, QStringLiteral("acpr.Pout"));
        qInfo("cylinder about (%g, %g) %s: Pout %.6e W/m, exactly %.6e", c.cx, c.cy, c.unit, Pgot, P);
        QVERIFY2(std::abs(Pgot / P - 1) < 5e-3, qPrintable(QStringLiteral("%1, exactly %2").arg(Pgot).arg(P)));
    }
    // The sphere about the axis, its centre at z = 100 mm.
    const Run s = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
        {"type": "circle", "name": "outer", "center": ["0", "100"], "radius": "200", "sector": "180", "rotation": "-90"},
        {"type": "circle", "name": "inner", "center": ["0", "100"], "radius": "50", "sector": "180", "rotation": "-90"},
        {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
        "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
        "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
          {"type": "model", "selection": {"all": true}},
          {"type": "velocity", "vn": "1[mm/s]", "selection": {"between": [["air"], ["inner"]]}},
          {"type": "radiation", "wave": "spherical", "center": ["0", "100"], "selection": {"of": ["outer"], "except": {"box": [-0.001, -300, 0.001, 400]}}}]}],
        "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "8"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                                      .arg(f, 0, 'g', 17)
                                      .toUtf8()));
    QVERIFY2(s.error.isEmpty(), qPrintable(s.error));
    const cd ps = rho * c0 * v0 * j * k * a / (1.0 + j * k * a);
    for (const QPointF& pt : {QPointF(70.7107, 170.7107), QPointF(0, 220), QPointF(140, 40), QPointF(120, 100), QPointF(100, 240)}) {
        const double rr = std::hypot(pt.x(), pt.y() - 100) * 1e-3;
        const cd exact = ps * (a / rr) * std::exp(-j * k * (rr - a));
        const cd got(at(s, QStringLiteral("acpr.p"), pt), at(s, QStringLiteral("acpr.p_im"), pt));
        qInfo("sphere about z = 100 mm, r = %.4g m: p %.6e%+.6ej Pa, exactly %.6e%+.6ej", rr, got.real(), got.imag(), exact.real(), exact.imag());
        QVERIFY2(std::abs(got - exact) < 1e-3 * std::abs(ps), qPrintable(QStringLiteral("at %1: %2%3j, exactly %4%5j").arg(rr).arg(got.real()).arg(got.imag()).arg(exact.real()).arg(exact.imag())));
    }
    const double P = 2 * M_PI * a * a * rho * c0 * v0 * v0 * (k * a) * (k * a) / (1 + (k * a) * (k * a));
    QVERIFY2(std::abs(global(s, QStringLiteral("acpr.Pout")) / P - 1) < 1e-3, qPrintable(QString::number(global(s, QStringLiteral("acpr.Pout")))));
}

// A duct 500 x 20 mm, driven at 1 mm/s at one end, hard elsewhere: its
// discrete resonance (near c/2L = 343.2 Hz) found to a double; there, with no
// loss anywhere, its amplitude is rounding's, refused - the system singular
// to rounding, not a pressure whose sign rounding chose.
void TestFemPhysics::losslessResonance()
{
    auto duct = [](double f, const QString& model = QString()) {
        return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
          "geometry": [{"type": "rectangle", "name": "duct", "size": ["500", "20"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
          "physics": [{"type": "acoustics", "tag": "acpr", "features": [{"type": "model", %2"selection": {"all": true}},
            {"type": "velocity", "vn": "1[mm/s]", "selection": {"of": ["duct"], "side": "left"}}]}],
          "mesh": {"size": "coarse", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "20"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                                 .arg(f, 0, 'g', 17)
                                 .arg(model)
                                 .toUtf8()));
    };
    // The resonance found with a loss factor of 1e-9 there, bounded at every
    // step: Im p = C d/(d² + η²) still turns where the detuning d does, and
    // the bisection runs on to neighbouring doubles - each case below then
    // judged at the resonance itself, not where a first refusal stopped.
    const QString small = QStringLiteral(R"("eta": "1e-9", )");
    auto resonanceOf = [&small](const std::function<Run(double, const QString&)>& solve, const QPointF& pt, double lo, double hi, double* f) {
        auto sign = [&pt](const Run& r) { return at(r, QStringLiteral("acpr.p_im"), pt) > 0; };
        const Run first = solve(lo, small), last = solve(hi, small);
        QVERIFY2(first.error.isEmpty() && last.error.isEmpty(), qPrintable(first.error + last.error));
        const bool below = sign(first);
        QVERIFY(sign(last) != below);
        for (int i = 0; i < 80; ++i) {
            const double mid = 0.5 * (lo + hi);
            if (mid <= lo || mid >= hi) break;
            const Run r = solve(mid, small);
            QVERIFY2(r.error.isEmpty(), qPrintable(QStringLiteral("%1 Hz: %2").arg(mid, 0, 'g', 17).arg(r.error)));
            (sign(r) == below ? lo : hi) = mid;
        }
        QVERIFY2(std::nextafter(lo, hi) >= hi, qPrintable(QStringLiteral("[%1, %2] Hz").arg(lo, 0, 'g', 17).arg(hi, 0, 'g', 17)));
        *f = lo;
    };
    double resonance = 0;
    resonanceOf(duct, {5, 10}, 330, 356, &resonance);
    if (QTest::currentTestFailed()) return;
    qInfo("the duct's resonance: %.17g Hz", resonance);
    // With no loss at all: refused - singular to rounding, or, at a double
    // where a pivot comes out exactly zero (Eigen's LU met two in 401 near
    // the coupled duct's), not factorized at all; the missing loss named
    // either way.
    auto singular = [](const QString& error) {
        return error.contains(QLatin1String("singular to rounding")) || error.contains(QLatin1String("could not be factorized"));
    };
    const QString refused = duct(resonance).error;
    QVERIFY2(singular(refused) && refused.contains(QLatin1String("cavity with no losses")), qPrintable(refused));
    // A loss factor of 1e-3 there: solved, Q 1000.
    const Run lossy = duct(resonance, QStringLiteral(R"("eta": "1e-3", )"));
    QVERIFY2(lossy.error.isEmpty(), qPrintable(lossy.error));
    QVERIFY(std::isfinite(global(lossy, QStringLiteral("acpr.pmax"))));
    // A loss factor of 3e-12, Q 3e11, solved as well (ε|A||x|/|b| refused
    // it, the residual it left about a fifth of the limit), and rightly:
    // p = C/(d + jη), C from the solve at 1e-4 (d negligible there), gives
    // back the loss it was given.
    auto impliedLoss = [&resonance](const std::function<Run(double, const QString&)>& solve, const QPointF& pt, double eta, double* implied) {
        auto pOf = [&pt](const Run& r) { return std::complex<double>(at(r, QStringLiteral("acpr.p"), pt), at(r, QStringLiteral("acpr.p_im"), pt)); };
        const Run q4 = solve(resonance, QStringLiteral(R"("eta": "1e-4", )"));
        const Run q = solve(resonance, QStringLiteral(R"("eta": "%1", )").arg(eta, 0, 'g', 17));
        QVERIFY2(q4.error.isEmpty() && q.error.isEmpty(), qPrintable(q4.error + q.error));
        *implied = (std::complex<double>(0, 1e-4) * pOf(q4) / pOf(q)).imag();
    };
    double implied = 0;
    impliedLoss(duct, {5, 10}, 3e-12, &implied);
    if (QTest::currentTestFailed()) return;
    QVERIFY2(std::abs(implied / 3e-12 - 1) < 0.01, qPrintable(QStringLiteral("implied loss factor %1").arg(implied)));
    // A loss factor of 2e-13: the residual two or three times the limit,
    // refused.
    const Run fainter = duct(resonance, QStringLiteral(R"("eta": "2e-13", )"));
    QVERIFY2(fainter.error.contains(QLatin1String("losses are too small to bound")), qPrintable(fainter.error));
    // Losses too small to bound it - a loss factor of 1e-17, the far end's
    // impedance 1e30 Pa s/m (all but hard): no longer lossless, still
    // judged, refused as such.
    const Run slight = duct(resonance, QStringLiteral(R"("eta": "1e-17", )"));
    QVERIFY2(slight.error.contains(QLatin1String("losses are too small to bound")), qPrintable(slight.error));
    QByteArray stiff = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
      "geometry": [{"type": "rectangle", "name": "duct", "size": ["500", "20"]}],
      "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
      "physics": [{"type": "acoustics", "tag": "acpr", "features": [{"type": "model", "selection": {"all": true}},
        {"type": "velocity", "vn": "1[mm/s]", "selection": {"of": ["duct"], "side": "left"}},
        {"type": "impedance", "Z": "1e30[Pa*s/m]", "selection": {"of": ["duct"], "side": "right"}}]}],
      "mesh": {"size": "coarse", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "20"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                           .arg(resonance, 0, 'g', 17)
                           .toUtf8();
    const Run nearHard = run(modelOf(stiff));
    QVERIFY2(nearHard.error.contains(QLatin1String("losses are too small to bound")), qPrintable(nearHard.error));
    // The same duct in a fluid solved with a damped steel slab (η 0.01)
    // under another column of its air: the duct's resonance out of the
    // coupling's reach, undamped whatever the slab's loss - refused too,
    // the fluid named.
    auto coupled = [](double f, const QString& model = QString()) {
        return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
          "geometry": [{"type": "rectangle", "name": "slab", "size": ["20", "10"]},
                       {"type": "rectangle", "name": "column", "position": ["0", "10"], "size": ["20", "30"]},
                       {"type": "rectangle", "name": "duct", "position": ["0", "100"], "size": ["500", "20"]}],
          "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "rho": "7850[kg/m^3]", "selection": {"only": ["slab"]}},
                        {"label": "air", "material": "Air", "selection": {"only": ["column", "duct"]}}],
          "physics": [{"type": "solid", "tag": "solid", "selection": {"only": ["slab"]}, "features": [
                         {"type": "damping", "kind": "loss", "eta": "0.01", "selection": {"all": true}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "left"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "bottom"}}]},
                      {"type": "acoustics", "tag": "acpr", "selection": {"only": ["column", "duct"]}, "features": [
                         {"type": "model", %2"selection": {"all": true}},
                         {"type": "structure", "solid": "solid", "selection": {"between": [["slab"], ["column"]]}},
                         {"type": "velocity", "vn": "1[mm/s]", "selection": {"of": ["duct"], "side": "left"}}]}],
          "mesh": {"size": "coarse", "features": [{"type": "size", "level": "domain", "selection": {"only": ["duct"]}, "hmax": "20"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                                 .arg(f, 0, 'g', 17)
                                 .arg(model)
                                 .toUtf8()));
    };
    resonanceOf(coupled, {5, 110}, 330, 356, &resonance);
    if (QTest::currentTestFailed()) return;
    qInfo("on the slab, the duct's resonance: %.17g Hz", resonance);
    const Run c0 = coupled(resonance);
    QVERIFY2(singular(c0.error) && c0.error.contains(QLatin1String("no loss in acpr")), qPrintable(c0.error));
    const Run c1 = coupled(resonance, small);
    QVERIFY2(c1.error.isEmpty(), qPrintable(c1.error));
    QVERIFY2(c1.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("with acpr")), qPrintable(c1.solution->log.join(QLatin1Char('\n'))));
    // Its air given a loss factor of 3e-12: judged as the solid's system,
    // solved and right as the duct alone was; of 2e-13 and of 1e-17, too
    // small to bound it: refused, the slab's damping or the fluid's losses
    // said too small.
    impliedLoss(coupled, {5, 110}, 3e-12, &implied);
    if (QTest::currentTestFailed()) return;
    QVERIFY2(std::abs(implied / 3e-12 - 1) < 0.01, qPrintable(QStringLiteral("on the slab, implied loss factor %1").arg(implied)));
    for (const char* eta : {"2e-13", "1e-17"}) {
        const Run faint = coupled(resonance, QStringLiteral(R"("eta": "%1", )").arg(QLatin1String(eta)));
        QVERIFY2(faint.error.contains(QLatin1String("its damping, or the losses of acpr, too small to bound")),
                 qPrintable(QStringLiteral("η %1: %2").arg(QLatin1String(eta), faint.error)));
    }
}

// A slab 10 x 2 µm (E 1 MPa, ν 0) held at its bottom, sliding at its sides,
// under a gap of 1 µm to a grounded electrode, its top at V: its top pulled
// up by ε0 V²/2 (g0 - v)² against the stiffness E/t - v exact where it
// balances, uniform everywhere (each element's field exact). Its pull-in at
// v = g0/3, V = √(8 E g0³ / 27 ε0 t): past it refused, the gap said closed.
void TestFemPhysics::electrostaticForce()
{
    auto slab = [](double V, int order = 2, double rho = 0, const QString& more = QString()) {
        return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
          "geometry": [{"type": "rectangle", "name": "slab", "size": ["10", "2"]},
                       {"type": "rectangle", "name": "gap", "position": ["0", "2"], "size": ["10", "1"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"only": ["gap"]}}],
          "physics": [{"type": "electrostatics", "tag": "es", "order": "%2", "selection": {"only": ["gap"]}, "features": [
                         {"type": "terminal", "name": "1", "V0": "%1[V]", "selection": {"of": ["gap"], "side": "bottom"}},
                         {"type": "ground", "selection": {"of": ["gap"], "side": "top"}}%3]},
                      {"type": "solid", "tag": "solid", "order": "%2", "selection": {"only": ["slab"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "1[MPa]", "nu": "0", "selection": {"all": true}},
                         {"type": "fixed", "selection": {"of": ["slab"], "side": "bottom"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "left"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "right"}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["gap"], "side": "bottom"}}]}%4],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.25"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-9", "maxiter": "200"}]}]})json")
                                 .arg(V, 0, 'g', 17)
                                 .arg(order)
                                 .arg(rho == 0 ? QString()
                                               : QStringLiteral(R"(, {"type": "spacecharge", "rho": "%1[C/m^3]", "selection": {"all": true}})")
                                                     .arg(rho, 0, 'g', 17),
                                      more)
                                 .toUtf8()));
    };
    const double E = 1e6, t = 2e-6, g0 = 1e-6, k = E / t, w = 10e-6;
    const double pullIn = std::sqrt(8 * k * g0 * g0 * g0 / (27 * Eps0));
    auto integral = [](const Run& r, const QString& expression, Level level, const QJsonObject& selection, bool revolved = false) {
        Node node;
        node.type = QStringLiteral("integral");
        node.props.insert(QStringLiteral("expression"), expression);
        node.props.insert(QStringLiteral("level"), level == Level::Boundary ? QStringLiteral("boundary") : QStringLiteral("domain"));
        node.props.insert(QStringLiteral("selection"), selection);
        if (revolved) node.props.insert(QStringLiteral("revolved"), true);
        const DerivedResult d = evaluateDerived(*r.solution, node);
        return d.error.isEmpty() && d.values.size() == 1 ? d.values[0].value : NAN;
    };
    // v where k v = ε0 V² / 2 (g0 - v)², below g0/3.
    auto exact = [&](double V) {
        double lo = 0, hi = g0 / 3;
        for (int i = 0; i < 200; ++i) {
            const double v = 0.5 * (lo + hi);
            (k * v < Eps0 * V * V / (2 * (g0 - v) * (g0 - v)) ? lo : hi) = v;
        }
        return 0.5 * (lo + hi);
    };
    // (Its top, just inside it: on the boundary the gap's triangle may be found.)
    const QPointF top(5, 2 - 1e-9);
    for (const double share : {0.5, 0.9}) {
        const double V = share * pullIn;
        const Run r = slab(V);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double v = exact(V);
        const double got = at(r, QStringLiteral("solid.v"), top);
        QVERIFY2(std::abs(got / v - 1) < 1e-6, qPrintable(QStringLiteral("at %1 V: v %2 against %3").arg(V).arg(got).arg(v)));
        // Its pull, and the gap's capacitance, as the gap has closed.
        const double F = Eps0 * V * V / (2 * (g0 - v) * (g0 - v)) * w, C = Eps0 * w / (g0 - v);
        QVERIFY2(std::abs(global(r, QStringLiteral("solid.Fesy")) / F - 1) < 1e-6,
                 qPrintable(QStringLiteral("Fesy %1 against %2").arg(global(r, QStringLiteral("solid.Fesy"))).arg(F)));
        QVERIFY(std::abs(global(r, QStringLiteral("solid.Fesx"))) < 1e-9 * F);
        // What holds it: its bottom's reaction that pull's.
        QVERIFY2(std::abs(global(r, QStringLiteral("solid.Ry")) / F + 1) < 1e-6,
                 qPrintable(QStringLiteral("Ry %1 against %2").arg(global(r, QStringLiteral("solid.Ry"))).arg(-F)));
        QVERIFY2(std::abs(global(r, QStringLiteral("es.C11")) / C - 1) < 1e-6,
                 qPrintable(QStringLiteral("C11 %1 against %2").arg(global(r, QStringLiteral("es.C11"))).arg(C)));
        // Its field where the gap's air is now: V across what is left.
        QVERIFY(std::abs(at(r, QStringLiteral("es.Ey"), {5, 2.5}) / (V / (g0 - v)) - 1) < 1e-6);
    }
    // Linear elements alike (the field uniform, exact in them too).
    {
        const Run r = slab(0.9 * pullIn, 1);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY(std::abs(at(r, QStringLiteral("solid.v"), top) / exact(0.9 * pullIn) - 1) < 1e-6);
    }
    // A charge in the gap's air, ρ, its density where the air is now: the
    // field at the slab V/g - ρ g/2ε0, g the gap that is left.
    {
        const double V = 0.5 * pullIn, rho = 0.6 * Eps0 * V / (g0 * g0);
        double lo = 0, hi = g0 / 3;
        for (int i = 0; i < 200; ++i) {
            const double v = 0.5 * (lo + hi), g = g0 - v, E = V / g - rho * g / (2 * Eps0);
            (k * v < Eps0 * E * E / 2 ? lo : hi) = v;
        }
        const double v = 0.5 * (lo + hi);
        const Run r = slab(V, 2, rho);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double got = at(r, QStringLiteral("solid.v"), top);
        QVERIFY2(std::abs(got / v - 1) < 1e-3, qPrintable(QStringLiteral("with a space charge: v %1 against %2").arg(got).arg(v)));
    }
    const Run past = slab(1.02 * pullIn);
    QVERIFY(!past.error.isEmpty());
    QVERIFY2(past.error.contains(QLatin1String("closed")) && past.error.contains(QLatin1String("pull-in")), qPrintable(past.error));

    // Integrals over the gap as it is now: its energy density's the gap's
    // energy, its left side's length g0 - v (moved, without its stretch,
    // g0/(g0 - v) times and g0).
    {
        const double V = 0.9 * pullIn, v = exact(V);
        const Run r = slab(V);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double W = global(r, QStringLiteral("es.W")), We = integral(r, QStringLiteral("es.We"), Level::Domain,
                                                                            QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("gap")}}});
        QVERIFY2(std::abs(We / W - 1) < 1e-9, qPrintable(QStringLiteral("∫We %1 against W %2").arg(We).arg(W)));
        // (Per metre of its thickness: the side's length in m².)
        const double side = integral(r, QStringLiteral("1"), Level::Boundary,
                                     QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("gap")}}, {QStringLiteral("side"), QStringLiteral("left")}});
        QVERIFY2(std::abs(side / (g0 - v) - 1) < 1e-9, qPrintable(QStringLiteral("its side %1 against %2").arg(side).arg(g0 - v)));
        // The solid's, where it is drawn: its area (the solid's own field
        // where it was solved).
        const QJsonObject onSlab{{QStringLiteral("only"), QJsonArray{QStringLiteral("slab")}}};
        const double area = integral(r, QStringLiteral("1"), Level::Domain, onSlab);
        QVERIFY2(std::abs(area / (w * t) - 1) < 1e-12, qPrintable(QStringLiteral("the slab's area %1 against %2").arg(area).arg(w * t)));
        // (Its v over it: the mean of its top's v and its fixed bottom's 0,
        // uniaxial - v at each height in proportion.)
        const double vs = integral(r, QStringLiteral("solid.v"), Level::Domain, onSlab);
        QVERIFY2(std::abs(vs / (0.5 * v * w * t) - 1) < 1e-6, qPrintable(QStringLiteral("∫v over the slab %1 against %2").arg(vs).arg(0.5 * v * w * t)));
    }
    // Another physics on the gap, solved where its air was drawn - a heat
    // transfer, Q in it, 300 K at its top, its bottom insulated: integrated
    // where it was solved, ∫(T - 300 K) w Q g0³/3k at any voltage.
    {
        const QString heat = QStringLiteral(R"(, {"type": "heat", "tag": "ht", "selection": {"only": ["gap"]}, "features": [
            {"type": "solid", "source": "user", "k": "1[W/(m*K)]", "selection": {"all": true}},
            {"type": "source", "Q0": "1e12[W/m^3]", "selection": {"all": true}},
            {"type": "temperature", "T0": "300[K]", "selection": {"of": ["gap"], "side": "top"}}]})");
        const double expected = w * 1e12 * g0 * g0 * g0 / 3;
        for (const double share : {0.0, 0.9}) {
            const Run r = slab(share * pullIn, 2, 0, heat);
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const double got = integral(r, QStringLiteral("T - 300[K]"), Level::Domain, QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("gap")}}});
            QVERIFY2(std::abs(got / expected - 1) < 1e-9,
                     qPrintable(QStringLiteral("at %1 of pull-in: ∫(T - 300 K) %2 against %3").arg(share).arg(got).arg(expected)));
            // Of both kinds - es.We read where the air went, T where it was
            // drawn: over it as drawn, said (and not of one kind alone).
            Node node;
            node.type = QStringLiteral("integral");
            node.props.insert(QStringLiteral("expression"), QStringLiteral("es.We*T/T"));
            node.props.insert(QStringLiteral("level"), QStringLiteral("domain"));
            node.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("gap")}}});
            const DerivedResult mixed = evaluateDerived(*r.solution, node);
            QVERIFY2(mixed.error.isEmpty() && mixed.note.contains(QLatin1String("reads es, whose mesh moved")), qPrintable(mixed.error + mixed.note));
            node.props.insert(QStringLiteral("expression"), QStringLiteral("T"));
            QVERIFY(evaluateDerived(*r.solution, node).note.isEmpty());
            node.props.insert(QStringLiteral("expression"), QStringLiteral("es.We"));
            QVERIFY(evaluateDerived(*r.solution, node).note.isEmpty());
            // Its average alike; over a boundary of the gap alike.
            node.type = QStringLiteral("average");
            node.props.insert(QStringLiteral("expression"), QStringLiteral("es.We*T/T"));
            const DerivedResult mean = evaluateDerived(*r.solution, node);
            QVERIFY2(mean.error.isEmpty() && mean.note.contains(QLatin1String("reads es, whose mesh moved")), qPrintable(mean.error + mean.note));
            node.type = QStringLiteral("integral");
            node.props.insert(QStringLiteral("expression"), QStringLiteral("es.V*T/T"));
            node.props.insert(QStringLiteral("level"), QStringLiteral("boundary"));
            node.props.insert(QStringLiteral("selection"),
                              QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("gap")}}, {QStringLiteral("side"), QStringLiteral("left")}});
            const DerivedResult side = evaluateDerived(*r.solution, node);
            QVERIFY2(side.error.isEmpty() && side.note.contains(QLatin1String("reads es, whose mesh moved")), qPrintable(side.error + side.note));
            node.props.insert(QStringLiteral("expression"), QStringLiteral("es.V"));
            QVERIFY(evaluateDerived(*r.solution, node).note.isEmpty());
        }
    }
    // A film of εr 7.5 on the far electrode, held where it is drawn - the air
    // alone squeezed: the field in the air V/(g - v + tf/εr), g the air's
    // gap at rest; a film on the slab moves with the air instead (said).
    {
        auto filmed = [](double V, bool onSlab, const QString& epsr = QStringLiteral("7.5")) {
            return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
          "geometry": [{"type": "rectangle", "name": "slab", "size": ["10", "2"]},
                       {"type": "rectangle", "name": "gap", "position": ["0", "%2"], "size": ["10", "0.8"]},
                       {"type": "rectangle", "name": "film", "position": ["0", "%3"], "size": ["10", "0.2"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"only": ["gap"]}},
                        {"label": "film", "epsilonr": "%4", "selection": {"only": ["film"]}}],
          "physics": [{"type": "electrostatics", "tag": "es", "selection": {"only": ["gap", "film"]}, "features": [
                         {"type": "terminal", "name": "1", "V0": "%1[V]", "selection": {"of": ["slab"], "side": "top"}},
                         {"type": "ground", "selection": {"box": [-1, 2.99, 11, 3.01]}}]},
                      {"type": "solid", "tag": "solid", "selection": {"only": ["slab"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "1[MPa]", "nu": "0", "selection": {"all": true}},
                         {"type": "fixed", "selection": {"of": ["slab"], "side": "bottom"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "left"}},
                         {"type": "roller", "selection": {"of": ["slab"], "side": "right"}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["slab"], "side": "top"}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.1"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-9", "maxiter": "200"}]}]})json")
                                     .arg(V, 0, 'g', 17)
                                     .arg(onSlab ? QStringLiteral("2.2") : QStringLiteral("2"), onSlab ? QStringLiteral("2") : QStringLiteral("2.8"), epsr)
                                     .toUtf8()));
        };
        const double ge = 0.8e-6 + 0.2e-6 / 7.5, filmPullIn = std::sqrt(8 * k * ge * ge * ge / (27 * Eps0)), V = 0.9 * filmPullIn;
        double lo = 0, hi = ge / 3;
        for (int i = 0; i < 200; ++i) {
            const double v = 0.5 * (lo + hi);
            (k * v < Eps0 * V * V / (2 * (ge - v) * (ge - v)) ? lo : hi) = v;
        }
        const double v = 0.5 * (lo + hi);
        const Run r = filmed(V, false);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double got = at(r, QStringLiteral("solid.v"), top);
        QVERIFY2(std::abs(got / v - 1) < 1e-6, qPrintable(QStringLiteral("a film on the electrode: v %1 against %2").arg(got).arg(v)));
        QVERIFY2(std::abs(global(r, QStringLiteral("es.C11")) / (Eps0 * w / (ge - v)) - 1) < 1e-6,
                 qPrintable(QStringLiteral("C11 %1 against %2").arg(global(r, QStringLiteral("es.C11"))).arg(Eps0 * w / (ge - v))));
        // (Said once, not each round.)
        QVERIFY2(r.solution->log.filter(QLatin1String("held where it is drawn")).size() == 1, qPrintable(r.solution->log.join(QLatin1Char('\n'))));
        QVERIFY(!r.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("Warning")));
        const Run onSlab = filmed(0.5 * filmPullIn, true);
        QVERIFY2(onSlab.error.isEmpty(), qPrintable(onSlab.error));
        QVERIFY2(onSlab.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("Warning")) &&
                     onSlab.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("moves with the air")),
                 qPrintable(onSlab.solution->log.join(QLatin1Char('\n'))));
        // A film of εr 1.0006 typed by hand: air (to 1e-3), moving with the
        // rest of it - neither held nor warned.
        const Run nearAir = filmed(0.5 * filmPullIn, false, QStringLiteral("1.0006"));
        QVERIFY2(nearAir.error.isEmpty(), qPrintable(nearAir.error));
        const QString said = nearAir.solution->log.join(QLatin1Char('\n'));
        QVERIFY2(!said.contains(QLatin1String("held where it is drawn")) && !said.contains(QLatin1String("Warning")), qPrintable(said));
    }
    // A slab of εr 4 half into a parallel plate, the field on both its sides:
    // drawn in by V² Δ(C per length)/2 - the field singular at its corners,
    // refined there.
    {
        const Run r = run(modelOf(QByteArray(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
          "geometry": [{"type": "rectangle", "name": "box", "size": ["30", "2"]},
                       {"type": "rectangle", "name": "slab", "position": ["10", "0.5"], "size": ["20", "1"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"only": ["box"]}},
                        {"label": "d", "epsilonr": "4", "selection": {"only": ["slab"]}}],
          "physics": [{"type": "electrostatics", "tag": "es", "features": [
                         {"type": "terminal", "name": "1", "V0": "10[V]", "selection": {"of": ["box"], "side": "bottom"}},
                         {"type": "ground", "selection": {"of": ["box"], "side": "top"}}]},
                      {"type": "solid", "tag": "solid", "selection": {"only": ["slab"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "1[GPa]", "nu": "0", "selection": {"all": true}},
                         {"type": "fixed", "selection": {"of": ["slab"], "side": "right"}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["slab"], "side": "left"}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["slab"], "side": "top"}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["slab"], "side": "bottom"}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.1"},
                                                  {"type": "size", "level": "point", "selection": {"box": [9.99, 0.49, 10.01, 0.51]}, "hmax": "0.001"},
                                                  {"type": "size", "level": "point", "selection": {"box": [9.99, 1.49, 10.01, 1.51]}, "hmax": "0.001"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-11", "maxiter": "50"}]}]})json")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double pull = -0.5 * 100 * Eps0 * (1 / 1.25e-6 - 1 / 2e-6), fx = global(r, QStringLiteral("solid.Fesx"));
        QVERIFY2(std::abs(fx / pull - 1) < 0.015, qPrintable(QStringLiteral("a dielectric drawn in: Fesx %1 against %2").arg(fx).arg(pull)));
        QVERIFY(std::abs(global(r, QStringLiteral("solid.Fesy"))) < 1e-3 * std::abs(pull));
    }
    // Under an electrode at 20° to it, from an apex at its origin, the field
    // on a beam is V/(θ0 x) - its pull ε0 V²/(2 θ0² x²) along it, as a
    // Boundary Load of that pull bends it alike. (The air an annular
    // sector, its arcs along the field.)
    {
        auto wedge = [](bool byField) {
            return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
          "geometry": [{"type": "circle", "name": "outer", "radius": "30", "sector": "20"},
                       {"type": "circle", "name": "inner", "radius": "10", "sector": "20"},
                       {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"]},
                       {"type": "rectangle", "name": "beam", "position": ["10", "-2"], "size": ["20", "2"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"only": ["air"]}}],
          "physics": [{"type": "electrostatics", "tag": "es", "selection": {"only": ["air"]}, "features": [
                         {"type": "terminal", "name": "1", "V0": "10[V]", "selection": {"of": ["beam"], "side": "top"}},
                         {"type": "ground", "selection": {"box": [9.3, 3.3, 28.3, 10.3]}}]},
                      {"type": "solid", "tag": "solid", "selection": {"only": ["beam"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "10[GPa]", "nu": "0.3", "selection": {"all": true}},
                         {"type": "fixed", "selection": {"of": ["beam"], "side": "left"}},
                         %1]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.2"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-11", "maxiter": "50"}]}]})json")
                                     .arg(byField ? QStringLiteral(R"({"type": "esforce", "es": ["es"], "selection": {"of": ["beam"], "side": "top"}})")
                                                  : QStringLiteral(R"({"type": "load", "Fy": "%1[N]/x^2", "selection": {"of": ["beam"], "side": "top"}})")
                                                        .arg(0.5 * Eps0 * 100 / std::pow(M_PI / 9, 2), 0, 'g', 17))
                                     .toUtf8()));
        };
        const Run field = wedge(true), load = wedge(false);
        QVERIFY2(field.error.isEmpty() && load.error.isEmpty(), qPrintable(field.error + load.error));
        for (const double x : {10.2, 11.0, 15.0, 29.8}) {
            const double a = at(field, QStringLiteral("solid.v"), {x, -1e-9}), b = at(load, QStringLiteral("solid.v"), {x, -1e-9});
            QVERIFY2(std::abs(a / b - 1) < 6e-5, qPrintable(QStringLiteral("a pull varying along it: v at %1 µm %2 against %3").arg(x).arg(a).arg(b)));
        }
    }
    // What it is refused: no electrostatics, a boundary off the solid or
    // without the field, a gap moved by two solids; and what it is not
    // felt in (a frequency response, modes) said.
    {
        auto refused = [](const QString& physics, const QString& study = QStringLiteral(R"({"type": "stationary"})")) {
            return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um",
          "geometry": [{"type": "rectangle", "name": "slab", "size": ["10", "2"]},
                       {"type": "rectangle", "name": "gap", "position": ["0", "2"], "size": ["10", "1"]},
                       {"type": "rectangle", "name": "top", "position": ["0", "3"], "size": ["10", "1"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"only": ["gap"]}}],
          "physics": [{"type": "electrostatics", "tag": "es", "selection": {"only": ["gap"]}, "features": [
                         {"type": "terminal", "name": "1", "V0": "1[V]", "selection": {"of": ["gap"], "side": "bottom"}},
                         {"type": "ground", "selection": {"of": ["gap"], "side": "top"}}]}, %1],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
          "studies": [{"type": "study", "steps": [%2]}]})json")
                                     .arg(physics, study)
                                     .toUtf8()));
        };
        auto solid = [](const QString& tag, const QString& on, const QString& es, const QString& at) {
            return QStringLiteral(R"({"type": "solid", "tag": "%1", "selection": {"only": ["%2"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "1[GPa]", "nu": "0.3", "selection": {"all": true}},
                         {"type": "fixed", "selection": {"of": ["%2"], "side": "%5"}},
                         {"type": "esforce", "es": ["%3"], "selection": {"of": ["gap"], "side": "%4"}}]})")
                .arg(tag, on, es, at, on == QLatin1String("slab") ? QStringLiteral("bottom") : QStringLiteral("top"));
        };
        struct Refusal {
            QString physics, said;
        };
        for (const Refusal& c : {Refusal{solid("solid", "slab", "nothing", "bottom"), "no electrostatics nothing"},
                                 Refusal{solid("solid", "slab", "es", "top"), "is not on the solid"},
                                 Refusal{solid("solid", "slab", "es", "bottom") + "," + solid("lid", "top", "es", "top"), "two solids"}}) {
            const Run r = refused(c.physics);
            QVERIFY2(r.error.contains(c.said), qPrintable(c.said + QStringLiteral(": ") + r.error));
        }
        {
            const Run r = refused(QStringLiteral(R"({"type": "solid", "tag": "solid", "selection": {"only": ["slab", "top"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "1[GPa]", "nu": "0.3", "selection": {"all": true}},
                         {"type": "fixed", "selection": {"of": ["slab"], "side": "bottom"}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["top"], "side": "top"}}]})"));
            QVERIFY2(r.error.contains(QLatin1String("has no es on either side")), qPrintable(r.error));
        }
        for (const QString& study : {QStringLiteral(R"({"type": "frequency", "frequencies": "1[MHz]"})"), QStringLiteral(R"({"type": "eigenfrequency", "count": 2})")}) {
            const Run r = refused(solid("solid", "slab", "es", "bottom"), study);
            const QString log = r.solution ? r.solution->log.join(QLatin1Char('\n')) : QString();
            QVERIFY2(log.contains(QLatin1String("felt at rest alone")), qPrintable(r.error + QLatin1Char('\n') + log));
        }
    }

    // A block in a box, its sides moved by (1, 2) µm, against one drawn
    // there (all its sides, a ring about the axis moved out with its hoop
    // stretched): the gap's capacitance and the pull on the block alike,
    // and the field at each point of the air where that air went - in the
    // plane, and about an axis (the air's radial stretch weighed too).
    auto block = [](bool axi, double x0, double y0, double dx, double dy) {
        return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "um", %5
          "geometry": [{"type": "rectangle", "name": "box", "size": ["20", "10"]},
                       {"type": "rectangle", "name": "block", "position": ["%1", "%2"], "size": ["4", "2"]}],
          "materials": [{"label": "air", "material": "Air", "selection": {"only": ["box"]}}],
          "physics": [{"type": "electrostatics", "tag": "es", "selection": {"only": ["box"]}, "features": [
                         {"type": "terminal", "name": "1", "V0": "10[V]", "selection": {"of": ["block"]}},
                         {"type": "ground", "selection": {"of": ["box"], "side": "top"}}]},
                      {"type": "solid", "tag": "solid", "selection": {"only": ["block"]}, "features": [
                         {"type": "elastic", "source": "user", "E": "1[GPa]", "nu": "0", "selection": {"all": true}},
                         {"type": "displacement", "u0": "%3[um]", "v0": "%4[um]", "selection": {"of": ["block"]}},
                         {"type": "esforce", "es": ["es"], "selection": {"of": ["block"]}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.25"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-9", "maxiter": "200"}]}]})json")
                                 .arg(x0)
                                 .arg(y0)
                                 .arg(dx)
                                 .arg(dy)
                                 .arg(axi ? QStringLiteral(R"("space": "axisymmetric",)") : QString())
                                 .toUtf8()));
    };
    for (const bool axi : {false, true}) {
        const Run moved = block(axi, 8, 3, 1, 2), there = block(axi, 9, 5, 0, 0);
        QVERIFY2(moved.error.isEmpty() && there.error.isEmpty(), qPrintable(moved.error + there.error));
        const QString fy = axi ? QStringLiteral("solid.Fesz") : QStringLiteral("solid.Fesy");
        const double c = global(moved, QStringLiteral("es.C11")), cThere = global(there, QStringLiteral("es.C11"));
        const double f = global(moved, fy), fThere = global(there, fy);
        const double ex = at(moved, QStringLiteral("es.Ex"), {12.02, 4}), exThere = at(there, QStringLiteral("es.Ex"), {13.02, 6});
        const double e = at(moved, QStringLiteral("es.normE"), {10, 5.02}), eThere = at(there, QStringLiteral("es.normE"), {11, 7.02});
        const QString said = QStringLiteral("%1: C11 %2 / %3, %4 %5 / %6, Ex %7 / %8, |E| %9 / %10")
                                 .arg(axi ? QStringLiteral("about an axis") : QStringLiteral("in the plane"))
                                 .arg(c).arg(cThere).arg(fy).arg(f).arg(fThere).arg(ex).arg(exThere).arg(e).arg(eThere);
        QVERIFY2(std::abs(c / cThere - 1) < 2e-4, qPrintable(said));
        QVERIFY2(std::abs(f / fThere - 1) < 0.03, qPrintable(said));
        QVERIFY2(std::abs(ex / exThere - 1) < 2e-3, qPrintable(said));
        QVERIFY2(std::abs(e / eThere - 1) < 2e-3, qPrintable(said));
        // Its energy integrated over the air as it is now (about the axis,
        // its rings' radii as they are now).
        const QJsonObject box{{QStringLiteral("only"), QJsonArray{QStringLiteral("box")}}};
        const double we = integral(moved, QStringLiteral("es.We"), Level::Domain, box, axi), weThere = integral(there, QStringLiteral("es.We"), Level::Domain, box, axi);
        QVERIFY2(std::abs(we / weThere - 1) < 2e-4, qPrintable(QStringLiteral("%1, ∫We %2 / %3").arg(said).arg(we).arg(weThere)));
        // Its sides' area as they are now, along the air moved (about the
        // axis, their radii as they are now).
        const QJsonObject sides{{QStringLiteral("of"), QJsonArray{QStringLiteral("block")}}};
        const double area = integral(moved, QStringLiteral("1"), Level::Boundary, sides, axi), areaThere = integral(there, QStringLiteral("1"), Level::Boundary, sides, axi);
        QVERIFY2(std::abs(area / areaThere - 1) < 1e-9, qPrintable(QStringLiteral("%1, its sides %2 / %3").arg(said).arg(area).arg(areaThere)));
        // Held on all its sides, the pull on them is what holds it. (Its ν
        // 0: a ring moved out stretches round, and with ν that pushes along
        // the axis too. Its E no more than it needs: at 1e15 Pa, K u, nought,
        // was the sum of terms 1e13 times the pull, rounded to a fifth of it.)
        const double held = global(moved, axi ? QStringLiteral("solid.Rz") : QStringLiteral("solid.Ry"));
        QVERIFY2(std::abs(held / f + 1) < 1e-6, qPrintable(QStringLiteral("%1: held by %2 against a pull of %3").arg(said).arg(held).arg(f)));
    }
    {
        QFile f(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/mems_bridge_pull_in.qfem"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const Run r = run(modelOf(f.readAll(), f.fileName()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        // The example: swept to just short of its pull-in, its travel and
        // capacitance growing ever faster, as its description says.
        QVERIFY2(r.study.stopped.isEmpty(), qPrintable(r.study.stopped));
        QCOMPARE(int(r.study.solutions.size()), 8);
        std::vector<double> v, c, fy;
        for (const auto& s : r.study.solutions) {
            v.push_back(-evaluateAt(*s, Locator(*s->meshPtr()), QStringLiteral("solid.v"), {100, 1.5}, nullptr).value_or(NAN));
            c.push_back(s->global(QStringLiteral("es.C11")).value_or(NAN));
            fy.push_back(-s->global(QStringLiteral("solid.Fesy")).value_or(NAN));
        }
        for (std::size_t k = 1; k < v.size(); ++k) QVERIFY(v[k] > v[k - 1] && c[k] > c[k - 1] && fy[k] > fy[k - 1]);
        const QString said = QStringLiteral("travel %1, %2, %3 µm at 10, 20, 23.5 V").arg(v[1] * 1e6).arg(v[3] * 1e6).arg(v[7] * 1e6);
        QVERIFY2(std::abs(v[1] / 0.045e-6 - 1) < 0.02 && std::abs(v[3] / 0.23e-6 - 1) < 0.02 && std::abs(v[7] / 0.44e-6 - 1) < 0.02, qPrintable(said));
    }
}

void TestFemPhysics::solvedInTheOrderOfWhatTheyRead()
{
    // A solid that reads a heat's temperature, a heat made by a current, the
    // current's conductivity the temperature's: the last two in turn till
    // they agree, then the solid, once - listed first. The bar's ends at
    // 300 K, Kohlrausch's: its hottest where V²/8 = ∫ k/σ dT = k/σ0
    // (θ + a θ²/2) - its expansion ∫ α θ dx.
    auto model = [](int rounds) {
        return modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bar", "size": ["10", "1"]}],
            "materials": [{"label": "m", "k": "10[W/(m*K)]", "sigma": "1e6[S/m]/(1 + 0.004[1/K]*(T - 300[K]))", "E": "100[GPa]", "nu": "0",
                           "alpha": "1e-5[1/K]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
                {"type": "elastic", "default": true, "thermal": true, "T": "ht.T", "Tref": "300[K]", "selection": {"all": true}},
                {"type": "roller", "selection": {"of": ["bar"], "side": "left"}},
                {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}}]},
              {"type": "heat", "tag": "ht", "features": [
                {"type": "source", "Q0": "ec.Qrh", "selection": {"all": true}},
                {"type": "temperature", "T0": "300[K]", "selection": {"of": ["bar"], "side": "left"}},
                {"type": "temperature", "T0": "300[K]", "selection": {"of": ["bar"], "side": "right"}}]},
              {"type": "currents", "tag": "ec", "features": [
                {"type": "potential", "V0": "0.07[V]", "selection": {"of": ["bar"], "side": "left"}},
                {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]}],
            "mesh": {"size": "fine"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-9", "maxiter": %1}]}]})json").arg(rounds).toUtf8());
    };
    const double want = (-1 + std::sqrt(1 + 2 * 0.004 * 0.07 * 0.07 / 8 * 1e6 / 10)) / 0.004;
    Run r = run(model(50));
    QVERIFY2(r.error.isEmpty() && r.study.warnings.isEmpty(), qPrintable(r.error + r.study.warnings.join(QLatin1Char('\n'))));
    const double hottest = at(r, QStringLiteral("ht.T"), {5, 0.5}) - 300;
    QVERIFY2(std::abs(hottest / want - 1) < 1e-3, qPrintable(QStringLiteral("%1 K, %2 K").arg(hottest).arg(want)));
    auto stretch = [](const Run& r) {
        double sum = 0;
        for (int k = 0; k < 200; ++k) sum += at(r, QStringLiteral("ht.T - 300[K]"), {(k + 0.5) / 20, 0.5}) * 1e-5 * 10e-3 / 200;
        return sum;
    };
    // (Its end's mean: the end itself bulges, as it is the colder.)
    auto moved = [](const Run& r) {
        double sum = 0;
        for (int k = 0; k < 20; ++k) sum += at(r, QStringLiteral("solid.u"), {9.9999, (k + 0.5) / 20}) / 20;
        return sum;
    };
    QVERIFY2(std::abs(moved(r) / stretch(r) - 1) < 1e-3, qPrintable(QStringLiteral("%1 m, %2 m").arg(moved(r)).arg(stretch(r))));
    // Two rounds too few for them to agree: kept, with a warning, and the
    // solid still solved - at the temperature they reached.
    r = run(model(2));
    QVERIFY2(r.error.isEmpty() && r.study.warnings.join(QLatin1Char('\n')).contains(QLatin1String("the coupled physics did not converge in 2 iterations")),
             qPrintable(r.error + r.study.warnings.join(QLatin1Char('\n'))));
    QVERIFY2(moved(r) > 1e-7 && std::abs(moved(r) / stretch(r) - 1) < 1e-3, qPrintable(QStringLiteral("%1 m, %2 m").arg(moved(r)).arg(stretch(r))));
    // A charge of the temperature, listed last, at rest and at a frequency:
    // solved after the two the same way, agreed or not. (At a frequency it
    // was not solved once they did not agree: 0 V, kept beside their
    // warning.)
    auto charged = [](const QString& step, int rounds) {
        return modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bar", "size": ["10", "1"]}],
            "materials": [{"label": "m", "k": "10[W/(m*K)]", "sigma": "1e6[S/m]/(1 + 0.004[1/K]*(T - 300[K]))", "epsilonr": "1",
                           "selection": {"all": true}}],
            "physics": [{"type": "heat", "tag": "ht", "features": [
                {"type": "source", "Q0": "ec.Qrh", "selection": {"all": true}},
                {"type": "temperature", "T0": "300[K]", "selection": {"of": ["bar"], "side": "left"}},
                {"type": "temperature", "T0": "300[K]", "selection": {"of": ["bar"], "side": "right"}}]},
              {"type": "currents", "tag": "ec", "features": [
                {"type": "potential", "V0": "0.07[V]", "selection": {"of": ["bar"], "side": "left"}},
                {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]},
              {"type": "electrostatics", "tag": "es", "features": [
                {"type": "spacecharge", "rho": "1e-6[C/(m^3*K)]*(ht.T - 300[K])", "selection": {"all": true}},
                {"type": "ground", "selection": {"of": ["bar"], "side": "left"}},
                {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]}],
            "mesh": {"size": "normal"}}],
          "studies": [{"type": "study", "steps": [{"type": "%1", %2"tolerance": "1e-9", "maxiter": %3}]}]})json")
                           .arg(step, step == QLatin1String("frequency") ? QStringLiteral(R"("frequencies": "50[Hz]", )") : QString())
                           .arg(rounds)
                           .toUtf8());
    };
    for (int rounds : {50, 2}) {
        const Run still = run(charged(QStringLiteral("stationary"), rounds));
        const Run at50 = run(charged(QStringLiteral("frequency"), rounds));
        QVERIFY2(still.error.isEmpty() && at50.error.isEmpty(), qPrintable(still.error + at50.error));
        QCOMPARE(at50.study.warnings.join(QLatin1Char('\n')).contains(QLatin1String("did not converge in 2 iterations")), rounds == 2);
        const double v = at(still, QStringLiteral("es.V"), {5, 0.5}), v50 = at(at50, QStringLiteral("es.V"), {5, 0.5});
        QVERIFY2(v > 10 && std::abs(v50 / v - 1) < 1e-6, qPrintable(QStringLiteral("%1 rounds: %2 V at rest, %3 V at 50 Hz").arg(rounds).arg(v).arg(v50)));
    }
    // Two groups in turn, neither agreed in 2 rounds - the charge and a solid
    // its potential pushes, after the heat and the current: the first one's
    // warning said, its physics named.
    const Run two = run(modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bar", "size": ["10", "1"]}],
        "materials": [{"label": "m", "k": "10[W/(m*K)]", "sigma": "1e6[S/m]/(1 + 0.004[1/K]*(T - 300[K]))", "epsilonr": "1",
                       "E": "100[GPa]", "nu": "0", "selection": {"all": true}}],
        "physics": [{"type": "electrostatics", "tag": "es", "features": [
            {"type": "spacecharge", "rho": "1e-6[C/(m^3*K)]*(ht.T - 300[K]) + 1e3[C/m^4]*solid.u", "selection": {"all": true}},
            {"type": "ground", "selection": {"of": ["bar"], "side": "left"}},
            {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]},
          {"type": "solid", "tag": "solid", "model": "planestress", "features": [
            {"type": "bodyload", "fx": "1e3[N/(m^3*V)]*es.V", "selection": {"all": true}},
            {"type": "roller", "selection": {"of": ["bar"], "side": "left"}},
            {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}}]},
          {"type": "heat", "tag": "ht", "features": [
            {"type": "source", "Q0": "ec.Qrh", "selection": {"all": true}},
            {"type": "temperature", "T0": "300[K]", "selection": {"of": ["bar"], "side": "left"}},
            {"type": "temperature", "T0": "300[K]", "selection": {"of": ["bar"], "side": "right"}}]},
          {"type": "currents", "tag": "ec", "features": [
            {"type": "potential", "V0": "0.07[V]", "selection": {"of": ["bar"], "side": "left"}},
            {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]}],
        "mesh": {"size": "normal"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-9", "maxiter": 2}]}]})json")
                                       .toUtf8()));
    const QString said = two.study.warnings.join(QLatin1Char('\n'));
    QVERIFY2(two.error.isEmpty() && said.count(QLatin1String("did not converge")) == 1
                 && said.contains(QLatin1String("the coupled physics did not converge in 2 iterations: Heat Transfer in Solids and Electric Currents")),
             qPrintable(two.error + said));
    QVERIFY2(at(two, QStringLiteral("es.V"), {5, 0.5}) > 10 && at(two, QStringLiteral("solid.u"), {9.9999, 0.5}) > 0,
             qPrintable(QStringLiteral("%1 V, %2 m").arg(at(two, QStringLiteral("es.V"), {5, 0.5})).arg(at(two, QStringLiteral("solid.u"), {9.9999, 0.5}))));
}

void TestFemPhysics::thermoelectric()
{
    // A leg 2 mm long, 1 mm across, 1 mm thick: a current I in at its left
    // end, out at its right, kept at Th; its left end fed q0 of heat. With
    // S, σ and k constant, -k T'' = J²/σ (the Peltier heat S T J flows on
    // through it): T a parabola, quadratic elements exact. Its cold end
    // Tc = (Q + I² R/2 + K Th)/(S I + K) - the heat Q = q0 A pumped off it,
    // R = L/σA, K = kA/L - and its voltage I R + S (Th - Tc).
    auto leg = [](double I, double q0, int order = 2, bool upright = false, bool axi = false, bool inTime = false, bool joule = true) {
        // (Upright: along y, S a tensor - its yy the leg's, its xx another.
        // Without its Joule heating: a Heat Source of ec.Qrh instead.)
        const QString thermo = upright ? QStringLiteral(R"("anisotropy": "diagonal", "Sxx": "5e-5[V/K]", "Syy": "1.5e-4[V/K]")")
                                       : joule ? QStringLiteral(R"("S": "2e-4[V/K]")") : QStringLiteral(R"("S": "2e-4[V/K]", "joule": false)");
        const QString source = joule ? QString() : QStringLiteral(R"({"type": "source", "Q0": "ec.Qrh", "selection": {"all": true}},)");
        const QString in = upright || axi ? QStringLiteral("bottom") : QStringLiteral("left");
        const QString out = upright || axi ? QStringLiteral("top") : QStringLiteral("right");
        const QString size = upright ? QStringLiteral(R"(["1", "2"])") : axi ? QStringLiteral(R"(["0.5", "2"])") : QStringLiteral(R"(["2", "1"])");
        return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", %7
          "geometry": [{"type": "rectangle", "name": "leg", "size": %6}],
          "physics": [{"type": "currents", "tag": "ec", "order": "%3", "features": [
                         {"type": "conservation", "source": "user", "sigma": "1e5[S/m]", "selection": {"all": true}},
                         {"type": "terminal", "name": "1", "drive": "current", "I0": "%1[A]", "selection": {"of": ["leg"], "side": "%4"}},
                         {"type": "ground", "selection": {"of": ["leg"], "side": "%5"}},
                         {"type": "thermoelectric", "source": "user", %8, "selection": {"all": true}}]},
                      {"type": "heat", "tag": "ht", "order": "%3", "features": [ %10
                         {"type": "solid", "source": "user", "k": "1.5[W/(m*K)]", "rho": "7000[kg/m^3]", "Cp": "160[J/(kg*K)]", "selection": {"all": true}},
                         {"type": "init", "T0": "300[K]", "selection": {"all": true}},
                         {"type": "temperature", "T0": "300[K]", "selection": {"of": ["leg"], "side": "%5"}},
                         {"type": "flux", "kind": "general", "q0": "%2[W/m^2]", "selection": {"of": ["leg"], "side": "%4"}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.25"}]}}],
          "studies": [{"type": "study", "steps": [%9]}]})json")
                                 .arg(I, 0, 'g', 17)
                                 .arg(q0, 0, 'g', 17)
                                 .arg(order)
                                 .arg(in, out, size)
                                 .arg(axi ? QStringLiteral(R"("space": "axisymmetric",)") : QString(), thermo,
                                      inTime ? QStringLiteral(R"x({"type": "transient", "times": "0, 1, 2, 4, 8, 16, 32", "rtol": "1e-5"})x")
                                             : QStringLiteral(R"x({"type": "stationary", "tolerance": "1e-10", "maxiter": "200"})x"))
                                 .arg(source)
                                 .toUtf8()));
    };
    const double L = 2e-3, sigma = 1e5, k = 1.5, Th = 300;
    struct Case {
        const char* what;
        double I, q0;
        bool upright, axi, joule;
    };
    for (const Case& c : {Case{"a cooler", 1, 5000, false, false, true}, Case{"a cooler, upright, S a tensor", 1, 5000, true, false, true},
                          Case{"a generator, open", 0, 5000, false, false, true}, Case{"a cooler about an axis", 0.8, 5000, false, true, true},
                          Case{"a cooler, its Joule heat ec.Qrh's", 1, 5000, false, false, false}}) {
        const double S = c.upright ? 1.5e-4 : 2e-4;
        const double A = c.axi ? M_PI * 0.25e-6 : 1e-6;
        const double J = c.I / A, R = L / (sigma * A), K = k * A / L, Q = c.q0 * A;
        const double Tc = (Q + 0.5 * c.I * c.I * R + K * Th) / (S * c.I + K);
        const double V = c.I * R + S * (Th - Tc);
        // T along it, from its cold end.
        const double a = (S * Tc * J - c.q0) / k;
        auto T = [&](double x) { return Tc + a * x - J * J * x * x / (2 * k * sigma); };
        const Run r = leg(c.I, c.q0, 2, c.upright, c.axi, false, c.joule);
        QVERIFY2(r.error.isEmpty(), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.what), r.error)));
        // Each round of the two, the heat solved with the currents' J held:
        // they agree in three (with a Heat Source of ec.Qrh instead of its
        // Joule heating, J of T as it is, in 16).
        int rounds = 0;
        for (const QString& line : r.solution->log) rounds += line.contains(QLatin1String(", iteration ")) ? 1 : 0;
        QVERIFY2(rounds <= (c.joule ? 3 : 30), qPrintable(QStringLiteral("%1: %2 rounds").arg(QLatin1String(c.what)).arg(rounds)));
        // The heat in two Newton steps a round, T S J and J·E linear in T
        // with J held: its Jacobian with their derivatives (without the
        // Peltier flux's or the Joule heat's, 8 steps in 3 rounds - the same
        // T at last). (A Heat Source of ec.Qrh: J·E with J's Seebeck part
        // read as it is, of ∇T - 9 steps.)
        int solves = 0;
        for (const QString& line : r.solution->log) {
            if (!c.joule) break;
            static const QRegularExpression steps(QStringLiteral("Newton converged in (\\d+) steps"));
            const QRegularExpressionMatch m = steps.match(line);
            if (!m.hasMatch()) continue;
            ++solves;
            QVERIFY2(m.captured(1).toInt() <= 2, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.what), line)));
        }
        QVERIFY2(!c.joule || solves >= rounds, qPrintable(QStringLiteral("%1: %2 Newton solves in %3 rounds").arg(QLatin1String(c.what)).arg(solves).arg(rounds)));
        auto point = [&](double x) { return c.upright || c.axi ? QPointF(0.25, x * 1e3) : QPointF(x * 1e3, 0.5); };
        for (const double x : {0.0, 0.5e-3, 1e-3, 1.5e-3}) {
            const double got = at(r, QStringLiteral("T"), point(x));
            QVERIFY2(std::abs(got - T(x)) < 1e-7 * Th,
                     qPrintable(QStringLiteral("%1: T %2 K at %3 mm, against %4").arg(QLatin1String(c.what)).arg(got, 0, 'g', 12).arg(x * 1e3).arg(T(x), 0, 'g', 12)));
        }
        const double got = global(r, QStringLiteral("ec.V_1"));
        QVERIFY2(std::abs(got - V) < 1e-7 * std::abs(S * Th) + 1e-9 * std::abs(V),
                 qPrintable(QStringLiteral("%1: V %2 against %3").arg(QLatin1String(c.what)).arg(got, 0, 'g', 12).arg(V, 0, 'g', 12)));
        // The current: the terminal's, and J along it, its Seebeck part in.
        QVERIFY(std::abs(at(r, c.upright || c.axi ? QStringLiteral("ec.Jy") : QStringLiteral("ec.Jx"), point(1e-3)) - J) < 1e-6 * (std::abs(J) + 1e3));
        // The power fed it, I V, its current's J·E in all - ec.P, and the
        // Joule heat the heat transfer is given (ht.P: with the heat fed
        // its cold end).
        if (c.I != 0) {
            QVERIFY2(std::abs(global(r, QStringLiteral("ec.P")) / (c.I * V) - 1) < 1e-6,
                     qPrintable(QStringLiteral("%1: ec.P %2 against I V %3").arg(QLatin1String(c.what)).arg(global(r, QStringLiteral("ec.P"))).arg(c.I * V)));
            QVERIFY2(std::abs(global(r, QStringLiteral("ht.P")) / (c.I * V + Q) - 1) < 1e-6,
                     qPrintable(QStringLiteral("%1: ht.P %2 against I V + Q %3").arg(QLatin1String(c.what)).arg(global(r, QStringLiteral("ht.P"))).arg(c.I * V + Q)));
            // The heat its current carries at the middle, S T J.
            QVERIFY(std::abs(at(r, c.upright || c.axi ? QStringLiteral("ht.qPy") : QStringLiteral("ht.qPx"), point(1e-3)) / (S * T(1e-3) * J) - 1) < 1e-6);
        } else {
            // Open: no current, the Seebeck voltage of its ends' difference.
            QVERIFY(std::abs(global(r, QStringLiteral("ec.P"))) < 1e-12);
            QVERIFY(std::abs(at(r, QStringLiteral("ec.Jsx"), point(1e-3)) - S * sigma * c.q0 / k) < 1e-6 * S * sigma * c.q0 / k);
        }
    }
    // In time, from 300 K: its cold end cooling to the steady Tc (L² ρ Cp
    // / k 3 s).
    {
        const double S = 2e-4, A = 1e-6, R = L / (sigma * A), K = k * A / L, Q = 5000 * A;
        const double Tc = (Q + 0.5 * R + K * Th) / (S + K);
        const Run r = leg(1, 5000, 2, false, false, true);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& ts = *r.solution;
        QCOMPARE(ts.snapshotCount(), 7);
        double before = Th + 1e-9;
        for (int i = 1; i < ts.snapshotCount(); ++i) {
            ts.select(i);
            const double t = evaluateAt(ts, Locator(*ts.meshPtr()), QStringLiteral("T"), {0, 0.5}, nullptr).value_or(NAN);
            // (Its steps' error, 1e-5 of a step's change: 3e-5 K under the
            // steady Tc at 16 s, on it at 32.)
            QVERIFY2(t <= before + 1e-4, qPrintable(QStringLiteral("Tc %1 after %2").arg(t).arg(before)));
            before = t;
        }
        QVERIFY2(std::abs(before - Tc) < 1e-3, qPrintable(QStringLiteral("in time: Tc %1 after 32 s against %2").arg(before, 0, 'g', 10).arg(Tc, 0, 'g', 10)));
    }
    // Linear elements: nearer as they are finer.
    {
        const double S = 2e-4, A = 1e-6, R = L / (sigma * A), K = k * A / L, Q = 5000 * A;
        const double Tc = (Q + 0.5 * R + K * Th) / (S + K);
        const double got = at(leg(1, 5000, 1), QStringLiteral("T"), {0, 0.5});
        QVERIFY2(std::abs(got - Tc) < 0.05, qPrintable(QStringLiteral("linear: Tc %1 against %2").arg(got).arg(Tc)));
    }

    // A p-type leg on an n-type one, their materials' S, σ and k: at the
    // junction the Peltier heat (S2 - S1) T J. Each half a parabola, the
    // flux on through the junction: Tc and the junction's Tj from those.
    {
        const Run r = run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]",
          "geometry": [{"type": "rectangle", "name": "p", "size": ["1", "1"]}, {"type": "rectangle", "name": "n", "position": ["1", "0"], "size": ["1", "1"]}],
          "materials": [{"material": "Bismuth telluride (p-type)", "selection": {"only": ["p"]}},
                        {"material": "Bismuth telluride (n-type)", "selection": {"only": ["n"]}}],
          "physics": [{"type": "currents", "tag": "ec", "features": [
                         {"type": "terminal", "name": "1", "drive": "current", "I0": "1.5[A]", "selection": {"of": ["p"], "side": "left"}},
                         {"type": "ground", "selection": {"of": ["n"], "side": "right"}},
                         {"type": "thermoelectric", "selection": {"all": true}}]},
                      {"type": "heat", "tag": "ht", "features": [
                         {"type": "temperature", "T0": "300[K]", "selection": {"of": ["n"], "side": "right"}},
                         {"type": "flux", "kind": "general", "q0": "2000[W/m^2]", "selection": {"of": ["p"], "side": "left"}}]}],
          "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.25"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary", "tolerance": "1e-10", "maxiter": "200"}]}]})json")
                                      .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double h = 1e-3, J = 1.5e6, q0 = 2000, S1 = 200e-6, s1 = 1.0e5, k1 = 1.4, S2 = -180e-6, s2 = 1.1e5, k2 = 1.5;
        const double b1 = J * J / (2 * k1 * s1), b2 = J * J / (2 * k2 * s2);
        // The flux's jump at the junction, as Tc is: linear in it.
        auto tj = [&](double tc) { return tc + h * (S1 * J * tc - q0) / k1 - b1 * h * h; };
        auto jump = [&](double tc) {
            const double Tj = tj(tc), a1 = (S1 * J * tc - q0) / k1, a2 = (Th - Tj + b2 * h * h) / h;
            return (-k1 * (a1 - 2 * b1 * h) + S1 * J * Tj) - (-k2 * a2 + S2 * J * Tj);
        };
        const double Tc = -jump(0) / (jump(1) - jump(0)), Tj = tj(Tc);
        const double V = J * 1e-6 * (h / (s1 * 1e-6) + h / (s2 * 1e-6)) + S1 * (Tj - Tc) + S2 * (Th - Tj);
        const double gc = at(r, QStringLiteral("T"), {0, 0.5}), gj = at(r, QStringLiteral("T"), {1, 0.5});
        QVERIFY2(std::abs(gc - Tc) < 1e-7 * Th && std::abs(gj - Tj) < 1e-7 * Th,
                 qPrintable(QStringLiteral("Tc %1, Tj %2 against %3, %4").arg(gc, 0, 'g', 12).arg(gj, 0, 'g', 12).arg(Tc, 0, 'g', 12).arg(Tj, 0, 'g', 12)));
        QVERIFY2(std::abs(global(r, QStringLiteral("ec.V_1")) - V) < 1e-7 * std::abs(V),
                 qPrintable(QStringLiteral("V %1 against %2").arg(global(r, QStringLiteral("ec.V_1")), 0, 'g', 12).arg(V, 0, 'g', 12)));
    }

    {
        QFile f(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/peltier_cooler.qfem"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const Run r = run(modelOf(f.readAll(), f.fileName()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY2(r.study.stopped.isEmpty(), qPrintable(r.study.stopped));
        QCOMPARE(int(r.study.solutions.size()), 6);
        // The example: coldest at 3 A, as its description says, each
        // current's cold side near the textbook couple's - its legs alone,
        // their S, σ and k, the copper left out - and the power fed it I V.
        const double I[6] = {0.5, 1, 2, 3, 4, 5};
        const double Sc = 380e-6, Rc = 1.6e-3 / (1e5 * 1e-6) + 1.6e-3 / (1.1e5 * 1e-6), Kc = 2.9e-6 / 1.6e-3, Q = 0.01;
        std::vector<double> tc;
        for (int k = 0; k < 6; ++k) {
            const Solution& s = *r.study.solutions[std::size_t(k)];
            tc.push_back(evaluateAt(s, Locator(*s.meshPtr()), QStringLiteral("T"), {1.5, 2 - 1e-9}, nullptr).value_or(NAN));
            const double textbook = (Q + I[k] * I[k] * Rc / 2 + Kc * Th) / (Sc * I[k] + Kc);
            QVERIFY2(std::abs(tc.back() - textbook) < 0.03 * (Th - textbook),
                     qPrintable(QStringLiteral("at %1 A: Tc %2 against the textbook's %3").arg(I[k]).arg(tc.back()).arg(textbook)));
            const double V = s.global(QStringLiteral("ec.V_1")).value_or(NAN), P = s.global(QStringLiteral("ec.P")).value_or(NAN);
            QVERIFY(std::abs(P / (I[k] * V) - 1) < 1e-6);
        }
        for (int k = 0; k < 6; ++k)
            if (k != 3) QVERIFY(tc[3] < tc[std::size_t(k)]);
        QVERIFY2(std::abs(tc[3] - 234.6) < 0.1 && std::abs(tc[5] - 253) < 0.5, qPrintable(QStringLiteral("Tc %1 at 3 A, %2 at 5 A").arg(tc[3]).arg(tc[5])));
    }
    // Driven by a voltage: solved in turn, the change falls by the loop
    // gain (S/R)(I R - S Tc)/(S I + K) a round - its sign alternating, 0.61
    // at S 2e-4, 0.91 at 2.4e-4 - and past 1 grows: refused, not kept.
    {
        auto driven = [](double S, int maxiter = 50, double tolerance = 1e-6, const QString& step = QString()) {
            return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]",
              "geometry": [{"type": "rectangle", "name": "leg", "size": ["2", "1"]}],
              "physics": [{"type": "currents", "tag": "ec", "features": [
                             {"type": "conservation", "source": "user", "sigma": "1e5[S/m]", "selection": {"all": true}},
                             {"type": "terminal", "name": "1", "V0": "0.01[V]", "selection": {"of": ["leg"], "side": "left"}},
                             {"type": "ground", "selection": {"of": ["leg"], "side": "right"}},
                             {"type": "thermoelectric", "source": "user", "S": "%1[V/K]", "selection": {"all": true}}]},
                          {"type": "heat", "tag": "ht", "features": [
                             {"type": "solid", "source": "user", "k": "1.5[W/(m*K)]", "rho": "7000[kg/m^3]", "Cp": "160[J/(kg*K)]", "selection": {"all": true}},
                             {"type": "init", "T0": "300[K]", "selection": {"all": true}},
                             {"type": "temperature", "T0": "300[K]", "selection": {"of": ["leg"], "side": "right"}},
                             {"type": "flux", "kind": "general", "q0": "5000[W/m^2]", "selection": {"of": ["leg"], "side": "left"}}]}],
              "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.25"}]}}],
              "studies": [{"type": "study", "steps": [%2]}]})json")
                                     .arg(S, 0, 'g', 17)
                                     .arg(step.isEmpty() ? QStringLiteral(R"({"type": "stationary", "maxiter": "%1", "tolerance": "%2"})")
                                                               .arg(maxiter)
                                                               .arg(tolerance, 0, 'g', 17)
                                                         : step)
                                     .toUtf8()));
        };
        auto rounds = [](const Run& r) {
            int n = 0;
            for (const QString& line : r.solution->log) n += line.contains(QLatin1String(", iteration ")) ? 1 : 0;
            return n;
        };
        // Its current, as a leg's: V = I R + S (Th - Tc), Tc as above.
        auto current = [&](double S) {
            const double A = 1e-6, R = L / (sigma * A), K = k * A / L, Q = 5000 * A;
            double lo = 0, hi = 1;
            for (int i = 0; i < 200; ++i) {
                const double I = 0.5 * (lo + hi), Tc = (Q + 0.5 * I * I * R + K * Th) / (S * I + K);
                (I * R + S * (Th - Tc) > 0.01 ? hi : lo) = I;
            }
            return 0.5 * (lo + hi);
        };
        const Run fine = driven(2e-4);
        QVERIFY2(fine.error.isEmpty() && fine.study.warnings.isEmpty(), qPrintable(fine.error + fine.study.warnings.join(QLatin1String("; "))));
        QVERIFY2(rounds(fine) <= 30, qPrintable(QString::number(rounds(fine))));
        QVERIFY2(std::abs(global(fine, QStringLiteral("ec.I_1")) / current(2e-4) - 1) < 1e-4,
                 qPrintable(QStringLiteral("I %1 against %2").arg(global(fine, QStringLiteral("ec.I_1"))).arg(current(2e-4))));
        // In time, at a step where its rounds run away: that step taken
        // again, smaller (as one not converged is).
        {
            const Run r = driven(2.8e-4, 50, 1e-6, QStringLiteral(R"({"type": "transient", "times": "0, 0.01"})"));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const QStringList taken = r.solution->log.filter(QLatin1String("taken again with a smaller one"));
            QVERIFY2(taken.size() == 1 && !taken[0].contains(QLatin1String(" 0 taken again")), qPrintable(taken.join(QLatin1String("; "))));
        }
        // Another physics run away - a heat transfer alone, k falling as
        // T⁻³, by Picard's iterations: refused, said as its own (not "the
        // coupled physics ... solved in turn"), a thermoelectric's way out
        // not said - nor beside a currents whose Thermoelectric Effect is
        // off, a currents off whose effect is on, or one the step does not
        // solve.
        {
            auto heatAway = [](const QString& currents, const QString& steps) {
                return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
                  "geometry": [{"type": "rectangle", "name": "r", "size": ["2", "1"]}],
                  "physics": [{"type": "heat", "tag": "ht", "features": [
                                 {"type": "solid", "source": "user", "k": "1[W/(m*K)]*(300[K]/T)^3", "selection": {"all": true}},
                                 {"type": "source", "Q0": "1e8[W/m^3]", "selection": {"all": true}},
                                 {"type": "temperature", "T0": "300[K]", "selection": {"of": ["r"], "side": "right"}}]}%1]}],
                  "studies": [{"type": "study", "steps": [%2]}]})json")
                                       .arg(currents, steps.isEmpty() ? QStringLiteral(R"({"type": "stationary", "nonlinear": "picard"})") : steps)
                                       .toUtf8()));
            };
            auto currents = [](bool on, bool effect) {
                return QStringLiteral(R"(, {"type": "currents", "tag": "ec", "enabled": %1, "features": [
                    {"type": "conservation", "source": "user", "sigma": "1e5[S/m]", "selection": {"all": true}},
                    {"type": "ground", "selection": {"of": ["r"], "side": "right"}},
                    {"type": "thermoelectric", "enabled": %2, "source": "user", "S": "2e-4[V/K]", "selection": {"all": true}}]})")
                    .arg(on ? QStringLiteral("true") : QStringLiteral("false"), effect ? QStringLiteral("true") : QStringLiteral("false"));
            };
            const Run alone = heatAway(QString(), QString());
            QVERIFY2(alone.error.contains(QLatin1String("Heat Transfer in Solids did not converge - it ran away: by Picard's iterations"))
                         && !alone.error.contains(QLatin1String("thermoelectric")),
                     qPrintable(alone.error));
            for (const auto& [what, h] : {std::pair{"its effect off", heatAway(currents(true, false), QString())},
                                          std::pair{"the currents off", heatAway(currents(false, true), QString())},
                                          std::pair{"the currents solved in a step before",
                                                    heatAway(currents(true, true), QStringLiteral(R"({"type": "stationary", "physics": ["ec"]},
                                                        {"type": "stationary", "nonlinear": "picard", "physics": ["ht"]})"))}}) {
                QVERIFY2(h.error.contains(QLatin1String("ran away")) && !h.error.contains(QLatin1String("thermoelectric")),
                         qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(what), h.error)));
            }
            // (Its currents solved in no step: refused, said - it threw.)
            const Run unsolved = heatAway(currents(true, true), QStringLiteral(R"({"type": "stationary", "nonlinear": "picard", "physics": ["ht"]})"));
            QVERIFY2(unsolved.error.contains(QLatin1String("is ec's, not solved")), qPrintable(unsolved.error));
        }
        // In a step in frequency, the leg at rest at each: refused alike.
        {
            const Run r = driven(2.8e-4, 50, 1e-6, QStringLiteral(R"({"type": "frequency", "frequencies": "1[kHz]"})"));
            QVERIFY2(r.error.contains(QLatin1String("ran away")) && r.error.contains(QLatin1String("drive it by a current")), qPrintable(r.error));
        }
        // Asked for more than its rounding gives: its change at last
        // wandering between 5e-15 and 3e-14 - its rounding's, not grown:
        // kept with its warning.
        const Run tight = driven(2e-4, 80, 1e-17);
        QVERIFY2(tight.error.isEmpty(), qPrintable(tight.error));
        QVERIFY2(tight.study.warnings.join(QLatin1String("; ")).contains(QLatin1String("did not converge")), qPrintable(tight.study.warnings.join(QLatin1String("; "))));
        // Slow, its change still falling: kept, said.
        const Run slow = driven(2.4e-4);
        QVERIFY2(slow.error.isEmpty(), qPrintable(slow.error));
        QVERIFY2(slow.study.warnings.join(QLatin1String("; ")).contains(QLatin1String("did not converge")), qPrintable(slow.study.warnings.join(QLatin1String("; "))));
        // (Given longer, its heat at last not finite - said as the runaway's,
        // not only that.)
        const Run longer = driven(3.2e-4, 400);
        QVERIFY2(longer.error.contains(QLatin1String("ran away")) && longer.error.contains(QLatin1String("not finite")), qPrintable(longer.error));
        for (const double S : {2.8e-4, 3.2e-4}) {
            const Run away = driven(S);
            QVERIFY2(away.error.contains(QLatin1String("ran away")) && away.error.contains(QLatin1String("drive it by a current")),
                     qPrintable(QStringLiteral("S %1: %2 (warnings: %3)").arg(S).arg(away.error, away.study.warnings.join(QLatin1String("; ")))));
            // (Its currents and its heat solved in turn: said as theirs, not
            // as one physics' by Picard's iterations.)
            QVERIFY2(away.error.contains(QLatin1String("the coupled physics did not converge - they ran away: solved in turn, their change grew"))
                         && !away.error.contains(QLatin1String("Picard")),
                     qPrintable(QStringLiteral("S %1: %2").arg(S).arg(away.error)));
        }
    }
    // Refused: its Joule heat given twice; a material without S.
    {
        auto refused = [](const QString& heat, const QString& material) {
            return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
              "geometry": [{"type": "rectangle", "name": "leg", "size": ["2", "1"]}],
              "materials": [{"label": "m", "sigma": "1e5[S/m]", "k": "1.5[W/(m*K)]"%2, "selection": {"all": true}}],
              "physics": [{"type": "currents", "tag": "ec", "features": [
                             {"type": "terminal", "name": "1", "V0": "0.01[V]", "selection": {"of": ["leg"], "side": "left"}},
                             {"type": "ground", "selection": {"of": ["leg"], "side": "right"}},
                             {"type": "thermoelectric", "selection": {"all": true}}]},
                          {"type": "heat", "tag": "ht", "features": [
                             {"type": "temperature", "T0": "300[K]", "selection": {"of": ["leg"], "side": "right"}}%1]}]}],
              "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                     .arg(heat, material)
                                     .toUtf8()));
        };
        const Run twice = refused(QStringLiteral(R"(, {"type": "source", "Q0": "ec.Qrh", "selection": {"all": true}})"), QStringLiteral(R"(, "S": "2e-4[V/K]")"));
        QVERIFY2(twice.error.contains(QLatin1String("twice")), qPrintable(twice.error));
        const Run noS = refused(QString(), QString());
        QVERIFY2(noS.error.contains(QLatin1String("Seebeck")), qPrintable(noS.error));
        QVERIFY2(refused(QString(), QStringLiteral(R"(, "S": "2e-4[V/K]")")).error.isEmpty(), "with S, not refused");
        // (Another heat source beside its Joule heating: not the same heat.)
        const Run other = refused(QStringLiteral(R"(, {"type": "source", "Q0": "1e5[W/m^3]", "selection": {"all": true}})"), QStringLiteral(R"(, "S": "2e-4[V/K]")"));
        QVERIFY2(other.error.isEmpty(), qPrintable(other.error));
    }
    // Refused: a heat transfer not there; a domain of it outside the heat
    // transfer, whose heat its current carries.
    {
        auto outside = [](const QString& heat, const QString& heatSelection) {
            return run(modelOf(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm",
              "geometry": [{"type": "rectangle", "name": "leg", "size": ["2", "1"]}, {"type": "rectangle", "name": "cap", "position": ["2", "0"], "size": ["1", "1"]}],
              "materials": [{"label": "m", "sigma": "1e5[S/m]", "k": "1.5[W/(m*K)]", "S": "2e-4[V/K]", "selection": {"all": true}}],
              "physics": [{"type": "currents", "tag": "ec", "features": [
                             {"type": "terminal", "name": "1", "drive": "current", "I0": "1[A]", "selection": {"of": ["leg"], "side": "left"}},
                             {"type": "ground", "selection": {"of": ["cap"], "side": "right"}},
                             {"type": "thermoelectric", %1 "selection": {"all": true}}]},
                          {"type": "heat", "tag": "ht", %2 "features": [
                             {"type": "temperature", "T0": "300[K]", "selection": {"of": ["leg"], "side": "left"}}]}]}],
              "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                     .arg(heat, heatSelection)
                                     .toUtf8()));
        };
        QVERIFY2(outside(QString(), QString()).error.isEmpty(), qPrintable(outside(QString(), QString()).error));
        const Run none = outside(QStringLiteral(R"("heat": ["hx"],)"), QString());
        QVERIFY2(none.error.contains(QLatin1String("there is no heat transfer hx")), qPrintable(none.error));
        const Run part = outside(QString(), QStringLiteral(R"("selection": {"only": ["leg"]},)"));
        QVERIFY2(part.error.contains(QLatin1String("domain 2 is not in")), qPrintable(part.error));
    }
    // The plane's and the axis's alone.
    {
        const NodeKind* te = nodeKind(QStringLiteral("currents/thermoelectric"));
        QVERIFY(te && (te->spaces & Spaces::TwoD) == Spaces::TwoD && !(te->spaces & Spaces::ThreeD));
    }
}

void TestFemPhysics::coupledRunaway()
{
    // The rule a coupled solve is refused by, its rounds' relative changes
    // (the first round's first): grown from their least, not falling.
    using detail::ranAway;
    // Falling, however slowly: kept.
    QVERIFY(!ranAway({1, 0.5, 0.48, 0.46, 0.44, 0.42, 0.40}, 1e-6, false));
    // Grown from its least: refused; with fewer than six rounds, not yet.
    QVERIFY(ranAway({1, 0.01, 0.03, 0.05, 0.1, 0.2, 0.4}, 1e-6, false));
    QVERIFY(!ranAway({1, 0.01, 0.05, 0.1, 0.2}, 1e-6, false));
    // Grown to a swing between two states, its change the same each round.
    QVERIFY(ranAway({1, 0.01, 0.3, 0.3, 0.3, 0.3, 0.3}, 1e-6, false));
    // Swinging from its second round, never grown: kept (not converged,
    // said as such by the step), not refused.
    QVERIFY(!ranAway({1, 0.3, 0.3, 0.3, 0.3, 0.3, 0.3}, 1e-6, false));
    QVERIFY(!ranAway({1, 0.3, 0.29, 0.3, 0.29, 0.3, 0.29}, 1e-6, false));
    // Grown and then falling again, each round less than the one before:
    // kept, as falling.
    QVERIFY(!ranAway({1, 0.01, 0.1, 0.6, 0.5, 0.4, 0.3, 0.2, 0.1}, 1e-6, false));
    // Its least the rounds' after the first (the first's from where it
    // started).
    QVERIFY(!ranAway({0.001, 0.1, 0.15, 0.12, 0.16, 0.13, 0.14}, 1e-6, false));
    // At its rounding: wandering above twice its least, but not above
    // 1e-6, nor ten times the tolerance.
    QVERIFY(!ranAway({1, 1e-9, 5e-9, 3e-9, 6e-9, 4e-9, 7e-9}, 1e-12, false));
    QVERIFY(!ranAway({1, 1e-5, 5e-5, 3e-5, 6e-5, 4e-5, 7e-5}, 1e-5, false));
    QVERIFY(ranAway({1, 1e-5, 5e-5, 3e-5, 6e-5, 4e-5, 7e-5}, 1e-6, false));
    // A solve failing after two rounds grown.
    QVERIFY(ranAway({1, 0.01, 0.05, 0.1}, 1e-6, true));
    QVERIFY(!ranAway({1, 0.01, 0.015, 0.05}, 1e-6, true));
}

void TestFemPhysics::solidInTime()
{
    // The bar of solidHarmonic (steel, 100 x 5 mm, ν 0: a rod), its inertia
    // in time. Held at rest under 100 N at its end and let go at t = 0: its
    // end's displacement a triangle wave, U0 (1 - c t/L) to t = 2L/c (c =
    // √(E/ρ), U0 = F L/(E A)) - its energy all kinetic at L/c, the implicit
    // midpoint rule keeping W + Wk. With a mass damping αdM every mode loses
    // its energy as exp(-αdM t): after a period 4L/c, its energy that of
    // the start. Driven by F0 sin ωt with a stiffness damping βdK, once the
    // start has died away, the frequency domain's response; at rest at each
    // time where its inertia is not taken; without a density, refused.
    using cd = std::complex<double>;
    const double E = 200e9, rho = 7850, L = 0.1, A = 0.005 * 0.001, F0 = 100;
    const double c = std::sqrt(E / rho), U0 = F0 * L / (E * A), T = 4 * L / c;
    auto bar = [](const QString& load, const QString& extra, const QString& step, const QString& time = QStringLiteral("dynamic"),
                  const QString& density = QStringLiteral(R"x(, "rho": "7850[kg/m^3]")x")) {
        return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "bar", "size": ["100", "5"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0"%5, "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "time": "%4", "features": [
              {"type": "roller", "selection": {"of": ["bar"], "side": "left"}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}},
              {"type": "load", "Fx": "%1/(5[mm]*1[mm])", "selection": {"of": ["bar"], "side": "right"}}%2]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "1"}]}}],
          "studies": [{"type": "study", "steps": [%3]}]})json")
            .arg(load, extra, step, time, density)
            .toUtf8();
    };
    const QString let = QStringLiteral("if(t > 0[s], 0[N], 100[N])");
    auto times = [&](std::initializer_list<double> fractions) {
        QStringList out;
        for (double f : fractions) out << QStringLiteral("%1[s]").arg(f * T, 0, 'g', 17);
        return out.join(QLatin1String(", "));
    };
    // Let go, by the implicit midpoint rule: no damping of its own.
    {
        const Run r = run(modelOf(bar(let, QString(), QStringLiteral(R"x({"type": "transient", "times": "%1", "method": "midpoint", "stepping": "fixed",
            "dt": "%2[s]"})x").arg(times({0, 0.125, 0.25, 0.375, 0.625, 1})).arg(T / 1600, 0, 'g', 17))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 6);
        s.select(0);
        const double W0 = global(r, QStringLiteral("solid.W"));
        QVERIFY2(std::abs(at(r, QStringLiteral("solid.u"), {100, 2.5}) / U0 - 1) < 1e-3, qPrintable(QString::number(at(r, QStringLiteral("solid.u"), {100, 2.5}))));
        QVERIFY(std::abs(W0 / (0.5 * F0 * U0) - 1) < 1e-3);
        QCOMPARE(global(r, QStringLiteral("solid.Wk")), 0.0);
        double worst = 0, drift = 0;
        for (int k = 1; k < s.snapshotCount(); ++k) {
            s.select(k);
            const double tau = s.snapshotTime(k) / T;   // in periods
            const double phase = 4 * tau - 4 * std::floor(tau);   // in L/c, 0 to 4
            const double exact = phase <= 2 ? 1 - phase : phase - 3;
            const double u = at(r, QStringLiteral("solid.u"), {100, 2.5}) / U0;
            const double W = global(r, QStringLiteral("solid.W")), Wk = global(r, QStringLiteral("solid.Wk"));
            qInfo("let go: t = %.3f T, end %.4f U0 (exactly %.4f), W %.4f Wk %.4f of W0", tau, u, exact, W / W0, Wk / W0);
            worst = std::max(worst, std::abs(u - exact));
            drift = std::max(drift, std::abs((W + Wk) / W0 - 1));
            if (std::abs(tau - 0.25) < 1e-9) QVERIFY2(Wk / W0 > 0.97, qPrintable(QString::number(Wk / W0)));
            // Where it is held: -F0 till the wave let go comes back at L/c,
            // then +F0 to 3L/c.
            if (std::abs(tau - 0.125) < 1e-9 || std::abs(tau - 0.375) < 1e-9) {
                const double R = global(r, QStringLiteral("solid.Rx")), expected = tau < 0.25 ? -F0 : F0;
                qInfo("let go: t = %.3f T, the reaction %.3f N (exactly %.0f N)", tau, R, expected);
                QVERIFY2(std::abs(R - expected) < 0.03 * F0, qPrintable(QString::number(R)));
            }
        }
        qInfo("let go: the end within %.2e of U0 of the triangle wave, W + Wk within %.2e of W0", worst, drift);
        QVERIFY2(worst < 0.02, qPrintable(QString::number(worst)));
        QVERIFY2(drift < 1e-6, qPrintable(QString::number(drift)));
    }
    // A mass damping: its energy after a period exp(-αdM T) of the start's.
    {
        const double alpha = 2000;
        const Run r = run(modelOf(bar(let, QStringLiteral(R"x(, {"type": "damping", "kind": "rayleigh", "alphadM": "2000[1/s]", "selection": {"all": true}})x"),
                                      QStringLiteral(R"x({"type": "transient", "times": "%1", "method": "midpoint", "stepping": "fixed", "dt": "%2[s]"})x")
                                          .arg(times({0, 1}))
                                          .arg(T / 1600, 0, 'g', 17))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 2);
        s.select(0);
        const double E0 = global(r, QStringLiteral("solid.W")) + global(r, QStringLiteral("solid.Wk"));
        s.select(1);
        const double E1 = global(r, QStringLiteral("solid.W")) + global(r, QStringLiteral("solid.Wk"));
        qInfo("mass damping: energy after a period %.5f of the start's, exp(-αdM T) %.5f", E1 / E0, std::exp(-alpha * T));
        QVERIFY2(std::abs(E1 / E0 - std::exp(-alpha * T)) < 2e-3, qPrintable(QString::number(E1 / E0)));
    }
    // Driven at 5 kHz with a stiffness damping: as in the frequency domain.
    {
        const QString damping = QStringLiteral(R"x(, {"type": "damping", "kind": "rayleigh", "betadK": "1e-5[s]", "selection": {"all": true}})x");
        const Run f = run(modelOf(bar(QStringLiteral("100[N]"), damping, QStringLiteral(R"x({"type": "frequency", "frequencies": "5[kHz]"})x"))));
        QVERIFY2(f.error.isEmpty(), qPrintable(f.error));
        const cd x(at(f, QStringLiteral("solid.u"), {100, 2.5}), at(f, QStringLiteral("solid.u_im"), {100, 2.5}));
        const Run t = run(modelOf(bar(QStringLiteral("100[N]*sin(2*pi*5[kHz]*t)"), damping,
                                      QStringLiteral(R"x({"type": "transient", "times": "range(0, 20[us], 0.5[ms])", "stepping": "fixed", "dt": "0.5[us]"})x"))));
        QVERIFY2(t.error.isEmpty(), qPrintable(t.error));
        Solution& s = *t.solution;
        QCOMPARE(s.snapshotCount(), 26);
        double worst = 0;
        for (int k = 15; k < s.snapshotCount(); ++k) {
            s.select(k);
            const double tt = s.snapshotTime(k), w = 2 * M_PI * 5e3;
            worst = std::max(worst, std::abs(at(t, QStringLiteral("solid.u"), {100, 2.5}) - (x.real() * std::sin(w * tt) + x.imag() * std::cos(w * tt))) / std::abs(x));
        }
        qInfo("stiffness damping at 5 kHz: in time within %.2e of the amplitude %.4e m", worst, std::abs(x));
        QVERIFY2(worst < 5e-3, qPrintable(QString::number(worst)));
        // (Driven by a body load of t the same: its loads of each time.)
        const QString body = damping + QStringLiteral(R"x(, {"type": "bodyload", "fx": "%1[N/m^3]", "fy": "0[N/m^3]", "selection": {"all": true}})x");
        const Run fb = run(modelOf(bar(QStringLiteral("0[N]"), body.arg(QStringLiteral("2e8")), QStringLiteral(R"x({"type": "frequency", "frequencies": "5[kHz]"})x"))));
        QVERIFY2(fb.error.isEmpty(), qPrintable(fb.error));
        const cd xb(at(fb, QStringLiteral("solid.u"), {100, 2.5}), at(fb, QStringLiteral("solid.u_im"), {100, 2.5}));
        const Run tb = run(modelOf(bar(QStringLiteral("0[N]"), body.arg(QStringLiteral("2e8*sin(2*pi*5[kHz]*t)")),
                                       QStringLiteral(R"x({"type": "transient", "times": "range(0, 20[us], 0.5[ms])", "stepping": "fixed", "dt": "0.5[us]"})x"))));
        QVERIFY2(tb.error.isEmpty(), qPrintable(tb.error));
        double worstBody = 0;
        for (int k = 15; k < tb.solution->snapshotCount(); ++k) {
            tb.solution->select(k);
            const double tt = tb.solution->snapshotTime(k), w = 2 * M_PI * 5e3;
            worstBody = std::max(worstBody, std::abs(at(tb, QStringLiteral("solid.u"), {100, 2.5}) - (xb.real() * std::sin(w * tt) + xb.imag() * std::cos(w * tt))) / std::abs(xb));
        }
        qInfo("a body load of t at 5 kHz: in time within %.2e of the amplitude %.4e m", worstBody, std::abs(xb));
        QVERIFY2(worstBody < 5e-3, qPrintable(QString::number(worstBody)));
        // Its velocity there the displacement's rate: ω times it, a quarter
        // period on.
        s.select(25);
        const double tt = s.snapshotTime(25), w = 2 * M_PI * 5e3;
        const double rate = w * (x.real() * std::cos(w * tt) - x.imag() * std::sin(w * tt));
        QVERIFY2(std::abs(at(t, QStringLiteral("solid.ut"), {100, 2.5}) - rate) < 1e-2 * w * std::abs(x),
                 qPrintable(QStringLiteral("%1 against %2").arg(at(t, QStringLiteral("solid.ut"), {100, 2.5})).arg(rate)));
    }
    // Its held end moved, u0 = U (1 - cos ωt) at 200 Hz, a mass damping
    // αdM (4000/s) taking the start's ringing away: the support's force
    // -E A k tan(kL) û0 of the drive's phasor û0 = -U, k² = (ω² - jωαdM)/c²
    // - the bar's inertia and damping, its held row's share (half an
    // element's mass) in it too.
    {
        const QByteArray json = R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "bar", "size": ["100", "5"]}],
            "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0", "rho": "7850[kg/m^3]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "time": "dynamic", "features": [
              {"type": "displacement", "x": true, "y": false, "u0": "10[um]*(1 - cos(2*pi*200[Hz]*t))", "selection": {"of": ["bar"], "side": "left"}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}},
              {"type": "damping", "kind": "rayleigh", "alphadM": "4000[1/s]", "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "1"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 1.25[ms], 5[ms])", "stepping": "fixed", "dt": "5[us]"}]}]})json";
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 5);
        const double w = 2 * M_PI * 200;
        const cd k = std::sqrt(cd(w * w, -w * 4000)) / c, phasor = -E * A * k * std::tan(k * L) * cd(-10e-6, 0);
        const double amplitude = std::abs(phasor);
        double worst = 0;
        for (int i = 3; i < s.snapshotCount(); ++i) {
            s.select(i);
            const double R = global(r, QStringLiteral("solid.Rx")), expected = (phasor * std::exp(cd(0, w * s.snapshotTime(i)))).real();
            qInfo("held end moved: t = %.2f ms, the reaction %.6f N (exactly %.6f N)", s.snapshotTime(i) * 1e3, R, expected);
            worst = std::max(worst, std::abs(R - expected) / amplitude);
        }
        // (Within 2e-5 of it; without the held row's inertia 9e-4 off.)
        QVERIFY2(worst < 2e-4, qPrintable(QString::number(worst)));
    }
    // Its inertia not taken: at rest at each time, let go at once.
    {
        const Run r = run(modelOf(bar(let, QString(), QStringLiteral(R"x({"type": "transient", "times": "0, 1[us]"})x"), QStringLiteral("static"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        r.solution->select(1);
        QVERIFY(std::abs(at(r, QStringLiteral("solid.u"), {100, 2.5})) < 1e-12 * U0);
        QVERIFY(!r.solution->global(QStringLiteral("solid.Wk")).has_value());
        const Run none = run(modelOf(bar(let, QString(), QStringLiteral(R"x({"type": "transient", "times": "0, 1[us]"})x"), QStringLiteral("dynamic"),
                                         QString())));
        QVERIFY2(none.error.contains(QLatin1String("no density rho")) && none.error.contains(QLatin1String("inertia")), qPrintable(none.error));
        // A loss factor: the frequency domain's, said to be left out.
        const Run loss = run(modelOf(bar(let, QStringLiteral(R"x(, {"type": "damping", "kind": "loss", "eta": "0.02", "selection": {"all": true}})x"),
                                         QStringLiteral(R"x({"type": "transient", "times": "0, 1[us]"})x"))));
        QVERIFY2(loss.error.isEmpty(), qPrintable(loss.error));
        QVERIFY2(!loss.solution->log.filter(QStringLiteral("loss factor η is the frequency domain's - left out in time")).isEmpty(),
                 qPrintable(loss.solution->log.join(QLatin1Char('\n'))));
    }
}

void TestFemPhysics::solidMassNeeded()
{
    // No density: an Eigenfrequency step says which domain needs one; a free
    // solid at rest is still said to be held nowhere.
    const QByteArray json = R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
        {"type": "rectangle", "name": "beam", "size": ["10", "2"]}],
        "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "selection": {"all": true}}],
        "physics": [{"type": "solid", "tag": "solid", "features": [%1]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "%2"}]}]})json";
    const Run eig = run(modelOf(QString::fromUtf8(json).arg(QStringLiteral(R"({"type": "fixed", "selection": {"of": ["beam"], "side": "left"}})"),
                                                             QStringLiteral("eigenfrequency")).toUtf8()));
    QVERIFY2(eig.error.contains(QLatin1String("domain 1 (beam) has no density rho")), qPrintable(eig.error));
    const Run free = run(modelOf(QString::fromUtf8(json).arg(QString(), QStringLiteral("stationary")).toUtf8()));
    QVERIFY2(free.error.contains(QLatin1String("nothing holds the solid")), qPrintable(free.error));
    // What it takes is offered in the plane and about the axis: a density,
    // a Damping, what an Eigenfrequency step searches about.
    const NodeKind* damping = nodeKind(QStringLiteral("solid/damping"));
    QVERIFY(damping && (damping->spaces & Spaces::TwoD) == Spaces::TwoD);
    const PropertyDef* rho = nodeKind(QStringLiteral("solid/elastic"))->property(QStringLiteral("rho"));
    QVERIFY(rho && (rho->spaces & Spaces::TwoD) == Spaces::TwoD);
    const PropertyDef* fshift = nodeKind(QStringLiteral("eigenfrequency"))->property(QStringLiteral("fshift"));
    QVERIFY(fshift && (fshift->spaces & Spaces::TwoD) == Spaces::TwoD);
}

void TestFemPhysics::thickCylinder()
{
    // About the axis: a long cylinder, 10 to 20 mm, 100 MPa inside, held
    // along z (plane strain): u(r) = (1+ν) p a²/(E (b²-a²)) ((1-2ν) r + b²/r),
    // σθ(a) = p (b² + a²)/(b² - a²).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
        {"type": "rectangle", "name": "wall", "position": ["10", "0"], "size": ["10", "4"]}],
        "materials": [{"label": "steel", "E": "200[GPa]", "nu": "0.3", "selection": {"all": true}}],
        "physics": [{"type": "solid", "tag": "solid", "features": [
          {"type": "roller", "selection": {"of": ["wall"], "side": "bottom"}},
          {"type": "roller", "selection": {"of": ["wall"], "side": "top"}},
          {"type": "load", "kind": "pressure", "p": "100[MPa]", "selection": {"of": ["wall"], "side": "left"}}]}],
        "mesh": {"size": "fine"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY(r.solution->axisymmetric());
    const double E = 200e9, nu = 0.3, p = 100e6, a = 0.01, b = 0.02;
    for (double radius : {0.01, 0.015, 0.02}) {
        const double exact = (1 + nu) * p * a * a / (E * (b * b - a * a)) * ((1 - 2 * nu) * radius + b * b / radius);
        const double got = at(r, QStringLiteral("solid.u"), {radius * 1000, 2});
        QVERIFY2(std::abs(got - exact) / exact < 1e-4, qPrintable(QStringLiteral("r %1: %2, exactly %3").arg(radius).arg(got).arg(exact)));
    }
    const double hoop = at(r, QStringLiteral("solid.sphi"), {10, 2});
    const double exactHoop = p * (b * b + a * a) / (b * b - a * a);
    QVERIFY2(std::abs(hoop - exactHoop) / exactHoop < 5e-3, qPrintable(QStringLiteral("%1, exactly %2").arg(hoop).arg(exactHoop)));
    // r is x about the axis.
    QVERIFY(std::abs(at(r, QStringLiteral("r"), {15, 2}) - 0.015) < 1e-12);
}

void TestFemPhysics::thermalExpansion()
{
    // 100 K warmer, α 1e-5: free, it grows α ΔT L and is not stressed; held
    // between two walls (plane stress), σx = -E α ΔT.
    for (const bool held : {false, true}) {
        const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "thickness": "1[mm]", "geometry": [
            {"type": "rectangle", "name": "bar", "size": ["20", "5"]}],
            "materials": [{"label": "m", "E": "100[GPa]", "nu": "0.25", "alpha": "1e-5[1/K]", "selection": {"all": true}}],
            "physics": [{"type": "solid", "tag": "solid", "model": "planestress", "features": [
              {"type": "elastic", "default": true, "thermal": true, "T": "393.15[K]", "selection": {"all": true}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "left"}},
              {"type": "roller", "selection": {"of": ["bar"], "side": "bottom"}}%1]}],
            "mesh": {"size": "coarse"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                    .arg(held ? QString::fromUtf8(R"json(, {"type": "roller", "selection": {"of": ["bar"], "side": "right"}})json") : QString())
                                    .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        if (!held) {
            QVERIFY(std::abs(at(r, QStringLiteral("solid.u"), {20, 2.5}) - 1e-5 * 100 * 0.02) < 1e-12);
            QVERIFY(std::abs(at(r, QStringLiteral("solid.v"), {20, 5}) - 1e-5 * 100 * 0.005) < 1e-12);
            QVERIFY(at(r, QStringLiteral("solid.mises"), {10, 2.5}) < 1e-3);
        } else {
            const double sx = at(r, QStringLiteral("solid.sx"), {10, 2.5});
            QVERIFY2(std::abs(sx + 100e9 * 1e-5 * 100) < 1e-3, qPrintable(QString::number(sx)));
            QVERIFY(std::abs(at(r, QStringLiteral("solid.sy"), {10, 2.5})) < 1e-3);
        }
    }
}

void TestFemPhysics::sphericalCapacitor()
{
    // About the axis, a sphere of 1 mm in one of 2 mm: C = 4πε0 ab/(b-a).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [
        {"type": "circle", "name": "outer", "radius": "2", "sector": "180", "rotation": "-90"},
        {"type": "circle", "name": "inner", "radius": "1", "sector": "180", "rotation": "-90"},
        {"type": "difference", "name": "gap", "input": ["outer"], "tools": ["inner"], "keep": true}],
        "materials": [{"label": "air", "material": "Air", "selection": {"all": true}}],
        "physics": [{"type": "electrostatics", "tag": "es", "selection": {"only": ["gap"]}, "features": [
          {"type": "terminal", "name": "1", "V0": "1[V]", "selection": {"between": [["gap"], ["inner"]]}},
          {"type": "ground", "selection": {"of": ["outer"], "except": {"box": [-0.001, -3, 0.001, 3]}}}]}],
        "mesh": {"size": "fine"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double exact = 4 * M_PI * Eps0 * 1e-3 * 2e-3 / 1e-3;
    const double got = global(r, QStringLiteral("es.C11"));
    qInfo("sphere: C = %.8e F, exactly %.8e (%.2e)", got, exact, std::abs(got - exact) / exact);
    QVERIFY2(std::abs(got - exact) / exact < 1e-3, qPrintable(QStringLiteral("%1, exactly %2").arg(got).arg(exact)));
    // Its energy integrated round the axis: half C V².
    Node integral;
    integral.type = QStringLiteral("integral");
    integral.props.insert(QStringLiteral("expression"), QStringLiteral("es.We"));
    integral.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
    const DerivedResult d = evaluateDerived(*r.solution, integral);
    QVERIFY2(d.error.isEmpty() && d.values.size() == 1, qPrintable(d.error));
    QVERIFY2(std::abs(d.values[0].value - 0.5 * got) / (0.5 * got) < 2e-3, qPrintable(QString::number(d.values[0].value)));
}

// A sweep's points solved at once (its "parallel"): the same solutions, in
// the sweep's order, each its own mesh where the geometry changes - one for
// all where it does not; its time the whole sweep's. A semiconductor's
// points, each from the one before, one after another - said.
// A part of the model no value is set in - a box touching none of the
// grounded one, a conductor floating alone there: refused, said which (an
// Eigen's LDLT had said it solved: -2.9e12 V there); the same grounded, a
// floating conductor where a ground is, and a convective flux, solved.
void TestFemPhysics::aPartLeftFloating()
{
    auto twoBoxes = [](const QString& physics, const QString& features) {
        return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm",
            "geometry": [{"type": "rectangle", "name": "a", "size": ["10", "10"]},
                         {"type": "rectangle", "name": "b", "position": ["12", "0"], "size": ["10", "10"]},
                         {"type": "circle", "name": "blob", "center": ["17", "5"], "radius": "1"}, {"type": "form union"}],
            "materials": [{"label": "m", "epsilonr": "4", "k": "1[W/(m*K)]", "selection": {"all": true}}],
            "physics": [{"type": "%1", "tag": "p", "features": [%2]}],
            "mesh": {"size": "coarse"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(physics, features)
            .toUtf8();
    };
    const QString charge = QStringLiteral(R"({"type": "spacecharge", "rho": "1e-6[C/m^3]", "selection": {"only": ["blob"]}})");
    const QString groundA = QStringLiteral(R"({"type": "ground", "selection": {"of": ["a"]}})");
    const Run floating = run(modelOf(twoBoxes(QStringLiteral("electrostatics"), charge + QLatin1Char(',') + groundA)));
    QVERIFY2(floating.error.contains(QStringLiteral("touch no set potential")) && floating.error.contains(QStringLiteral("(b)"))
                 && floating.error.contains(QStringLiteral("(blob)")) && floating.error.contains(QStringLiteral("left floating"))
                 && !floating.error.contains(QStringLiteral("(a)")),
             qPrintable(floating.error));
    // (Nothing set anywhere: said as before.)
    const Run none = run(modelOf(twoBoxes(QStringLiteral("electrostatics"), charge)));
    QVERIFY2(none.error.contains(QStringLiteral("no potential is set")), qPrintable(none.error));
    // Both grounded: solved, the charge's potential above nought.
    const Run grounded = run(modelOf(twoBoxes(QStringLiteral("electrostatics"),
                                              charge + QLatin1Char(',') + QStringLiteral(R"({"type": "ground", "selection": {"exterior": true}})"))));
    QVERIFY2(grounded.error.isEmpty(), qPrintable(grounded.error));
    QVERIFY(at(grounded, QStringLiteral("V"), QPointF(17, 5)) > 0);
    // A floating conductor (its charge given) in the grounded box: solved;
    // alone in the other: refused.
    const QString floatingWire = QStringLiteral(R"({"type": "floating", "Q0": "1e-12[C]", "selection": {"of": ["blob"]}})");
    // (b grounded, its conductor floating: fine - a alone said)
    const Run withGround = run(modelOf(twoBoxes(QStringLiteral("electrostatics"),
                                                floatingWire + QLatin1Char(',') + QStringLiteral(R"({"type": "ground", "selection": {"of": ["b"]}})"))));
    QVERIFY2(withGround.error.contains(QStringLiteral("domain 1 (a) touches no set potential")), qPrintable(withGround.error));
    const Run aloneInB = run(modelOf(twoBoxes(QStringLiteral("electrostatics"), floatingWire + QLatin1Char(',') + groundA)));
    QVERIFY2(aloneInB.error.contains(QStringLiteral("touch no set potential")), qPrintable(aloneInB.error));
    const Run conductorGrounded = run(modelOf(twoBoxes(QStringLiteral("electrostatics"),
                                                       floatingWire + QLatin1Char(',') + QStringLiteral(R"({"type": "ground", "selection": {"exterior": true}})"))));
    QVERIFY2(conductorGrounded.error.isEmpty(), qPrintable(conductorGrounded.error));
    // Heat: a source in the box no temperature reaches - refused; let it
    // lose heat by convection there and it is solved.
    const QString source = QStringLiteral(R"({"type": "source", "Q0": "1e5[W/m^3]", "selection": {"only": ["blob"]}})");
    const QString tempA = QStringLiteral(R"({"type": "temperature", "T0": "300[K]", "selection": {"of": ["a"]}})");
    const Run hot = run(modelOf(twoBoxes(QStringLiteral("heat"), source + QLatin1Char(',') + tempA)));
    QVERIFY2(hot.error.contains(QStringLiteral("touch no set temperature and lose no heat")), qPrintable(hot.error));
    const Run cooled = run(modelOf(twoBoxes(QStringLiteral("heat"),
                                            source + QLatin1Char(',') + tempA + QLatin1Char(',')
                                                + QStringLiteral(R"({"type": "flux", "kind": "convective", "h": "10[W/(m^2*K)]", "selection": {"of": ["b"], "side": "top"}})"))));
    QVERIFY2(cooled.error.isEmpty(), qPrintable(cooled.error));
    QVERIFY(at(cooled, QStringLiteral("T"), QPointF(17, 5)) > 293.15);
}

// A sweep's points at once, each on its own thread, each compiling its
// material's conductivity: a sum of 190 terms, compiled by recursion - on
// std::thread's 512 kB of macOS a stack overflow under the sanitizers (a
// frame of 5 kB a level). Its threads have a
// main thread's 8 MB.
void TestFemPhysics::aSweepsPointsAtOnceCompileDeepExpressions()
{
    const QByteArray json = QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "L", "expression": "10[mm]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bar", "size": ["L", "1"]}],
        "materials": [{"label": "m", "sigma": "1e6[S/m]*(%1)", "selection": {"all": true}}],
        "physics": [{"type": "currents", "tag": "ec", "features": [
          {"type": "terminal", "name": "1", "V0": "1[V]", "selection": {"of": ["bar"], "side": "left"}},
          {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["L", "10, 20", "mm"]], "parallel": 2}, {"type": "stationary"}]}]})json")
                                .arg(QStringLiteral("0+").repeated(189) + QLatin1Char('1'))
                                .toUtf8();
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QCOMPARE(int(r.study.solutions.size()), 2);
    // G = σ w t / L, the bar 1 mm wide, a metre deep (2D).
    QVERIFY(std::abs(r.study.solutions[0]->global(QStringLiteral("ec.G11")).value_or(NAN) - 1e6 * 1e-3 / 10e-3) < 1);
    QVERIFY(std::abs(r.study.solutions[1]->global(QStringLiteral("ec.G11")).value_or(NAN) - 1e6 * 1e-3 / 20e-3) < 1);
    QCOMPARE(r.study.solutions[1]->atOnce, 2);
}

void TestFemPhysics::sweepPointsAtOnce()
{
    const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "L", "expression": "10[mm]"}, {"name": "s", "expression": "1e6[S/m]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bar", "size": ["L", "1"]}],
        "materials": [{"label": "m", "sigma": "s", "selection": {"all": true}}],
        "physics": [{"type": "currents", "tag": "ec", "features": [
          {"type": "terminal", "name": "1", "V0": "1[V]", "selection": {"of": ["bar"], "side": "left"}},
          {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["L", "10, 15, 20, 25, 30, 40", "mm"]] %1}, {"type": "stationary"}]}]})json";
    const Run one = run(modelOf(QString::fromUtf8(json).arg(QString()).toUtf8()));
    const Run four = run(modelOf(QString::fromUtf8(json).arg(QStringLiteral(R"(, "parallel": 4)")).toUtf8()));
    QVERIFY2(one.error.isEmpty() && four.error.isEmpty(), qPrintable(one.error + four.error));
    QCOMPARE(int(four.study.solutions.size()), 6);
    for (std::size_t i = 0; i < 6; ++i) {
        const Solution &a = *one.study.solutions[i], &b = *four.study.solutions[i];
        QCOMPARE(b.label, a.label);
        QCOMPARE(b.sweptValues, a.sweptValues);
        QVERIFY(b.global(QStringLiteral("ec.G11")).value_or(NAN) == a.global(QStringLiteral("ec.G11")).value_or(NAN));
        QCOMPARE(b.atOnce, 4);
        QCOMPARE(a.atOnce, 1);
        QVERIFY(b.sweepSeconds > 0);
    }
    QVERIFY(four.study.solutions[0]->meshPtr() != four.study.solutions[1]->meshPtr());
    // The conductivity swept, three at once: one mesh for all.
    QByteArray other = QString::fromUtf8(json).arg(QStringLiteral(R"(, "parallel": 3)")).toUtf8();
    other.replace(R"json([["L", "10, 15, 20, 25, 30, 40", "mm"]])json", R"json([["s", "range(1e6, 1e6, 3e6)", "S/m"]])json");
    const Run kept = run(modelOf(other));
    QVERIFY2(kept.error.isEmpty(), qPrintable(kept.error));
    QCOMPARE(int(kept.study.solutions.size()), 3);
    QVERIFY(kept.study.solutions[0]->meshPtr() == kept.study.solutions[2]->meshPtr());
    QVERIFY(std::abs(kept.study.solutions[2]->global(QStringLiteral("ec.G11")).value_or(NAN) / 3e5 - 1) < 1e-9);   // (σ A / L, per metre of thickness)
    // A semiconductor's points: one after another, said.
    const QByteArray semi = R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "Va", "expression": "0[V]"}],
      "components": [{"unit": "um", "geometry": [{"type": "rectangle", "name": "p", "size": ["1", "1"]}, {"type": "rectangle", "name": "n", "position": ["1", "0"], "size": ["1", "1"]}],
        "materials": [{"material": "Silicon", "selection": {"all": true}}],
        "physics": [{"type": "semiconductor", "tag": "semi", "features": [
          {"type": "doping", "dopant": "acceptor", "N0": "1e17[1/cm^3]", "selection": {"only": ["p"]}},
          {"type": "doping", "dopant": "donor", "N0": "1e17[1/cm^3]", "selection": {"only": ["n"]}},
          {"type": "ohmic", "name": "a", "V0": "Va", "selection": {"of": ["p"], "side": "left"}},
          {"type": "ohmic", "name": "k", "V0": "0[V]", "selection": {"of": ["n"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.1"}}],
      "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["Va", "0.1, 0.2", "V"]], "parallel": 2}, {"type": "stationary"}]}]})json";
    const Run walked = run(modelOf(semi));
    QVERIFY2(walked.error.isEmpty(), qPrintable(walked.error));
    QCOMPARE(int(walked.study.solutions.size()), 2);
    QCOMPARE(walked.study.solutions[1]->atOnce, 1);
    QVERIFY2(walked.study.log.join(QLatin1Char(' ')).contains(QLatin1String("one point after another - Semiconductor starts from the point before")),
             qPrintable(walked.study.log.join(QLatin1Char('\n'))));
}

void TestFemPhysics::sweeps()
{
    // A bar's length swept (the geometry made again), then its conductivity
    // (the mesh kept): R = L / (σ A).
    const QByteArray json = R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "L", "expression": "10[mm]"}, {"name": "s", "expression": "1e6[S/m]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bar", "size": ["L", "1"]}],
        "materials": [{"label": "m", "sigma": "s", "selection": {"all": true}}],
        "physics": [{"type": "currents", "tag": "ec", "features": [
          {"type": "terminal", "name": "1", "V0": "1[V]", "selection": {"of": ["bar"], "side": "left"}},
          {"type": "ground", "selection": {"of": ["bar"], "side": "right"}}]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "sweep", "parameters": [["L", "10, 20, 40", "mm"]]}, {"type": "stationary"}]}]})json";
    Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QCOMPARE(int(r.study.solutions.size()), 3);
    QCOMPARE(r.study.swept, QStringList{QStringLiteral("L")});
    const double lengths[] = {0.01, 0.02, 0.04};
    for (int i = 0; i < 3; ++i) {
        const Solution& s = *r.study.solutions[std::size_t(i)];
        const double R = 1 / s.global(QStringLiteral("ec.G11")).value_or(NAN);
        const double exact = lengths[i] / (1e6 * 1e-3 * 1.0);   // per metre of thickness
        QVERIFY2(std::abs(R - exact) / exact < 1e-9, qPrintable(QStringLiteral("%1: %2, exactly %3").arg(s.label).arg(R).arg(exact)));
        QCOMPARE(s.sweptValues.value(QStringLiteral("L")), lengths[i]);
    }
    QCOMPARE(r.study.solutions[0]->label, QStringLiteral("L = 10 mm"));
    QVERIFY(r.study.solutions[0]->meshPtr() != r.study.solutions[1]->meshPtr());
    // The conductivity swept: one mesh for all.
    QByteArray other = json;
    other.replace(R"json([["L", "10, 20, 40", "mm"]])json", R"json([["s", "range(1e6, 1e6, 3e6)", "S/m"]])json");
    r = run(modelOf(other));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QCOMPARE(int(r.study.solutions.size()), 3);
    QVERIFY(r.study.solutions[0]->meshPtr() == r.study.solutions[2]->meshPtr());
    // Two parameters, every combination: 3 x 2.
    other = json;
    other.replace(R"json([["L", "10, 20, 40", "mm"]])json", R"json([["L", "10, 20, 40", "mm"], ["s", "1e6, 2e6", "S/m"]])json");
    r = run(modelOf(other));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QCOMPARE(int(r.study.solutions.size()), 6);
    QCOMPARE(r.study.solutions[1]->label, QStringLiteral("L = 10 mm, s = 2 MS/m"));
    // Its instances, for results.
    SolutionSet set{r.study.solutions, r.study.swept};
    QCOMPARE(int(instances(set, true).size()), 6);
    const std::vector<Instance> one = instances(set, false, 2);
    QCOMPARE(int(one.size()), 1);
    QCOMPARE(one[0].point, 1);
    // Values close: each point named apart - as many figures as tell them
    // apart (21.542937, 21.543037, 21.543137 were each "21.54": one name for
    // three points, the update check of 8bd5709).
    other = json;
    other.replace(R"json([["L", "10, 20, 40", "mm"]])json", R"json([["L", "21.542937, 21.543037, 21.543137", "mm"]])json");
    r = run(modelOf(other));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QCOMPARE(r.study.solutions[0]->label, QStringLiteral("L = 21.5429 mm"));
    QCOMPARE(r.study.solutions[2]->label, QStringLiteral("L = 21.5431 mm"));
    QVERIFY(r.study.solutions[1]->label != r.study.solutions[0]->label && r.study.solutions[1]->label != r.study.solutions[2]->label);
    // A unit missing for a parameter that has one: said.
    other = json;
    other.replace(R"json([["L", "10, 20, 40", "mm"]])json", R"json([["L", "10, 20", ""]])json");
    r = run(modelOf(other));
    QVERIFY(r.error.contains(QLatin1String("give its values a unit")));
}

void TestFemPhysics::cutLines()
{
    const Run r = run(modelOf(slab(QString::fromUtf8(R"json({"type": "transient", "times": "0, 20, 40"})json"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    SolutionSet set{{r.solution}, {}};
    const std::vector<Instance> all = instances(set, true);
    QCOMPARE(int(all.size()), 3);
    QCOMPARE(all[1].label, QStringLiteral("t = 20 s"));
    const Locator locator(*r.mesh);
    const double rate = std::pow(M_PI / (2 * 0.01), 2) * 1e-6;
    for (const Instance& in : all) {
        Solution* s = select(set, in);
        QVERIFY(s);
        const LineData line = lineData(*s, locator, QStringLiteral("T"), {0, 1}, {10, 1}, 11);
        QVERIFY2(line.error.isEmpty(), qPrintable(line.error));
        QCOMPARE(int(line.values.size()), 11);
        QVERIFY(std::abs(line.along.back() - 0.01) < 1e-15);
        for (int i = 0; i < 11; ++i) {
            const double x = 0.001 * i;
            const double exact = 300 + 10 * std::sin(M_PI * x / 0.02) * std::exp(-rate * in.time);
            QVERIFY2(std::abs(line.values[std::size_t(i)] - exact) < 2e-2, qPrintable(QStringLiteral("t %1, x %2").arg(in.time).arg(x)));
        }
    }
    // Outside the domains: no value.
    const LineData out = lineData(*r.solution, locator, QStringLiteral("T"), {-5, 1}, {5, 1}, 3);
    QVERIFY(std::isnan(out.values[0]) && std::isfinite(out.values[2]));
}

void TestFemPhysics::dxfImport()
{
    // A closed polyline (a 10 x 5 rectangle, its right side bulged out into a
    // half circle), a circle in it, three lines making a triangle, a spline;
    // in millimetres ($INSUNITS 4).
    const QByteArray dxf = "0\nSECTION\n2\nHEADER\n9\n$INSUNITS\n70\n4\n0\nENDSEC\n"
                           "0\nSECTION\n2\nENTITIES\n"
                           "0\nLWPOLYLINE\n8\nouter\n90\n4\n70\n1\n10\n0\n20\n0\n10\n10\n20\n0\n42\n1\n10\n10\n20\n5\n10\n0\n20\n5\n"
                           "0\nCIRCLE\n8\nouter\n10\n3\n20\n2.5\n40\n1\n"
                           "0\nLINE\n8\ntri\n10\n20\n20\n0\n11\n24\n21\n0\n"
                           "0\nLINE\n8\ntri\n10\n20\n20\n3\n11\n24\n21\n0\n"
                           "0\nLINE\n8\ntri\n10\n20\n20\n0\n11\n20\n21\n3\n"
                           "0\nTEXT\n8\ntri\n1\nhello\n"
                           "0\nENDSEC\n0\nEOF\n";
    ImportedDrawing d = readDxf(dxf);
    QVERIFY2(d.error.isEmpty(), qPrintable(d.error));
    QCOMPARE(d.unit, 1e-3);
    QCOMPARE(int(d.paths.size()), 3);
    int closed = 0;
    for (const ImportedPath& p : d.paths) closed += p.closed ? 1 : 0;
    QCOMPARE(closed, 3);
    QVERIFY(d.warnings.join(QLatin1Char(' ')).contains(QLatin1String("TEXT")));
    // A layer alone.
    d = readDxf(dxf, {QStringLiteral("tri")});
    QCOMPARE(int(d.paths.size()), 1);
    QCOMPARE(int(d.paths[0].curves.size()), 3);
    // Not a DXF.
    QVERIFY(!readDxf("hello\nworld\n").error.isEmpty());
}

void TestFemPhysics::svgImport()
{
    // 20 x 10 mm (the viewBox in mm): a rectangle with rounded corners, a
    // circle, a path of a Bézier and an arc, a hidden one.
    const QByteArray svg = R"json(<svg xmlns="http://www.w3.org/2000/svg" width="20mm" height="10mm" viewBox="0 0 20 10">
      <rect x="1" y="1" width="8" height="6" rx="1"/>
      <g transform="translate(15, 5)"><circle cx="0" cy="0" r="2"/></g>
      <path d="M 10 9 C 11 8, 12 8, 13 9 A 1.5 1.5 0 0 1 10 9 Z"/>
      <rect x="0" y="0" width="1" height="1" style="display:none"/>
      <text x="0" y="0">label</text>
    </svg>)json";
    const ImportedDrawing d = readSvg(svg);
    QVERIFY2(d.error.isEmpty(), qPrintable(d.error));
    QVERIFY(std::abs(d.unit - 1e-3) < 1e-15);
    QCOMPARE(int(d.paths.size()), 3);
    for (const ImportedPath& p : d.paths) QVERIFY(p.closed);
    // y turned up: the circle about (15, -5).
    bool found = false;
    for (const ImportedPath& p : d.paths)
        for (const Curve& c : p.curves)
            if (c.kind == Curve::Arc && std::abs(c.c.x() - 15) < 1e-12 && std::abs(c.c.y() + 5) < 1e-12) found = true;
    QVERIFY(found);
    QVERIFY(d.warnings.join(QLatin1Char(' ')).contains(QLatin1String("text")));
}

void TestFemPhysics::importedGeometry()
{
    // The drawings as an Import feature: domains, a hole, areas.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        QFile f(dir.filePath(QStringLiteral("plate.svg")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(R"json(<svg xmlns="http://www.w3.org/2000/svg" width="10mm" height="5mm" viewBox="0 0 10 5">
                  <rect x="0" y="0" width="10" height="5"/><circle cx="5" cy="2.5" r="1"/></svg>)json");
    }
    const QString file = dir.filePath(QStringLiteral("plate.qfem"));
    Model m = modelOf(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
        {"type": "import", "name": "plate", "file": "plate.svg"}],
        "materials": [{"label": "m", "k": "1", "selection": {"all": true}}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "temperature", "T0": "300[K]", "selection": {"exterior": true}},
          {"type": "source", "Q0": "1e6[W/m^3]", "selection": {"all": true}}]}],
        "mesh": {"size": "normal"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json",
                      file);
    std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
    GeometryBuild g = buildGeometry(m, *ps);
    QVERIFY2(g.ok(), qPrintable(QStringList(g.errors.values()).join(QLatin1String("; "))));
    QCOMPARE(int(g.topology->domains.size()), 1);   // the circle a hole
    QVERIFY(std::abs(g.topology->domains[0].area - (50 - M_PI)) < 1e-3);
    QCOMPARE(g.files, QStringList{QFileInfo(dir.filePath(QStringLiteral("plate.svg"))).absoluteFilePath()});
    // Solids only where asked: curves alone make no domain.
    m.geometry().children[0].props.insert(QStringLiteral("curves"), QStringLiteral("curves"));
    g = buildGeometry(m, *ps);
    QVERIFY(!g.ok() || g.topology->domains.empty());
    // Scaled and moved; a DXF the same way.
    {
        QFile f(dir.filePath(QStringLiteral("shape.dxf")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("0\nSECTION\n2\nENTITIES\n0\nLWPOLYLINE\n90\n4\n70\n1\n10\n0\n20\n0\n10\n4\n20\n0\n10\n4\n20\n2\n10\n0\n20\n2\n0\nENDSEC\n0\nEOF\n");
    }
    m.geometry().children[0].props.insert(QStringLiteral("file"), QStringLiteral("shape.dxf"));
    m.geometry().children[0].props.insert(QStringLiteral("curves"), QStringLiteral("solids"));
    m.geometry().children[0].props.insert(QStringLiteral("scale"), QStringLiteral("2"));
    m.geometry().children[0].props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("1"), QStringLiteral("1")});
    g = buildGeometry(m, *ps);
    QVERIFY2(g.ok(), qPrintable(QStringList(g.errors.values()).join(QLatin1String("; "))));
    QVERIFY(std::abs(g.topology->domains[0].area - 32) < 1e-9);
    QVERIFY(std::abs(g.topology->bounds.left() - 1) < 1e-9);
    // A file missing: said.
    m.geometry().children[0].props.insert(QStringLiteral("file"), QStringLiteral("none.dxf"));
    g = buildGeometry(m, *ps);
    QVERIFY(!g.ok());
    QVERIFY(g.errors.value(g.failedAt).contains(QLatin1String("cannot be read")));
    Q_UNUSED(slowBuild);
}

void TestFemPhysics::theExamples()
{
    // Each of phase 2's examples, solved as it comes, against what it says.
    const QString dir = QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/");
    auto load = [&](const QString& name) {
        QFile f(dir + name);
        if (!f.open(QIODevice::ReadOnly)) qFatal("no example %s", qPrintable(name));
        return modelOf(f.readAll(), dir + name);
    };
    {
        // The heater: hotter at each output time, a minute's 31 of them.
        const Run r = run(load(QStringLiteral("heater_transient.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(r.solution->snapshotCount(), 31);
        double last = 0;
        for (int k = 0; k < r.solution->snapshotCount(); ++k) {
            r.solution->select(k);
            const double tmax = global(r, QStringLiteral("ht.Tmax"));
            QVERIFY2(tmax >= last - 1e-9, qPrintable(QStringLiteral("t %1: %2 after %3").arg(r.solution->snapshotTime(k)).arg(tmax).arg(last)));
            last = tmax;
        }
        qInfo("heater: %.2f °C after a minute (%s)", last - 273.15, qPrintable(r.solution->log.join(QLatin1String("; "))));
        QVERIFY(last - 273.15 > 25 && last - 273.15 < 200);
    }
    {
        // The bimetal: Timoshenko's tip, within a few per cent (plane stress
        // is no beam) - down: the aluminium on top grows more.
        const Run r = run(load(QStringLiteral("bimetal_strip.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double n = 70.0 / 170, dAlpha = 23e-6 - 2.6e-6, h = 1e-3, L = 0.02;
        const double kappa = 24 * dAlpha * 100 / (h * (12 + (1 + n) * (1 + 1 / n)));
        const double exact = kappa * L * L / 2;
        const double tip = -at(r, QStringLiteral("solid.v"), {20, 0.5});
        qInfo("bimetal: tip %.4f mm, Timoshenko %.4f mm", tip * 1e3, exact * 1e3);
        QVERIFY2(std::abs(tip - exact) / exact < 0.05, qPrintable(QStringLiteral("%1, Timoshenko %2").arg(tip).arg(exact)));
    }
    {
        // The via: its liner's 2πε0εr H / ln(r2/r1), and somewhat more.
        const Run r = run(load(QStringLiteral("tsv_axisymmetric.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double liner = 2 * M_PI * Eps0 * 3.9 * 50e-6 / std::log(5.5 / 5);
        const double c = global(r, QStringLiteral("es.C11"));
        qInfo("via: %.2f fF, the liner alone %.2f fF", c * 1e15, liner * 1e15);
        QVERIFY2(c > liner && c < 1.5 * liner, qPrintable(QString::number(c)));
    }
    {
        // The sweep: nine widths, Z0 falling as the strip widens; 3 mm, 50 Ω.
        const Run r = run(load(QStringLiteral("microstrip_sweep.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.study.solutions.size()), 9);
        const Node* lp = r.solution->model().find(QStringLiteral("lp1"));
        QVERIFY(lp);
        double previous = INFINITY;
        for (const auto& s : r.study.solutions) {
            const DerivedResult d = evaluateDerived(*s, *lp);
            QVERIFY2(d.error.isEmpty(), qPrintable(d.error));
            double z0 = NAN;
            for (const DerivedValue& v : d.values)
                if (v.name == QLatin1String("Z0")) z0 = v.value;
            QVERIFY2(z0 < previous, qPrintable(s->label));
            previous = z0;
            if (s->label == QLatin1String("w = 3 mm")) QVERIFY2(std::abs(z0 - 50.3) < 0.5, qPrintable(QString::number(z0)));
        }
    }
    {
        // The heat sink, drawn: radiation by Newton's method.
        const Run r = run(load(QStringLiteral("heatsink_import.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.mesh->topology->domains.size()), 2);
        const double tmax = global(r, QStringLiteral("ht.Tmax")) - 273.15;
        qInfo("heat sink: %.1f °C at most, Rth %.3f K/W", tmax, global(r, QStringLiteral("ht.Rth")));
        QVERIFY(tmax > 30 && tmax < 150);
        QVERIFY(r.solution->log.join(QLatin1Char(' ')).contains(QLatin1String("Newton converged")));
    }
    {
        // The disk in water: one system of the three at each frequency; the
        // power it takes ½ G V², the sound it sends out less (its loss), most
        // of it about the thickness mode; its conductance there at most.
        const Run r = run(load(QStringLiteral("piezo_disk_in_water.qfem")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 25);
        QVERIFY2(s.log.join(QLatin1Char('\n')).contains(QLatin1String("with es, acpr")), qPrintable(s.log.join(QLatin1Char('\n'))));
        double gmax = 0, fpeak = 0, best = 0;
        for (int i = 0; i < s.snapshotCount(); ++i) {
            s.select(i);
            const double f = s.snapshotFrequency(i), g = global(r, QStringLiteral("es.Y_1")), b = global(r, QStringLiteral("es.Y_1_im"));
            const double pin = 0.5 * g, pout = global(r, QStringLiteral("acpr.Pout"));
            qInfo("disk in water at %.3f MHz: Y %.4e%+.4ej S, %.4e W in, %.4e W out", f / 1e6, g, b, pin, pout);
            QVERIFY2(g > 0 && pout > 0 && pout < pin, qPrintable(QStringLiteral("at %1 Hz: G %2, Pout %3").arg(f).arg(g).arg(pout)));
            if (g > gmax) gmax = g, fpeak = f;
            best = std::max(best, pout / pin);
        }
        QVERIFY2(fpeak > 0.85e6 && fpeak < 1.3e6, qPrintable(QString::number(fpeak)));
        QVERIFY2(best > 0.5, qPrintable(QString::number(best)));
    }
}

QTEST_GUILESS_MAIN(TestFemPhysics)
#include "test_fem_physics.moc"
