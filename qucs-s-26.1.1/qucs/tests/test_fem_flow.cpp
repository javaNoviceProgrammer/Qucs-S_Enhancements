/*
 * test_fem_flow.cpp - laminar flow against what is known: Poiseuille's
 *                     channel and Hagen-Poiseuille's pipe (exact on
 *                     Taylor-Hood elements), a channel's flow started from
 *                     rest (its Fourier series), the lid-driven cavity at
 *                     Re 100 (Ghia, Ghia and Shin 1982), the flow past a
 *                     cylinder at Re 20 (Schäfer and Turek 1996), a fan's
 *                     operating point against a duct's resistance, and the
 *                     heat a developed channel flow carries from its walls
 *                     (Nusselt's 7.54); a diluted species carried, reacting
 *                     and spreading (Danckwerts' plug flow, Sherwood's
 *                     7.54, Taylor and Aris' dispersion, a turbulent pipe's
 *                     as its heat); a porous matrix's flow (Darcy's,
 *                     Forchheimer's and Ergun's drag, Brinkman's channel, a
 *                     bed beside a clear channel, its inertia and its
 *                     capacity)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_results.h"
#include "fem_sparse.h"

#include <QtTest>

#include <cmath>
#include <functional>

using namespace qucs_s::fem;

namespace {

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
    if (!v) {
        QStringList names;
        if (r.solution)
            for (const Variable& g : r.solution->globals()) names << g.name;
        qWarning("no global %s (%s)", qPrintable(name), qPrintable(names.join(QLatin1String(", "))));
    }
    return v ? *v : NAN;
}

bool near(double got, double want, double relative, double absolute = 0)
{
    return std::abs(got - want) <= relative * std::abs(want) + absolute;
}

QString says(double got, double want) { return QStringLiteral("%1, wanted %2").arg(got, 0, 'g', 8).arg(want, 0, 'g', 8); }

} // namespace

class TestFemFlow : public QObject
{
    Q_OBJECT

private slots:
    void poiseuilleChannel();
    void hagenPoiseuillePipe();
    void radialFlowBetweenDiscs();
    void halfChannelAtASlant();
    void startUpInTime();
    void aPressureInletsTotalPressure();
    void lidDrivenCavity();
    void itsInertiaBroughtInBySteps();
    void cylinderInAChannel();
    void fanAtTheIntake();
    void fanInTheDuct();
    void fanCurveOfPoints();
    void aThinWallShutsTheDuct();
    void aBaffleAndItsTip();
    void aBoxAWallCutsInTwo();
    void aClosedCanAboutItsAxis();
    void heatCarriedFromTheWalls();
    void aLayerTooThinToResolve();
    void aPulseCarriedDownstream();
    void aLayerJustResolved();
    void theExample();
    void turbulentChannelAgainstDean();
    void turbulentPipeAgainstBlasius();
    void turbulenceRefused();
    void whatComesAfterATurbulentFlow();
    void turbulentPipeHeated();
    void turbulentHeatRefused();
    void turbulentPipeThroughASolid();
    void turbulentHeatLowPrandtl();
    void turbulentWallHeldOverASolid();
    void turbulentChannelSlowAndTilted();
    void turbulentCouette();
    void aSlowLuTurnsToEigen();
    void speciesPlugFlowReaction();
    void speciesUpwindedAboutTheAxis();
    void speciesFromTheWalls();
    void speciesTaylorAris();
    void speciesTurbulentAsHeat();
    void speciesBoundaries();
    void speciesRefused();
    void porousBedPressureDrop();
    void porousBrinkmanChannel();
    void porousBesideAClearChannel();
    void porousSpinUp();
    void aForcePushesFromRest();
    void porousWallForce();
    void porousInertia();
    void porousTurned();
    void porousForchheimerNewton();
    void porousPressureInlet();
    void porousLikeAViscousFluid();
    void porousReadsItsPressure();
    void porousRefused();
};

void TestFemFlow::poiseuilleChannel()
{
    // A channel 20 x 2 mm of water at 0.01 m/s on average, its developed
    // parabola coming in: u = 1.5 U at the middle all along, the pressure
    // falling by 12 µ U L / H² - Taylor-Hood's quadratic velocity and linear
    // pressure exact. The walls carry what the pressure pushes.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "H", "expression": "2[mm]"}, {"name": "U", "expression": "0.01[m/s]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["20", "2"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "inlet", "U0": "6*U*y*(H-y)/H^2", "selection": {"of": ["duct"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.5"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double U = 0.01, H = 0.002, L = 0.02, mu = 1e-3;
    for (double x : {2.0, 10.0, 19.5}) {
        QVERIFY2(near(at(r, QStringLiteral("spf.u"), {x, 1}), 1.5 * U, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.u"), {x, 1}), 1.5 * U)));
        QVERIFY2(near(at(r, QStringLiteral("spf.u"), {x, 0.5}), 6 * U * 0.25 * 0.75, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.u"), {x, 0.5}), 6 * U * 0.1875)));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.v"), {x, 0.7})) < 1e-6 * U, qPrintable(QString::number(at(r, QStringLiteral("spf.v"), {x, 0.7}))));
    }
    const double drop = 12 * mu * U * L / (H * H);
    QVERIFY2(near(at(r, QStringLiteral("spf.p"), {0, 1}), drop, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.p"), {0, 1}), drop)));
    QVERIFY2(near(at(r, QStringLiteral("spf.p"), {10, 0.3}), drop / 2, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.p"), {10, 0.3}), drop / 2)));
    QVERIFY2(near(at(r, QStringLiteral("spf.px"), {7, 1.4}), -drop / L, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.px"), {7, 1.4}), -drop / L)));
    QVERIFY2(std::abs(at(r, QStringLiteral("spf.divu"), {7, 1.4})) < 1e-6 * U / H, qPrintable(QString::number(at(r, QStringLiteral("spf.divu"), {7, 1.4}))));
    QVERIFY2(near(at(r, QStringLiteral("spf.vort"), {7, 0}), -6 * U / H, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.vort"), {7, 0}), -6 * U / H)));
    // Through the inlet and the outlet alike: U H per metre of depth.
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_inl1")), U * H, 1e-9), qPrintable(says(global(r, QStringLiteral("spf.Q_inl1")), U * H)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), U * H, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), U * H)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Umax")), 1.5 * U, 1e-9), qPrintable(says(global(r, QStringLiteral("spf.Umax")), 1.5 * U)));
    // The walls' shear, downstream, balances the pressure on the section.
    QVERIFY2(near(global(r, QStringLiteral("spf.Fx_wall_spf")), drop * H, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Fx_wall_spf")), drop * H)));
    QVERIFY2(std::abs(global(r, QStringLiteral("spf.Fy_wall_spf"))) < 1e-6 * drop * H, qPrintable(QString::number(global(r, QStringLiteral("spf.Fy_wall_spf")))));
}

void TestFemFlow::hagenPoiseuillePipe()
{
    // A pipe of radius 1 mm and 10 mm long about its axis: u_z = 2 U (1 -
    // r²/R²) in, the pressure falling by 8 µ L U / R², Q = π R² U - the
    // axis free of any condition (u_r = 0 there by itself).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "R", "expression": "1[mm]"}, {"name": "U", "expression": "0.02[m/s]"}],
      "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [{"type": "rectangle", "name": "pipe", "size": ["1", "10"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "inlet", "U0": "2*U*(1-(x/R)^2)", "selection": {"of": ["pipe"], "side": "bottom"}},
          {"type": "outlet", "selection": {"of": ["pipe"], "side": "top"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double U = 0.02, R = 0.001, L = 0.01, mu = 1e-3;
    for (double z : {1.0, 5.0, 9.5}) {
        QVERIFY2(near(at(r, QStringLiteral("spf.v"), {0, z}), 2 * U, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.v"), {0, z}), 2 * U)));
        QVERIFY2(near(at(r, QStringLiteral("spf.v"), {0.5, z}), 1.5 * U, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.v"), {0.5, z}), 1.5 * U)));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.u"), {0.4, z})) < 1e-6 * U, qPrintable(QString::number(at(r, QStringLiteral("spf.u"), {0.4, z}))));
    }
    const double drop = 8 * mu * L * U / (R * R);
    QVERIFY2(near(at(r, QStringLiteral("spf.p"), {0.3, 0}), drop, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.p"), {0.3, 0}), drop)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_inl1")), M_PI * R * R * U, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_inl1")), M_PI * R * R * U)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), M_PI * R * R * U, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), M_PI * R * R * U)));
    // The wall's drag along the axis: the pressure on the section, π R² Δp.
    QVERIFY2(near(global(r, QStringLiteral("spf.Fy_wall_spf")), M_PI * R * R * drop, 1e-5),
             qPrintable(says(global(r, QStringLiteral("spf.Fy_wall_spf")), M_PI * R * R * drop)));
}

void TestFemFlow::radialFlowBetweenDiscs()
{
    // Creeping flow out between two discs 1 mm apart, from r = 1 to 5 mm:
    // u_r = 3Q/(8π r b) (1 - ((z - b)/b)²), the pressure falling as 3µQ/(4π
    // b³) ln(r0/r) - Stokes' exact solution, its 1/r what the axis' terms (µ
    // u/r², u/r in the divergence, p/r) make of a flow across it. Its
    // velocity given at both rims (an outlet's µ ∂u/∂n - p = 0 is not this
    // flow's, ∂u_r/∂r = -u_r/r): its pressure held at a node, the
    // differences compared.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "Q", "expression": "1e-7[m^3/s]"}, {"name": "b", "expression": "0.5[mm]"}],
      "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [{"type": "rectangle", "name": "gap", "position": ["1", "0"], "size": ["4", "1"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "inertia": false, "features": [
          {"type": "inlet", "U0": "3*Q/(8*pi*x*b)*(1-((y-b)/b)^2)", "selection": {"of": ["gap"], "side": "left"}},
          {"type": "inlet", "U0": "-3*Q/(8*pi*x*b)*(1-((y-b)/b)^2)", "selection": {"of": ["gap"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.1"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double Q = 1e-7, b = 5e-4, mu = 1e-3;
    for (double rr : {1.5, 3.0, 4.5}) {
        const double want = 3 * Q / (8 * M_PI * rr * 1e-3 * b);
        QVERIFY2(near(at(r, QStringLiteral("spf.u"), {rr, 0.5}), want, 2e-3), qPrintable(says(at(r, QStringLiteral("spf.u"), {rr, 0.5}), want)));
        QVERIFY2(near(at(r, QStringLiteral("spf.u"), {rr, 0.25}), 0.75 * want, 2e-3), qPrintable(says(at(r, QStringLiteral("spf.u"), {rr, 0.25}), 0.75 * want)));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.v"), {rr, 0.3})) < 1e-3 * want, qPrintable(QString::number(at(r, QStringLiteral("spf.v"), {rr, 0.3}))));
        const double dp = 3 * mu * Q / (4 * M_PI * b * b * b) * std::log(5 / rr);
        const double got = at(r, QStringLiteral("spf.p"), {rr, 0.5}) - at(r, QStringLiteral("spf.p"), {5, 0.5});
        qInfo("discs at r = %.1f mm: u_r %.6e (%.6e), dp %.6e Pa (%.6e)", rr, at(r, QStringLiteral("spf.u"), {rr, 0.5}), want, got, dp);
        QVERIFY2(near(got, dp, 2e-3), qPrintable(says(got, dp)));
    }
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_inl1")), Q, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_inl1")), Q)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_inl2")), -Q, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_inl2")), -Q)));
}

void TestFemFlow::halfChannelAtASlant()
{
    // Half of Poiseuille's channel, 1 mm from its wall to the line it is
    // symmetric about, 10 mm long: along the axes (the slip's normal
    // component fixed), then turned 30° (held by a penalty) - exact either
    // way, the velocity along the channel, the pressure falling by 3 µ U L
    // / h², the flow U h.
    for (const double degrees : {0.0, 30.0}) {
        const double c = std::cos(degrees * M_PI / 180), s = std::sin(degrees * M_PI / 180);
        // (The sides as boxes: the left from the origin to (-s, c), the
        // bottom to (10c, 10s).)
        auto box = [](double x0, double y0, double x1, double y1) {
            return QStringLiteral("[%1, %2, %3, %4]").arg(std::min(x0, x1) - 0.05).arg(std::min(y0, y1) - 0.05).arg(std::max(x0, x1) + 0.05).arg(std::max(y0, y1) + 0.05);
        };
        const QString json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "parameters": [{"name": "h", "expression": "1[mm]"}, {"name": "U", "expression": "0.01[m/s]"}, {"name": "c", "expression": "%1"}, {"name": "s", "expression": "%2"}],
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["10", "1"], "rotation": "%3"}],
            "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
            "physics": [{"type": "flow", "tag": "spf", "features": [
              {"type": "inlet", "kind": "velocity", "u0": "1.5*U*(1-((-x*s+y*c-h)/h)^2)*c", "v0": "1.5*U*(1-((-x*s+y*c-h)/h)^2)*s", "selection": {"box": %4}},
              {"type": "outlet", "selection": {"box": %5}},
              {"type": "symmetry", "selection": {"box": %6}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                 .arg(c, 0, 'g', 17)
                                 .arg(s, 0, 'g', 17)
                                 .arg(degrees)
                                 .arg(box(0, 0, -s, c), box(10 * c, 10 * s, 10 * c - s, 10 * s + c), box(-s, c, 10 * c - s, 10 * s + c));
        const Run r = run(modelOf(json.toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double U = 0.01, h = 0.001, mu = 1e-3, L = 0.01;
        auto point = [&](double along, double across) { return QPointF(along * c - across * s, along * s + across * c); };
        for (double along : {2.0, 5.0, 9.0}) {
            const QPointF mid = point(along, 1.0), quarter = point(along, 0.5);
            QVERIFY2(near(at(r, QStringLiteral("spf.U"), mid), 1.5 * U, 1e-5), qPrintable(QStringLiteral("%1°: ").arg(degrees) + says(at(r, QStringLiteral("spf.U"), mid), 1.5 * U)));
            QVERIFY2(near(at(r, QStringLiteral("spf.U"), quarter), 1.5 * U * 0.75, 1e-5),
                     qPrintable(QStringLiteral("%1°: ").arg(degrees) + says(at(r, QStringLiteral("spf.U"), quarter), 1.125 * U)));
            // Along the channel: nothing across it.
            const double across = -at(r, QStringLiteral("spf.u"), quarter) * s + at(r, QStringLiteral("spf.v"), quarter) * c;
            QVERIFY2(std::abs(across) < 1e-5 * U, qPrintable(QStringLiteral("%1°: %2 m/s across").arg(degrees).arg(across)));
        }
        const double drop = 3 * mu * U * L / (h * h);
        QVERIFY2(near(at(r, QStringLiteral("spf.p"), point(0, 0.5)), drop, 1e-5), qPrintable(QStringLiteral("%1°: ").arg(degrees) + says(at(r, QStringLiteral("spf.p"), point(0, 0.5)), drop)));
        QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), U * h, 1e-5), qPrintable(QStringLiteral("%1°: ").arg(degrees) + says(global(r, QStringLiteral("spf.Q_out1")), U * h)));
    }
}

void TestFemFlow::aPressureInletsTotalPressure()
{
    // Navier-Stokes through a channel from a pressure inlet: its p0 the total
    // pressure of the water at rest outside - where it comes in, its pressure
    // ρu²/2 less (the inertia's energy not brought in through a boundary
    // of a pressure: stable). Less flow than Stokes' 1 cm/s on average.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["20", "2"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "inlet", "kind": "pressure", "p0": "0.6[Pa]", "selection": {"of": ["duct"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.2"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double u = at(r, QStringLiteral("spf.u"), {0, 1}), p = at(r, QStringLiteral("spf.p"), {0, 1});
    const double want = 0.6 - 0.5 * 1000 * u * u;
    qInfo("a pressure inlet: %.4f Pa where it comes in at %.4f m/s (%.4f Pa: p0 - ρu²/2), the flow %.4g m³/s", p, u, want, global(r, QStringLiteral("spf.Q_inl1")));
    QVERIFY2(std::abs(p - want) < 0.05 * 0.5 * 1000 * u * u, qPrintable(says(p, want)));
    QVERIFY2(global(r, QStringLiteral("spf.Q_inl1")) < 0.99 * 2e-5 && global(r, QStringLiteral("spf.Q_inl1")) > 0.8 * 2e-5,
             qPrintable(QString::number(global(r, QStringLiteral("spf.Q_inl1")))));
}

void TestFemFlow::startUpInTime()
{
    // Water at rest in a channel 2 mm high, a pressure gradient G switched
    // on: u(H/2, t) = G H²/8µ - Σ (odd n) 4 G H²/(µ π³ n³) (-1)^((n-1)/2)
    // exp(-n² π² ν t / H²) - the channel's own diffusion. Stokes': the inlet's
    // pressure the static one (Navier-Stokes' takes it as the total).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "dp", "expression": "0.008[Pa]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["4", "2"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "inertia": false, "features": [
          {"type": "inlet", "kind": "pressure", "p0": "dp", "selection": {"of": ["duct"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
      "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 0.25, 2)", "rtol": "1e-5"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(s.snapshotCount(), 9);
    const double G = 0.008 / 0.004, H = 0.002, mu = 1e-3, nu = 1e-6;
    auto exact = [&](double t) {
        double u = G * H * H / (8 * mu);
        for (int n = 1; n < 200; n += 2) u -= 4 * G * H * H / (mu * std::pow(M_PI * n, 3)) * ((n / 2) % 2 ? -1 : 1) * std::exp(-n * n * M_PI * M_PI * nu * t / (H * H));
        return u;
    };
    double worst = 0;
    for (int k = 1; k < s.snapshotCount(); ++k) {
        s.select(k);
        const double t = s.snapshotTime(k), want = exact(t), got = at(r, QStringLiteral("spf.u"), {2, 1});
        worst = std::max(worst, std::abs(got - want) / exact(1e9));
        QVERIFY2(near(got, want, 0.01), qPrintable(QStringLiteral("t = %1 s: ").arg(t) + says(got, want)));
    }
    qInfo("start-up: worst error %.2e of the steady speed", worst);
}

void TestFemFlow::lidDrivenCavity()
{
    // A square of 1 m, its lid at 1 m/s, ρ 1 and µ 0.01: Re 100 - against
    // Ghia, Ghia and Shin's table (1982): u along the vertical middle, v
    // along the horizontal one. The pressure held at a node (no outlet).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "m", "geometry": [{"type": "rectangle", "name": "box", "size": ["1", "1"]}],
        "materials": [{"label": "fluid", "rho": "1[kg/m^3]", "mu": "0.01[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "wall", "moving": true, "uw": "1[m/s]", "selection": {"of": ["box"], "side": "top"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.025"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double u[][2] = {{0.9766, 0.84123}, {0.9531, 0.68717}, {0.8516, 0.23151}, {0.7344, 0.00332}, {0.6172, -0.13641}, {0.5, -0.20581},
                           {0.4531, -0.21090}, {0.2813, -0.15662}, {0.1719, -0.10150}, {0.1016, -0.06434}, {0.0625, -0.04192}};
    const double v[][2] = {{0.0625, 0.09233}, {0.1563, 0.16077}, {0.2344, 0.17527}, {0.5, 0.05454}, {0.8047, -0.24533}, {0.9063, -0.16914}, {0.9531, -0.08864}};
    double worst = 0;
    for (const auto& g : u) {
        const double got = at(r, QStringLiteral("spf.u"), {0.5, g[0]});
        worst = std::max(worst, std::abs(got - g[1]));
        QVERIFY2(std::abs(got - g[1]) < 0.01, qPrintable(QStringLiteral("u at y = %1: ").arg(g[0]) + says(got, g[1])));
    }
    for (const auto& g : v) {
        const double got = at(r, QStringLiteral("spf.v"), {g[0], 0.5});
        worst = std::max(worst, std::abs(got - g[1]));
        QVERIFY2(std::abs(got - g[1]) < 0.01, qPrintable(QStringLiteral("v at x = %1: ").arg(g[0]) + says(got, g[1])));
    }
    qInfo("cavity at Re 100: worst difference from Ghia et al. %.4f m/s", worst);
    // Ghia et al.'s grid of 129 a coarse one at Re 100: the extremes against
    // Marchi, Suero and Araki's 1024 x 1024 (2009) - u's least -0.2140424 at y
    // 0.4581, v's most 0.1795728 at x 0.2370 and least -0.2538030 at x 0.8104.
    double umin = 1, vmax = -1, vmin = 1;
    for (double y = 0.40; y <= 0.52; y += 0.002) umin = std::min(umin, at(r, QStringLiteral("spf.u"), {0.5, y}));
    for (double x = 0.18; x <= 0.30; x += 0.002) vmax = std::max(vmax, at(r, QStringLiteral("spf.v"), {x, 0.5}));
    for (double x = 0.75; x <= 0.87; x += 0.002) vmin = std::min(vmin, at(r, QStringLiteral("spf.v"), {x, 0.5}));
    qInfo("cavity's extremes: u %.5f (-0.21404), v %.5f (0.17957) and %.5f (-0.25380)", umin, vmax, vmin);
    QVERIFY2(std::abs(umin + 0.2140424) < 3e-4, qPrintable(says(umin, -0.2140424)));
    QVERIFY2(std::abs(vmax - 0.1795728) < 3e-4, qPrintable(says(vmax, 0.1795728)));
    QVERIFY2(std::abs(vmin + 0.2538030) < 3e-4, qPrintable(says(vmin, -0.2538030)));
    // The lid drags the fluid along: its force on the lid against it.
    QVERIFY2(global(r, QStringLiteral("spf.Fx_wall1")) < 0, qPrintable(QString::number(global(r, QStringLiteral("spf.Fx_wall1")))));
}

void TestFemFlow::cylinderInAChannel()
{
    // Schäfer and Turek's 2D-1 (1996): a cylinder of 0.1 m at (0.2, 0.2) in
    // a channel 2.2 x 0.41 m, a parabola of 0.3 m/s at its middle coming in,
    // ρ 1, µ 0.001 - Re 20 on the mean speed 0.2 m/s. Its drag and lift
    // coefficients 2F/(ρ U² D) 5.57953523384 and 0.010618948146, the
    // pressure's difference across it 0.11752016697 Pa (John and Matthies'
    // values to their digits).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "m", "geometry": [
          {"type": "rectangle", "name": "channel", "size": ["2.2", "0.41"]},
          {"type": "circle", "name": "cyl", "center": ["0.2", "0.2"], "radius": "0.05"},
          {"type": "difference", "name": "fluid", "input": ["channel"], "tools": ["cyl"]}],
        "materials": [{"label": "fluid", "rho": "1[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "inlet", "U0": "4*0.3[m/s]*y*(0.41[m]-y)/0.41[m]^2", "selection": {"box": [-0.01, -0.01, 0.01, 0.42]}},
          {"type": "outlet", "selection": {"box": [2.19, -0.01, 2.21, 0.42]}},
          {"type": "wall", "selection": {"box": [0.14, 0.14, 0.26, 0.26]}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.03", "features": [
          {"type": "size", "level": "boundary", "selection": {"box": [0.14, 0.14, 0.26, 0.26]}, "hmax": "0.004"},
          {"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.03"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double scale = 0.5 * 1 * 0.2 * 0.2 * 0.1;
    const double cd = global(r, QStringLiteral("spf.Fx_wall1")) / scale, cl = global(r, QStringLiteral("spf.Fy_wall1")) / scale;
    const double dp = at(r, QStringLiteral("spf.p"), {0.15, 0.2}) - at(r, QStringLiteral("spf.p"), {0.25, 0.2});
    qInfo("cylinder at Re 20: cD %.5f (5.57954), cL %.5f (0.01062), dp %.5f Pa (0.11752); %d nodes", cd, cl, dp, r.solution->fields()[0].space->size());
    QVERIFY2(near(cd, 5.57953523384, 0.002), qPrintable(says(cd, 5.57953523384)));
    QVERIFY2(near(cl, 0.010618948146, 0.05), qPrintable(says(cl, 0.010618948146)));
    QVERIFY2(near(dp, 0.11752016697, 0.005), qPrintable(says(dp, 0.11752016697)));
    // What comes in goes out.
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), global(r, QStringLiteral("spf.Q_inl1")), 1e-4),
             qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), global(r, QStringLiteral("spf.Q_inl1")))));
}

namespace {

/// A duct 20 x 2 mm of water (its resistance 12 µ L / H³: 30,000 Pa per
/// m³/s through a metre of depth), \a features its flow's - Stokes' (an
/// edge's p0 its static pressure: Navier-Stokes' takes it as the total, the
/// fluid drawn in from rest).
QByteArray duct(const QString& features, bool split = false)
{
    const QString geometry = split ? QStringLiteral(R"({"type": "rectangle", "name": "a", "size": ["10", "2"]},
                                                       {"type": "rectangle", "name": "b", "position": ["10", "0"], "size": ["10", "2"]})")
                                   : QStringLiteral(R"({"type": "rectangle", "name": "a", "size": ["20", "2"]})");
    return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [%1],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "inertia": false, "features": [%2]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
        .arg(geometry, features)
        .toUtf8();
}


/// Air at 20 m/s turbulent (k-ε, wall functions, 5 % intensity, 1.4 mm
/// eddies) into a duct 10 mm across - a channel's half (its top a symmetry,
/// its bottom a wall) or a pipe's radius about its axis -, \a len long, the
/// flow along x (along the axis, y), meshed at \a hmax mm (at the wall at
/// \a wall, if given).
QByteArray turbulentDuct(bool pipe, double len, const QString& hmax, const QString& physics = QString(), const QString& wall = QString())
{
    const QString size = pipe ? QStringLiteral(R"(["10", "%1"])").arg(len) : QStringLiteral(R"(["%1", "10"])").arg(len);
    const QString sides = pipe ? QStringLiteral(R"(
          {"type": "inlet", "U0": "20[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"of": ["duct"], "side": "bottom"}},
          {"type": "outlet", "selection": {"of": ["duct"], "side": "top"}})")
                               : QStringLiteral(R"(
          {"type": "inlet", "U0": "20[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"of": ["duct"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}},
          {"type": "symmetry", "selection": {"of": ["duct"], "side": "top"}})");
    return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", %1"geometry": [{"type": "rectangle", "name": "duct", "size": %2}],
        "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "turbulence": "kepsilon"%3, "features": [%4]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%5", "features": [{"type": "size", "level": "boundary", "selection": {"of": ["duct"], "side": "%6"}, "hmax": "%7"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
        .arg(pipe ? QStringLiteral(R"("space": "axisymmetric", )") : QString(), size, physics, sides, hmax, pipe ? QStringLiteral("right") : QStringLiteral("bottom"),
             wall.isEmpty() ? hmax : wall)
        .toUtf8();
}

/// The wall functions' distance δw (mm): the mean of half the heights of
/// the cells on the wall at \a x = \a wall (along y: \a alongY false).
double wallDistance(const Mesh& mesh, double wall, bool alongY)
{
    double sum = 0;
    int count = 0;
    for (const std::array<int, 3>& t : mesh.triangles) {
        int on[3], n = 0;
        for (int c = 0; c < 3; ++c)
            if (std::abs((alongY ? mesh.nodes[std::size_t(t[c])].x() : mesh.nodes[std::size_t(t[c])].y()) - wall) < 1e-9) on[n++] = t[c];
        if (n != 2) continue;
        const QPointF a = mesh.nodes[std::size_t(t[0])], b = mesh.nodes[std::size_t(t[1])], c = mesh.nodes[std::size_t(t[2])];
        const double area = 0.5 * std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
        const QPointF e = mesh.nodes[std::size_t(on[1])] - mesh.nodes[std::size_t(on[0])];
        sum += area / std::hypot(e.x(), e.y());
        ++count;
    }
    return count > 0 ? sum / count : NAN;
}

/// Its turns from the log ("at rest in N turns"), -1 not said.
int turnsOf(const Run& r)
{
    static const QRegularExpression said(QStringLiteral("turbulence at rest in (\\d+) turns"));
    for (const QString& line : r.solution->log)
        if (const QRegularExpressionMatch m = said.match(line); m.hasMatch()) return m.captured(1).toInt();
    return -1;
}

/// Why its turbulence is not at rest - a turn limit reached, or no turn
/// said at rest -; empty, at rest. (A test's checks on a field still
/// moving pass or fail by chance: a Couette flow's 300 turns, still
/// moving 7 % a turn, passed its checks.)
QString unsettled(const Run& r)
{
    if (!r.solution) return r.error;
    const QString said = r.solution->log.join(QLatin1String("; ")) + QLatin1String("; ") + r.study.warnings.join(QLatin1String("; "));
    if (said.contains(QLatin1String("its turbulence did not converge")) || !said.contains(QLatin1String("turbulence at rest in"))) return said;
    return QString();
}

#define QVERIFY_SETTLED(r) QVERIFY2(unsettled(r).isEmpty(), qPrintable(unsettled(r)))

} // namespace

void TestFemFlow::fanAtTheIntake()
{
    // An intake fan of 1 Pa at no flow, 5e-5 m³/s free, blowing into the
    // duct: where its curve meets the duct's, Q = Δp0 / (R + Δp0/Qmax) =
    // 2e-5 m³/s at 0.6 Pa - the developed flow exact, the fan's slope in its
    // solve by Woodbury's identity.
    const Run r = run(modelOf(duct(QStringLiteral(R"(
          {"type": "fan", "direction": ["1", "0"], "dp0": "1[Pa]", "Qmax": "5e-5[m^3/s]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}})"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_fan1")), 2e-5, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_fan1")), 2e-5)));
    QVERIFY2(near(global(r, QStringLiteral("spf.dp_fan1")), 0.6, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.dp_fan1")), 0.6)));
    QVERIFY2(near(at(r, QStringLiteral("spf.p"), {0, 1}), 0.6, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.p"), {0, 1}), 0.6)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), 2e-5, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), 2e-5)));
    // Turned round, an exhaust at the far end pulls the same flow through.
    const Run e = run(modelOf(duct(QStringLiteral(R"(
          {"type": "inlet", "kind": "pressure", "p0": "0[Pa]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "fan", "direction": ["1", "0"], "dp0": "1[Pa]", "Qmax": "5e-5[m^3/s]", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}})"))));
    QVERIFY2(e.error.isEmpty(), qPrintable(e.error));
    QVERIFY2(near(global(e, QStringLiteral("spf.Q_fan1")), 2e-5, 1e-6), qPrintable(says(global(e, QStringLiteral("spf.Q_fan1")), 2e-5)));
    QVERIFY2(near(at(e, QStringLiteral("spf.p"), {20, 1}), -0.6, 1e-6), qPrintable(says(at(e, QStringLiteral("spf.p"), {20, 1}), -0.6)));
}

void TestFemFlow::fanInTheDuct()
{
    // The same fan inside the duct, at x = 10 mm between its two halves,
    // open to 0 Pa at both ends: the same operating point - the pressure
    // jumping by 0.6 Pa across it (spread over an element: the pressure is
    // continuous).
    const Run r = run(modelOf(duct(QStringLiteral(R"(
          {"type": "inlet", "kind": "pressure", "p0": "0[Pa]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}},
          {"type": "fan", "direction": ["1", "0"], "dp0": "1[Pa]", "Qmax": "5e-5[m^3/s]", "selection": {"box": [9.99, -0.01, 10.01, 2.01]}})"),
                                   true)));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double Q = global(r, QStringLiteral("spf.Q_fan1"));
    qInfo("fan in the duct: Q %.6e m³/s (2e-5), Δp %.6f Pa (0.6)", Q, global(r, QStringLiteral("spf.dp_fan1")));
    QVERIFY2(near(Q, 2e-5, 1e-6), qPrintable(says(Q, 2e-5)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), Q, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), Q)));
    // The velocity the duct's own on the fan's line too (no spike there).
    QVERIFY2(near(at(r, QStringLiteral("spf.u"), {10, 1}), 1.5 * 2e-5 / 0.002, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.u"), {10, 1}), 0.015)));
    QVERIFY2(near(at(r, QStringLiteral("spf.p"), {5, 1}), -0.15, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.p"), {5, 1}), -0.15)));
    QVERIFY2(near(at(r, QStringLiteral("spf.p"), {15, 1}), 0.15, 1e-6), qPrintable(says(at(r, QStringLiteral("spf.p"), {15, 1}), 0.15)));
    // Blowing the other way, the flow runs back - out at the left.
    const Run back = run(modelOf(duct(QStringLiteral(R"(
          {"type": "outlet", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "inlet", "kind": "pressure", "p0": "0[Pa]", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}},
          {"type": "fan", "direction": ["-1", "0"], "dp0": "1[Pa]", "Qmax": "5e-5[m^3/s]", "selection": {"box": [9.99, -0.01, 10.01, 2.01]}})"),
                                      true)));
    QVERIFY2(back.error.isEmpty(), qPrintable(back.error));
    QVERIFY2(near(global(back, QStringLiteral("spf.Q_fan1")), Q, 1e-6), qPrintable(says(global(back, QStringLiteral("spf.Q_fan1")), Q)));
    QVERIFY2(near(global(back, QStringLiteral("spf.Q_out1")), Q, 1e-6), qPrintable(says(global(back, QStringLiteral("spf.Q_out1")), Q)));
    QVERIFY2(near(at(back, QStringLiteral("spf.u"), {5, 1}), -0.015, 1e-6), qPrintable(says(at(back, QStringLiteral("spf.u"), {5, 1}), -0.015)));
}

void TestFemFlow::fanCurveOfPoints()
{
    // A datasheet's curve, (0, 1.2), (1e-5, 1), (3e-5, 0.2), (4e-5, 0): it
    // meets the duct's 30,000 Pa per m³/s on its middle piece, at 2e-5 m³/s
    // and 0.6 Pa.
    const Run r = run(modelOf(duct(QStringLiteral(R"(
          {"type": "fan", "direction": ["1", "0"], "curve": "table", "points": [["0", "1.2[Pa]"], ["1e-5[m^3/s]", "1[Pa]"], ["3e-5", "0.2"], ["4e-5", "0"]],
           "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}})"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_fan1")), 2e-5, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Q_fan1")), 2e-5)));
    QVERIFY2(near(global(r, QStringLiteral("spf.dp_fan1")), 0.6, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.dp_fan1")), 0.6)));
    // Its flows must rise.
    const Run bad = run(modelOf(duct(QStringLiteral(R"(
          {"type": "fan", "curve": "table", "points": [["2e-5", "1"], ["1e-5", "0"]], "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}})"))));
    QVERIFY(bad.error.contains(QLatin1String("must rise")));
}

void TestFemFlow::aThinWallShutsTheDuct()
{
    // A wall across the duct, between its halves, 1 Pa against it: nothing
    // through - its nodes a pressure each side (one across it tested both
    // sides' continuity together: 56 % of the open duct's flow went
    // through), Stokes' and Navier-Stokes'. The pressure the inlet's on its
    // side, the outlet's on the other.
    for (const bool inertia : {false, true}) {
        QByteArray json = duct(QStringLiteral(R"(
          {"type": "inlet", "kind": "pressure", "p0": "1[Pa]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}},
          {"type": "wall", "selection": {"box": [9.99, -0.01, 10.01, 2.01]}})"),
                               true);
        if (inertia) json.replace(R"("inertia": false, )", "");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double open = 1.0 / 30000;
        for (const char* q : {"spf.Q_inl1", "spf.Q_out1"})
            QVERIFY2(std::abs(global(r, QString::fromLatin1(q))) < 1e-9 * open, qPrintable(QStringLiteral("%1: %2").arg(q).arg(global(r, QString::fromLatin1(q)))));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.u"), {5, 1})) < 1e-9 * open / 0.002, qPrintable(QString::number(at(r, QStringLiteral("spf.u"), {5, 1}))));
        QVERIFY2(near(at(r, QStringLiteral("spf.p"), {5, 1}), 1, 1e-9), qPrintable(says(at(r, QStringLiteral("spf.p"), {5, 1}), 1)));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.p"), {15, 1})) < 1e-9, qPrintable(QString::number(at(r, QStringLiteral("spf.p"), {15, 1}))));
        // Right beside it each side's own (its triangles' corners' - the nodes'
        // read the other side's half across them).
        QVERIFY2(near(at(r, QStringLiteral("spf.p"), {9.97, 1}), 1, 1e-9), qPrintable(says(at(r, QStringLiteral("spf.p"), {9.97, 1}), 1)));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.p"), {10.03, 1})) < 1e-9, qPrintable(QString::number(at(r, QStringLiteral("spf.p"), {10.03, 1}))));
        QVERIFY2(std::abs(at(r, QStringLiteral("spf.px"), {9.97, 1})) < 1e-6, qPrintable(QString::number(at(r, QStringLiteral("spf.px"), {9.97, 1}))));
        // What holds it: the pressure on its 2 mm, along the duct alone.
        QVERIFY2(near(global(r, QStringLiteral("spf.Fx_wall1")), 1 * 0.002, 1e-6), qPrintable(says(global(r, QStringLiteral("spf.Fx_wall1")), 0.002)));
        QVERIFY2(std::abs(global(r, QStringLiteral("spf.Fy_wall1"))) < 1e-9 * 0.002, qPrintable(QString::number(global(r, QStringLiteral("spf.Fy_wall1")))));
    }
    // A wall and a fan on one boundary: the last one's, either way.
    const QString ends = QStringLiteral(R"(
          {"type": "inlet", "kind": "pressure", "p0": "0[Pa]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}},)");
    const QString wall = QStringLiteral(R"({"type": "wall", "selection": {"box": [9.99, -0.01, 10.01, 2.01]}})");
    const QString fan = QStringLiteral(R"({"type": "fan", "dp0": "1[Pa]", "Qmax": "5e-5[m^3/s]", "selection": {"box": [9.99, -0.01, 10.01, 2.01]}})");
    const Run fanLast = run(modelOf(duct(ends + wall + QStringLiteral(", ") + fan, true)));
    QVERIFY2(fanLast.error.isEmpty(), qPrintable(fanLast.error));
    QVERIFY2(near(global(fanLast, QStringLiteral("spf.Q_fan1")), 2e-5, 1e-6), qPrintable(says(global(fanLast, QStringLiteral("spf.Q_fan1")), 2e-5)));
    const Run wallLast = run(modelOf(duct(ends + fan + QStringLiteral(", ") + wall, true)));
    QVERIFY2(wallLast.error.isEmpty(), qPrintable(wallLast.error));
    QVERIFY2(std::abs(global(wallLast, QStringLiteral("spf.Q_out1"))) < 1e-9 * 2e-5, qPrintable(QString::number(global(wallLast, QStringLiteral("spf.Q_out1")))));
    QVERIFY2(global(wallLast, QStringLiteral("spf.Q_fan1")) == 0, qPrintable(QString::number(global(wallLast, QStringLiteral("spf.Q_fan1")))));
}

void TestFemFlow::aBaffleAndItsTip()
{
    // A baffle up from the floor halfway across the duct, at x = 5 mm (the
    // left side of an inner rectangle), its tip refined: the fluid goes over
    // its tip - one pressure there, the triangles round it joined above it
    // -, what comes in going out, the same through each section, less than
    // the open duct's.
    const Run r = run(modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "a", "size": ["20", "2"]},
                                                 {"type": "rectangle", "name": "b", "position": ["5", "0"], "size": ["10", "1"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "inertia": false, "features": [
          {"type": "inlet", "kind": "pressure", "p0": "1[Pa]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}},
          {"type": "wall", "selection": {"box": [4.99, -0.01, 5.01, 1.01]}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.125", "features": [
          {"type": "size", "level": "point", "selection": {"box": [4.99, 0.99, 5.01, 1.01]}, "hmax": "0.02"}]}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json").toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double Q = global(r, QStringLiteral("spf.Q_inl1"));
    QVERIFY2(Q > 0 && Q < 0.9 / 30000, qPrintable(QString::number(Q)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), Q, 1e-9), qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), Q)));
    auto section = [&](double x) {
        double sum = 0;
        const int n = 800;
        for (int k = 0; k <= n; ++k) {
            const double y = 2.0 * k / n, w = (k == 0 || k == n) ? 0.5 : 1.0;
            sum += w * at(r, QStringLiteral("spf.u"), {x, y});
        }
        return sum * 0.002 / n;
    };
    for (double x : {2.0, 4.0, 6.0, 12.0}) QVERIFY2(near(section(x), Q, 1e-3), qPrintable(QStringLiteral("x = %1 mm: ").arg(x) + says(section(x), Q)));
    // A strip 0.02 mm thick in its place, cut out of the flow (its walls the
    // flow's own, no thin wall): the same flow, to its thickness (0.6 %;
    // its tip unrefined, the thin wall's passed 2.3 % more).
    const Run strip = run(modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "a", "size": ["20", "2"]},
                                                 {"type": "rectangle", "name": "s", "position": ["4.99", "0"], "size": ["0.02", "1"]}],
        "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "inertia": false, "selection": {"only": ["a"]}, "features": [
          {"type": "inlet", "kind": "pressure", "p0": "1[Pa]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.125"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json").toUtf8()));
    QVERIFY2(strip.error.isEmpty(), qPrintable(strip.error));
    qInfo("a baffle: %.6e m³/s; a strip 0.02 mm thick %.6e", Q, global(strip, QStringLiteral("spf.Q_inl1")));
    QVERIFY2(near(Q, global(strip, QStringLiteral("spf.Q_inl1")), 0.01), qPrintable(says(Q, global(strip, QStringLiteral("spf.Q_inl1")))));
    // Over its tip the pressure one: the same just before and after it.
    const double before = at(r, QStringLiteral("spf.p"), {4.98, 1.3}), after = at(r, QStringLiteral("spf.p"), {5.02, 1.3});
    qInfo("a baffle: %.6e m³/s; over its tip %.5f and %.5f Pa", Q, before, after);
    QVERIFY2(std::abs(before - after) < 0.02, qPrintable(QStringLiteral("%1 against %2").arg(before).arg(after)));
}

void TestFemFlow::aBoxAWallCutsInTwo()
{
    // The lid-driven box, a wall across it at y = 0.5 m: its lower half
    // closed off - its own pressure level held, not singular -, at rest; the
    // upper half driven.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "m", "geometry": [{"type": "rectangle", "name": "low", "size": ["1", "0.5"]},
                                                {"type": "rectangle", "name": "high", "position": ["0", "0.5"], "size": ["1", "0.5"]}],
        "materials": [{"label": "fluid", "rho": "1[kg/m^3]", "mu": "0.01[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "wall", "moving": true, "uw": "1[m/s]", "selection": {"box": [-0.01, 0.99, 1.01, 1.01]}},
          {"type": "wall", "selection": {"box": [-0.01, 0.49, 1.01, 0.51]}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.05"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY2(std::abs(at(r, QStringLiteral("spf.U"), {0.5, 0.25})) < 1e-9, qPrintable(QString::number(at(r, QStringLiteral("spf.U"), {0.5, 0.25}))));
    QVERIFY2(at(r, QStringLiteral("spf.u"), {0.5, 0.95}) > 0.1 && at(r, QStringLiteral("spf.u"), {0.5, 0.6}) < -0.01,
             qPrintable(QStringLiteral("%1, %2").arg(at(r, QStringLiteral("spf.u"), {0.5, 0.95})).arg(at(r, QStringLiteral("spf.u"), {0.5, 0.6}))));
}

void TestFemFlow::aClosedCanAboutItsAxis()
{
    // Water in a closed can about its axis, 1 mm across and 2 mm high, its
    // weight on it: its pressure held at a node (the axis no opening), at
    // rest the pressure ρ g Δz deeper down; its lid turning it (a ring of
    // speed), the same to a part in a thousand.
    for (const bool lid : {false, true}) {
        const QString wall = lid ? QStringLiteral(R"(, {"type": "wall", "moving": true, "uw": "0.01[m/s]*x*(1[mm]-x)/(1[mm])^2", "selection": {"box": [-0.01, 1.99, 1.01, 2.01]}})")
                                 : QString();
        const Run r = run(modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [{"type": "rectangle", "name": "can", "size": ["1", "2"]}],
            "materials": [{"label": "water", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
            "physics": [{"type": "flow", "tag": "spf", "inertia": false, "features": [
              {"type": "force", "Fy": "-1000*9.81[N/m^3]", "selection": {"all": true}}%1]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.1"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json").arg(wall).toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double dp = at(r, QStringLiteral("spf.p"), {0.5, 0.5}) - at(r, QStringLiteral("spf.p"), {0.5, 1.5});
        QVERIFY2(near(dp, 1000 * 9.81 * 1e-3, lid ? 1e-3 : 1e-9), qPrintable(says(dp, 9.81)));
        const double umax = global(r, QStringLiteral("spf.Umax"));
        QVERIFY2(lid ? umax > 1e-3 : umax < 1e-12, qPrintable(QString::number(umax)));
    }
}

void TestFemFlow::itsInertiaBroughtInBySteps()
{
    // The cavity at Re 1000, eight Newton steps allowed: from rest it does
    // not converge, its inertia brought in by steps does - against Botella
    // and Peyret's u least on the vertical middle, -0.38857 at y 0.1717.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "m", "geometry": [{"type": "rectangle", "name": "box", "size": ["1", "1"]}],
        "materials": [{"label": "fluid", "rho": "1[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "wall", "moving": true, "uw": "1[m/s]", "selection": {"of": ["box"], "side": "top"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.02"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary", "maxiter": 8}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY2(r.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("brought in by steps")), qPrintable(r.solution->log.join(QLatin1Char('\n'))));
    double umin = 1;
    for (double y = 0.12; y <= 0.22; y += 0.002) umin = std::min(umin, at(r, QStringLiteral("spf.u"), {0.5, y}));
    qInfo("the cavity at Re 1000, by steps: u least %.5f (-0.38857)", umin);
    QVERIFY2(near(umin, -0.38857, 0.002), qPrintable(says(umin, -0.38857)));
}

void TestFemFlow::heatCarriedFromTheWalls()
{
    // A developed flow between plates 1 mm apart, its walls at 310 K, 300 K
    // coming in: far down the channel the temperature's difference from the
    // walls decays as exp(-λx), λ = Nu k / (ρ Cp U H²) - Nu 7.5407 on the
    // hydraulic diameter 2H (Shah and London). Pe 200: the axial
    // conduction's part a part in ten thousand. The velocity from the flow
    // solved, then as given: the same.
    auto model = [](const QString& velocity) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "parameters": [{"name": "H", "expression": "1[mm]"}, {"name": "U", "expression": "0.01[m/s]"}],
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["40", "1"]}],
            "materials": [{"label": "fluid", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "k": "0.1[W/(m*K)]", "Cp": "2000[J/(kg*K)]",
                           "selection": {"all": true}}],
            "physics": [{"type": "flow", "tag": "spf", "features": [
              {"type": "inlet", "U0": "6*U*y*(H-y)/H^2", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}}]},
              {"type": "heat", "tag": "ht", "features": [
              {"type": "fluid", %1 "selection": {"all": true}},
              {"type": "temperature", "T0": "310[K]", "selection": {"of": ["duct"], "side": ["top", "bottom"]}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["duct"], "side": "left"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.125"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(velocity)
            .toUtf8();
    };
    double nus[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        const Run r = run(modelOf(model(k == 0 ? QString() : QStringLiteral(R"("velocity": "user", "ux": "6*U*y*(H-y)/H^2", "uy": "0[m/s]",)"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double t1 = 310 - at(r, QStringLiteral("ht.T"), {20, 0.5}), t2 = 310 - at(r, QStringLiteral("ht.T"), {35, 0.5});
        const double lambda = std::log(t1 / t2) / 0.015;
        nus[k] = lambda * 1000 * 2000 * 0.01 * 1e-6 / 0.1;
        qInfo("heat carried (%s): Nu %.4f (7.5407)", k == 0 ? "the flow's velocity" : "a velocity given", nus[k]);
        QVERIFY2(near(nus[k], 7.5407, 0.015), qPrintable(says(nus[k], 7.5407)));
        // Warmer where it has travelled further.
        QVERIFY(at(r, QStringLiteral("ht.T"), {5, 0.5}) < at(r, QStringLiteral("ht.T"), {30, 0.5}));
    }
    QVERIFY2(near(nus[0], nus[1], 1e-3), qPrintable(says(nus[0], nus[1])));
}

void TestFemFlow::aLayerTooThinToResolve()
{
    // Heat carried at 1 m/s against a conduction of 1e-4: 0 in, 1 held at
    // the outflow - a layer 0.1 mm thick there, ten times thinner than an
    // element. Galerkin's alone wiggles from end to end; streamline upwind
    // keeps it at 0 up to the layer, within its bounds short of the last
    // element (in it a quadratic one's SUPG dips to -0.085). Its ρCp 1, then
    // water's 4e6, k with it: the same (its upwinding along ρCp u - along u
    // alone, water's wiggled).
    for (const char* props : {R"("k": "1e-4[W/(m*K)]", "rho": "1[kg/m^3]", "Cp": "1[J/(kg*K)]")",
                              R"("k": "400[W/(m*K)]", "rho": "1000[kg/m^3]", "Cp": "4000[J/(kg*K)]")"}) {
    const Run r = run(modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "m", "geometry": [{"type": "rectangle", "name": "slab", "size": ["1", "0.2"]}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "fluid", "source": "user", %1, "velocity": "user",
           "ux": "1[m/s]", "uy": "0[m/s]", "selection": {"all": true}},
          {"type": "temperature", "T0": "0[K]", "selection": {"of": ["slab"], "side": "left"}},
          {"type": "temperature", "T0": "1[K]", "selection": {"of": ["slab"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.02"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json").arg(QLatin1String(props)).toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    double lo = 1, hi = 0, upstream = 0;
    for (double x = 0.01; x < 0.975; x += 0.0037)
        for (double y : {0.03, 0.1, 0.17}) {
            const double T = at(r, QStringLiteral("ht.T"), {x, y});
            lo = std::min(lo, T);
            hi = std::max(hi, T);
            if (x < 0.9) upstream = std::max(upstream, std::abs(T));
        }
    qInfo("a layer too thin: T from %.4f to %.4f K, upstream within %.2e K", lo, hi, upstream);
    QVERIFY2(lo > -0.02 && hi < 1.02, qPrintable(QStringLiteral("%1 to %2").arg(lo).arg(hi)));
    QVERIFY2(upstream < 1e-3, qPrintable(QString::number(upstream)));
    }
}

void TestFemFlow::aPulseCarriedDownstream()
{
    // A warm pulse carried at 1 cm/s down a channel insulated along its
    // sides: in 4 s it travels 40 mm and spreads, σ² = σ0² + 2αt - 300 K +
    // 10 K σ0/σ exp(-(x - x0 - U t)²/2σ²). Water-like heat (α 1e-6 m²/s, a
    // cell Péclet number of 2.5), then almost none (α 1e-8, 250): the
    // streamline upwind's capacity term keeps its pace and height.
    for (const double alpha : {1e-6, 1e-8}) {
        const Run r = run(modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "parameters": [{"name": "s0", "expression": "4[mm]"}],
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["100", "4"]}],
            "physics": [{"type": "heat", "tag": "ht", "features": [
              {"type": "fluid", "source": "user", "k": "%1[W/(m*K)]", "rho": "1000[kg/m^3]", "Cp": "1[J/(kg*K)]", "velocity": "user",
               "ux": "0.01[m/s]", "uy": "0[m/s]", "selection": {"all": true}},
              {"type": "init", "T0": "300[K] + 10[K]*exp(-(x-20[mm])^2/(2*s0^2))", "selection": {"all": true}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["duct"], "side": "left"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
          "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 1, 4)", "rtol": "1e-6"}]}]})json")
                                      .arg(alpha * 1000)
                                      .toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        s.select(s.snapshotCount() - 1);
        const double t = s.snapshotTime(s.snapshotCount() - 1), U = 0.01, s0 = 0.004;
        const double sigma = std::sqrt(s0 * s0 + 2 * alpha * t);
        double worst = 0;
        for (double x = 40; x <= 80; x += 2.5) {
            const double d = x * 1e-3 - 0.02 - U * t;
            const double want = 300 + 10 * s0 / sigma * std::exp(-d * d / (2 * sigma * sigma));
            const double got = at(r, QStringLiteral("ht.T"), {x, 2});
            worst = std::max(worst, std::abs(got - want));
        }
        qInfo("a pulse carried 40 mm, α %g m²/s: worst error %.4f K of its %.3f K", alpha, worst, 10 * s0 / sigma);
        QVERIFY2(worst < 0.02, qPrintable(QString::number(worst)));
    }
}

void TestFemFlow::theExample()
{
    // The fan-cooled board: its fan where its curve meets the channel's
    // resistance (on its curve, the flow out what it blows in), the chips
    // warmer than the room by kelvins, the air out warmer by what they give
    // it - 0.3 W over ρ Cp Q.
    QFile f(QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics/fan_cooled_board.qfem"));
    QVERIFY(f.open(QIODevice::ReadOnly));
    const Run r = run(modelOf(f.readAll()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double Q = global(r, QStringLiteral("spf.Q_fan1")), dp = global(r, QStringLiteral("spf.dp_fan1"));
    const double tmax = global(r, QStringLiteral("ht.Tmax"));
    const double U = Q / (0.02 * 0.05), Re = 1.204 * U * 0.02 / 1.814e-5;
    qInfo("the fan-cooled board: %.4g m³/s at %.4f Pa (Re %.0f), the chips %.2f K over the room", Q, dp, Re, tmax - 293.15);
    QVERIFY2(Q > 0 && near(dp, 0.1 * (1 - Q / 2e-4), 1e-9), qPrintable(QStringLiteral("%1 at %2").arg(Q).arg(dp)));
    QVERIFY2(near(global(r, QStringLiteral("spf.Q_out1")), Q, 1e-3), qPrintable(says(global(r, QStringLiteral("spf.Q_out1")), Q)));
    QVERIFY2(Re > 100 && Re < 1000, qPrintable(QString::number(Re)));
    QVERIFY2(tmax > 294 && tmax < 340, qPrintable(QString::number(tmax)));
    // The air's mean rise at the outlet, its speed's weight: 0.3 W / (ρ Cp Q).
    double num = 0, den = 0;
    for (int k = 0; k <= 200; ++k) {
        const double y = 20.0 * k / 200, w = (k == 0 || k == 200) ? 0.5 : 1.0;
        const double u = at(r, QStringLiteral("spf.u"), {99.9, y}), T = at(r, QStringLiteral("ht.T"), {99.9, y});
        num += w * u * T;
        den += w * u;
    }
    const double rise = num / den - 293.15, want = 0.3 / (1.204 * 1005 * Q);
    qInfo("the air out %.3f K warmer (%.3f K by its heat)", rise, want);
    QVERIFY2(near(rise, want, 0.03), qPrintable(says(rise, want)));
}

void TestFemFlow::aLayerJustResolved()
{
    // The same slab, its conduction 0.02: a layer at the outflow 20 mm thick
    // on elements of 40 - T = (e^((x-1)/δ) - e^(-1/δ))/(1 - e^(-1/δ)). The
    // upwinding of what is left of the whole equation (its conduction's
    // second derivatives too): within 0.005 of it; of the convection alone
    // 0.015.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "m", "geometry": [{"type": "rectangle", "name": "slab", "size": ["1", "0.2"]}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "fluid", "source": "user", "k": "0.02[W/(m*K)]", "rho": "1[kg/m^3]", "Cp": "1[J/(kg*K)]", "velocity": "user",
           "ux": "1[m/s]", "uy": "0[m/s]", "selection": {"all": true}},
          {"type": "temperature", "T0": "0[K]", "selection": {"of": ["slab"], "side": "left"}},
          {"type": "temperature", "T0": "1[K]", "selection": {"of": ["slab"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.04"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double delta = 0.02;
    double worst = 0;
    for (double x = 0.5; x < 1; x += 0.001) {
        const double want = (std::exp((x - 1) / delta) - std::exp(-1 / delta)) / (1 - std::exp(-1 / delta));
        worst = std::max(worst, std::abs(at(r, QStringLiteral("ht.T"), {x, 0.1}) - want));
    }
    qInfo("a layer just resolved: within %.4f K of its exponential", worst);
    QVERIFY2(worst < 0.008, qPrintable(QString::number(worst)));
}

void TestFemFlow::turbulentChannelAgainstDean()
{
    // Air at 20 m/s into a channel 20 mm across (its half, 10 mm, the
    // other's a symmetry) 120 half-heights long, its mesh 2.5 mm: developed
    // by 80 half-heights, its wall's shear there under Dean's, Cf = 0.073
    // Re^-0.25 (Re on the full height) - by k-ε's own (about 7 %: its limit
    // as δw goes to nought) and by its wall functions' lift-off (the wall δw
    // below the mesh's, δw half the first cell: about 1 % a mm here). 0.87
    // of Dean's at δw 0.77 mm; the wall's cells halved, 0.89 (0.43 mm) -
    // the interior's halved too, the same to 0.4 %.
    // At the wall the log layer's equilibrium: k = uτ²/√Cµ and u = uτ
    // (ln(δw+)/κ + B), uτ the shear's √(τw/ρ). The wall's drag the flow's
    // loss of momentum: the inlet's pressure on it less the outlet's gain
    // of momentum flux.
    const double rho = 1.2, mu = 1.8e-5, nu = mu / rho, U = 20;
    const double dean = 0.5 * rho * U * U * 0.073 * std::pow(U * 0.02 / nu, -0.25);
    double ratio[2] = {NAN, NAN};
    for (int fine = 0; fine < 2; ++fine) {
        const Run r = run(modelOf(turbulentDuct(false, 1200, QStringLiteral("2.5"), QString(), fine ? QStringLiteral("1.25") : QString())));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY_SETTLED(r);
        const int turns = turnsOf(r);
        const double delta = wallDistance(*r.mesh, 0, false);
        double dp = 0;
        for (double y : {1.0, 3.0, 5.0, 7.0, 9.0}) dp += (at(r, QStringLiteral("spf.p"), {1100, y}) - at(r, QStringLiteral("spf.p"), {900, y})) / 5;
        const double tau = -dp / 0.2 * 0.01;
        ratio[fine] = tau / dean;
        const double ut = std::sqrt(tau / rho), kw = at(r, QStringLiteral("spf.k"), {1000, 0}), uw = at(r, QStringLiteral("spf.u"), {1000, 0});
        const double logLaw = std::log(ut * delta * 1e-3 / nu) / 0.41 + 5.2;
        // (The momentum: the inlet's mean pressure over its 10 mm; the
        // outlet's flux ∫ρu² dy, by the midpoints of 400 strips.)
        double pin = 0, flux = 0;
        for (int j = 0; j < 400; ++j) {
            const double y = (j + 0.5) * 10.0 / 400;
            pin += at(r, QStringLiteral("spf.p"), {0, y}) * 0.01 / 400;
            const double u = at(r, QStringLiteral("spf.u"), {1200, y});
            flux += rho * u * u * 0.01 / 400;
        }
        const double drag = pin - (flux - rho * U * U * 0.01), Fx = global(r, QStringLiteral("spf.Fx_wall_spf"));
        const QString said = QStringLiteral("%1 turns; δw %2 mm; τw %3 Pa, %4 of Dean's; k at the wall %5 uτ²/√Cµ, u %6 uτ, the log law's %7; drag %8 N/m, its momentum's %9")
                                 .arg(turns).arg(delta).arg(tau).arg(tau / dean).arg(kw * std::sqrt(0.09) / (ut * ut)).arg(uw / ut).arg(logLaw).arg(Fx).arg(drag);
        qInfo("a turbulent channel: %s", qPrintable(said));
        QVERIFY2(turns > 0 && turns <= 40, qPrintable(said));
        QVERIFY2(fine ? tau / dean > 0.86 && tau / dean < 0.93 : tau / dean > 0.84 && tau / dean < 0.9, qPrintable(said));
        QVERIFY2(std::abs(kw * std::sqrt(0.09) / (ut * ut) - 1) < 0.05, qPrintable(said));
        QVERIFY2(std::abs(uw / ut / logLaw - 1) < 0.05, qPrintable(said));
        QVERIFY2(std::abs(Fx / drag - 1) < 0.01, qPrintable(said));
    }
    QVERIFY2(ratio[1] > ratio[0] + 0.012, qPrintable(QStringLiteral("%1 of Dean's, the wall's cells halved %2").arg(ratio[0]).arg(ratio[1])));
}

void TestFemFlow::turbulentPipeAgainstBlasius()
{
    // Air at 20 m/s into a pipe of radius 10 mm about its axis, 120 radii
    // long, its mesh 2.5 mm: developed by 80 radii, its wall's shear there
    // under Blasius', f = 0.316 Re^-0.25 (τw = f ρ U²/8), as the channel's
    // is under Dean's: 0.88 of it.
    const Run r = run(modelOf(turbulentDuct(true, 1200, QStringLiteral("2.5"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    const int turns = turnsOf(r);
    const double rho = 1.2, mu = 1.8e-5, nu = mu / rho, U = 20;
    double dp = 0;
    for (double x : {1.0, 3.0, 5.0, 7.0, 9.0}) dp += (at(r, QStringLiteral("spf.p"), {x, 1100}) - at(r, QStringLiteral("spf.p"), {x, 900})) / 5;
    const double tau = -dp / 0.2 * 0.01 / 2, blasius = 0.316 * std::pow(U * 0.02 / nu, -0.25) * rho * U * U / 8;
    const QString said = QStringLiteral("%1 turns; τw %2 Pa, %3 of Blasius'").arg(turns).arg(tau).arg(tau / blasius);
    QVERIFY2(turns > 0 && turns <= 40, qPrintable(said));
    QVERIFY2(tau / blasius > 0.84 && tau / blasius < 0.92, qPrintable(said));
    qInfo("a turbulent pipe: %s", qPrintable(said));
}

void TestFemFlow::turbulenceRefused()
{
    // A thin wall (its wall functions on the flow's edge only), an inlet's
    // intensity or length scale not more than 0 (where they vary too, but
    // for its ends), a flow too slow for its wall functions (warned), the
    // turns' tolerance not more than 0; too few turns said as not
    // converged; a step in time.
    QByteArray thin = duct(QStringLiteral(R"(
          {"type": "inlet", "U0": "0.01[m/s]", "selection": {"box": [-0.01, -0.01, 0.01, 2.01]}},
          {"type": "outlet", "selection": {"box": [19.99, -0.01, 20.01, 2.01]}},
          {"type": "wall", "selection": {"box": [9.99, -0.01, 10.01, 2.01]}})"),
                           true);
    thin.replace(R"("inertia": false, )", R"("turbulence": "kepsilon", )");
    const Run wall = run(modelOf(thin));
    QVERIFY2(wall.error.contains(QLatin1String("is a thin wall")), qPrintable(wall.error));
    const Run intensity = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5")).replace(R"("IT": "0.05")", R"("IT": "0")")));
    QVERIFY2(intensity.error.contains(QLatin1String("its turbulence intensity must be more than 0")), qPrintable(intensity.error));
    const Run length = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5")).replace(R"("LT": "1.4[mm]")", R"("LT": "-1[mm]")")));
    QVERIFY2(length.error.contains(QLatin1String("its turbulence length scale must be more than 0")), qPrintable(length.error));
    // ... nor where they vary: below nought, or nought, over most of it.
    const Run half = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5")).replace(R"("IT": "0.05")", R"x("IT": "if(y < 8[mm], -0.05, 0.05)")x")));
    QVERIFY2(half.error.contains(QLatin1String("Inlet: its turbulence intensity must be more than 0 all along it (-0.05 at a point of it)")), qPrintable(half.error));
    const Run none = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5")).replace(R"("LT": "1.4[mm]")", R"x("LT": "if(y < 8[mm], 0[mm], 1.4[mm])")x")));
    QVERIFY2(none.error.contains(QLatin1String("Inlet: its turbulence length scale must be more than 0 all along it (0 at a point of it)")), qPrintable(none.error));
    // ... but nought at its ends, where it meets the wall and the symmetry:
    // a mixing length's, an intensity of its profile's.
    const Run ends = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5"))
                                     .replace(R"("IT": "0.05")", R"("IT": "0.05*y*(10[mm]-y)/25[mm^2]")")
                                     .replace(R"("LT": "1.4[mm]")", R"("LT": "0.4*y*(10[mm]-y)/10[mm]")")));
    QVERIFY2(ends.error.isEmpty(), qPrintable(ends.error));
    QVERIFY_SETTLED(ends);
    // Too slow a flow for its wall functions (1 m/s, Re 1333): solved,
    // its walls' y+ (all under 11.06) said with why.
    const Run slow = run(modelOf(turbulentDuct(false, 1200, QStringLiteral("2.5")).replace(R"("U0": "20[m/s]")", R"("U0": "1[m/s]")")));
    QVERIFY2(slow.error.isEmpty(), qPrintable(slow.error));
    QVERIFY_SETTLED(slow);
    const QString slowSaid = slow.study.warnings.join(QLatin1String("; "));
    QVERIFY2(slowSaid.contains(QStringLiteral("Laminar Flow - its walls' y+ at most")) &&
                 slowSaid.contains(QStringLiteral("under the log law's 11.06: too slow a flow, or too thin a cell at its walls, for k-ε's wall functions, "
                                                  "its wall shear and eddies not to be trusted")),
             qPrintable(slowSaid));
    // ... but not the 20 m/s channel (its y+ some 50).
    const Run fast = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5"))));
    QVERIFY2(fast.error.isEmpty() && !fast.study.warnings.join(QLatin1String("; ")).contains(QLatin1String("y+")), qPrintable(fast.study.warnings.join(QLatin1String("; "))));
    QVERIFY_SETTLED(fast);
    const Run tolerance = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5"), QStringLiteral(R"(, "turbtol": "0")"))));
    QVERIFY2(tolerance.error.contains(QLatin1String("its turns' tolerance: it must be more than 0")), qPrintable(tolerance.error));
    const Run few = run(modelOf(turbulentDuct(false, 100, QStringLiteral("5"), QStringLiteral(R"(, "turns": 2)"))));
    const QString words = few.error + few.study.warnings.join(QLatin1String("; "));
    QVERIFY2(words.contains(QLatin1String("its turbulence did not converge in 2 turns")), qPrintable(words));
    QByteArray inTime = turbulentDuct(false, 100, QStringLiteral("5"));
    inTime.replace(R"({"type": "stationary"})", R"({"type": "transient", "times": "0, 1[ms]"})");
    const Run stepped = run(modelOf(inTime));
    QVERIFY2(stepped.error.contains(QStringLiteral("its k-ε turbulence is solved at rest (a stationary step), not in time")), qPrintable(stepped.error));
}


void TestFemFlow::turbulentPipeHeated()
{
    // Air at 20 m/s up a pipe 10 mm round (Re 26,700, Pr 0.704), heated
    // 1000 W/m² through its wall, then its wall held at 330 K: far up it
    // (45 to 55 diameters) its Nusselt number against Gnielinski's 64.35,
    // within 5 % - its eddies conducting Cp µt/Prt, its wall's fluid at δw
    // joined to the wall by the thermal law of the wall. The wall's own
    // temperature under the flux T + q/hw; under the held temperature the
    // flux hw (Tw - T) as the bulk's rise has it.
    auto heated = [](const QByteArray& wall) {
        QByteArray json = turbulentDuct(true, 1200, QStringLiteral("2.5"));
        json.replace(R"("mu": "1.8e-5[Pa*s]")", R"("mu": "1.8e-5[Pa*s]", "k": "0.0257[W/(m*K)]", "Cp": "1005[J/(kg*K)]")");
        json.replace(R"({"of": ["duct"], "side": "top"}}]}])", R"({"of": ["duct"], "side": "top"}}]},
          {"type": "heat", "tag": "ht", "features": [
            {"type": "fluid", "selection": {"all": true}}, )" + wall + R"(,
            {"type": "temperature", "T0": "293.15[K]", "selection": {"of": ["duct"], "side": "bottom"}}]}])");
        return run(modelOf(json));
    };
    constexpr double Gnielinski = 64.35, RhoUCp = 1.2 * 20 * 1005, Q = 1000;
    // The mixing cup's temperature at z (mm).
    auto bulk = [](const Run& r, double z) {
        double sut = 0, su = 0;
        for (int i = 0; i < 200; ++i) {
            const double rr = (i + 0.5) / 200 * 10, w = at(r, QStringLiteral("spf.v"), {rr, z}) * rr;
            sut += w * at(r, QStringLiteral("ht.T"), {rr, z});
            su += w;
        }
        return sut / su;
    };
    const Run flux = heated(R"({"type": "flux", "kind": "general", "q0": "1000[W/m^2]", "selection": {"of": ["duct"], "side": "right"}})");
    QVERIFY2(flux.error.isEmpty(), qPrintable(flux.error));
    QVERIFY_SETTLED(flux);
    double nu = 0;
    QString said;
    for (double z : {900.0, 1000.0, 1100.0}) {
        const double hw = at(flux, QStringLiteral("ht.hw"), {9.999, z}), tw = at(flux, QStringLiteral("ht.T"), {10, z}) + Q / hw;
        // (Its heat all carried: the bulk's rise q 2πR z/(ṁ Cp).)
        const double tb = bulk(flux, z), rise = 293.15 + Q * 2 * z * 1e-3 / (RhoUCp * 0.01);
        QVERIFY2(std::abs(tb - rise) < 0.02, qPrintable(says(tb, rise)));
        nu += Q / (tw - tb) * 0.02 / 0.0257 / 3;
        said += QStringLiteral("z %1 mm: hw %2, the wall %3 K, the bulk %4 K; ").arg(z).arg(hw, 0, 'f', 2).arg(tw, 0, 'f', 3).arg(tb, 0, 'f', 3);
    }
    said += QStringLiteral("Nu %1 (Gnielinski's %2)").arg(nu, 0, 'f', 2).arg(Gnielinski);
    qInfo("a heated turbulent pipe: %s", qPrintable(said));
    QVERIFY2(nu > 0.95 * Gnielinski && nu < 1.05 * Gnielinski, qPrintable(said));
    // Its eddies conduct, its flux theirs too: in the core some 80 times the
    // air's; near the wall the heat on its way in.
    const double kt = at(flux, QStringLiteral("ht.kt"), {5, 1000}), qr = at(flux, QStringLiteral("ht.qx"), {9, 1000});
    QVERIFY2(kt > 50 * 0.0257 && kt < 150 * 0.0257, qPrintable(says(kt, 2.0)));
    QVERIFY2(qr < -0.75 * Q && qr > -1.15 * Q, qPrintable(says(qr, -Q)));
    // Held at 330 K: the flux from the wall's hw as the bulk's rise has it.
    const Run held = heated(R"({"type": "temperature", "T0": "330[K]", "selection": {"of": ["duct"], "side": "right"}})");
    QVERIFY2(held.error.isEmpty(), qPrintable(held.error));
    QVERIFY_SETTLED(held);
    double nuHeld = 0;
    said.clear();
    for (double z : {900.0, 1000.0, 1100.0}) {
        const double hw = at(held, QStringLiteral("ht.hw"), {9.999, z}), q = hw * (330 - at(held, QStringLiteral("ht.T"), {10, z}));
        const double tb = bulk(held, z), risen = (bulk(held, z + 20) - bulk(held, z - 20)) / 0.04 * RhoUCp * 0.01 / 2;
        QVERIFY2(std::abs(q / risen - 1) < 0.03, qPrintable(says(q, risen)));
        nuHeld += q / (330 - tb) * 0.02 / 0.0257 / 3;
        said += QStringLiteral("z %1 mm: q %2 W/m² (the bulk's rise %3); ").arg(z).arg(q, 0, 'f', 1).arg(risen, 0, 'f', 1);
    }
    said += QStringLiteral("Nu %1").arg(nuHeld, 0, 'f', 2);
    qInfo("a turbulent pipe's wall held: %s", qPrintable(said));
    QVERIFY2(nuHeld > 0.95 * Gnielinski && nuHeld < 1.05 * Gnielinski, qPrintable(said));
}

void TestFemFlow::turbulentHeatRefused()
{
    // A turbulent Prandtl number not above 0, said; 0.85 taken.
    auto model = [](const QString& prt) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["100", "10"]}],
            "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "k": "0.0257[W/(m*K)]", "Cp": "1005[J/(kg*K)]",
                           "selection": {"all": true}}],
            "physics": [{"type": "flow", "tag": "spf", "turbulence": "kepsilon", "features": [
              {"type": "inlet", "U0": "20[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}},
              {"type": "symmetry", "selection": {"of": ["duct"], "side": "top"}}]},
              {"type": "heat", "tag": "ht", "features": [
              {"type": "fluid", "Prt": "%1", "selection": {"all": true}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "temperature", "T0": "350[K]", "selection": {"of": ["duct"], "side": "bottom"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "5"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(prt)
            .toUtf8();
    };
    const Run zero = run(modelOf(model(QStringLiteral("0"))));
    QVERIFY2(zero.error.contains(QStringLiteral("its turbulent Prandtl number must be more than 0")), qPrintable(zero.error));
    const Run taken = run(modelOf(model(QStringLiteral("0.85"))));
    QVERIFY2(taken.error.isEmpty(), qPrintable(taken.error));
    QVERIFY_SETTLED(taken);
    QVERIFY(at(taken, QStringLiteral("ht.T"), {90, 1}) > 300.5);
}

void TestFemFlow::turbulentPipeThroughASolid()
{
    // The heated pipe in a steel tube 2 mm thick (k 15), heated 833.3 W/m²
    // round its outside - 1000 W/m² through its bore: its inner wall's
    // Nusselt number the plain pipe's, Gnielinski's within 5 %; across the
    // steel q R ln(12/10)/k = 0.1216 K; the fluid's nodes on the wall
    // apart from the steel's by q/hw. Its heat transfer before the flow in
    // the model (the flow's walls known all the same).
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "space": "axisymmetric",
        "geometry": [{"type": "rectangle", "name": "duct", "size": ["10", "1200"]},
                     {"type": "rectangle", "name": "tube", "position": ["10", "0"], "size": ["2", "1200"]}],
        "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "k": "0.0257[W/(m*K)]", "Cp": "1005[J/(kg*K)]",
                       "selection": {"only": ["duct"]}},
                      {"label": "steel", "k": "15[W/(m*K)]", "rho": "7800[kg/m^3]", "Cp": "500[J/(kg*K)]", "selection": {"only": ["tube"]}}],
        "physics": [{"type": "heat", "tag": "ht", "features": [
            {"type": "fluid", "selection": {"only": ["duct"]}},
            {"type": "solid", "selection": {"only": ["tube"]}},
            {"type": "flux", "kind": "general", "q0": "1000[W/m^2]*10/12", "selection": {"of": ["tube"], "side": "right"}},
            {"type": "temperature", "T0": "293.15[K]", "selection": {"of": ["duct"], "side": "bottom"}}]},
          {"type": "flow", "tag": "spf", "turbulence": "kepsilon", "selection": {"only": ["duct"]}, "features": [
            {"type": "inlet", "U0": "20[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"of": ["duct"], "side": "bottom"}},
            {"type": "outlet", "selection": {"of": ["duct"], "side": "top"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "2.5"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    constexpr double Q = 1000, Gnielinski = 64.35;
    double nu = 0;
    QString said;
    for (double z : {900.0, 1000.0, 1100.0}) {
        const double inner = at(r, QStringLiteral("ht.T"), {10.001, z}), outer = at(r, QStringLiteral("ht.T"), {12, z});
        const double fluid = at(r, QStringLiteral("ht.T"), {9.999, z}), hw = at(r, QStringLiteral("ht.hw"), {9.999, z});
        const double tb = 293.15 + Q * 2 * z * 1e-3 / (1.2 * 20 * 1005 * 0.01);
        // (Across the steel, conducted; across the wall function, q/hw.)
        QVERIFY2(std::abs((outer - inner) / (Q * 0.01 * std::log(1.2) / 15) - 1) < 0.03, qPrintable(says(outer - inner, 0.1216)));
        QVERIFY2(std::abs((inner - fluid) * hw / Q - 1) < 0.05, qPrintable(says((inner - fluid) * hw, Q)));
        nu += Q / (inner - tb) * 0.02 / 0.0257 / 3;
        said += QStringLiteral("z %1 mm: the steel %2 to %3 K, the fluid on the wall %4 K, hw %5; ")
                    .arg(z)
                    .arg(inner, 0, 'f', 3)
                    .arg(outer, 0, 'f', 3)
                    .arg(fluid, 0, 'f', 3)
                    .arg(hw, 0, 'f', 2);
    }
    said += QStringLiteral("Nu %1 (Gnielinski's %2)").arg(nu, 0, 'f', 2).arg(Gnielinski);
    qInfo("a turbulent pipe in a steel tube: %s", qPrintable(said));
    // At the inlet's corner the air's node held at 293.15 K, the steel's
    // beside it free - warmer, its heat on its way in.
    const double air = at(r, QStringLiteral("ht.T"), {9.999, 0.001}), steel = at(r, QStringLiteral("ht.T"), {10.001, 0.001});
    QVERIFY2(std::abs(air - 293.15) < 0.01, qPrintable(says(air, 293.15)));
    QVERIFY2(steel > 293.15 + 1, qPrintable(says(steel, 295.0)));
    QVERIFY2(nu > 0.95 * Gnielinski && nu < 1.05 * Gnielinski, qPrintable(said));
    // The error the heat's refinement weighs: the air's cells on the wall
    // read its values, not the steel's - no jump of q/hw across them, their
    // largest past the inlet's (z 200 mm on) below the air's largest off
    // the wall (0.18 against 0.34; the steel's read, 5.5 against 3.7).
    {
        int fi = -1;
        for (int i = 0; i < int(r.solution->fields().size()); ++i)
            if (r.solution->fields()[std::size_t(i)].tag == QLatin1String("ht")) fi = i;
        const std::vector<double> eta = errorIndicators(*r.solution, fi);
        const Mesh& mesh = *r.mesh;
        double wall = 0, air = 0;
        for (int t = 0; t < int(mesh.triangles.size()); ++t) {
            double rmax = 0, zmin = INFINITY;
            for (int k : mesh.triangles[std::size_t(t)]) {
                rmax = std::max(rmax, mesh.nodes[std::size_t(k)].x());
                zmin = std::min(zmin, mesh.nodes[std::size_t(k)].y());
            }
            const double e = eta[std::size_t(t)];
            if (rmax > 10.0001) continue;
            if (rmax < 9.9999) air = std::max(air, e);
            else if (zmin > 200) wall = std::max(wall, e);
        }
        QVERIFY2(wall < air, qPrintable(QStringLiteral("the wall's cells %1, the air's %2").arg(wall).arg(air)));
    }
}

void TestFemFlow::whatComesAfterATurbulentFlow()
{
    // A heat a turbulent flow carries, listed before it: the flow solved
    // once, then the heat - nothing of the heat's feeds back. (In turn till
    // they agreed, the flow was solved three times.)
    auto model = [](int turns, const QString& step = QStringLiteral(R"({"type": "stationary"})")) {
        return modelOf(QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "ch", "size": ["100", "5"]}],
            "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "k": "0.0257[W/(m*K)]", "Cp": "1005[J/(kg*K)]",
                           "selection": {"all": true}}],
            "physics": [{"type": "heat", "tag": "ht", "features": [
                {"type": "fluid", "selection": {"all": true}},
                {"type": "temperature", "T0": "293.15[K]", "selection": {"of": ["ch"], "side": "left"}},
                {"type": "temperature", "T0": "313.15[K]", "selection": {"of": ["ch"], "side": "bottom"}}]},
              {"type": "flow", "tag": "spf", "turbulence": "kepsilon", "turns": %1, "features": [
                {"type": "inlet", "U0": "15[m/s]", "selection": {"of": ["ch"], "side": "left"}},
                {"type": "outlet", "selection": {"of": ["ch"], "side": "right"}},
                {"type": "symmetry", "selection": {"of": ["ch"], "side": "top"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1.5"}}],
          "studies": [{"type": "study", "steps": [%2]}]})json").arg(turns).arg(step).toUtf8());
    };
    Run r = run(model(300));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    const QString log = r.solution->log.join(QLatin1Char('\n'));
    QVERIFY2(log.count(QLatin1String("its turbulence at rest in")) == 1 && !log.contains(QLatin1String("relative change")), qPrintable(log));
    QVERIFY2(global(r, QStringLiteral("ht.Tmax")) > 297, qPrintable(says(global(r, QStringLiteral("ht.Tmax")), 299.9)));
    // Its turns too few: refused, the heat named - it was shown at 293.15 K
    // all over, as if solved, beside a warning of the flow's.
    r = run(model(2));
    QVERIFY2(r.error.contains(QLatin1String("its turbulence did not converge in 2 turns")) && r.error.contains(QLatin1String("Not solved after it: Heat Transfer")),
             qPrintable(r.error + r.study.warnings.join(QLatin1Char('\n'))));
    // The same in a Frequency Domain step.
    r = run(model(2, QStringLiteral(R"({"type": "frequency", "frequencies": "50[Hz]"})")));
    QVERIFY2(r.error.contains(QLatin1String("its turbulence did not converge in 2 turns")) && r.error.contains(QLatin1String("Not solved after it: Heat Transfer")),
             qPrintable(r.error + r.study.warnings.join(QLatin1Char('\n'))));
    // Alone, what it reached is kept, with its warning.
    Model alone = model(2);
    for (Node& c : alone.component().children)
        if (c.type == QLatin1String("heat")) c.enabled = false;
    r = run(alone);
    QVERIFY2(r.error.isEmpty() && r.study.warnings.join(QLatin1Char('\n')).contains(QLatin1String("did not converge in 2 turns")), qPrintable(r.error));
}

void TestFemFlow::turbulentHeatLowPrandtl()
{
    // A fluid of the air's flow and Prandtl number 0.025 (a liquid
    // metal's), then 0.0125: its walls' y+ 6 to 12, inside the conduction
    // layer (below Prt/(κ Pr), 83 and 166) where the log law alone is
    // below nought; their hw k/δw - twice as much for twice the
    // conductivity, never below nought; its temperature between the
    // inlet's and the wall's.
    auto model = [](double k) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["100", "10"]}],
            "materials": [{"label": "melt", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "k": "%1[W/(m*K)]", "Cp": "1005[J/(kg*K)]",
                           "selection": {"all": true}}],
            "physics": [{"type": "heat", "tag": "ht", "features": [
              {"type": "fluid", "selection": {"all": true}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "temperature", "T0": "350[K]", "selection": {"of": ["duct"], "side": "bottom"}}]},
              {"type": "flow", "tag": "spf", "turbulence": "kepsilon", "features": [
              {"type": "inlet", "U0": "2[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}},
              {"type": "symmetry", "selection": {"of": ["duct"], "side": "top"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "5"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(k)
            .toUtf8();
    };
    const double k = 1.8e-5 * 1005 / 0.025;
    const Run one = run(modelOf(model(k))), two = run(modelOf(model(2 * k)));
    QVERIFY2(one.error.isEmpty(), qPrintable(one.error));
    QVERIFY_SETTLED(one);
    QVERIFY2(two.error.isEmpty(), qPrintable(two.error));
    QVERIFY_SETTLED(two);
    QString said;
    for (double x : {20.0, 40.0, 60.0, 80.0}) {
        const double h1 = at(one, QStringLiteral("ht.hw"), {x, 0.01}), h2 = at(two, QStringLiteral("ht.hw"), {x, 0.01});
        said += QStringLiteral("x %1 mm: hw %2, %3; ").arg(x).arg(h1, 0, 'f', 1).arg(h2, 0, 'f', 1);
        QVERIFY2(h1 > 0 && h2 > 0, qPrintable(said));
        QVERIFY2(std::abs(h2 / h1 - 2) < 0.01, qPrintable(said));
        for (const Run* r : {&one, &two}) {
            const double t = at(*r, QStringLiteral("ht.T"), {x, 2});
            QVERIFY2(t > 299.9 && t < 350.1, qPrintable(says(t, 325)));
        }
    }
    qInfo("a low Prandtl number's walls: %s", qPrintable(said));
}

void TestFemFlow::turbulentWallHeldOverASolid()
{
    // A channel's turbulent air over a steel plate, the wall between them
    // held at 350 K: the steel's side held (the wall's own temperature),
    // the air's on it hw apart - whichever side of each edge the mesher
    // put first.
    auto model = [](const QString& plate) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm",
            "geometry": [{"type": "rectangle", "name": "duct", "size": ["100", "10"]},
                         {"type": "rectangle", "name": "plate", "position": ["0", "-2"], "size": ["%1", "2"]}],
            "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "k": "0.0257[W/(m*K)]", "Cp": "1005[J/(kg*K)]",
                           "selection": {"only": ["duct"]}},
                          {"label": "steel", "k": "15[W/(m*K)]", "rho": "7800[kg/m^3]", "Cp": "500[J/(kg*K)]", "selection": {"only": ["plate"]}}],
            "physics": [{"type": "heat", "tag": "ht", "features": [
              {"type": "fluid", "selection": {"only": ["duct"]}},
              {"type": "solid", "selection": {"only": ["plate"]}},
              {"type": "temperature", "T0": "300[K]", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "temperature", "T0": "350[K]", "selection": {"of": ["duct"], "side": "bottom"}}]},
              {"type": "flow", "tag": "spf", "turbulence": "kepsilon", "selection": {"only": ["duct"]}, "features": [
              {"type": "inlet", "U0": "5[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}},
              {"type": "symmetry", "selection": {"of": ["duct"], "side": "top"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "2"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(plate)
            .toUtf8();
    };
    const Run r = run(modelOf(model(QStringLiteral("100"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    QString said;
    for (double x : {10.0, 30.0, 50.0, 70.0, 90.0}) {
        const double steel = at(r, QStringLiteral("ht.T"), {x, -0.001}), air = at(r, QStringLiteral("ht.T"), {x, 0.001});
        const double hw = at(r, QStringLiteral("ht.hw"), {x, 0.001});
        said += QStringLiteral("x %1 mm: the steel %2 K, the air %3 K, hw %4; ").arg(x).arg(steel, 0, 'f', 4).arg(air, 0, 'f', 3).arg(hw, 0, 'f', 2);
        QVERIFY2(std::abs(steel - 350) < 1e-6, qPrintable(said));
        QVERIFY2(air > 300 && air < 349, qPrintable(said));
        QVERIFY2(hw > 0 && std::isfinite(hw), qPrintable(said));
    }
    qInfo("a turbulent wall held over a solid: %s", qPrintable(said));
    // The plate under half the channel (the wall split where it ends):
    // over the steel the steel held, past it the air's wall held beyond
    // its wall function.
    const Run half = run(modelOf(model(QStringLiteral("50"))));
    QVERIFY2(half.error.isEmpty(), qPrintable(half.error));
    QVERIFY_SETTLED(half);
    const double steel = at(half, QStringLiteral("ht.T"), {25, -0.001}), past = at(half, QStringLiteral("ht.T"), {75, 0.001});
    QVERIFY2(std::abs(steel - 350) < 1e-6, qPrintable(says(steel, 350)));
    QVERIFY2(past > 300 && past < 349, qPrintable(says(past, 320)));
}

void TestFemFlow::turbulentChannelSlowAndTilted()
{
    // The channel at 3 m/s (Re 4000 on its full height): its walls' y+
    // near the log law's 11, uτ there the larger of the log layer's and
    // the sublayer's and δw+ floored at 11.06 - 0.90 of Dean's (uτ of k
    // alone 0.81; no floor 0.915).
    const double rho = 1.2, mu = 1.8e-5, nu = mu / rho;
    auto dean = [&](double U) { return 0.5 * rho * U * U * 0.073 * std::pow(U * 0.02 / nu, -0.25); };
    {
        const Run r = run(modelOf(turbulentDuct(false, 1200, QStringLiteral("2.5")).replace(R"("U0": "20[m/s]")", R"("U0": "3[m/s]")")));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY_SETTLED(r);
        double dp = 0;
        for (double y : {1.0, 3.0, 5.0, 7.0, 9.0}) dp += (at(r, QStringLiteral("spf.p"), {1100, y}) - at(r, QStringLiteral("spf.p"), {900, y})) / 5;
        const double ratio = -dp / 0.2 * 0.01 / dean(3);
        qInfo("a slow turbulent channel: %.4f of Dean's", ratio);
        QVERIFY2(ratio > 0.88 && ratio < 0.91, qPrintable(says(ratio, 0.898)));
    }
    // The 20 m/s channel turned 30° from the axes: its wall's shear Dean's
    // as along x (0.87), nothing through its wall (0.08 mm/s; its
    // penalty gone, 50 mm/s and 0.002 of Dean's).
    const double c = std::cos(M_PI / 6), sn = std::sin(M_PI / 6), L = 1200, H = 10;
    auto pt = [&](double a, double b) { return QPointF(a * c - b * sn, a * sn + b * c); };
    auto P = [&](double a, double b) { return QStringLiteral(R"(["%1", "%2"])").arg(pt(a, b).x(), 0, 'f', 6).arg(pt(a, b).y(), 0, 'f', 6); };
    const QString json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "polygon", "name": "duct", "points": [%1, %2, %3, %4]}],
        "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "turbulence": "kepsilon", "features": [
          {"type": "inlet", "U0": "20[m/s]", "IT": "0.05", "LT": "1.4[mm]", "selection": {"box": [%5, -0.01, 0.01, %6]}},
          {"type": "outlet", "selection": {"box": [%7, %8, %9, %10]}},
          {"type": "symmetry", "selection": {"box": [%11, %12, %13, %14]}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "2.5"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                             .arg(P(0, 0), P(L, 0), P(L, H), P(0, H))
                             .arg(-H * sn - 0.01).arg(H * c + 0.01)
                             .arg(L * c - H * sn - 0.01).arg(L * sn - 0.01).arg(L * c + 0.01).arg(L * sn + H * c + 0.01)
                             .arg(-H * sn - 0.01).arg(H * c - 0.01).arg(L * c - H * sn + 0.01).arg(L * sn + H * c + 0.01);
    const Run r = run(modelOf(json.toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    double dp = 0, through = 0;
    for (double y : {1.0, 3.0, 5.0, 7.0, 9.0}) {
        const QPointF p1 = pt(1100, y), p0 = pt(900, y);
        dp += (at(r, QStringLiteral("spf.p"), {p1.x(), p1.y()}) - at(r, QStringLiteral("spf.p"), {p0.x(), p0.y()})) / 5;
    }
    for (double a : {700.0, 800.0, 900.0, 1000.0, 1100.0}) {
        const QPointF w = pt(a, 0.0001);
        through = std::max(through, std::abs(-sn * at(r, QStringLiteral("spf.u"), {w.x(), w.y()}) + c * at(r, QStringLiteral("spf.v"), {w.x(), w.y()})));
    }
    const double ratio = -dp / 0.2 * 0.01 / dean(20);
    const QString said = QStringLiteral("%1 of Dean's, %2 mm/s through the wall").arg(ratio).arg(through * 1e3);
    qInfo("a tilted turbulent channel: %s", qPrintable(said));
    QVERIFY2(ratio > 0.84 && ratio < 0.9, qPrintable(said));
    QVERIFY2(through < 1e-3, qPrintable(said));
}

void TestFemFlow::turbulentCouette()
{
    // A gap 10 mm high, its lid sliding at 20 m/s over a wall at rest, the
    // linear profile coming in: by the middle of its 400 mm the turbulent
    // Couette flow's - u(y) + u(10 mm - y) 20 m/s (its wall functions on
    // each wall the same, the lid's of its slip against it), no pressure
    // to drive it, the two walls' drags equal and opposite.
    const QString json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "gap", "size": ["400", "10"]}],
        "materials": [{"label": "air", "rho": "1.2[kg/m^3]", "mu": "1.8e-5[Pa*s]", "selection": {"all": true}}],
        "physics": [{"type": "flow", "tag": "spf", "turbulence": "kepsilon", "features": [
          {"type": "wall", "moving": true, "uw": "20[m/s]", "selection": {"of": ["gap"], "side": "top"}},
          {"type": "inlet", "kind": "velocity", "u0": "20[m/s]*y/10[mm]", "v0": "0[m/s]", "IT": "0.05", "LT": "1[mm]", "selection": {"of": ["gap"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["gap"], "side": "right"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "2.5"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json");
    const Run r = run(modelOf(json.toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    QString said;
    double worst = 0;
    for (double y : {1.0, 3.0, 5.0}) {
        const double sum = at(r, QStringLiteral("spf.u"), {200, y}) + at(r, QStringLiteral("spf.u"), {200, 10 - y});
        worst = std::max(worst, std::abs(sum - 20));
        said += QStringLiteral("u(%1) + u(%2) %3 m/s; ").arg(y).arg(10 - y).arg(sum, 0, 'f', 3);
    }
    const double dp = at(r, QStringLiteral("spf.p"), {300, 5}) - at(r, QStringLiteral("spf.p"), {100, 5});
    const double still = global(r, QStringLiteral("spf.Fx_wall_spf")), lid = global(r, QStringLiteral("spf.Fx_wall1"));
    said += QStringLiteral("Δp %1 Pa; the wall's Fx %2 N/m, the lid's %3").arg(dp, 0, 'f', 2).arg(still).arg(lid);
    qInfo("a turbulent Couette flow: %s", qPrintable(said));
    QVERIFY2(worst < 0.2, qPrintable(said));
    QVERIFY2(std::abs(dp) < 5, qPrintable(said));
    QVERIFY2(still > 0 && lid < 0 && std::abs(still + lid) < 0.15 * still, qPrintable(said));
}

void TestFemFlow::speciesUpwindedAboutTheAxis()
{
    // c carried along the axis and diffusing, its source -D∇²c, held on
    // three sides: what the elements hold exactly, their upwinding's
    // residual the divergence's whole. About the axis that is
    // (1/r)∂(r ∂c/∂r)/∂r - not ∂²c/∂r² alone, nought on a linear element:
    // c = (r/1 mm)², 4 per mm², was 0.011 off on quadratic elements and
    // c = r/1 mm, 1/(r·1 mm), 0.014 on linear ones -; in the plane ∂²c/∂x².
    struct Case {
        bool axi;
        bool linear;
        const char* source;   // -D∇²c, mol/(m³ s)
        const char* c;        // of its coordinate across, mm
    };
    const Case cases[] = {
        {true, false, "-1e-6[m^2/s]*4e6[1/m^2]*1[mol/m^3]", "(%1/1[mm])^2"},
        {false, false, "-1e-6[m^2/s]*2e6[1/m^2]*1[mol/m^3]", "(%1/1[mm])^2"},
        {true, true, "-1e-6[m^2/s]/(r*1[mm])*1[mol/m^3]", "%1/1[mm]"},
    };
    for (const Case& k : cases) {
        const QString across = k.axi ? QStringLiteral("r") : QStringLiteral("x");
        const QString json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", %1 "geometry": [{"type": "rectangle", "name": "box", "size": ["10", "20"]}],
            "physics": [{"type": "species", "tag": "tds", %2 "features": [
              {"type": "transport", "D": "1e-6[m^2/s]", "velocity": "user", "ux": "0[m/s]", "uy": "0.01[m/s]", "selection": {"all": true}},
              {"type": "reaction", "R": "%3", "selection": {"all": true}},
              {"type": "concentration", "c0": "%4*1[mol/m^3]", "selection": {"of": ["box"], "side": ["right", "top", "bottom"]}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
                                 .arg(k.axi ? QStringLiteral(R"("space": "axisymmetric",)") : QString(),
                                      k.linear ? QStringLiteral(R"("order": "1",)") : QString(), QString::fromLatin1(k.source),
                                      QString::fromLatin1(k.c).arg(across));
        const Run r = run(modelOf(json.toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        double worst = 0;
        for (double x : {0.0, 0.3, 1.0, 2.5, 5.0, 8.0})
            for (double y : {3.0, 10.0, 17.0}) worst = std::max(worst, std::abs(at(r, QStringLiteral("tds.c"), {x, y}) - (k.linear ? x : x * x)));
        QVERIFY2(worst < 1e-9, qPrintable(QStringLiteral("%1, %2 elements: largest error %3")
                                              .arg(k.axi ? "about the axis" : "in the plane", k.linear ? "linear" : "quadratic")
                                              .arg(worst)));
    }
}

void TestFemFlow::aSlowLuTurnsToEigen()
{
    // A flow's Jacobians whose fresh factorizations by Accelerate grow slow
    // (a k-epsilon flow's later ones: minutes each) are factorized by
    // Eigen's LU from the next on - here any after a pattern's first
    // (QUCS_FEM_ACCELERATE_SLOW "0,0") -, the flow solved the same.
    setDirectSolver(DirectSolver::Accelerate);
    const QByteArray from = qgetenv("QUCS_FEM_ACCELERATE_FROM");
    const struct Reset {
        QByteArray from;
        ~Reset()
        {
            setDirectSolver(DirectSolver::Automatic);
            qunsetenv("QUCS_FEM_ACCELERATE_SLOW");
            if (from.isNull())
                qunsetenv("QUCS_FEM_ACCELERATE_FROM");
            else
                qputenv("QUCS_FEM_ACCELERATE_FROM", from);
        }
    } reset{from};
    qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
    if (!acceleratedLu()) QSKIP("Accelerate's LU is not in this build or on this macOS");
    const Model model = modelOf(turbulentDuct(false, 100, QStringLiteral("5")));
    const SolverUse first = solverUse();
    const Run usual = run(model);
    const SolverUse before = solverUse();
    QVERIFY2(usual.error.isEmpty(), qPrintable(usual.error));
    QVERIFY_SETTLED(usual);
    // (Accelerate's alone by default.)
    QCOMPARE(before.eigenLu - first.eigenLu, 0LL);
    QVERIFY(before.accelerateLu - first.accelerateLu > 2);
    qputenv("QUCS_FEM_ACCELERATE_SLOW", "0,0");
    const Run turned = run(model);
    const SolverUse after = solverUse();
    QVERIFY2(turned.error.isEmpty(), qPrintable(turned.error));
    QVERIFY_SETTLED(turned);
    const QString said = QStringLiteral("%1 of Accelerate's LUs, %2 of Eigen's").arg(after.accelerateLu - before.accelerateLu).arg(after.eigenLu - before.eigenLu);
    QVERIFY2(after.eigenLu > before.eigenLu, qPrintable(said));
    qInfo("a slow LU's flow: %s", qPrintable(said));
    for (const QString& field : {QStringLiteral("spf.u"), QStringLiteral("spf.k"), QStringLiteral("spf.p")}) {
        const double a = at(usual, field, {80, 5}), b = at(turned, field, {80, 5});
        QVERIFY2(std::abs(a - b) <= 1e-6 * std::max(std::abs(a), 1e-3),
                 qPrintable(QStringLiteral("%1 %2 against %3; %4").arg(field).arg(b, 0, 'g', 12).arg(a, 0, 'g', 12).arg(said)));
    }
}

void TestFemFlow::speciesPlugFlowReaction()
{
    // A species carried at U through a channel 200 mm long, held at 1 where
    // it comes in, consumed at k c and diffusing at D: c = exp(λx), λ = (U
    // - √(U² + 4kD))/(2D) - Danckwerts' far from the outlet.
    const QString json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "chan", "size": ["200", "10"]}],
        "physics": [{"type": "species", "tag": "tds", "features": [
          {"type": "transport", "D": "1e-5[m^2/s]", "velocity": "user", "ux": "0.01[m/s]", "uy": "0[m/s]", "selection": {"all": true}},
          {"type": "reaction", "R": "-0.1[1/s]*tds.c", "selection": {"all": true}},
          {"type": "concentration", "c0": "1[mol/m^3]", "selection": {"of": ["chan"], "side": "left"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "2.5"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json");
    const Run r = run(modelOf(json.toUtf8()));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double U = 0.01, k = 0.1, D = 1e-5, lambda = (U - std::sqrt(U * U + 4 * k * D)) / (2 * D);
    QString said;
    double worst = 0;
    for (double x : {25.0, 50.0, 100.0, 150.0}) {
        const double c = at(r, QStringLiteral("tds.c"), {x, 5}), exact = std::exp(lambda * x * 1e-3);
        worst = std::max(worst, std::abs(c / exact - 1));
        said += QStringLiteral("x %1 mm: c %2 (%3); ").arg(x).arg(c, 0, 'g', 6).arg(exact, 0, 'g', 6);
    }
    qInfo("a plug flow's first-order reaction: %s", qPrintable(said));
    QVERIFY2(worst < 1e-4, qPrintable(said));
    // Its total flux the carried U c and the diffusive -D λ c.
    const double cx = std::exp(lambda * 0.1), total = at(r, QStringLiteral("tds.tfluxx"), {100, 5});
    QVERIFY2(near(total, (U - D * lambda) * cx, 1e-3), qPrintable(says(total, (U - D * lambda) * cx)));
    QVERIFY2(near(at(r, QStringLiteral("tds.dfluxx"), {100, 5}), -D * lambda * cx, 1e-2), qPrintable(says(at(r, QStringLiteral("tds.dfluxx"), {100, 5}), -D * lambda * cx)));
    // The same consumed at an Arrhenius rate, A exp(-Ea/(R T)) c, of a
    // heat transfer's 350 K: its k 0.1 1/s.
    QString hot = json;
    hot.replace(R"("R": "-0.1[1/s]*tds.c")", R"("R": "-0.1[1/s]*exp(-50[kJ/mol]/R_const*(1/ht.T - 1/350[K]))*tds.c")");
    hot.replace(R"("mesh":)", R"("materials": [{"label": "m", "k": "1[W/(m*K)]", "selection": {"all": true}}],
        "mesh":)");
    hot.replace(R"("physics": [)", R"("physics": [{"type": "heat", "tag": "ht", "features": [
          {"type": "solid", "selection": {"all": true}},
          {"type": "temperature", "T0": "350[K]", "selection": {"of": ["chan"], "side": ["left", "right", "top", "bottom"]}}]},
          )");
    const Run arrhenius = run(modelOf(hot.toUtf8()));
    QVERIFY2(arrhenius.error.isEmpty(), qPrintable(arrhenius.error));
    const double c = at(arrhenius, QStringLiteral("tds.c"), {100, 5}), exact = std::exp(lambda * 0.1);
    QVERIFY2(near(c, exact, 1e-4), qPrintable(says(c, exact)));
}

void TestFemFlow::speciesFromTheWalls()
{
    // heatCarriedFromTheWalls' channel, a species for its heat: walls held
    // at nought, 1 coming in, D = k/(ρ Cp) - far down it c decays as
    // exp(-λx), λ = Sh D/(U H²), the Sherwood number 7.5407 as the
    // Nusselt number is. The velocity from the flow solved, then as given.
    auto model = [](const QString& velocity) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "parameters": [{"name": "H", "expression": "1[mm]"}, {"name": "U", "expression": "0.01[m/s]"}],
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "duct", "size": ["40", "1"]}],
            "materials": [{"label": "fluid", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}}],
            "physics": [{"type": "flow", "tag": "spf", "features": [
              {"type": "inlet", "U0": "6*U*y*(H-y)/H^2", "selection": {"of": ["duct"], "side": "left"}},
              {"type": "outlet", "selection": {"of": ["duct"], "side": "right"}}]},
              {"type": "species", "tag": "tds", "features": [
              {"type": "transport", "D": "5e-8[m^2/s]", %1 "selection": {"all": true}},
              {"type": "concentration", "c0": "0[mol/m^3]", "selection": {"of": ["duct"], "side": ["top", "bottom"]}},
              {"type": "concentration", "c0": "1[mol/m^3]", "selection": {"of": ["duct"], "side": "left"}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.125"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(velocity)
            .toUtf8();
    };
    double shs[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        const Run r = run(modelOf(model(k == 0 ? QStringLiteral(R"("velocity": "flow",)")
                                               : QStringLiteral(R"("velocity": "user", "ux": "6*U*y*(H-y)/H^2", "uy": "0[m/s]",)"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const double c1 = at(r, QStringLiteral("tds.c"), {20, 0.5}), c2 = at(r, QStringLiteral("tds.c"), {35, 0.5});
        const double lambda = std::log(c1 / c2) / 0.015;
        shs[k] = lambda * 0.01 * 1e-6 / 5e-8;
        qInfo("a species carried (%s): Sh %.4f (7.5407)", k == 0 ? "the flow's velocity" : "a velocity given", shs[k]);
        QVERIFY2(near(shs[k], 7.5407, 0.002), qPrintable(says(shs[k], 7.5407)));
        // Its flux into the walls down the gradient: out of the fluid.
        QVERIFY(at(r, QStringLiteral("tds.dfluxy"), {20, 0.999}) > 0 && at(r, QStringLiteral("tds.dfluxy"), {20, 0.001}) < 0);
    }
    QVERIFY2(near(shs[0], shs[1], 1e-3), qPrintable(says(shs[0], shs[1])));
}

void TestFemFlow::speciesTaylorAris()
{
    // A pulse in a Poiseuille flow between plates H apart, mean speed U:
    // across the gap its mean spreads as by D (1 + Pe²/210), Pe = U H/D
    // (Taylor 1953, Aris 1956) - here Pe 10, half as much again as D alone -
    // and moves at U.
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "parameters": [{"name": "H", "expression": "1[mm]"}, {"name": "U", "expression": "1[mm/s]"}],
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "gap", "size": ["120", "1"]}],
        "physics": [{"type": "species", "tag": "tds", "features": [
          {"type": "transport", "D": "1e-7[m^2/s]", "velocity": "user", "ux": "6*U*y*(H-y)/H^2", "uy": "0[m/s]", "selection": {"all": true}},
          {"type": "init", "c0": "exp(-((x-20[mm])/2[mm])^2)*1[mol/m^3]", "selection": {"all": true}},
          {"type": "concentration", "c0": "0[mol/m^3]", "selection": {"of": ["gap"], "side": "left"}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
      "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 20, 60)", "rtol": "1e-5"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    QCOMPARE(s.snapshotCount(), 4);
    // The gap's mean c along it (Simpson's across), its centre and spread.
    const Locator locator(*r.mesh);
    const Expression conc = Expression::compile(QStringLiteral("tds.c"), s.pointScope());
    auto moments = [&](int k, double* mean, double* variance) {
        s.select(k);
        double m0 = 0, m1 = 0, m2 = 0;
        for (double x = 0.1; x < 120; x += 0.2) {
            double c = 0;
            for (int j = 0; j <= 10; ++j) c += (j == 0 || j == 10 ? 1 : j % 2 ? 4 : 2) * evaluateAt(s, locator, conc, {x, j * 0.1}).value_or(NAN);
            c /= 30;
            m0 += c;
            m1 += c * x;
            m2 += c * x * x;
        }
        *mean = m1 / m0;
        *variance = (m2 / m0 - *mean * *mean) * 1e-6;
    };
    double x20 = 0, v20 = 0, x60 = 0, v60 = 0;
    moments(1, &x20, &v20);
    moments(3, &x60, &v60);
    const double D = 1e-7, pe = 1e-3 * 1e-3 / D, taylor = D * (1 + pe * pe / 210), spread = (v60 - v20) / (2 * 40);
    const double speed = (x60 - x20) / 40;
    const QString said = QStringLiteral("spread as by %1 m²/s (Taylor-Aris %2, D alone %3); moving at %4 mm/s (1)")
                             .arg(spread, 0, 'g', 5)
                             .arg(taylor, 0, 'g', 5)
                             .arg(D)
                             .arg(speed, 0, 'g', 5);
    qInfo("Taylor-Aris dispersion: %s", qPrintable(said));
    QVERIFY2(near(spread, taylor, 0.005), qPrintable(said));
    QVERIFY2(near(speed, 1, 0.002), qPrintable(said));
}

void TestFemFlow::speciesTurbulentAsHeat()
{
    // turbulentPipeHeated's pipe, its wall held, with a species for its
    // heat: D = k/(ρ Cp), so its Schmidt number ν/D the air's Prandtl
    // number, Sct its Prt - the same equation, its eddies' µt/(ρ Sct) heat's
    // Cp µt/Prt over ρ Cp, its wall's km heat's hw over ρ Cp. So c the
    // temperature's rise over the wall's everywhere, the law of the wall's
    // between (heat's Nu Gnielinski's within 1 %).
    QByteArray json = turbulentDuct(true, 1200, QStringLiteral("2.5"));
    json.replace(R"("mu": "1.8e-5[Pa*s]")", R"("mu": "1.8e-5[Pa*s]", "k": "0.0257[W/(m*K)]", "Cp": "1005[J/(kg*K)]")");
    json.replace(R"({"of": ["duct"], "side": "top"}}]}])", R"x({"of": ["duct"], "side": "top"}}]},
          {"type": "heat", "tag": "ht", "features": [
            {"type": "fluid", "selection": {"all": true}},
            {"type": "temperature", "T0": "330[K]", "selection": {"of": ["duct"], "side": "right"}},
            {"type": "temperature", "T0": "293.15[K]", "selection": {"of": ["duct"], "side": "bottom"}}]},
          {"type": "species", "tag": "tds", "features": [
            {"type": "transport", "D": "0.0257[W/(m*K)]/(1.2[kg/m^3]*1005[J/(kg*K)])", "velocity": "flow", "Sct": "0.85", "selection": {"all": true}},
            {"type": "concentration", "c0": "1[mol/m^3]", "selection": {"of": ["duct"], "side": "right"}},
            {"type": "concentration", "c0": "0[mol/m^3]", "selection": {"of": ["duct"], "side": "bottom"}}]}])x");
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    QVERIFY_SETTLED(r);
    QString said;
    double worst = 0;
    for (const QPointF& p : {QPointF(1, 300), QPointF(5, 900), QPointF(9, 1000), QPointF(10, 1000), QPointF(9.9, 1100)}) {
        const double c = at(r, QStringLiteral("tds.c"), p), rise = (at(r, QStringLiteral("ht.T"), p) - 293.15) / (330 - 293.15);
        worst = std::max(worst, std::abs(c - rise));
        said += QStringLiteral("(%1, %2): c %3, the rise %4; ").arg(p.x()).arg(p.y()).arg(c, 0, 'g', 7).arg(rise, 0, 'g', 7);
    }
    const double km = at(r, QStringLiteral("tds.km"), {9.9, 1000}), hw = at(r, QStringLiteral("ht.hw"), {9.9, 1000}) / (1.2 * 1005);
    const double dt = at(r, QStringLiteral("tds.Dt"), {5, 1000}), kt = at(r, QStringLiteral("ht.kt"), {5, 1000}) / (1.2 * 1005);
    said += QStringLiteral("km %1 m/s, hw/ρCp %2; Dt %3 m²/s, kt/ρCp %4").arg(km, 0, 'g', 7).arg(hw, 0, 'g', 7).arg(dt, 0, 'g', 7).arg(kt, 0, 'g', 7);
    qInfo("a species in a turbulent pipe as its heat: %s", qPrintable(said));
    QVERIFY2(worst < 1e-5, qPrintable(said));
    QVERIFY2(near(km, hw, 1e-6) && km > 0.01, qPrintable(said));
    QVERIFY2(near(dt, kt, 1e-6) && dt > 1e-4, qPrintable(said));
    // Its diffusive flux, its eddies' too, heat's over ρ Cp (330 - 293.15 K).
    for (const QString& part : {QStringLiteral("x"), QStringLiteral("y")}) {
        const double flux = at(r, QStringLiteral("tds.dflux") + part, {5, 900}),
                     heat = at(r, QStringLiteral("ht.q") + part, {5, 900}) / (1.2 * 1005 * (330 - 293.15));
        QVERIFY2(near(flux, heat, 1e-5) && std::abs(flux) > 0, qPrintable(says(flux, heat)));
    }
}

void TestFemFlow::speciesBoundaries()
{
    // Diffusion alone across a slab 10 mm wide (D 1e-9 m²/s), held at
    // nought on its left, its sides passing nothing: c = A x. On its
    // right exchanged with 1 mol/m³ beyond, kc 1e-7 m/s: D A = kc (1 - A L),
    // A 50 mol/m⁴; then fed 1e-6 mol/(m²s): D A = N0, A 1000.
    auto model = [](const QString& right) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "slab", "size": ["10", "2"]}],
            "physics": [{"type": "species", "tag": "tds", "features": [
              {"type": "transport", "D": "1e-9[m^2/s]", "selection": {"all": true}},
              {"type": "noflux", "selection": {"all": true}},
              {"type": "concentration", "c0": "0[mol/m^3]", "selection": {"of": ["slab"], "side": "left"}},
              %1]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(right)
            .toUtf8();
    };
    const struct {
        QString right;
        double A;
    } cases[] = {{QStringLiteral(R"({"type": "flux", "kind": "masstransfer", "kc": "1e-7[m/s]", "cb": "1[mol/m^3]", "selection": {"of": ["slab"], "side": "right"}})"), 50},
                 {QStringLiteral(R"({"type": "flux", "N0": "1e-6[mol/(m^2*s)]", "selection": {"of": ["slab"], "side": "right"}})"), 1000}};
    for (const auto& c : cases) {
        const Run r = run(modelOf(model(c.right)));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        for (double x : {2.5, 5.0, 10.0}) QVERIFY2(near(at(r, QStringLiteral("tds.c"), {x, 1}), c.A * x * 1e-3, 1e-9), qPrintable(says(at(r, QStringLiteral("tds.c"), {x, 1}), c.A * x * 1e-3)));
        // Its flux down the slope, -D A; nothing carried, the total the same.
        QVERIFY2(near(at(r, QStringLiteral("tds.dfluxx"), {5, 1}), -1e-9 * c.A, 1e-9), qPrintable(says(at(r, QStringLiteral("tds.dfluxx"), {5, 1}), -1e-9 * c.A)));
        QVERIFY2(near(at(r, QStringLiteral("tds.tfluxx"), {5, 1}), -1e-9 * c.A, 1e-9), qPrintable(says(at(r, QStringLiteral("tds.tfluxx"), {5, 1}), -1e-9 * c.A)));
        QVERIFY2(std::abs(at(r, QStringLiteral("tds.dfluxy"), {5, 1})) < 1e-12 * c.A, qPrintable(QString::number(at(r, QStringLiteral("tds.dfluxy"), {5, 1}))));
        QVERIFY2(near(global(r, QStringLiteral("tds.cmax")), c.A * 0.01, 1e-9), qPrintable(says(global(r, QStringLiteral("tds.cmax")), c.A * 0.01)));
        QVERIFY2(std::abs(global(r, QStringLiteral("tds.cmin"))) < 1e-12, qPrintable(QString::number(global(r, QStringLiteral("tds.cmin")))));
    }
    // A No Flux after a Concentration on the right: in its place, the slab
    // all at its left's nought.
    const Run over = run(modelOf(model(QStringLiteral(R"({"type": "concentration", "c0": "1[mol/m^3]", "selection": {"of": ["slab"], "side": "right"}},
              {"type": "noflux", "selection": {"of": ["slab"], "side": "right"}})"))));
    QVERIFY2(over.error.isEmpty(), qPrintable(over.error));
    QVERIFY2(std::abs(at(over, QStringLiteral("tds.c"), {10, 1})) < 1e-12, qPrintable(QString::number(at(over, QStringLiteral("tds.c"), {10, 1}))));
}

void TestFemFlow::speciesRefused()
{
    // Nothing that sets c: said - c read only by its D or its velocity
    // too, or by a reaction of its gradient or of T alone. A reaction of c
    // sets it - k (1 - c): 1 everywhere -, and so does one of its total
    // flux or of a D of c, and a flux of c, N0 (1 - c). A reaction in one
    // of two parts: the other said. A flow's velocity without the flow, a
    // turbulent Schmidt number not more than 0: said.
    auto model = [](const QString& features) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "slab", "size": ["10", "2"]}],
            "physics": [{"type": "species", "tag": "tds", "features": [%1]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(features)
            .toUtf8();
    };
    const QString transport = QStringLiteral(R"({"type": "transport", "D": "1e-9[m^2/s]", "selection": {"all": true}})");
    const Run loose = run(modelOf(model(transport)));
    QVERIFY2(loose.error.contains(QStringLiteral("no concentration is set and none leaves")), qPrintable(loose.error));
    const Run reacts = run(modelOf(model(transport + QStringLiteral(R"x(, {"type": "reaction", "R": "1e-3[1/s]*(1[mol/m^3] - tds.c)", "selection": {"all": true}})x"))));
    QVERIFY2(reacts.error.isEmpty(), qPrintable(reacts.error));
    QVERIFY2(near(at(reacts, QStringLiteral("tds.c"), {3, 1}), 1, 1e-6), qPrintable(QString::number(at(reacts, QStringLiteral("tds.c"), {3, 1}))));
    for (const QString& readsC :
         {QStringLiteral(R"x({"type": "transport", "D": "1e-9[m^2/s]*(1 + tds.c/1[mol/m^3])", "selection": {"all": true}})x"),
          QStringLiteral(R"x({"type": "transport", "D": "1e-9[m^2/s]", "velocity": "user", "ux": "1e-7[m/s]*tds.c/1[mol/m^3]", "selection": {"all": true}})x")}) {
        const Run closed = run(modelOf(model(readsC)));
        QVERIFY2(closed.error.contains(QStringLiteral("no concentration is set and none leaves")), qPrintable(closed.error));
    }
    // A rate of c's gradient alone does not set it - its x or y part or its
    // size - nor one of another field alone, here a heat transfer's T.
    for (const QString& gradient : {QStringLiteral("1e-6[m/s]*tds.gradcx"), QStringLiteral("1e-6[m/s]*tds.gradcy"), QStringLiteral("1e-6[m/s]*tds.gradc")}) {
        const Run byGradient =
            run(modelOf(model(transport + QStringLiteral(R"x(, {"type": "reaction", "R": "%1", "selection": {"all": true}})x").arg(gradient))));
        QVERIFY2(byGradient.error.contains(QStringLiteral("no concentration is set and none leaves")), qPrintable(gradient + QLatin1String(": ") + byGradient.error));
    }
    QByteArray heated = model(transport + QStringLiteral(R"x(, {"type": "reaction", "R": "1e-3[mol/(m^3*s)]*(ht.T/300[K] - 1)", "selection": {"all": true}})x"));
    heated.replace(R"("physics": [)", R"("materials": [{"label": "m", "k": "1[W/(m*K)]", "selection": {"all": true}}],
            "physics": [{"type": "heat", "tag": "ht", "features": [
              {"type": "solid", "selection": {"all": true}},
              {"type": "temperature", "T0": "300[K] + 10[K]*x/10[mm]", "selection": {"of": ["slab"], "side": ["left", "right"]}}]},
              )");
    const Run byT = run(modelOf(heated));
    QVERIFY2(byT.error.contains(QStringLiteral("no concentration is set and none leaves")), qPrintable(byT.error));
    // A rate of c's other variables that carry its value: its total flux,
    // carried (u c), and a D of c read as tds.D - each set to c 1.
    for (const QString& rate :
         {QStringLiteral(R"x({"type": "transport", "D": "1e-9[m^2/s]", "velocity": "user", "ux": "1e-6[m/s]", "selection": {"all": true}},
              {"type": "reaction", "R": "1[1/m]*(1e-6[mol/(m^2*s)] - tds.tfluxx)", "selection": {"all": true}})x"),
          QStringLiteral(R"x({"type": "transport", "D": "1e-9[m^2/s]*(1 + tds.c/1[mol/m^3])", "selection": {"all": true}},
              {"type": "reaction", "R": "1[mol/m^5]*(2e-9[m^2/s] - tds.D)", "selection": {"all": true}})x")}) {
        const Run set = run(modelOf(model(rate)));
        QVERIFY2(set.error.isEmpty(), qPrintable(set.error));
        for (double x : {1.0, 5.0, 9.0})
            QVERIFY2(near(at(set, QStringLiteral("tds.c"), {x, 1}), 1, 1e-6), qPrintable(QString::number(at(set, QStringLiteral("tds.c"), {x, 1}))));
    }
    const Run fed = run(modelOf(model(transport + QStringLiteral(R"x(, {"type": "flux", "N0": "1e-6[mol/(m^2*s)]*(1 - tds.c/1[mol/m^3])", "selection": {"of": ["slab"], "side": "right"}})x"))));
    QVERIFY2(fed.error.isEmpty(), qPrintable(fed.error));
    QVERIFY2(near(at(fed, QStringLiteral("tds.c"), {3, 1}), 1, 1e-6), qPrintable(QString::number(at(fed, QStringLiteral("tds.c"), {3, 1}))));
    auto parts = [](const QString& where) {
        return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "a", "size": ["10", "2"]},
              {"type": "rectangle", "name": "b", "position": ["20", "0"], "size": ["10", "2"]}],
            "physics": [{"type": "species", "tag": "tds", "features": [
              {"type": "transport", "D": "1e-9[m^2/s]", "selection": {"all": true}},
              {"type": "reaction", "R": "1e-3[1/s]*(1[mol/m^3] - tds.c)", "selection": %1}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
            .arg(where)
            .toUtf8();
    };
    const Run half = run(modelOf(parts(QStringLiteral(R"x({"only": ["a"]})x"))));
    QVERIFY2(half.error.contains(QStringLiteral("(b) touches no set concentration")) && !half.error.contains(QStringLiteral("(a)")),
             qPrintable(half.error));
    const Run both = run(modelOf(parts(QStringLiteral(R"x({"all": true})x"))));
    QVERIFY2(both.error.isEmpty(), qPrintable(both.error));
    QVERIFY2(near(at(both, QStringLiteral("tds.c"), {25, 1}), 1, 1e-6), qPrintable(QString::number(at(both, QStringLiteral("tds.c"), {25, 1}))));
    const Run noFlow = run(modelOf(model(QStringLiteral(R"({"type": "transport", "D": "1e-9[m^2/s]", "velocity": "flow", "selection": {"all": true}},
              {"type": "concentration", "selection": {"of": ["slab"], "side": "left"}})"))));
    QVERIFY2(noFlow.error.contains(QStringLiteral("there is no laminar flow spf (enabled) to take its velocity from")), qPrintable(noFlow.error));
    QByteArray json = turbulentDuct(false, 100, QStringLiteral("5"));
    json.replace(R"({"of": ["duct"], "side": "top"}}]}])", R"({"of": ["duct"], "side": "top"}}]},
          {"type": "species", "tag": "tds", "features": [
            {"type": "transport", "D": "2e-5[m^2/s]", "velocity": "flow", "Sct": "0", "selection": {"all": true}},
            {"type": "concentration", "selection": {"of": ["duct"], "side": "left"}}]}])");
    const Run sct = run(modelOf(json));
    QVERIFY2(sct.error.contains(QStringLiteral("its turbulent Schmidt number must be more than 0")), qPrintable(sct.error));
}

namespace {

/// A channel `size` mm, water (ρ 1000, µ 1e-3) in at 1 mm/s on its left,
/// out at 0 Pa on its right, `walls` on its bottom and at \a height (mm) -
/// `geometry` more beside it, `features` more.
QByteArray channel(const QString& size, const QString& walls, const QString& features, const QString& hmax, const QString& geometry = {},
                   double height = 0)
{
    const double length = size.section(QLatin1Char('"'), 1, 1).toDouble();
    if (height == 0) height = size.section(QLatin1Char('"'), 3, 3).toDouble();
    return QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "chan", "size": [%1]}%5],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "fluid", "source": "user", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}},
          {"type": "%2", "selection": {"box": [-1, -0.001, 1000, 0.001]}},
          {"type": "%2", "selection": {"box": [-1, %8, 1000, %9]}},
          {"type": "inlet", "U0": "1[mm/s]", "selection": {"box": [-0.001, -1, 0.001, 1000]}},
          {"type": "outlet", "selection": {"box": [%6, -1, %7, 1000]}}%3]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "%4"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json")
        .arg(size, walls, features, hmax, geometry)
        .arg(length - 0.001)
        .arg(length + 0.001)
        .arg(height - 0.001)
        .arg(height + 0.001)
        .toUtf8();
}

/// The mean of spf.u across the channel at \a x (mm), from 0 to \a h mm
/// (Simpson's, 80 intervals) - the plug inlet's corners, its walls', pass
/// a sixth of an element's less than U.
double meanAcross(const Run& r, double x, double h)
{
    double sum = 0;
    for (int i = 0; i <= 80; ++i) sum += (i == 0 || i == 80 ? 1 : i % 2 ? 4 : 2) * at(r, QStringLiteral("spf.u"), {x, std::clamp(h * i / 80, 1e-6, h - 1e-6)});
    return sum / (3 * 80);
}

} // namespace

void TestFemFlow::porousBedPressureDrop()
{
    // A bed 100 mm long between slip walls, water through it at 1 mm/s:
    // the flow uniform, its pressure falling by its drag alone - Darcy's
    // µU/κ, Forchheimer's βF U² more, and a packed bed's Ergun's
    // 150 µ (1-ε)² U/(dp² ε³) + 1.75 ρ (1-ε) U²/(dp ε³) - exactly, with
    // the flow's inertia and without it (Forchheimer's drag still not
    // linear: once solved in one step from rest, which has none).
    const double mu = 1e-3, rho = 1000, U = 1e-3;
    const double eps = 0.4, dp = 0.2e-3;
    const struct {
        QString porous;
        double gradient;
    } cases[] = {
        {QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-10[m^2]", "selection": {"all": true}})x"), mu * U / 1e-10},
        {QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-10[m^2]", "betaF": "1e9[kg/m^4]", "selection": {"all": true}})x"),
         mu * U / 1e-10 + 1e9 * U * U},
        {QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.4", "kind": "ergun", "dp": "0.2[mm]", "selection": {"all": true}})x"),
         150 * mu * (1 - eps) * (1 - eps) * U / (dp * dp * eps * eps * eps) + 1.75 * rho * (1 - eps) * U * U / (dp * eps * eps * eps)}};
    for (const bool inertia : {true, false})
        for (const auto& c : cases) {
            QByteArray json = channel(QStringLiteral(R"("100", "10")"), QStringLiteral("symmetry"), c.porous, QStringLiteral("2"));
            if (!inertia) json.replace(R"("tag": "spf", )", R"("tag": "spf", "inertia": false, )");
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const double p1 = at(r, QStringLiteral("spf.p"), {25, 5}), p2 = at(r, QStringLiteral("spf.p"), {75, 5});
            const double g = (p1 - p2) / 0.05, u = at(r, QStringLiteral("spf.u"), {50, 3});
            qInfo("a porous bed%s: %.6g Pa/m (%.6g), u %.6g m/s", inertia ? "" : " (no inertia)", g, c.gradient, u);
            QVERIFY2(near(g, c.gradient, 1e-6), qPrintable(says(g, c.gradient)));
            QVERIFY2(near(u, U, 1e-9), qPrintable(says(u, U)));
        }
}

void TestFemFlow::porousBrinkmanChannel()
{
    // A porous channel 2 mm high between walls (κ 1e-7 m², εp 0.5): the
    // flow developed, Brinkman's u = (G κ/µ)(1 - cosh(y'/λ)/cosh(h/λ)), λ
    // = √(κ/εp), y' from its middle - its mean (G κ/µ)(1 - (λ/h) tanh(h/λ)).
    const double mu = 1e-3, kappa = 1e-7, eps = 0.5, h = 1e-3;
    const double lambda = std::sqrt(kappa / eps), shape = 1 - lambda / h * std::tanh(h / lambda);
    const Run r = run(modelOf(channel(QStringLiteral(R"("20", "2")"), QStringLiteral("wall"),
                                      QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-7[m^2]", "selection": {"all": true}})x"),
                                      QStringLiteral("0.1"))));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double U = meanAcross(r, 10, 2), G = mu * U / (kappa * shape);
    const double g = (at(r, QStringLiteral("spf.p"), {6, 1}) - at(r, QStringLiteral("spf.p"), {14, 1})) / 0.008;
    double worst = 0;
    QString said;
    for (double y : {0.05, 0.2, 0.5, 1.0, 1.5, 1.9}) {
        const double yc = y * 1e-3 - h, want = G * kappa / mu * (1 - std::cosh(yc / lambda) / std::cosh(h / lambda));
        const double got = at(r, QStringLiteral("spf.u"), {10, y});
        worst = std::max(worst, std::abs(got - want) / U);
        said += QStringLiteral("y %1: %2 (%3); ").arg(y).arg(got, 0, 'g', 6).arg(want, 0, 'g', 6);
    }
    qInfo("Brinkman's channel: G %.6g Pa/m (%.6g); %s", g, G, qPrintable(said));
    QVERIFY2(near(g, G, 1e-3), qPrintable(says(g, G)));
    QVERIFY2(worst < 1e-3, qPrintable(said));
}

void TestFemFlow::porousBesideAClearChannel()
{
    // A channel 2 mm high, its lower half porous (κ 1e-8 m², εp 0.6), its
    // upper clear: the developed flow against a fine 1D solution of the
    // same, (µe u')' - (µ/κ) u + G = 0, µe µ/εp in the bed and µ above it,
    // u and µe u' continuous across - the flow slipping into the bed's
    // top over a layer √(κ/εp) deep.
    const double mu = 1e-3, kappa = 1e-8, eps = 0.6, H = 2e-3;
    const int n = 4000;
    const double dy = H / n;
    std::vector<double> a(n + 1), b(n + 1), c(n + 1), d(n + 1, 1.0), u(n + 1, 0.0);
    auto mue = [&](double y) { return y < H / 2 ? mu / eps : mu; };
    for (int i = 1; i < n; ++i) {
        const double w = mue((i - 0.5) * dy), e = mue((i + 0.5) * dy);
        a[std::size_t(i)] = -w / (dy * dy);
        c[std::size_t(i)] = -e / (dy * dy);
        b[std::size_t(i)] = (w + e) / (dy * dy) + (i * dy < H / 2 ? mu / kappa : (i * dy == H / 2 ? mu / kappa / 2 : 0));
    }
    // (Thomas: u 0 at both walls, G 1.)
    std::vector<double> cp(n + 1), dpv(n + 1);
    for (int i = 1; i < n; ++i) {
        const double m = b[std::size_t(i)] - (i > 1 ? a[std::size_t(i)] * cp[std::size_t(i - 1)] : 0);
        cp[std::size_t(i)] = c[std::size_t(i)] / m;
        dpv[std::size_t(i)] = (d[std::size_t(i)] - (i > 1 ? a[std::size_t(i)] * dpv[std::size_t(i - 1)] : 0)) / m;
    }
    for (int i = n - 1; i >= 1; --i) u[std::size_t(i)] = dpv[std::size_t(i)] - (i < n - 1 ? cp[std::size_t(i)] * u[std::size_t(i + 1)] : 0);
    double mean = 0;
    for (int i = 0; i < n; ++i) mean += (u[std::size_t(i)] + u[std::size_t(i + 1)]) / 2 * dy;
    mean /= H;
    const Run r = run(modelOf(channel(QStringLiteral(R"("20", "1")"), QStringLiteral("wall"),
                                      QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.6", "kappa": "1e-8[m^2]", "selection": {"only": ["chan"]}})x"),
                                      QStringLiteral("0.1"), QStringLiteral(R"x(, {"type": "rectangle", "name": "clear", "position": ["0", "1"], "size": ["20", "1"]})x"), 2)));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double U = meanAcross(r, 10, 2), G = U / mean;   // its pressure gradient for its mean
    const double g = (at(r, QStringLiteral("spf.p"), {6, 1.5}) - at(r, QStringLiteral("spf.p"), {14, 1.5})) / 0.008;
    double worst = 0;
    QString said;
    for (double y : {0.3, 0.8, 0.95, 1.0, 1.05, 1.2, 1.5, 1.8}) {
        const double want = G * u[std::size_t(std::lround(y * 1e-3 / dy))], got = at(r, QStringLiteral("spf.u"), {10, y});
        worst = std::max(worst, std::abs(got - want) / U);
        said += QStringLiteral("y %1: %2 (%3); ").arg(y).arg(got, 0, 'g', 6).arg(want, 0, 'g', 6);
    }
    qInfo("a porous bed beside a clear channel: G %.6g Pa/m (%.6g); %s", g, G, qPrintable(said));
    QVERIFY2(near(g, G, 2e-3), qPrintable(says(g, G)));
    QVERIFY2(worst < 2e-3, qPrintable(said));
}

void TestFemFlow::porousSpinUp()
{
    // A bed 10 mm long between slip walls, water at rest in it, 1 Pa
    // switched on across it (Stokes': the inlet's pressure the static
    // one): u = (G κ/µ)(1 - exp(-t/τ)), τ = ρκ/(εp µ) - its capacity ρ/εp
    // against Darcy's drag, 2 ms here.
    const double mu = 1e-3, rho = 1000, kappa = 1e-9, eps = 0.5, G = 1 / 0.01;
    const double tau = rho * kappa / (eps * mu), uEnd = G * kappa / mu;
    const QByteArray json = QByteArray(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "chan", "size": ["10", "2"]}],
        "physics": [{"type": "flow", "tag": "spf", "inertia": false, "features": [
          {"type": "fluid", "source": "user", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}},
          {"type": "symmetry", "selection": {"box": [-1, -1, 1000, 1000]}},
          {"type": "inlet", "kind": "pressure", "p0": "1[Pa]", "selection": {"of": ["chan"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["chan"], "side": "right"}},
          {"type": "porous", "epsilon": "0.5", "kappa": "1e-9[m^2]", "selection": {"all": true}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
      "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 0.5[ms], 6[ms])", "rtol": "1e-6"}]}]})json");
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    Solution& s = *r.solution;
    double worst = 0;
    QString said;
    for (int k = 1; k < s.snapshotCount(); ++k) {
        s.select(k);
        const double t = s.snapshotTime(k), want = uEnd * (1 - std::exp(-t / tau)), got = at(r, QStringLiteral("spf.u"), {5, 1});
        worst = std::max(worst, std::abs(got - want) / uEnd);
        if (k % 4 == 0) said += QStringLiteral("t %1 ms: %2 (%3); ").arg(t * 1e3).arg(got, 0, 'g', 6).arg(want, 0, 'g', 6);
    }
    qInfo("a porous bed spun up: %s", qPrintable(said));
    QVERIFY2(s.snapshotCount() == 13 && worst < 1e-4, qPrintable(said + QStringLiteral("worst %1").arg(worst)));
}

void TestFemFlow::porousWallForce()
{
    // Brinkman's channel (κ 1e-7 m², εp 0.5, 2 mm high, 20 long), its
    // inlet given the developed profile: its walls' shear (µ/εp) u' = G λ
    // tanh(h/λ) all along - the fluid's force on each wall that times 20 mm.
    const double mu = 1e-3, kappa = 1e-7, eps = 0.5, h = 1e-3, U = 1e-3, L = 0.02;
    const double lambda = std::sqrt(kappa / eps), shape = 1 - lambda / h * std::tanh(h / lambda), G = mu * U / (kappa * shape);
    QByteArray json = channel(QStringLiteral(R"("20", "2")"), QStringLiteral("wall"),
                              QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-7[m^2]", "selection": {"all": true}})x"),
                              QStringLiteral("0.1"));
    json.replace(R"("U0": "1[mm/s]")", QStringLiteral(R"x("U0": "%1[m/s]*(1 - cosh((y - 1[mm])/%2[m])/%3)")x")
                                           .arg(G * kappa / mu, 0, 'g', 17)
                                           .arg(lambda, 0, 'g', 17)
                                           .arg(std::cosh(h / lambda), 0, 'g', 17)
                                           .toUtf8());
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double want = G * lambda * std::tanh(h / lambda) * L;
    const double bottom = global(r, QStringLiteral("spf.Fx_wall1")), top = global(r, QStringLiteral("spf.Fx_wall2"));
    qInfo("a porous channel's walls: %.6g and %.6g N/m (%.6g)", bottom, top, want);
    QVERIFY2(near(bottom, want, 2e-3), qPrintable(says(bottom, want)));
    QVERIFY2(near(top, want, 2e-3), qPrintable(says(top, want)));
}

void TestFemFlow::porousInertia()
{
    // A bed between two slip plates 1 mm apart, about an axis, the flow out
    // from r 1 mm at 0.1 m/s to 5 mm: u = A/r, its viscous term none (a
    // potential flow), (ρ/εp²) u u' = -p' - (µ/κ) u - so p(r1) - p(r2) =
    // (ρ/εp²)(u2² - u1²)/2 + (µ/κ) A ln(r2/r1), its inertia and Darcy's
    // drag alike.
    const double rho = 1000, mu = 1e-3, eps = 0.5, kappa = 1e-8, A = 0.1 * 1e-3;
    const Run r = run(modelOf(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "mm", "space": "axisymmetric", "geometry": [{"type": "rectangle", "name": "bed", "position": ["1", "0"], "size": ["4", "1"]}],
        "physics": [{"type": "flow", "tag": "spf", "features": [
          {"type": "fluid", "source": "user", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}},
          {"type": "symmetry", "selection": {"of": ["bed"], "side": ["top", "bottom"]}},
          {"type": "inlet", "U0": "0.1[m/s]", "selection": {"of": ["bed"], "side": "left"}},
          {"type": "outlet", "selection": {"of": ["bed"], "side": "right"}},
          {"type": "porous", "epsilon": "0.5", "kappa": "1e-8[m^2]", "selection": {"all": true}}]}],
        "mesh": {"size": "normal", "custom": true, "hmax": "0.1"}}],
      "studies": [{"type": "study", "steps": [{"type": "stationary"}]}]})json"));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double r1 = 2e-3, r2 = 4e-3, u1 = A / r1, u2 = A / r2;
    const double inertia = rho / (eps * eps) * (u2 * u2 - u1 * u1) / 2, darcy = mu / kappa * A * std::log(r2 / r1);
    const double drop = at(r, QStringLiteral("spf.p"), {2, 0.5}) - at(r, QStringLiteral("spf.p"), {4, 0.5});
    const double u = at(r, QStringLiteral("spf.u"), {2, 0.5});
    qInfo("a porous bed's radial flow: p falls %.6g Pa (%.6g: %.6g its inertia, %.6g Darcy's); u %.6g m/s (%.6g)", drop, inertia + darcy,
          inertia, darcy, u, u1);
    QVERIFY2(near(u, u1, 5e-4), qPrintable(says(u, u1)));
    QVERIFY2(near(drop, inertia + darcy, 1e-3), qPrintable(says(drop, inertia + darcy)));
}

void TestFemFlow::aForcePushesFromRest()
{
    // Water at rest between slip walls, open at both ends (0 Pa), pushed by
    // 100 N/m³ from t 0: its flow uniform, its pressure none - u = F t/ρ;
    // in a bed (κ 1e-9 m², εp 0.5) (F κ/µ)(1 - exp(-t/τ)), τ = ρκ/(εp µ);
    // along y too, its v - each to 1e-4 of its largest. (The pressure,
    // there by rounding alone, once took the time steps' error with the
    // velocity's: they shrank to nothing at 500 ns.)
    const double rho = 1000, mu = 1e-3, F = 100, kappa = 1e-9, eps = 0.5, tau = rho * kappa / (eps * mu);
    for (const int which : {0, 1, 2}) {
        const bool bed = which == 1, alongY = which == 2;
        const QByteArray json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "chan", "size": [%2]}],
            "physics": [{"type": "flow", "tag": "spf", "features": [
              {"type": "fluid", "source": "user", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}},
              {"type": "symmetry", "selection": {"of": ["chan"], "side": [%3]}},
              {"type": "outlet", "selection": {"of": ["chan"], "side": [%4]}},
              {"type": "force", "%5": "100[N/m^3]", "selection": {"all": true}}%1]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "1"}}],
          "studies": [{"type": "study", "steps": [{"type": "transient", "times": "range(0, 0.5[ms], 6[ms])", "rtol": "1e-6"}]}]})json")
                                    .arg(bed ? QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-9[m^2]", "selection": {"all": true}})x")
                                             : QString())
                                    .arg(alongY ? QStringLiteral(R"("2", "10")") : QStringLiteral(R"("10", "2")"),
                                         alongY ? QStringLiteral(R"("left", "right")") : QStringLiteral(R"("top", "bottom")"),
                                         alongY ? QStringLiteral(R"("top", "bottom")") : QStringLiteral(R"("left", "right")"),
                                         alongY ? QStringLiteral("Fy") : QStringLiteral("Fx"))
                                    .toUtf8();
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        double worst = 0, top = 0;
        QString said;
        for (int k = 1; k < s.snapshotCount(); ++k) {
            s.select(k);
            const double t = s.snapshotTime(k), want = bed ? F * kappa / mu * (1 - std::exp(-t / tau)) : F * t / rho;
            const double got = alongY ? at(r, QStringLiteral("spf.v"), {1, 5}) : at(r, QStringLiteral("spf.u"), {5, 1});
            worst = std::max(worst, std::abs(got - want));
            top = std::max(top, std::abs(want));
            if (k % 4 == 0) said += QStringLiteral("t %1 ms: %2 (%3); ").arg(t * 1e3).arg(got, 0, 'g', 6).arg(want, 0, 'g', 6);
        }
        said += QStringLiteral("worst %1 of its largest").arg(worst / top);
        qInfo("pushed from rest%s: %s", bed ? " through a bed" : alongY ? " along y" : "", qPrintable(said));
        QVERIFY2(s.snapshotCount() == 13 && worst < 1e-4 * top, qPrintable(said));
    }
}

void TestFemFlow::porousTurned()
{
    // A bed 10 mm by 1 mm between slip walls, turned 30° (its walls held
    // by a penalty), water in at 1 mm/s: all of it out of the far end, its
    // pressure falling by µUL/κ, at κ 1e-10 to 1e-14 m² (its walls once let
    // 18 % of it through at 1e-12, nearly all at 1e-14); and at 0.1 m/s
    // through Forchheimer's βF 1e9 kg/m⁴ too, µU/κ + βF U² (its walls held
    // against βF U as well: without it 5e-5 of the flow left by them); and
    // its porosity rising along it, 0.5 to 0.9, at κ 1e-8 m² and 0.1 m/s,
    // its pores' speed falling - p + ρ (u/εp)²/2 falling by µUL/κ alone
    // (its inertia's ∇εp along x and y both); and at κ 1e-6 m², its
    // inertia ten times its drag, in 4 of Newton's steps (without its
    // term's slope u ∂εp/∂y, 5), to 2e-4 (its mesh's 9e-5).
    const double degrees = 30, c = std::cos(degrees * M_PI / 180), s = std::sin(degrees * M_PI / 180);
    auto box = [](double x0, double y0, double x1, double y1) {
        return QStringLiteral("[%1, %2, %3, %4]").arg(std::min(x0, x1) - 0.05).arg(std::min(y0, y1) - 0.05).arg(std::max(x0, x1) + 0.05).arg(std::max(y0, y1) + 0.05);
    };
    const struct {
        double kappa, beta, U;
        bool rising;
        int maxiter;
    } cases[] = {{1e-10, 0, 1e-3, false, 0}, {1e-12, 0, 1e-3, false, 0}, {1e-14, 0, 1e-3, false, 0},
                 {1e-10, 1e9, 0.1, false, 0},  {1e-8, 0, 0.1, true, 0},      {1e-6, 0, 0.1, true, 4}};
    const QString rising = QStringLiteral("0.5 + 0.4*(x*%1 + y*%2)/10[mm]").arg(c, 0, 'g', 17).arg(s, 0, 'g', 17);
    for (const auto& k : cases) {
        const double kappa = k.kappa, U = k.U;
        const QString json = QStringLiteral(R"json({"format": "qucs-s multiphysics 1",
          "components": [{"unit": "mm", "geometry": [{"type": "rectangle", "name": "bed", "size": ["10", "1"], "rotation": "%1"}],
            "physics": [{"type": "flow", "tag": "spf", "features": [
              {"type": "fluid", "source": "user", "rho": "1000[kg/m^3]", "mu": "1e-3[Pa*s]", "selection": {"all": true}},
              {"type": "inlet", "kind": "velocity", "u0": "%9[m/s]*%2", "v0": "%9[m/s]*%3", "selection": {"box": %4}},
              {"type": "outlet", "selection": {"box": %5}},
              {"type": "symmetry", "selection": {"box": %6}},
              {"type": "symmetry", "selection": {"box": %7}},
              {"type": "porous", "epsilon": "%11", "kappa": "%8[m^2]", "betaF": "%10[kg/m^4]", "selection": {"all": true}}]}],
            "mesh": {"size": "normal", "custom": true, "hmax": "0.25"}}],
          "studies": [{"type": "study", "steps": [{"type": "stationary"%12}]}]})json")
                                 .arg(degrees)
                                 .arg(c, 0, 'g', 17)
                                 .arg(s, 0, 'g', 17)
                                 .arg(box(0, 0, -s, c), box(10 * c, 10 * s, 10 * c - s, 10 * s + c), box(0, 0, 10 * c, 10 * s), box(-s, c, 10 * c - s, 10 * s + c))
                                 .arg(kappa)
                                 .arg(U)
                                 .arg(k.beta)
                                 .arg(k.rising ? rising : QStringLiteral("0.5"))
                                 .arg(k.maxiter > 0 ? QStringLiteral(R"(, "maxiter": %1)").arg(k.maxiter) : QString());
        const Run r = run(modelOf(json.toUtf8()));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY2(r.study.warnings.isEmpty(), qPrintable(r.study.warnings.join(QLatin1String("; "))));
        const double h = 1e-3, mu = 1e-3;
        const double out = global(r, QStringLiteral("spf.Q_out1")), in = U * h;
        auto point = [&](double along, double across) { return QPointF(along * c - across * s, along * s + across * c); };
        const double drop = at(r, QStringLiteral("spf.p"), point(2, 0.5)) - at(r, QStringLiteral("spf.p"), point(8, 0.5)), bernoulli = k.rising ? 1000 * U * U / 2 * (1 / (0.82 * 0.82) - 1 / (0.58 * 0.58)) : 0.0,
                     want = (mu * U / kappa + k.beta * U * U) * 0.006 + bernoulli;
        qInfo("a bed turned 30°, κ %g m², βF %g kg/m⁴, U %g m/s%s: out/in %.7f, drop %.6g Pa (%.6g)", kappa, k.beta, U, k.rising ? ", εp rising" : "", out / in, drop, want);
        // (At κ 1e-14 its drag 1e11 µ: the solve's rounding alone moves
        // out/in by 1e-5 - a sanitized build's 0.9999887.)
        const double tol = kappa < 1e-13 ? 1e-4 : kappa > 1e-7 ? 2e-4 : 1e-5;
        QVERIFY2(near(out, in, tol), qPrintable(QStringLiteral("κ %1: ").arg(kappa) + says(out, in)));
        QVERIFY2(near(drop, want, tol), qPrintable(QStringLiteral("κ %1: ").arg(kappa) + says(drop, want)));
    }
}

void TestFemFlow::porousForchheimerNewton()
{
    // A bed 100 mm long between slip walls, without the flow's inertia, fed
    // at 11000 Pa: µu/κ + βF u² = p0/L, Forchheimer's part ten times
    // Darcy's - u 1 mm/s in 9 of Newton's steps (its slope 2 βF u, not
    // βF u, the bed's - either half of it left 1 % to go at 8, kept with
    // a warning).
    QByteArray json = channel(QStringLiteral(R"("100", "10")"), QStringLiteral("symmetry"),
                              QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-10[m^2]", "betaF": "1e11[kg/m^4]", "selection": {"all": true}})x"),
                              QStringLiteral("2"));
    json.replace(R"({"type": "stationary"})", R"({"type": "stationary", "maxiter": 9})");
    json.replace(R"("tag": "spf", )", R"("tag": "spf", "inertia": false, )");
    json.replace(R"({"type": "inlet", "U0": "1[mm/s]")", R"({"type": "inlet", "kind": "pressure", "p0": "11000[Pa]")");
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double u = at(r, QStringLiteral("spf.u"), {50, 5});
    qInfo("a Forchheimer bed fed at a pressure: u %.9g m/s (0.001)", u);
    QVERIFY2(r.study.warnings.isEmpty(), qPrintable(r.study.warnings.join(QLatin1String("; "))));
    QVERIFY2(near(u, 1e-3, 1e-6), qPrintable(says(u, 1e-3)));
}

void TestFemFlow::porousPressureInlet()
{
    // A bed 100 mm long between slip walls fed at 30 Pa from fluid at rest,
    // the flow's inertia on: its pores' speed u/εp - Bernoulli's along it,
    // p + ρ (u/εp)²/2 falling by Darcy's µ u x/κ alone, so p0 = ρ (u/εp_out)²/2
    // + µ u L/κ. At εp 1 u 0.1646 m/s; at εp 0.5 0.1 (once the open
    // fluid's 0.1646 too); εp rising 0.5 to 0.9 along it 0.154, falling 0.9
    // to 0.5 0.1 (once the other way about: the pores' speed changing
    // along it gave back or cost nothing). (Its pressure curving as
    // 1/εp², a varying bed's elements 0.5 mm: u to 1.5e-7, p 1.5e-5.)
    const double rho = 1000, mu = 1e-3, kappa = 1e-6, L = 0.1, p0 = 30;
    // Rising as x² too - each varying one in 7 of Newton's steps, its
    // inertia's slope. (Their p at a quarter and three quarters.) A
    // porosity stepping between two domains, 0.5 | 0.9 and 0.9 | 0.5 at
    // the middle, is not taken (its ∇εp inside the domains alone) - said;
    // an open domain before a bed too (a step to 1), and 0.5 | 0.503, its
    // jump ρ/2 |1/εa² - 1/εb²| u² 0.24 Pa, past a hundredth of its range
    // of 10 Pa (unsquared 0.06 Pa, not) - and with its outlet at 1000 Pa,
    // its range pmax - pmin (not pmax's 10.3 Pa); 0.5 | 0.5005, its jump
    // 0.04 Pa, not said (at a thousandth of the range, 0.01 Pa, it was).
    const struct {
        QString eps, step;
        double in, out;
        std::function<double(double)> at;
        bool said = true;   // (a step: said)
        double base = 0;    // its outlet's pressure (Pa), the inlet's 30 Pa above it
    } cases[] = {{QStringLiteral("1"), QString(), 1, 1, [](double) { return 1.0; }},
                 {QStringLiteral("0.5"), QString(), 0.5, 0.5, [](double) { return 0.5; }},
                 {QStringLiteral("0.5 + 0.4*x/100[mm]"), QString(), 0.5, 0.9, [](double x) { return 0.5 + 0.4 * x / 0.1; }},
                 {QStringLiteral("0.9 - 0.4*x/100[mm]"), QString(), 0.9, 0.5, [](double x) { return 0.9 - 0.4 * x / 0.1; }},
                 {QStringLiteral("0.5 + 0.4*(x/100[mm])^2"), QString(), 0.5, 0.9, [](double x) { return 0.5 + 0.4 * x * x / 0.01; }},
                 {QStringLiteral("0.5"), QStringLiteral("0.9"), 0.5, 0.9, [](double x) { return x < 0.05 ? 0.5 : 0.9; }},
                 {QStringLiteral("0.9"), QStringLiteral("0.5"), 0.9, 0.5, [](double x) { return x < 0.05 ? 0.9 : 0.5; }},
                 {QStringLiteral("open"), QStringLiteral("0.5"), 1, 0.5, [](double x) { return x < 0.05 ? 1.0 : 0.5; }},
                 {QStringLiteral("0.5"), QStringLiteral("0.503"), 0.5, 0.503, [](double x) { return x < 0.05 ? 0.5 : 0.503; }},
                 {QStringLiteral("0.5"), QStringLiteral("0.5005"), 0.5, 0.5005, [](double x) { return x < 0.05 ? 0.5 : 0.5005; }, false},
                 {QStringLiteral("0.5"), QStringLiteral("0.503"), 0.5, 0.503, [](double x) { return x < 0.05 ? 0.5 : 0.503; }, true, 1000}};
    for (const auto& c : cases) {
        const bool varies = c.in != c.out;
        QByteArray json = channel(varies ? QStringLiteral(R"("100", "2")") : QStringLiteral(R"("100", "10")"), QStringLiteral("symmetry"),
                                  c.step.isEmpty() ? QStringLiteral(R"x(, {"type": "porous", "epsilon": "%1", "kappa": "1e-6[m^2]", "selection": {"all": true}})x").arg(c.eps)
                                                   : (c.eps == QLatin1String("open")
                                                          ? QString()
                                                          : QStringLiteral(R"x(, {"type": "porous", "epsilon": "%1", "kappa": "1e-6[m^2]", "selection": {"only": ["chan"]}})x").arg(c.eps)) +
                                                         QStringLiteral(R"x(, {"type": "porous", "epsilon": "%1", "kappa": "1e-6[m^2]", "selection": {"only": ["back"]}})x").arg(c.step),
                                  varies ? QStringLiteral("0.5") : QStringLiteral("2"));
        json.replace(R"({"type": "inlet", "U0": "1[mm/s]")", QStringLiteral(R"({"type": "inlet", "kind": "pressure", "p0": "%1[Pa]")").arg(30 + c.base).toUtf8());
        if (c.base != 0) json.replace(R"({"type": "outlet", )", QStringLiteral(R"({"type": "outlet", "p0": "%1[Pa]", )").arg(c.base).toUtf8());
        if (!c.step.isEmpty())
            json.replace(R"("name": "chan", "size": ["100", "2"]})",
                         R"("name": "chan", "size": ["50", "2"]}, {"type": "rectangle", "name": "back", "position": ["50", "0"], "size": ["50", "2"]})");
        if (varies && c.step.isEmpty()) json.replace(R"({"type": "stationary"})", R"({"type": "stationary", "maxiter": 7})");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const QString said = r.solution->log.join(QLatin1String("; ")) + r.study.warnings.join(QLatin1String("; "));
        QVERIFY2(!said.contains(QLatin1String("did not converge")), qPrintable(c.eps + QLatin1String(": ") + said));
        // (A step: not taken - said.)
        const bool warned = said.contains(QStringLiteral("its porosity steps from %1 to %2 between two domains and the flow crosses it")
                                              .arg(std::min(c.in, c.out))
                                              .arg(std::max(c.in, c.out)));
        QVERIFY2(warned == (!c.step.isEmpty() && c.said),
                 qPrintable(QStringLiteral("%1 | %2, outlet %3 Pa: ").arg(c.eps, c.step).arg(c.base) + said));
        if (!c.step.isEmpty()) continue;
        const QString name = c.step.isEmpty() ? c.eps : c.eps + QLatin1String(" | ") + c.step;
        const double a = rho / (2 * c.out * c.out), b = mu * L / kappa, want = (-b + std::sqrt(b * b + 4 * a * p0)) / (2 * a);
        const double y = varies ? 1 : 5, u = at(r, QStringLiteral("spf.u"), {75, y});
        qInfo("a bed fed at 30 Pa, εp %s: u %.9g m/s (%.9g)", qPrintable(name), u, want);
        QVERIFY2(near(u, want, 1e-6), qPrintable(QStringLiteral("εp %1: ").arg(name) + says(u, want)));
        for (const double x : {0.025, 0.075}) {
            const double e = c.at(x), pWant = p0 - rho * want * want / (2 * e * e) - mu / kappa * want * x, p = at(r, QStringLiteral("spf.p"), {x * 1e3, y});
            QVERIFY2(std::abs(p - pWant) <= (varies ? 1e-5 : 1e-6) * p0, qPrintable(QStringLiteral("εp %1 at %2 mm: ").arg(name).arg(x * 1e3) + says(p, pWant)));
        }
    }
    // Two beds of 0.5 and 0.9 one above the other, fed along their step:
    // the little that crosses it near its ends - not said.
    QByteArray along = channel(QStringLiteral(R"("100", "1")"), QStringLiteral("symmetry"),
                               QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-6[m^2]", "selection": {"only": ["chan"]}},
                                    {"type": "porous", "epsilon": "0.9", "kappa": "1e-6[m^2]", "selection": {"only": ["back"]}})x"),
                               QStringLiteral("0.5"), QStringLiteral(R"(, {"type": "rectangle", "name": "back", "position": ["0", "1"], "size": ["100", "1"]})"), 2);
    along.replace(R"({"type": "inlet", "U0": "1[mm/s]")", R"({"type": "inlet", "kind": "pressure", "p0": "30[Pa]")");
    const Run r = run(modelOf(along));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const QString said = r.solution->log.join(QLatin1String("; "));
    QVERIFY2(!said.contains(QLatin1String("steps from")) && !said.contains(QLatin1String("did not converge")), qPrintable(said));
    QVERIFY2(at(r, QStringLiteral("spf.u"), {50, 1.5}) > 0.1, qPrintable(said));
}

void TestFemFlow::porousLikeAViscousFluid()
{
    // Without the flow's inertia a bed of porosity 0.5 and permeability κ
    // is an open fluid of twice its viscosity, its drag µ/κ = 2µ/(2κ): the
    // same flow, and the same force on its walls - the plug inlet's
    // corners' too, their viscosity µ/εp.
    auto model = [](const QString& mu, const QString& porous) {
        QByteArray json = channel(QStringLiteral(R"("20", "2")"), QStringLiteral("wall"), porous, QStringLiteral("0.25"));
        json.replace(R"("tag": "spf", )", R"("tag": "spf", "inertia": false, )");
        json.replace(R"("mu": "1e-3[Pa*s]")", QStringLiteral(R"("mu": "%1")").arg(mu).toUtf8());
        return run(modelOf(json));
    };
    const Run bed = model(QStringLiteral("1e-3[Pa*s]"), QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-8[m^2]", "selection": {"all": true}})x"));
    const Run open = model(QStringLiteral("2e-3[Pa*s]"), QStringLiteral(R"x(, {"type": "porous", "epsilon": "1", "kappa": "2e-8[m^2]", "selection": {"all": true}})x"));
    QVERIFY2(bed.error.isEmpty(), qPrintable(bed.error));
    QVERIFY2(open.error.isEmpty(), qPrintable(open.error));
    for (const QString& name : {QStringLiteral("spf.Fx_wall1"), QStringLiteral("spf.Fx_wall2"), QStringLiteral("spf.Fy_wall1")}) {
        const double a = global(bed, name), b = global(open, name);
        qInfo("%s: a bed's %.9g N/m, a fluid twice as viscous %.9g", qPrintable(name), a, b);
        QVERIFY2(std::abs(a - b) <= 1e-9 * std::abs(global(open, QStringLiteral("spf.Fx_wall1"))), qPrintable(name + QLatin1String(": ") + says(a, b)));
    }
    const double a = at(bed, QStringLiteral("spf.u"), {0.5, 0.1}), b = at(open, QStringLiteral("spf.u"), {0.5, 0.1});
    QVERIFY2(near(a, b, 1e-9), qPrintable(says(a, b)));
}

void TestFemFlow::porousReadsItsPressure()
{
    // A bed whose permeability its pressure opens, κ0 (1 + p/P), without
    // the flow's inertia, water through it at 1 mm/s: κ0 (p + p²/(2P)) =
    // µ U (L - x) - solved to it, not in one step from rest (κ0's 1000 Pa
    // at the inlet for 732), to its elements' 3e-5.
    QByteArray json = channel(QStringLiteral(R"("100", "10")"), QStringLiteral("symmetry"),
                              QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5", "kappa": "1e-10[m^2]*(1 + spf.p/1000[Pa])", "selection": {"all": true}})x"),
                              QStringLiteral("2"));
    json.replace(R"("tag": "spf", )", R"("tag": "spf", "inertia": false, )");
    const Run r = run(modelOf(json));
    QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
    const double P = 1000, G = 1e-3 * 1e-3 / 1e-10;
    for (const double x : {25.0, 75.0}) {
        const double rhs = G * (0.1 - x / 1000), want = -P + std::sqrt(P * P + 2 * P * rhs), p = at(r, QStringLiteral("spf.p"), {x, 5});
        qInfo("a bed its pressure opens, at %g mm: %.9g Pa (%.9g)", x, p, want);
        QVERIFY2(near(p, want, 1e-4), qPrintable(says(p, want)));
    }
}

void TestFemFlow::porousRefused()
{
    // A porosity of 0 or over 1, a permeability of 0, a packed bed's
    // particles of no size, a porous matrix in a turbulent flow: said; a
    // porosity or permeability that leaves its range somewhere in it, too
    // (once taken as open fluid there), and a permeability so small its
    // drag is not finite; each refusal naming its matrix - one on the
    // second of two domains too, the first clear.
    const struct {
        QString porous, says;
    } cases[] = {
        {QStringLiteral(R"x(, {"type": "porous", "epsilon": "0", "selection": {"all": true}})x"), QStringLiteral("its porosity must be more than 0 and at most 1")},
        {QStringLiteral(R"x(, {"type": "porous", "epsilon": "1.2", "selection": {"all": true}})x"), QStringLiteral("its porosity must be more than 0 and at most 1")},
        {QStringLiteral(R"x(, {"type": "porous", "kappa": "0[m^2]", "selection": {"all": true}})x"), QStringLiteral("its permeability must be more than 0")},
        {QStringLiteral(R"x(, {"type": "porous", "kind": "ergun", "dp": "0[m]", "selection": {"all": true}})x"), QStringLiteral("its particle diameter must be more than 0")},
        {QStringLiteral(R"x(, {"type": "porous", "kind": "ergun", "epsilon": "1", "selection": {"all": true}})x"), QStringLiteral("a packed bed's porosity must be under 1")},
        {QStringLiteral(R"x(, {"type": "porous", "betaF": "-1[kg/m^4]", "selection": {"all": true}})x"), QStringLiteral("its Forchheimer coefficient must not be less than 0")},
        {QStringLiteral(R"x(, {"type": "porous", "betaF": "1e9[kg/m^4]*(1 - x/5[mm])", "selection": {"all": true}})x"), QStringLiteral("its Forchheimer coefficient is under 0 somewhere in it")},
        {QStringLiteral(R"x(, {"type": "porous", "kind": "ergun", "dp": "1[mm]*(1 - x/5[mm])", "selection": {"all": true}})x"), QStringLiteral("its particle diameter is not more than 0 somewhere in it")},
        {QStringLiteral(R"x(, {"type": "porous", "epsilon": "0.5 + x/10[mm]", "selection": {"all": true}})x"), QStringLiteral("its porosity is not in (0, 1] somewhere in it")},
        {QStringLiteral(R"x(, {"type": "porous", "kappa": "1e-9[m^2]*(1 - x/5[mm])", "selection": {"all": true}})x"),
         QStringLiteral("its permeability is not more than 0 somewhere in it")},
        {QStringLiteral(R"x(, {"type": "porous", "kind": "ergun", "epsilon": "min(1, 0.5 + x/5[mm])", "selection": {"all": true}})x"),
         QStringLiteral("a packed bed's porosity is not under 1 somewhere in it")},
        {QStringLiteral(R"x(, {"type": "porous", "kappa": "1e-320[m^2]", "selection": {"all": true}})x"), QStringLiteral("Porous Matrix: its drag is not finite somewhere in it")},
        {QStringLiteral(R"x(, {"type": "porous", "kind": "ergun", "dp": "1e-170[m]", "selection": {"all": true}})x"), QStringLiteral("Porous Matrix: its drag is not finite somewhere in it")}};
    for (const auto& c : cases) {
        const Run r = run(modelOf(channel(QStringLiteral(R"("10", "2")"), QStringLiteral("wall"), c.porous, QStringLiteral("1"))));
        QVERIFY2(r.error.contains(c.says), qPrintable(r.error));
    }
    const Run upper = run(modelOf(channel(
        QStringLiteral(R"("10", "1")"), QStringLiteral("wall"),
        QStringLiteral(R"x(, {"type": "porous", "label": "Upper Bed", "kappa": "1e-9[m^2]*(1 - x/5[mm])", "selection": {"only": ["clear"]}})x"), QStringLiteral("0.5"),
        QStringLiteral(R"x(, {"type": "rectangle", "name": "clear", "position": ["0", "1"], "size": ["10", "1"]})x"), 2)));
    QVERIFY2(upper.error.contains(QStringLiteral("Laminar Flow: Upper Bed: its permeability is not more than 0 somewhere in it")), qPrintable(upper.error));
    QByteArray json = turbulentDuct(false, 100, QStringLiteral("5"));
    json.replace(R"({"type": "outlet")", R"({"type": "porous", "selection": {"all": true}}, {"type": "outlet")");
    const Run turbulent = run(modelOf(json));
    QVERIFY2(turbulent.error.contains(QStringLiteral("a porous matrix is a laminar flow's")), qPrintable(turbulent.error));
}

QTEST_GUILESS_MAIN(TestFemFlow)
#include "test_fem_flow.moc"
