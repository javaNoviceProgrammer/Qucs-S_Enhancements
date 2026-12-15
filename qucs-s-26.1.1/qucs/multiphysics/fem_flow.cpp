/*
 * fem_flow.cpp - laminar flow: an incompressible Newtonian fluid's velocity
 *                (u, v) and pressure p, ρ(∂u/∂t + (u·∇)u) = -∇p + µ∇²u + F,
 *                ∇·u = 0, on Taylor-Hood elements (the velocity quadratic,
 *                the pressure linear) by Newton's method - in the plane or
 *                about an axis; walls (moving too), inlets, outlets, slip,
 *                volume forces and fans by their curves; a porous
 *                matrix's (Brinkman's equations: Darcy's and Forchheimer's
 *                drag, or Ergun's); a turbulent flow's mean by k-ε and
 *                wall functions, the mean flow and k-ε solved in turn by
 *                steps of pseudo-time
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_problem.h"

#include <Eigen/Dense>

#include <QCoreApplication>
#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <functional>
#include <atomic>
#include <map>
#include <set>
#include <mutex>

namespace qucs_s::fem::detail {

namespace {

/// A fan's pressure rise Δp at a flow Q (m³/s): straight from Δp0 at no
/// flow to none at Qmax, or straight between a datasheet's points (held
/// beyond them).
struct FanCurve {
    bool table = false;
    double dp0 = 0, qmax = 1;
    std::vector<double> q, dp;

    double at(double Q, double* slope) const
    {
        if (!table) {
            if (slope) *slope = -dp0 / qmax;
            return dp0 * (1 - Q / qmax);
        }
        if (slope) *slope = 0;
        if (q.size() == 1 || Q <= q.front()) return dp.front();
        if (Q >= q.back()) return dp.back();
        const std::size_t k = std::size_t(std::upper_bound(q.begin(), q.end(), Q) - q.begin()) - 1;
        const double s = (dp[k + 1] - dp[k]) / (q[k + 1] - q[k]);
        if (slope) *slope = s;
        return dp[k] + s * (Q - q[k]);
    }
};

/// A boundary's condition: the last feature's of those that set one.
struct Condition {
    enum Kind { None, Wall, Normal, Velocity, Pressure, Outlet, Symmetry, Fan };
    Kind kind = None;
    int feature = -1;    // its feature (globals)
    Expression a, b;     // Wall: uw, vw (invalid: at rest); Normal: U0; Velocity: u0, v0; Pressure, Outlet: p0
    Expression ti, tl;   // an inlet's turbulence intensity and length scale (k-ε)
    QString named;       // its feature's name (an inlet's, k-ε)
};

/// The standard k-ε model's constants (Launder and Spalding), and the log
/// law's: κ, B, and where it meets the viscous sublayer (y+ 11.06).
constexpr double Cmu = 0.09, C1e = 1.44, C2e = 1.92, SigmaK = 1.0, SigmaE = 1.3;
constexpr double Kappa = 0.41, LogB = 5.2, YPlusLow = 11.06;

/// A feature whose boundaries have globals: the flow through an inlet, an
/// outlet or a fan, the force on a wall.
struct FeatureInfo {
    QString tag;
    Condition::Kind kind = Condition::None;
    int fan = -1;
};

/// A domain's porous matrix: its porosity, and its permeability and
/// Forchheimer coefficient as given - or a packed bed's particle diameter
/// (Ergun's).
struct Porous {
    Expression eps, kappa, beta, dp;
    bool ergun = false;
    QString name;   // its feature's
    bool valid() const { return eps.isValid(); }
    /// What at() found out of its range (none: 0).
    enum Out { InRange, Porosity, BedPorosity, Permeability, Diameter, Forchheimer, NotFinite };
    /// Its εp, µ/κ (Darcy's drag's coefficient on u) and βF, at a point
    /// of density \a rho and viscosity \a mu (eps 1, drag 0: none) -
    /// which of them is out of its range there, if one is: its porosity
    /// not in (0, 1] (under 1 for a packed bed), its permeability or
    /// particle size not more than 0, its Forchheimer coefficient under 0
    /// (taken as none there).
    Out at(PointEvaluator& ev, double rho, double mu, double* e, double* drag, double* bf) const
    {
        *e = 1;
        *drag = *bf = 0;
        if (!valid()) return InRange;
        auto value = [&ev](const Expression& x) { return x.isConstant() ? x.constant() : ev.eval(x); };
        const double ep = value(eps);
        if (!(ep > 0 && ep <= 1)) return Porosity;
        if (ergun && !(ep < 1)) return BedPorosity;
        *e = ep;
        if (ergun) {
            const double d = value(dp);
            if (!(d > 0)) return Diameter;
            const double kappa = d * d * ep * ep * ep / (150 * (1 - ep) * (1 - ep));
            *drag = mu / kappa;
            *bf = 1.75 * rho * (1 - ep) / (d * ep * ep * ep);
            return std::isfinite(*drag) && std::isfinite(*bf) ? InRange : NotFinite;
        }
        const double k = value(kappa), b = beta.isValid() ? value(beta) : 0;
        if (!(k > 0)) return Permeability;
        if (!(b >= 0)) return Forchheimer;
        *drag = mu / k;
        *bf = b;
        return std::isfinite(*drag) && std::isfinite(*bf) ? InRange : NotFinite;
    }
    /// Whether its drag is not linear in u: Forchheimer's (other than a
    /// constant 0), or Ergun's.
    bool nonlinear() const { return valid() && (ergun || !(beta.isConstant() && beta.constant() == 0)); }
    bool constant() const
    {
        for (const Expression* x : {&eps, &kappa, &beta, &dp})
            if (x->isValid() && !x->isConstant()) return false;
        return true;
    }
};

struct Fan {
    int feature = -1;
    QPointF direction{1, 0};
    FanCurve curve;
    Expression p0;
    std::vector<char> on;   // by boundary
    double Q = 0, dp = 0, slope = 0;
    /// Inside the flow: the triangles beside its line, with χ at their
    /// corners - 0 on the side it draws from, ½ on the line, 1 on the side
    /// it blows to. Its jump the force Δp ∇χ over them: the pressure, linear
    /// on a triangle, can rise by Δp χ to meet it (a force on the line
    /// itself it cannot: the velocity there spiked to twice the duct's and
    /// its flow read 2.3 times what went through).
    std::vector<std::pair<int, std::array<double, 3>>> band;
};

/// A mesh edge the flow has on one side or both: its fluid triangle (the
/// left one where both are), whether the fluid is on both sides.
struct FlowEdge {
    int edge = -1;
    int tri = -1;
    bool interior = false;
    double delta = 0;   ///< a turbulent flow's wall: its wall function's distance δw (half its cell's height, m)
};

class FlowProblem : public Problem
{
public:
    FlowProblem(Solution& solution, int field) : Problem(solution, field) {}

    bool setup(QString* error) override;
    void initialize() override;
    bool solve(const SolveOptions& options, QString* error) override;
    void setGlobals() override;
    bool hasMass() const override { return true; }
    /// Its velocity's (u, v): its pressure algebraic - a flow pushed from
    /// rest between open ends has none, and its rounding against the
    /// velocity's change shrank the steps to nothing.
    std::size_t steppedValues() const override { return 2 * std::size_t(n()); }
    bool converged() const override { return a_converged; }

private:
    const Field& field() const { return a_s.fields()[std::size_t(a_fi)]; }
    using Problem::field;
    int n() const { return field().space->size(); }
    std::size_t at(int c, int dof) const { return std::size_t(c) * std::size_t(n()) + std::size_t(dof); }

    /// Its outward normal at s of a flow edge (away from its fluid
    /// triangle; an interior edge's to its right), the point there and the
    /// length per unit of s.
    QPointF normalAt(const FlowEdge& fe, double s, QPointF* x, double* jacobian) const;
    /// The reference point of triangle \a tri at s along mesh edge \a e.
    void edgeReference(int tri, int e, double s, double* xi, double* eta) const;
    void dirichletValues();
    /// The flows through the fans at the field as it is, their pressure
    /// rises and slopes.
    void fanFlows();
    /// The residual F (by equation) and, given \a trip, its Jacobian - and
    /// the fans' rank-one parts, B Cᵀ (columns by fan). \a full: the residual
    /// by value too, the fixed ones' (what holds them - a wall's force).
    void assemble(double mass, const std::vector<double>* history, double inertia, Eigen::VectorXd& F,
                  std::vector<Eigen::Triplet<double>>* trip, Eigen::MatrixXd* B, Eigen::MatrixXd* C, std::vector<double>* full) const;
    bool factor(const Eigen::SparseMatrix<double>& J, QString* error);
    /// Newton's method at an inertia's share (1 the whole: a continuation's
    /// steps less); false and why when it did not converge.
    bool newton(double mass, const std::vector<double>* history, double inertia, int maxIterations, double tolerance, QString* error);
    /// A mid-edge degree of freedom's pressure: its ends' mean (linear).
    void pressureBetween();
    /// Triangle \a t's corner \a k's pressure, its index in the values (a
    /// thin wall's side's own).
    std::size_t pressureAt(int t, int k) const;
    /// The volume flow through a feature's boundaries (m³/s) along its own
    /// sense: into an inlet, out of an outlet, along a fan's direction.
    double flowThrough(int feature) const;
    /// Newton's method at the whole inertia - from where it starts by its
    /// share's steps where it does not converge (said in the log).
    bool momentum(double mass, const std::vector<double>* history, const SolveOptions& o, QString* error);
    /// A turbulent flow's wall at a point: its friction ρ uτ/u+ (the
    /// traction ρ uτ/u+ u_t on the fluid against its slip) of its
    /// relative tangential velocity \a ut there, k, ρ, µ and δw.
    static double wallFriction(double ut, double k, double rho, double mu, double delta);
    /// k-ε at the mean flow as it stands: one step of pseudo-time (\a slow,
    /// the CFL number's inverse, over each point's eddies' own time), k and
    /// ε together by Newton's method - linear elements on the corners,
    /// streamline upwinded (SUPG); their largest move over their largest in
    /// \a change.
    bool turbulence(double mass, const std::vector<double>* history, double slow, double* change, QString* error);
    /// The eddies' viscosity at the nodes, ρ Cµ k²/ε (the middles' their
    /// ends' mean, as k's and ε's).
    void eddyViscosity();
    /// Its wall cells, for a heat transfer it carries (Field::wallCells).
    /// (Its walls' largest y+, uτ* δw/ν: NaN, no wall.)
    double wallCells();
    /// " - its walls' y+ at most \a top, ..." (too slow for wall functions).
    static QString tooSlow(double top)
    {
        return tr(" - its walls' y+ at most %1, under the log law's %2: too slow a flow, or too thin a cell at its walls, for k-ε's "
                  "wall functions, its wall shear and eddies not to be trusted (solve it laminar, or coarsen the cells at its walls)")
            .arg(top, 0, 'g', 3)
            .arg(YPlusLow);
    }
    static double eddies(double rho, double mu, double k, double ep, double S2);
    /// The flow's scale of speed: the largest its boundaries give, else 1 m/s.
    double speedScale() const;

    bool a_converged = true;
    bool a_inertia = true;
    bool a_open = false;          // a pressure fixed somewhere (else one node's held)
    bool a_varies = true;         // its coefficients read a field (its own too) or t
    std::vector<Condition> a_conditions;    // by boundary
    std::vector<char> a_axis;               // by boundary: on the axis (about it)
    std::vector<char> a_alignedX, a_alignedY;   // by boundary: its normal along x (y) throughout
    std::vector<FeatureInfo> a_features;
    std::vector<Fan> a_fans;
    std::vector<int> a_fanOf;               // by boundary: an interior fan's (-1 none)
    std::vector<FlowEdge> a_edges;
    std::vector<Expression> a_rho, a_mu;    // by domain
    std::vector<std::vector<std::pair<Expression, Expression>>> a_force;   // by domain
    std::vector<Porous> a_porous;           // by domain (invalid: open)
    struct Step {
        FlowEdge edge;
        double a, b;   // the porosities either side
    };
    std::vector<Step> a_steps;              // where a porosity steps between two domains
    /// Where the flow crosses a step of a porosity between two domains: its
    /// pores' speed u/εp jumps there, and what that costs or gives back,
    /// ρ (u/εp)²/2 across it, is not taken - its inertia's ∇εp is inside
    /// the domains alone - said. (Spread over the triangles beside the step
    /// it grew worse as they shrank, 2.6 % off at 0.5 mm, 4.5 % at 0.25;
    /// as a force on the edge alone Newton's method ran away.) A ramp
    /// across a layer is taken; a flow along the step loses nothing - said
    /// where what is not taken, ρ/2 |1/εa² - 1/εb²| (u·n)², passes a
    /// hundredth of the flow's range of pressures (at a thousandth a step
    /// of 0.5 to 0.5005 was said, its result 0.4 % off - within a mesh's
    /// own error). An open domain is a step to 1.
    void stepsCrossed() const;
    mutable std::atomic<int> a_porousOut{0};   // the first porous matrix's value out of its range met in assembly: its domain * 8 + Porous::Out
    std::vector<std::array<Expression, 3>> a_init;   // by domain: u0, v0, p0
    double a_size = 1;                      // the flow's extent (m), for its scales
    double a_meanRate = 0;                  // its eddies' rate, max(ε/k, √Cµ S), over the flow
    // Turbulence (k-ε): k, ε and µt the field's components 3 to 5; each
    // domain's k0 and ε0 (invalid: from the flow's scales); its turns.
    bool a_turbulent = false;
    int a_turns = 300;
    double a_turnTolerance = 1e-4;
    std::vector<std::array<Expression, 2>> a_initTurbulence;
    int components() const { return a_turbulent ? 6 : 3; }

    std::vector<int> a_eq;                  // by value: its equation, -1 none, -3 fixed
    std::vector<int> a_fixedBy;             // by value: the condition's feature that fixes it (-2 the axis, -3 a held pressure)
    /// A thin wall's: by triangle and corner, the pressure of its side
    /// where a wall's node has one of each (an extra unknown after the
    /// field's 3n values, -1: the node's own), and each extra's node.
    std::vector<int> a_split, a_extraNode;
    int a_neq = 0;
    std::unique_ptr<SparseLu<double>> a_lu;
    std::vector<int> a_outer, a_inner;
    double a_lastMass = 0;
    std::vector<double> a_lastHistory;
};

// ------------------------------------------------------------------ Setup

bool FlowProblem::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field& f = field();
    const Model& model = a_s.model();
    const Topology& topo = a_s.topology();
    const Mesh& mesh = a_s.mesh();
    const Space& sp = *f.space;
    if (sp.order() != 2) {
        *error = tr("%1: its velocity's elements are quadratic").arg(a_node->name());
        return false;
    }
    a_inertia = a_node->flag(QStringLiteral("inertia"));
    a_turbulent = a_node->text(QStringLiteral("turbulence")) == QLatin1String("kepsilon");
    a_turns = std::max(1, a_node->integer(QStringLiteral("turns")));
    QString why;
    if (a_turbulent) {
        const std::optional<double> tol = evaluateConstant(a_node->text(QStringLiteral("turbtol")), a_s.parameters().scope, Dim(), &why);
        if (!tol || !(*tol > 0)) problem(tr("%1: its turns' tolerance: %2").arg(a_node->name(), tol ? tr("it must be more than 0") : why));
        else a_turnTolerance = *tol;
        why.clear();
    }
    const QVector<int> domains = resolveSelection(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    const std::size_t nd = topo.domains.size(), nb = topo.boundaries.size();
    f.domains.assign(nd, 0);
    for (int d : domains) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    const std::vector<const Node*> material = materials();
    Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    coef.c.assign(nd, Expression());
    coef.sources.assign(nd, {});
    coef.sourceScale.assign(nd, 1.0);
    coef.capacity.assign(nd, Expression());
    coef.named.clear();
    coef.named[QStringLiteral("rho")].assign(nd, Expression());
    coef.named[QStringLiteral("mu")].assign(nd, Expression());
    a_rho.assign(nd, Expression());
    a_mu.assign(nd, Expression());
    a_force.assign(nd, {});
    a_porous.assign(nd, {});
    a_init.assign(nd, {});
    a_initTurbulence.assign(nd, {});
    a_conditions.assign(nb, Condition());
    a_fanOf.assign(nb, -1);
    a_features.clear();
    a_fans.clear();

    // Which boundaries the flow has on one side, or both.
    std::vector<int> sides(nb, 0);   // 1: one side, 2: both
    a_edges.clear();
    auto fluid = [&](int tri) { return tri >= 0 && f.domains[std::size_t(mesh.domain[std::size_t(tri)])]; };
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Mesh::Edge& me = mesh.edges[std::size_t(e)];
        const bool l = fluid(me.left), r = fluid(me.right);
        if (!l && !r) continue;
        FlowEdge fe;
        fe.edge = e;
        fe.tri = l ? me.left : me.right;
        fe.interior = l && r;
        a_edges.push_back(fe);
        sides[std::size_t(me.boundary)] = std::max(sides[std::size_t(me.boundary)], fe.interior ? 2 : 1);
    }
    // The axis (about it): a boundary of the flow along x = 0; boundaries
    // whose normal is along x (y) all along them - a slip's on them fixes
    // that component.
    const double scale = mesh.unitScale;
    const QRectF bounds = mesh.bounds();
    a_size = std::max(std::hypot(bounds.width(), bounds.height()) * scale, 1e-300);
    a_axis.assign(nb, 0);
    a_alignedX.assign(nb, 1);
    a_alignedY.assign(nb, 1);
    {
        std::vector<char> offAxis(nb, 0), seen(nb, 0);
        for (const FlowEdge& fe : a_edges) {
            const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
            const std::size_t b = std::size_t(me.boundary);
            seen[b] = 1;
            const QPointF pa = mesh.nodes[std::size_t(me.a)] * scale, pb = mesh.nodes[std::size_t(me.b)] * scale;
            const QPointF pm = sp.edgePoint(fe.edge, 0.5);
            if (std::abs(pa.x()) > 1e-9 * a_size || std::abs(pb.x()) > 1e-9 * a_size || std::abs(pm.x()) > 1e-9 * a_size) offAxis[b] = 1;
            for (double s : {0.2, 0.5, 0.8}) {
                const QPointF nrm = normalAt(fe, s, nullptr, nullptr);
                if (std::abs(nrm.x()) < 1 - 1e-9) a_alignedX[b] = 0;
                if (std::abs(nrm.y()) < 1 - 1e-9) a_alignedY[b] = 0;
            }
        }
        for (std::size_t b = 0; b < nb; ++b) {
            a_axis[b] = a_s.axisymmetric() && seen[b] && !offAxis[b] && sides[b] == 1;
            if (!seen[b]) a_alignedX[b] = a_alignedY[b] = 0;
        }
    }

    std::vector<const Node*> fluidOf(nd, nullptr);
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        const QString t = feature.type;
        if (t == QLatin1String("flow/fluid")) {
            for (int d : picked) fluidOf[std::size_t(d)] = &feature;
            continue;
        }
        if (t == QLatin1String("flow/init")) {
            std::array<Expression, 3> e;
            const char* keys[3] = {"u0", "v0", "p0"};
            for (int c = 0; c < 3; ++c) e[std::size_t(c)] = compile(feature.text(QString::fromLatin1(keys[c])), feature, QString::fromLatin1(keys[c]), false);
            for (int d : picked) a_init[std::size_t(d)] = e;
            if (a_turbulent) {
                std::array<Expression, 2> ke;
                const char* turb[2] = {"k0", "ep0"};
                for (int c = 0; c < 2; ++c)
                    if (!feature.text(QString::fromLatin1(turb[c])).trimmed().isEmpty())
                        ke[std::size_t(c)] = compile(feature.text(QString::fromLatin1(turb[c])), feature, QString::fromLatin1(turb[c]), false);
                for (int d : picked) a_initTurbulence[std::size_t(d)] = ke;
            }
            continue;
        }
        if (t == QLatin1String("flow/force")) {
            const Expression fx = compile(feature.text(QStringLiteral("Fx")), feature, QStringLiteral("Fx"));
            const Expression fy = compile(feature.text(QStringLiteral("Fy")), feature, QStringLiteral("Fy"));
            if (fx.isValid() && fy.isValid())
                for (int d : picked)
                    if (f.domains[std::size_t(d)]) a_force[std::size_t(d)].emplace_back(fx, fy);
            continue;
        }
        if (t == QLatin1String("flow/porous")) {
            Porous pm;
            pm.name = feature.name();
            pm.eps = compile(feature.text(QStringLiteral("epsilon")), feature, QStringLiteral("epsilon"));
            pm.ergun = feature.text(QStringLiteral("kind")) == QLatin1String("ergun");
            if (pm.ergun) {
                pm.dp = compile(feature.text(QStringLiteral("dp")), feature, QStringLiteral("dp"), false);
                if (pm.dp.isValid() && pm.dp.isConstant() && !(pm.dp.constant() > 0))
                    problem(tr("%1: its particle diameter must be more than 0").arg(feature.name()));
            } else {
                pm.kappa = compile(feature.text(QStringLiteral("kappa")), feature, QStringLiteral("kappa"));
                pm.beta = compile(feature.text(QStringLiteral("betaF")), feature, QStringLiteral("betaF"));
                if (pm.kappa.isValid() && pm.kappa.isConstant() && !(pm.kappa.constant() > 0))
                    problem(tr("%1: its permeability must be more than 0").arg(feature.name()));
                if (pm.beta.isValid() && pm.beta.isConstant() && !(pm.beta.constant() >= 0))
                    problem(tr("%1: its Forchheimer coefficient must not be less than 0").arg(feature.name()));
            }
            if (pm.eps.isValid() && pm.eps.isConstant() && !(pm.eps.constant() > 0 && pm.eps.constant() <= 1))
                problem(tr("%1: its porosity must be more than 0 and at most 1").arg(feature.name()));
            if (pm.ergun && pm.eps.isValid() && pm.eps.isConstant() && pm.eps.constant() >= 1)
                problem(tr("%1: a packed bed's porosity must be under 1").arg(feature.name()));
            if (a_turbulent) problem(tr("%1: a porous matrix is a laminar flow's (not k-ε's)").arg(feature.name()));
            if (!pm.eps.isValid() || (pm.ergun ? !pm.dp.isValid() : !pm.kappa.isValid() || !pm.beta.isValid())) continue;
            for (int d : picked)
                if (f.domains[std::size_t(d)]) a_porous[std::size_t(d)] = pm;
            continue;
        }
        if (k->selection != Level::Boundary) continue;
        FeatureInfo info;
        info.tag = feature.tag;
        Condition c;
        c.feature = int(a_features.size());
        if (t == QLatin1String("flow/wall")) {
            c.kind = Condition::Wall;
            if (feature.flag(QStringLiteral("moving"))) {
                c.a = compile(feature.text(QStringLiteral("uw")), feature, QStringLiteral("uw"), false);
                c.b = compile(feature.text(QStringLiteral("vw")), feature, QStringLiteral("vw"), false);
            }
        } else if (t == QLatin1String("flow/inlet")) {
            const QString kind = feature.text(QStringLiteral("kind"));
            if (kind == QLatin1String("velocity")) {
                c.kind = Condition::Velocity;
                c.a = compile(feature.text(QStringLiteral("u0")), feature, QStringLiteral("u0"), false);
                c.b = compile(feature.text(QStringLiteral("v0")), feature, QStringLiteral("v0"), false);
            } else if (kind == QLatin1String("pressure")) {
                c.kind = Condition::Pressure;
                c.a = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
            } else {
                c.kind = Condition::Normal;
                c.a = compile(feature.text(QStringLiteral("U0")), feature, QStringLiteral("U0"), false);
            }
            if (a_turbulent) {
                c.ti = compile(feature.text(QStringLiteral("IT")), feature, QStringLiteral("IT"), false);
                c.tl = compile(feature.text(QStringLiteral("LT")), feature, QStringLiteral("LT"), false);
                c.named = feature.name();
                for (const Expression* e : {&c.ti, &c.tl})
                    if (e->isValid() && e->isConstant() && !(e->constant() > 0))
                        problem(tr("%1: its turbulence %2 must be more than 0").arg(feature.name(), e == &c.ti ? tr("intensity") : tr("length scale")));
            }
        } else if (t == QLatin1String("flow/outlet")) {
            c.kind = Condition::Outlet;
            c.a = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
        } else if (t == QLatin1String("flow/symmetry")) {
            c.kind = Condition::Symmetry;
        } else if (t == QLatin1String("flow/fan")) {
            c.kind = Condition::Fan;
            Fan fan;
            fan.feature = c.feature;
            const QJsonArray dir = feature.props.value(QStringLiteral("direction")).toArray();
            double d[2] = {1, 0};
            for (int i = 0; i < 2 && i < dir.size(); ++i) {
                const QJsonValue v = dir.at(i);
                if (v.isDouble()) d[i] = v.toDouble();
                else if (const std::optional<double> x = evaluateConstant(v.toString(), a_s.parameters().scope, Dim(), &why)) d[i] = *x;
                else problem(tr("%1: its direction: %2").arg(feature.name(), why));
            }
            const double len = std::hypot(d[0], d[1]);
            if (!(len > 0)) {
                problem(tr("%1: its direction is none (0, 0)").arg(feature.name()));
                continue;
            }
            fan.direction = QPointF(d[0] / len, d[1] / len);
            if (feature.text(QStringLiteral("curve")) == QLatin1String("table")) {
                fan.curve.table = true;
                const QJsonValue rows = feature.props.value(QStringLiteral("points"));
                QJsonArray list;
                if (rows.isArray()) list = rows.toArray();
                else {
                    static const QRegularExpression rowSplit(QStringLiteral("[;\\n]")), cellSplit(QStringLiteral("[\\s,]+"));
                    for (const QString& row : rows.toString().split(rowSplit, Qt::SkipEmptyParts)) {
                        const QStringList cells = row.trimmed().split(cellSplit, Qt::SkipEmptyParts);
                        if (!cells.isEmpty()) list.append(QJsonArray{cells.value(0), cells.value(1)});
                    }
                }
                bool bad = false;
                for (const QJsonValue& r : list) {
                    const QJsonArray row = r.toArray();
                    double v[2] = {0, 0};
                    const Dim dims[2] = {Dim::of(3, 0, -1), Dim::of(-1, 1, -2)};
                    for (int i = 0; i < 2; ++i) {
                        const QJsonValue cell = row.at(i);
                        if (cell.isDouble()) v[i] = cell.toDouble();
                        else if (const std::optional<double> x = evaluateConstant(cell.toString(), a_s.parameters().scope, dims[i], &why)) v[i] = *x;
                        else {
                            problem(tr("%1: its curve's %2: %3").arg(feature.name(), cell.toString(), why));
                            bad = true;
                        }
                    }
                    fan.curve.q.push_back(v[0]);
                    fan.curve.dp.push_back(v[1]);
                }
                if (bad) continue;
                if (fan.curve.q.empty()) {
                    problem(tr("%1: its curve has no points (Q, Δp)").arg(feature.name()));
                    continue;
                }
                for (std::size_t i = 1; i < fan.curve.q.size(); ++i)
                    if (!(fan.curve.q[i] > fan.curve.q[i - 1])) {
                        problem(tr("%1: its curve's flows must rise from row to row").arg(feature.name()));
                        bad = true;
                        break;
                    }
                if (bad) continue;
            } else {
                const std::optional<double> dp0 = evaluateConstant(feature.text(QStringLiteral("dp0")), a_s.parameters().scope, Dim::of(-1, 1, -2), &why);
                if (!dp0) {
                    problem(tr("%1: its Δp0: %2").arg(feature.name(), why));
                    continue;
                }
                const std::optional<double> qmax = evaluateConstant(feature.text(QStringLiteral("Qmax")), a_s.parameters().scope, Dim::of(3, 0, -1), &why);
                if (!qmax || !(*qmax > 0)) {
                    problem(tr("%1: its Qmax: %2").arg(feature.name(), qmax ? tr("it must be more than 0") : why));
                    continue;
                }
                fan.curve.dp0 = *dp0;
                fan.curve.qmax = *qmax;
            }
            fan.p0 = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
            fan.on.assign(nb, 0);
            info.fan = int(a_fans.size());
            a_fans.push_back(std::move(fan));
        } else {
            continue;
        }
        info.kind = c.kind;
        a_features.push_back(info);
        // A wall chosen as "all": the flow's own boundaries, its interior
        // ones (the fluid on both sides) left free - its fans', a domain's
        // split; one chosen by number or object makes a thin wall there.
        const bool everywhere = feature.selection().value(QStringLiteral("all")).toBool();
        for (int b : picked) {
            if (b < 0 || b >= int(nb) || sides[std::size_t(b)] == 0) continue;
            if (a_axis[std::size_t(b)]) continue;
            if (c.kind == Condition::Wall && everywhere && sides[std::size_t(b)] == 2) continue;
            if (c.kind != Condition::Wall && c.kind != Condition::Fan && sides[std::size_t(b)] == 2) {
                problem(tr("%1: boundary %2 has the fluid on both sides - an inlet, an outlet or a slip is on the edge of the flow")
                            .arg(feature.name())
                            .arg(b + 1));
                continue;
            }
            // The last feature's: what was there before let go - a fan's
            // boundary no longer its (a wall picked before a fan inside the
            // flow stayed a wall, the fan's flow 0).
            const std::size_t bi = std::size_t(b);
            if (a_fanOf[bi] >= 0) a_fans[std::size_t(a_fanOf[bi])].on[bi] = 0;
            a_fanOf[bi] = -1;
            if (a_conditions[bi].kind == Condition::Fan) a_fans[std::size_t(a_features[std::size_t(a_conditions[bi].feature)].fan)].on[bi] = 0;
            a_conditions[bi] = Condition();
            if (c.kind == Condition::Fan) {
                a_fans[std::size_t(info.fan)].on[bi] = 1;
                if (sides[bi] == 2) {
                    a_fanOf[bi] = info.fan;
                    continue;
                }
            }
            a_conditions[bi] = c;
        }
    }
    // An interior fan's band: the triangles with a corner on its line, the
    // side each is on by its normal along the direction it blows.
    for (int k = 0; k < int(a_fans.size()); ++k) {
        Fan& fan = a_fans[std::size_t(k)];
        std::map<int, QPointF> lineNormal;   // by node on its line: its edges' n_f
        for (const FlowEdge& fe : a_edges) {
            if (!fe.interior) continue;
            const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
            if (a_fanOf[std::size_t(me.boundary)] != k) continue;
            QPointF nrm = normalAt(fe, 0.5, nullptr, nullptr);
            if (nrm.x() * fan.direction.x() + nrm.y() * fan.direction.y() < 0) nrm = -nrm;
            lineNormal[me.a] += nrm;
            lineNormal[me.b] += nrm;
        }
        if (lineNormal.empty()) continue;
        for (int t = 0; t < int(mesh.triangles.size()); ++t) {
            if (!fluid(t)) continue;
            const std::array<int, 3>& tv = mesh.triangles[std::size_t(t)];
            int on = -1;
            for (int v : tv)
                if (lineNormal.count(v)) on = v;
            if (on < 0) continue;
            QPointF c(0, 0);
            for (int v : tv) c += mesh.nodes[std::size_t(v)];
            c = c / 3 - mesh.nodes[std::size_t(on)];
            const QPointF nf = lineNormal[on];
            const double side = c.x() * nf.x() + c.y() * nf.y() > 0 ? 1.0 : 0.0;
            std::array<double, 3> chi{};
            for (int i = 0; i < 3; ++i) chi[std::size_t(i)] = lineNormal.count(tv[std::size_t(i)]) ? 0.5 : side;
            fan.band.emplace_back(t, chi);
        }
    }
    // A turbulent flow's walls: its wall functions on the edge of the flow,
    // their δw half the height of each wall's cell (the log layer's first
    // point - its mesh not resolving the viscous sublayer).
    if (a_turbulent)
        for (FlowEdge& fe : a_edges) {
            const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
            if (a_conditions[std::size_t(me.boundary)].kind != Condition::Wall) continue;
            if (fe.interior) {
                problem(tr("%1: boundary %2 is a thin wall (the fluid on both sides) - a turbulent flow's walls are on its edge")
                            .arg(a_node->name())
                            .arg(me.boundary + 1));
                break;
            }
            const std::array<int, 3>& tv = mesh.triangles[std::size_t(fe.tri)];
            const QPointF a = mesh.nodes[std::size_t(tv[0])] * scale, b = mesh.nodes[std::size_t(tv[1])] * scale,
                          c = mesh.nodes[std::size_t(tv[2])] * scale;
            const double area = 0.5 * std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
            const QPointF ea = mesh.nodes[std::size_t(me.a)] * scale, eb = mesh.nodes[std::size_t(me.b)] * scale;
            const double len = std::hypot(eb.x() - ea.x(), eb.y() - ea.y());
            fe.delta = len > 0 ? area / len : 0.0;
        }
    // Each domain's ρ and µ: its Fluid Properties', or its material's.
    a_varies = false;
    for (int d = 0; d < int(nd); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        const Node* feat = fluidOf[std::size_t(d)];
        const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
        if (!feat) {
            problem(tr("domain %1 (%2) has no Fluid Properties").arg(d + 1).arg(object));
            continue;
        }
        const bool user = feat->text(QStringLiteral("source")) == QLatin1String("user");
        const Node* m = material[std::size_t(d)];
        auto property = [&](const QString& key, const QString& name) {
            QString text;
            const Node* where = feat;
            if (user) text = feat->text(key);
            else if (!m) {
                problem(tr("domain %1 (%2) has no material: its %3 is needed").arg(d + 1).arg(object, name));
                return Expression();
            } else {
                text = materialProperty(*m, key, &a_s.parameters().scope);
                where = m;
            }
            if (text.trimmed().isEmpty()) {
                problem(user ? tr("domain %1 (%2): its %3 is not given").arg(d + 1).arg(object, name)
                             : tr("domain %1 (%2): its material, %3, has no %4").arg(d + 1).arg(object, m->name(), name));
                return Expression();
            }
            return compile(text, *where, key);
        };
        a_rho[std::size_t(d)] = property(QStringLiteral("rho"), tr("density"));
        a_mu[std::size_t(d)] = property(QStringLiteral("mu"), tr("dynamic viscosity"));
        for (const Expression* e : {&a_rho[std::size_t(d)], &a_mu[std::size_t(d)]})
            if (e->isValid() && e->isConstant() && !(e->constant() > 0))
                problem(tr("domain %1 (%2): its %3 must be more than 0").arg(d + 1).arg(object, e == &a_rho[std::size_t(d)] ? tr("density") : tr("viscosity")));
        coef.named[QStringLiteral("rho")][std::size_t(d)] = a_rho[std::size_t(d)];
        coef.named[QStringLiteral("mu")][std::size_t(d)] = a_mu[std::size_t(d)];
        coef.c[std::size_t(d)] = a_mu[std::size_t(d)];
        coef.capacity[std::size_t(d)] = a_rho[std::size_t(d)];
        for (const Expression* e : {&a_rho[std::size_t(d)], &a_mu[std::size_t(d)]})
            if (e->isValid() && a_s.varies(*e)) a_varies = true;
        for (const auto& [fx, fy] : a_force[std::size_t(d)])
            if (a_s.varies(fx) || a_s.varies(fy)) a_varies = true;
        const Porous& pm = a_porous[std::size_t(d)];
        for (const Expression* e : {&pm.eps, &pm.kappa, &pm.beta, &pm.dp})
            if (e->isValid() && a_s.varies(*e)) a_varies = true;
    }
    for (const Fan& fan : a_fans)
        if (fan.p0.isValid() && a_s.varies(fan.p0)) a_varies = true;
    for (const Condition& c : a_conditions)
        if ((c.kind == Condition::Pressure || c.kind == Condition::Outlet) && c.a.isValid() && a_s.varies(c.a)) a_varies = true;
    // The edges where a porosity steps between two domains (with the
    // flow's inertia), for saying, once solved, where the flow crosses them
    // (stepsCrossed()).
    a_steps.clear();
    if (a_inertia && std::any_of(a_porous.begin(), a_porous.end(), [](const Porous& pm) { return pm.valid(); })) {
        PointEvaluator pev(a_s);
        auto epsAt = [&](int tri, int e) {
            const Porous& pm = a_porous[std::size_t(mesh.domain[std::size_t(tri)])];
            if (!pm.valid()) return 1.0;
            if (pm.eps.isConstant()) return pm.eps.constant();
            if (a_s.varies(pm.eps)) return NaN;
            double xi = 0, eta = 0;
            edgeReference(tri, e, 0.5, &xi, &eta);
            pev.moveTo(tri, xi, eta);
            return pev.eval(pm.eps);
        };
        for (const FlowEdge& fe : a_edges) {
            if (!fe.interior) continue;
            const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
            if (mesh.domain[std::size_t(me.left)] == mesh.domain[std::size_t(me.right)]) continue;
            const double ea = epsAt(me.left, fe.edge), eb = epsAt(me.right, fe.edge);
            if (std::isfinite(ea) && std::isfinite(eb) && std::abs(ea - eb) > 1e-9 * std::max(ea, eb)) a_steps.push_back({fe, ea, eb});
        }
    }
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }

    // The equations: u and v at each of the flow's nodes, p at its
    // triangles' corners - those a condition fixes fixed.
    const int N = sp.size();
    // A thin wall (a Wall inside the flow): its nodes' pressure one of each
    // side - the triangles round a node apart where the wall parts them,
    // joined round a baffle's tip. One pressure across it tested both sides'
    // continuity together, and a duct shut by a wall passed 56 % of its
    // open flow.
    a_split.assign(std::size_t(3 * sp.elements()), -1);
    a_extraNode.clear();
    {
        std::set<std::pair<int, int>> thin;
        for (const FlowEdge& fe : a_edges) {
            const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
            if (fe.interior && a_conditions[std::size_t(me.boundary)].kind == Condition::Wall) thin.insert(std::minmax(me.a, me.b));
        }
        std::map<int, std::vector<int>> around;
        for (const auto& [a, b] : thin) {
            around[a];
            around[b];
        }
        for (int t = 0; t < sp.elements(); ++t) {
            if (!fluid(t)) continue;
            for (int v : mesh.triangles[std::size_t(t)])
                if (const auto it = around.find(v); it != around.end()) it->second.push_back(t);
        }
        for (const auto& [node, tris] : around) {
            const int m = int(tris.size());
            std::vector<int> root(static_cast<std::size_t>(m));
            for (int i = 0; i < m; ++i) root[std::size_t(i)] = i;
            const std::function<int(int)> find = [&](int i) { return root[std::size_t(i)] == i ? i : root[std::size_t(i)] = find(root[std::size_t(i)]); };
            for (int i = 0; i < m; ++i)
                for (int j = i + 1; j < m; ++j)
                    for (int o : mesh.triangles[std::size_t(tris[std::size_t(i)])]) {
                        if (o == node) continue;
                        const auto& tj = mesh.triangles[std::size_t(tris[std::size_t(j)])];
                        if (std::find(tj.begin(), tj.end(), o) != tj.end() && !thin.count(std::minmax(node, o)))
                            root[std::size_t(find(i))] = find(j);
                    }
            std::map<int, int> extraOf;   // by component's root: its extra (the first's none)
            for (int i = 0; i < m; ++i) {
                const int r = find(i);
                if (extraOf.empty()) extraOf[r] = -1;
                if (!extraOf.count(r)) {
                    extraOf[r] = int(a_extraNode.size());
                    a_extraNode.push_back(node);
                }
                const int e = extraOf[r];
                if (e < 0) continue;
                const auto& tv = mesh.triangles[std::size_t(tris[std::size_t(i)])];
                for (int k = 0; k < 3; ++k)
                    if (tv[std::size_t(k)] == node) a_split[std::size_t(3 * tris[std::size_t(i)] + k)] = e;
            }
        }
    }
    const int extras = int(a_extraNode.size());
    // (A turbulent flow's k, ε and µt after u, v and p - it has no thin
    // walls, its values no extras after them.)
    const std::size_t all = std::size_t(components()) * std::size_t(N) + std::size_t(extras);
    f.values.resize(all, 0.0);
    f.sides = extras > 0 ? std::make_shared<const std::vector<int>>(a_split) : nullptr;
    f.wallCells.reset();
    f.wallBoundaries.reset();
    if (a_turbulent) {
        // (Its walls, for a heat transfer it carries: on the flow's edge.)
        auto walls = std::make_shared<std::vector<char>>(nb, 0);
        for (std::size_t b = 0; b < nb; ++b) (*walls)[b] = a_conditions[b].kind == Condition::Wall && !a_axis[b] && sides[b] == 1;
        f.wallBoundaries = std::move(walls);
    }
    a_eq.assign(all, -1);
    a_fixedBy.assign(all, -1);
    for (int e = 0; e < extras; ++e) a_eq[std::size_t(3 * N + e)] = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        if (!fluid(t)) continue;
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < 6; ++i) a_eq[at(0, dofs[i])] = a_eq[at(1, dofs[i])] = 0;
        for (int k = 0; k < 3; ++k) a_eq[at(2, dofs[k])] = 0;
    }
    // Fixed by priority: a slip's (or the axis') component, then an inlet's
    // velocity, then a moving wall's, then a wall's at rest - a corner where
    // a wall meets an inlet is at rest.
    std::vector<int> priority(std::size_t(components() * N), 0);
    auto fix = [&](int c, int dof, int level, int by) {
        const std::size_t v = at(c, dof);
        // (Of two at one priority the later feature's: a thin wall's ends
        // its own, not the walls' it meets.)
        if (a_eq[v] == -1 || priority[v] > level || (priority[v] == level && a_fixedBy[v] > by)) return;
        priority[v] = level;
        a_eq[v] = -3;
        a_fixedBy[v] = by;
    };
    a_open = false;
    for (const FlowEdge& fe : a_edges) {
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        const std::size_t b = std::size_t(me.boundary);
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        if (a_axis[b]) {
            for (int dof : ed)
                if (dof >= 0) fix(0, dof, 1, -2);
            continue;
        }
        const Condition& c = a_conditions[b];
        switch (c.kind) {
        case Condition::Symmetry:
            for (int dof : ed) {
                if (dof < 0) continue;
                if (a_alignedX[b]) fix(0, dof, 1, c.feature);
                else if (a_alignedY[b]) fix(1, dof, 1, c.feature);
            }
            break;
        case Condition::Normal:
        case Condition::Velocity:
            for (int dof : ed)
                if (dof >= 0) {
                    fix(0, dof, 2, c.feature);
                    fix(1, dof, 2, c.feature);
                }
            break;
        case Condition::Wall: {
            // (A wall at rest over a moving one where they meet: a lid's
            // corners still.)
            const int level = c.a.isValid() || c.b.isValid() ? 3 : 4;
            // A turbulent flow's: no flow through it, the fluid slipping
            // along it (its friction the wall function's) - its normal
            // component fixed where it is along x or y, else held by a
            // penalty, as a slip's.
            if (a_turbulent) {
                for (int dof : ed) {
                    if (dof < 0) continue;
                    if (a_alignedX[b]) fix(0, dof, level, c.feature);
                    else if (a_alignedY[b]) fix(1, dof, level, c.feature);
                }
                break;
            }
            for (int dof : ed)
                if (dof >= 0) {
                    fix(0, dof, level, c.feature);
                    fix(1, dof, level, c.feature);
                }
            break;
        }
        case Condition::Pressure:
        case Condition::Outlet:
        case Condition::Fan:
            if (!fe.interior) a_open = true;
            break;
        case Condition::None:
            // (No condition: free - the do-nothing condition at p = 0.)
            if (!fe.interior) a_open = true;
            break;
        }
    }
    // Each part of the flow its thin walls close off (all of it, with none)
    // whose pressure is fixed nowhere - no boundary of a pressure: one node's
    // held at 0, its level the rest's (a box a wall cut in two was singular).
    {
        std::set<std::pair<int, int>> thin;
        for (const FlowEdge& fe : a_edges) {
            const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
            if (fe.interior && a_conditions[std::size_t(me.boundary)].kind == Condition::Wall) thin.insert(std::minmax(me.a, me.b));
        }
        const int nt = sp.elements();
        std::vector<int> root(static_cast<std::size_t>(nt));
        for (int t = 0; t < nt; ++t) root[std::size_t(t)] = t;
        const std::function<int(int)> find = [&](int i) { return root[std::size_t(i)] == i ? i : root[std::size_t(i)] = find(root[std::size_t(i)]); };
        std::map<std::pair<int, int>, int> byEdge;
        for (int t = 0; t < nt; ++t) {
            if (!fluid(t)) continue;
            const auto& tv = mesh.triangles[std::size_t(t)];
            for (int k = 0; k < 3; ++k) {
                const auto key = std::minmax(tv[std::size_t(k)], tv[std::size_t((k + 1) % 3)]);
                const auto [it, made] = byEdge.emplace(key, t);
                if (!made && !thin.count(key)) root[std::size_t(find(t))] = find(it->second);
            }
        }
        std::set<int> open;
        for (const FlowEdge& fe : a_edges) {
            if (fe.interior) continue;
            // (The axis no opening: its condition none, as no feature's on it -
            // a closed can about its axis was singular.)
            if (a_axis[std::size_t(mesh.edges[std::size_t(fe.edge)].boundary)]) continue;
            const Condition::Kind k = a_conditions[std::size_t(mesh.edges[std::size_t(fe.edge)].boundary)].kind;
            if (k == Condition::Pressure || k == Condition::Outlet || k == Condition::Fan || k == Condition::None) open.insert(find(fe.tri));
        }
        std::set<int> held;
        for (int t = 0; t < nt; ++t) {
            if (!fluid(t) || open.count(find(t)) || !held.insert(find(t)).second) continue;
            const std::size_t v = pressureAt(t, 0);
            a_eq[v] = -3;
            a_fixedBy[v] = -3;
        }
    }
    a_neq = 0;
    for (int& e : a_eq)
        if (e == 0) e = a_neq++;
    a_lu.reset();
    a_converged = true;
    return true;
}

QPointF FlowProblem::normalAt(const FlowEdge& fe, double s, QPointF* x, double* jacobian) const
{
    const Space& sp = *field().space;
    const Mesh& mesh = a_s.mesh();
    double jac = 0;
    const QPointF p = sp.edgePoint(fe.edge, s, &jac);
    if (x) *x = p;
    if (jacobian) *jacobian = jac;
    const double h = 1e-6;
    const QPointF ta = sp.edgePoint(fe.edge, std::max(0.0, s - h)), tb = sp.edgePoint(fe.edge, std::min(1.0, s + h));
    const double tx = tb.x() - ta.x(), ty = tb.y() - ta.y(), len = std::hypot(tx, ty);
    QPointF nrm = len > 0 ? QPointF(ty / len, -tx / len) : QPointF(0, 0);
    if (!fe.interior) {
        // Away from its fluid triangle.
        const std::array<int, 3>& tv = mesh.triangles[std::size_t(fe.tri)];
        QPointF c(0, 0);
        for (int v : tv) c += mesh.nodes[std::size_t(v)] * mesh.unitScale;
        c /= 3;
        if ((c.x() - p.x()) * nrm.x() + (c.y() - p.y()) * nrm.y() > 0) nrm = -nrm;
    }
    return nrm;
}

void FlowProblem::edgeReference(int tri, int e, double s, double* xi, double* eta) const
{
    const Mesh& mesh = a_s.mesh();
    const Mesh::Edge& me = mesh.edges[std::size_t(e)];
    const std::array<int, 3>& tv = mesh.triangles[std::size_t(tri)];
    const int k = Space::localEdge(tv, me.a, me.b);
    const double q = tv[std::size_t(std::max(0, k))] == me.a ? s : 1 - s;
    if (k == 0) {
        *xi = q;
        *eta = 0;
    } else if (k == 1) {
        *xi = 1 - q;
        *eta = q;
    } else {
        *xi = 0;
        *eta = 1 - q;
    }
}

// ------------------------------------------------------------------ Values

void FlowProblem::initialize()
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    const auto& defs = a_s.definitions();
    auto evalAt = [&](const Expression& e, QPointF p) {
        if (!e.isValid()) return 0.0;
        if (e.isConstant()) return e.constant();
        for (int s = 0; s < int(defs.size()); ++s) {
            const auto k = defs[std::size_t(s)].kind;
            values[std::size_t(s)] = k == Solution::VariableDef::X ? p.x() : k == Solution::VariableDef::Y ? p.y()
                                     : k == Solution::VariableDef::Time                                 ? a_s.time()
                                                                                                         : NaN;
        }
        const double v = e.eval(values.data());
        return std::isfinite(v) ? v : 0.0;
    };
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const std::array<Expression, 3>& e = a_init[std::size_t(d)];
        for (int i = 0; i < 6; ++i) {
            const int dof = sp.dofs(t)[i];
            const QPointF p = sp.point(dof);
            for (int c = 0; c < 3; ++c) f.values[at(c, dof)] = evalAt(e[std::size_t(c)], p);
        }
    }
    for (std::size_t e = 0; e < a_extraNode.size(); ++e) f.values[std::size_t(3 * sp.size()) + e] = f.values[at(2, a_extraNode[e])];
    dirichletValues();
    pressureBetween();
    if (!a_turbulent) return;
    // k and ε on the corners: as given, else 5 % turbulence of the flow's
    // speed and its eddies ten times as viscous as the fluid.
    const double U = speedScale();
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const std::array<Expression, 2>& ke = a_initTurbulence[std::size_t(d)];
        for (int c = 0; c < 3; ++c) {
            const int dof = sp.dofs(t)[c];
            const QPointF p = sp.point(dof);
            double rho = evalAt(a_rho[std::size_t(d)], p), mu = evalAt(a_mu[std::size_t(d)], p);
            if (!(rho > 0)) rho = 1.204;
            if (!(mu > 0)) mu = 1.814e-5;
            const double k = ke[0].isValid() ? evalAt(ke[0], p) : 1.5 * (0.05 * U) * (0.05 * U);
            const double ep = ke[1].isValid() ? evalAt(ke[1], p) : rho * Cmu * k * k / (10 * mu);
            f.values[at(3, dof)] = std::max(k, 0.0);
            f.values[at(4, dof)] = std::max(ep, 0.0);
        }
    }
    eddyViscosity();
}

double FlowProblem::speedScale() const
{
    const Field& f = field();
    const int N = n();
    double U = 0;
    for (int dof = 0; dof < N; ++dof)
        if (a_eq[at(0, dof)] == -3 || a_eq[at(1, dof)] == -3) U = std::max(U, std::hypot(f.values[at(0, dof)], f.values[at(1, dof)]));
    return U > 0 ? U : 1.0;
}

double FlowProblem::eddies(double rho, double mu, double k, double ep, double S2)
{
    // µt = ρ Cµ k T, the eddies' time T = k/ε no longer than Durbin's
    // realizable 0.6/(√3 Cµ S) (S² = 2 SijSij): k's production then no more
    // than 0.35 S k - its step's growth bounded. Unbounded, µt S² = ρ Cµ
    // k² S²/ε ran k up where ε was yet small, and the turns never settled
    // (a channel's wall shear five times its own). The log layer's k/ε S,
    // 1/√Cµ = 3.3, is under the bound's 3.85.
    if (!(k > 0)) return 0.0;
    double T = ep > 0 ? k / ep : std::numeric_limits<double>::infinity();
    if (S2 > 0) T = std::min(T, 0.6 / (std::sqrt(3.0) * Cmu * std::sqrt(S2)));
    // (Bounded too: 10⁶ times the fluid's, where neither bounds it.)
    return std::min(rho * Cmu * k * T, 1e6 * mu);
}

void FlowProblem::eddyViscosity()
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const bool axi = a_s.axisymmetric();
    PointEvaluator ev(a_s);
    const double corner[3][2] = {{0, 0}, {1, 0}, {0, 1}};
    // Each corner's shear rate, its elements' mean.
    std::vector<double> shear(std::size_t(n()), 0.0), count(std::size_t(n()), 0.0);
    double rateSum = 0, areaSum = 0;
    // (No slower than its crossing at its fastest - a flow at rest, its
    // eddies and shear yet none, leapt to a laminar flow's speed.)
    double fastest = speedScale();
    for (int dof = 0; dof < n(); ++dof) fastest = std::max(fastest, std::hypot(f.values[at(0, dof)], f.values[at(1, dof)]));
    const double floorRate = fastest / a_size;
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const int* dofs = sp.dofs(t);
        Shape s2;
        double gx[6], gy[6];
        for (int c = 0; c < 3; ++c) {
            shapeAt(2, corner[c][0], corner[c][1], s2);
            const Space::Map mp = sp.map(t, corner[c][0], corner[c][1]);
            double ux = 0, uy = 0, vx = 0, vy = 0;
            for (int i = 0; i < 6; ++i) {
                Space::gradient(mp, s2.dxi[i], s2.deta[i], gx[i], gy[i]);
                ux += gx[i] * f.values[at(0, dofs[i])];
                uy += gy[i] * f.values[at(0, dofs[i])];
                vx += gx[i] * f.values[at(1, dofs[i])];
                vy += gy[i] * f.values[at(1, dofs[i])];
            }
            const double r = mp.x.x(), inv = axi && r > 0 ? f.values[at(0, dofs[c])] / r : 0.0;
            const double S2 = 2 * ux * ux + 2 * vy * vy + (uy + vx) * (uy + vx) + 2 * inv * inv;
            if (!std::isfinite(S2)) continue;
            shear[std::size_t(dofs[c])] += S2;
            count[std::size_t(dofs[c])] += 1;
        }
    }
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const Expression& er = a_rho[std::size_t(d)];
        const Expression& em = a_mu[std::size_t(d)];
        const int* dofs = sp.dofs(t);
        for (int c = 0; c < 3; ++c) {
            double rho = er.isConstant() ? er.constant() : NaN, mu = em.isConstant() ? em.constant() : NaN;
            if (!er.isConstant() || !em.isConstant()) {
                ev.moveTo(t, corner[c][0], corner[c][1]);
                if (!er.isConstant()) rho = ev.eval(er);
                if (!em.isConstant()) mu = ev.eval(em);
            }
            if (!(rho > 0)) rho = 1.204;
            if (!(mu > 0)) mu = 1.814e-5;
            const std::size_t dof = std::size_t(dofs[c]);
            const double S2 = count[dof] > 0 ? shear[dof] / count[dof] : 0.0, k = f.values[at(3, dofs[c])], ep = f.values[at(4, dofs[c])];
            const double next = eddies(rho, mu, k, ep, S2);
            const double third = std::abs(sp.map(t, 1.0 / 3, 1.0 / 3).det) / 6;
            rateSum += third * std::max({k > 0 && ep > 0 ? ep / k : 0.0, std::sqrt(Cmu * S2), floorRate});
            areaSum += third;
            f.values[at(5, dofs[c])] = next;
        }
        for (int k = 0; k < 3; ++k) {
            for (int c = 3; c < 6; ++c)
                f.values[at(c, dofs[3 + k])] = 0.5 * (f.values[at(c, dofs[k])] + f.values[at(c, dofs[(k + 1) % 3])]);
        }
    }
    a_meanRate = areaSum > 0 ? rateSum / areaSum : floorRate;
}

void FlowProblem::dirichletValues()
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const int N = sp.size();
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    const auto& defs = a_s.definitions();
    auto evalAt = [&](const Expression& e, QPointF p) {
        if (!e.isValid()) return 0.0;
        if (e.isConstant()) return e.constant();
        for (int s = 0; s < int(defs.size()); ++s) {
            const auto k = defs[std::size_t(s)].kind;
            values[std::size_t(s)] = k == Solution::VariableDef::X ? p.x() : k == Solution::VariableDef::Y ? p.y()
                                     : k == Solution::VariableDef::Time                                 ? a_s.time()
                                                                                                         : NaN;
        }
        const double v = e.eval(values.data());
        return std::isfinite(v) ? v : 0.0;
    };
    // An inlet's inward normal at each of its nodes: its edges' there, as
    // they meet.
    std::vector<QPointF> inward(std::size_t(N), QPointF(0, 0));
    for (const FlowEdge& fe : a_edges) {
        if (fe.interior) continue;
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        if (a_conditions[std::size_t(me.boundary)].kind != Condition::Normal) continue;
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        const double s[3] = {0, 1, 0.5};
        for (int i = 0; i < 3; ++i)
            if (ed[std::size_t(i)] >= 0) inward[std::size_t(ed[std::size_t(i)])] -= normalAt(fe, s[i], nullptr, nullptr);
    }
    for (const FlowEdge& fe : a_edges) {
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        for (int dof : sp.edgeDofs(fe.edge)) {
            if (dof < 0) continue;
            const QPointF p = sp.point(dof);
            for (int c = 0; c < 2; ++c) {
                const std::size_t v = at(c, dof);
                if (a_eq[v] != -3) continue;
                const int by = a_fixedBy[v];
                if (by < 0) {
                    f.values[v] = 0;   // (the axis)
                    continue;
                }
                // The condition of the feature that fixed it - on this edge's
                // boundary, or another's that meets it there.
                const Condition* cond = nullptr;
                const Condition& here = a_conditions[std::size_t(me.boundary)];
                if (here.feature == by) cond = &here;
                else
                    for (const Condition& other : a_conditions)
                        if (other.feature == by) {
                            cond = &other;
                            break;
                        }
                if (!cond) continue;
                double value = 0;
                switch (cond->kind) {
                case Condition::Wall: value = (c == 0 ? cond->a : cond->b).isValid() ? evalAt(c == 0 ? cond->a : cond->b, p) : 0.0; break;
                case Condition::Velocity: value = evalAt(c == 0 ? cond->a : cond->b, p); break;
                case Condition::Normal: {
                    const QPointF nin = inward[std::size_t(dof)];
                    const double len = std::hypot(nin.x(), nin.y());
                    value = len > 0 ? evalAt(cond->a, p) * (c == 0 ? nin.x() : nin.y()) / len : 0.0;
                    break;
                }
                default: value = 0;   // (a slip's component)
                }
                f.values[v] = value;
            }
        }
    }
    for (std::size_t v = at(2, 0); v < f.values.size(); ++v)
        if (a_eq[v] == -3) f.values[v] = 0;
}

std::size_t FlowProblem::pressureAt(int t, int k) const
{
    const int e = a_split[std::size_t(3 * t + k)];
    return e >= 0 ? std::size_t(3 * n() + e) : at(2, field().space->dofs(t)[k]);
}

void FlowProblem::pressureBetween()
{
    // A middle's: its ends' mean, of its triangle's side (a thin wall's
    // middle one side's).
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        for (int k = 0; k < 3; ++k)
            f.values[at(2, sp.dofs(t)[3 + k])] = 0.5 * (f.values[pressureAt(t, k)] + f.values[pressureAt(t, (k + 1) % 3)]);
    }
}

void FlowProblem::fanFlows()
{
    for (Fan& fan : a_fans) {
        fan.Q = flowThrough(fan.feature);
        fan.dp = fan.curve.at(fan.Q, &fan.slope);
    }
}

double FlowProblem::flowThrough(int feature) const
{
    const Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const FeatureInfo& info = a_features[std::size_t(feature)];
    const Fan* fan = info.fan >= 0 ? &a_fans[std::size_t(info.fan)] : nullptr;
    double Q = 0;
    for (const FlowEdge& fe : a_edges) {
        const int b = mesh.edges[std::size_t(fe.edge)].boundary;
        if (fan ? !fan->on[std::size_t(b)] : a_conditions[std::size_t(b)].feature != feature) continue;
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        for (const auto& q : lineRule(4)) {
            QPointF x;
            double jac = 0;
            QPointF nrm = normalAt(fe, q[0], &x, &jac);
            const double s = q[0];
            const double N[3] = {(1 - s) * (1 - 2 * s), s * (2 * s - 1), 4 * s * (1 - s)};
            double u = 0, v = 0;
            for (int i = 0; i < 3; ++i) {
                u += N[i] * f.values[at(0, ed[std::size_t(i)])];
                v += N[i] * f.values[at(1, ed[std::size_t(i)])];
            }
            double sense = 1;
            if (fan) sense = nrm.x() * fan->direction.x() + nrm.y() * fan->direction.y() >= 0 ? 1 : -1;
            else if (info.kind != Condition::Outlet) sense = -1;   // (in through an inlet, a wall's)
            Q += q[1] * jac * a_s.weight(x) * sense * (u * nrm.x() + v * nrm.y());
        }
    }
    return Q;
}

// ------------------------------------------------------------------ Assembly

void FlowProblem::assemble(double mass, const std::vector<double>* history, double inertia, Eigen::VectorXd& F,
                           std::vector<Eigen::Triplet<double>>* trip, Eigen::MatrixXd* B, Eigen::MatrixXd* C,
                           std::vector<double>* full) const
{
    const Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const bool axi = a_s.axisymmetric();
    const double rhoInertia = a_inertia ? inertia : 0.0;
    F = Eigen::VectorXd::Zero(a_neq);
    if (full) full->assign(f.values.size(), 0.0);
    if (trip) trip->clear();
    std::mutex lock;
    const TriangleRule& rule = triangleRule(5);
    const int nt = sp.elements();
    parallelFor(nt, [&](int begin, int end) {
        PointEvaluator ev(a_s);
        std::vector<Eigen::Triplet<double>> local;
        std::vector<std::pair<std::size_t, double>> rhs;
        double R[15], K[225];
        for (int t = begin; t < end; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
            const int* dofs = sp.dofs(t);
            std::size_t gi[15];
            for (int i = 0; i < 6; ++i) {
                gi[i] = at(0, dofs[i]);
                gi[6 + i] = at(1, dofs[i]);
            }
            for (int k = 0; k < 3; ++k) gi[12 + k] = pressureAt(t, k);
            double U[6], V[6], P[3], HU[6] = {}, HV[6] = {}, MUT[6] = {};
            for (int i = 0; i < 6; ++i) {
                U[i] = f.values[gi[i]];
                V[i] = f.values[gi[6 + i]];
                if (a_turbulent) MUT[i] = f.values[at(5, dofs[i])];
                if (history && mass > 0) {
                    HU[i] = (*history)[gi[i]];
                    HV[i] = (*history)[gi[6 + i]];
                }
            }
            for (int k = 0; k < 3; ++k) P[k] = f.values[gi[12 + k]];
            const Expression& er = a_rho[std::size_t(dom)];
            const Expression& em = a_mu[std::size_t(dom)];
            const auto& forces = a_force[std::size_t(dom)];
            const Porous& porous = a_porous[std::size_t(dom)];
            const bool constant = er.isConstant() && em.isConstant() && forces.empty() && porous.constant();
            // (A porosity varying: its values on the triangle's six nodes, for
            // its gradient.)
            const bool epsVaries = porous.valid() && !porous.eps.isConstant();
            double EPS[6] = {1, 1, 1, 1, 1, 1};
            if (epsVaries) {
                static constexpr double node[6][2] = {{0, 0}, {1, 0}, {0, 1}, {0.5, 0}, {0.5, 0.5}, {0, 0.5}};
                for (int i = 0; i < 6; ++i) {
                    ev.moveTo(t, node[i][0], node[i][1]);
                    EPS[i] = ev.eval(porous.eps);
                }
            }
            std::fill(R, R + 15, 0.0);
            std::fill(K, K + 225, 0.0);
            Shape s2, s1;
            double gx[6], gy[6], qx[3], qy[3];
            for (const auto& q : rule.points) {
                shapeAt(2, q[0], q[1], s2);
                shapeAt(1, q[0], q[1], s1);
                const Space::Map m = sp.map(t, q[0], q[1]);
                const double r = m.x.x();
                const double w = q[2] * std::abs(m.det) * a_s.weight(m.x);
                for (int i = 0; i < 6; ++i) Space::gradient(m, s2.dxi[i], s2.deta[i], gx[i], gy[i]);
                for (int k = 0; k < 3; ++k) Space::gradient(m, s1.dxi[k], s1.deta[k], qx[k], qy[k]);
                double u = 0, v = 0, ux = 0, uy = 0, vx = 0, vy = 0, p = 0, hu = 0, hv = 0, mut = 0;
                for (int i = 0; i < 6; ++i) {
                    mut += s2.n[i] * MUT[i];
                    u += s2.n[i] * U[i];
                    v += s2.n[i] * V[i];
                    ux += gx[i] * U[i];
                    uy += gy[i] * U[i];
                    vx += gx[i] * V[i];
                    vy += gy[i] * V[i];
                    hu += s2.n[i] * HU[i];
                    hv += s2.n[i] * HV[i];
                }
                for (int k = 0; k < 3; ++k) p += s1.n[k] * P[k];
                double rho = 0, mu = 0, fx = 0, fy = 0;
                if (constant) {
                    rho = er.constant();
                    mu = em.constant();
                    if (porous.valid()) ev.moveTo(t, q[0], q[1]);
                } else {
                    ev.moveTo(t, q[0], q[1]);
                    rho = ev.eval(er);
                    mu = ev.eval(em);
                    for (const auto& [ex, ey] : forces) {
                        const double a = ev.eval(ex), b = ev.eval(ey);
                        if (std::isfinite(a)) fx += a;
                        if (std::isfinite(b)) fy += b;
                    }
                }
                // A porous matrix's: its capacity ρ/εp, its inertia
                // (ρ/εp)(u·∇)(u/εp), its viscosity µ/εp, its drag (µ/κ + βF
                // |u|) u (Brinkman's). (Its inertia (ρ/εp²)(u·∇)u where εp
                // is uniform; where it varies its pores' speed u/εp changes
                // along the flow too, -(ρ/εp³) u (u·∇εp) - without it a bed
                // whose εp rose 0.5 to 0.9 got back no pressure, fed at 30 Pa
                // 0.1 m/s for 0.154.)
                double eps = 1, drag = 0, bf = 0;
                if (const Porous::Out out = porous.at(ev, rho, mu, &eps, &drag, &bf)) {
                    int none = 0;
                    a_porousOut.compare_exchange_strong(none, dom * 8 + int(out));
                }
                const double speed = std::hypot(u, v);
                const double ri = rho * rhoInertia / (eps * eps);
                double ex = 0, ey = 0;
                if (epsVaries)
                    for (int i = 0; i < 6; ++i) {
                        ex += gx[i] * EPS[i];
                        ey += gy[i] * EPS[i];
                    }
                const double c3 = epsVaries && std::isfinite(ex) && std::isfinite(ey) ? ri / eps : 0.0, along = u * ex + v * ey;
                const double cx = ri * (u * ux + v * uy) - c3 * u * along + (drag + bf * speed) * u;
                const double cy = ri * (u * vx + v * vy) - c3 * v * along + (drag + bf * speed) * v;
                const double rm = rho / eps;
                mu /= eps;
                const double mx = mass > 0 ? rm * (mass * u - hu) : 0.0, my = mass > 0 ? rm * (mass * v - hv) : 0.0;
                const double inv = axi && r > 0 ? 1 / r : 0.0;
                const double div = ux + vy + u * inv;
                // A turbulent flow's viscous stress (µ + µt)(∇u + ∇uᵀ) - its
                // viscosity varying, the Laplacian's form not the same (2ρk/3
                // in the pressure). µt as it stands: k-ε's, the turn's.
                const double me = mu + std::max(mut, 0.0);
                for (int i = 0; i < 6; ++i) {
                    const double Ni = s2.n[i];
                    if (a_turbulent) {
                        R[i] += w * ((mx + cx - fx) * Ni + me * (2 * ux * gx[i] + (uy + vx) * gy[i]) - p * gx[i] + (2 * me * u * inv * inv - p * inv) * Ni);
                        R[6 + i] += w * ((my + cy - fy) * Ni + me * ((uy + vx) * gx[i] + 2 * vy * gy[i]) - p * gy[i]);
                        continue;
                    }
                    R[i] += w * ((mx + cx - fx) * Ni + mu * (ux * gx[i] + uy * gy[i]) - p * gx[i] + (mu * u * inv * inv - p * inv) * Ni);
                    R[6 + i] += w * ((my + cy - fy) * Ni + mu * (vx * gx[i] + vy * gy[i]) - p * gy[i]);
                }
                for (int k = 0; k < 3; ++k) R[12 + k] -= w * s1.n[k] * div;
                if (!trip) continue;
                for (int i = 0; i < 6; ++i) {
                    const double Ni = s2.n[i];
                    for (int j = 0; j < 6; ++j) {
                        const double Nj = s2.n[j];
                        if (a_turbulent) {
                            const double base = rho * mass * Ni * Nj + ri * Ni * (u * gx[j] + v * gy[j]);
                            K[i * 15 + j] += w * (base + ri * Ni * Nj * ux + me * (2 * gx[i] * gx[j] + gy[i] * gy[j]) + 2 * me * Ni * Nj * inv * inv);
                            K[i * 15 + 6 + j] += w * (ri * Ni * Nj * uy + me * gy[i] * gx[j]);
                            K[(6 + i) * 15 + j] += w * (ri * Ni * Nj * vx + me * gx[i] * gy[j]);
                            K[(6 + i) * 15 + 6 + j] += w * (base + ri * Ni * Nj * vy + me * (gx[i] * gx[j] + 2 * gy[i] * gy[j]));
                            continue;
                        }
                        // (Forchheimer's βF |u| u: its slope βF (|u| I + u uᵀ/|u|).)
                        const double nn = Ni * Nj, dd = drag + bf * speed, fu = speed > 0 ? bf / speed : 0.0;
                        const double base = rm * mass * nn + mu * (gx[i] * gx[j] + gy[i] * gy[j]) + ri * Ni * (u * gx[j] + v * gy[j]) + dd * nn;
                        // (And -(ρ/εp³) u (u·∇εp)'s: -c3 (along I + u ∇εpᵀ).)
                        K[i * 15 + j] += w * (base + ri * nn * ux + mu * nn * inv * inv + fu * u * u * nn - c3 * (along + u * ex) * nn);
                        K[i * 15 + 6 + j] += w * (ri * nn * uy + fu * u * v * nn - c3 * u * ey * nn);
                        K[(6 + i) * 15 + j] += w * (ri * nn * vx + fu * u * v * nn - c3 * v * ex * nn);
                        K[(6 + i) * 15 + 6 + j] += w * (base + ri * nn * vy + fu * v * v * nn - c3 * (along + v * ey) * nn);
                    }
                    for (int k = 0; k < 3; ++k) {
                        const double qk = s1.n[k];
                        K[i * 15 + 12 + k] -= w * qk * (gx[i] + Ni * inv);
                        K[(6 + i) * 15 + 12 + k] -= w * qk * gy[i];
                        K[(12 + k) * 15 + i] -= w * qk * (gx[i] + Ni * inv);
                        K[(12 + k) * 15 + 6 + i] -= w * qk * gy[i];
                    }
                }
            }
            for (int a = 0; a < 15; ++a) {
                rhs.emplace_back(gi[a], R[a]);
                if (!trip) continue;
                const int row = a_eq[gi[a]];
                if (row < 0) continue;
                for (int b = 0; b < 15; ++b) {
                    const int col = a_eq[gi[b]];
                    if (col >= 0 && K[a * 15 + b] != 0) local.emplace_back(row, col, K[a * 15 + b]);
                }
            }
        }
        const std::lock_guard<std::mutex> hold(lock);
        for (const auto& [v, r] : rhs) {
            if (full) (*full)[v] += r;
            if (a_eq[v] >= 0) F(a_eq[v]) += r;
        }
        if (trip) trip->insert(trip->end(), local.begin(), local.end());
    });

    // The boundaries: an outlet's and a pressure inlet's pressure, a fan's
    // (its rank-one part, its slope's), a slip's on an oblique boundary.
    const int nf = int(a_fans.size());
    if (B) *B = Eigen::MatrixXd::Zero(a_neq, nf);
    if (C) *C = Eigen::MatrixXd::Zero(a_neq, nf);
    PointEvaluator ev(a_s);
    const double porousSpeed = std::any_of(a_porous.begin(), a_porous.end(), [](const Porous& pm) { return pm.nonlinear(); }) ? speedScale() : 0;
    auto add = [&](std::size_t v, double r) {
        if (full) (*full)[v] += r;
        if (a_eq[v] >= 0) F(a_eq[v]) += r;
    };
    for (const FlowEdge& fe : a_edges) {
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        const std::size_t b = std::size_t(me.boundary);
        const Condition& c = a_conditions[b];
        const int interiorFan = fe.interior ? a_fanOf[b] : -1;
        const bool pressure = !fe.interior && (c.kind == Condition::Outlet || c.kind == Condition::Pressure);
        const bool edgeFan = !fe.interior && c.kind == Condition::Fan;
        // (A turbulent flow's wall slips too - against its wall function's
        // friction.)
        const bool wallFn = a_turbulent && !fe.interior && c.kind == Condition::Wall && fe.delta > 0;
        const bool slip = !fe.interior && (c.kind == Condition::Symmetry || wallFn) && !a_alignedX[b] && !a_alignedY[b] && !a_axis[b];
        if (!pressure && !edgeFan && interiorFan < 0 && !slip && !wallFn) continue;
        const Expression& erho = a_rho[std::size_t(mesh.domain[std::size_t(fe.tri)])];
        const Fan* fan = interiorFan >= 0 ? &a_fans[std::size_t(interiorFan)] : edgeFan ? &a_fans[std::size_t(a_features[std::size_t(c.feature)].fan)] : nullptr;
        const int fanIndex = fan ? int(fan - a_fans.data()) : -1;
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        // (A slip's penalty: far stiffer than the fluid's viscous and
        // inertial resistance there.)
        double penalty = 0;
        if (slip) {
            const QPointF pa = sp.point(ed[0]), pb = sp.point(ed[1]);
            const double h = std::max(std::hypot(pb.x() - pa.x(), pb.y() - pa.y()), 1e-300);
            const Expression& em = a_mu[std::size_t(mesh.domain[std::size_t(fe.tri)])];
            double mu = em.isConstant() ? em.constant() : NaN;
            if (!std::isfinite(mu)) {
                double xi = 0, eta = 0;
                edgeReference(fe.tri, fe.edge, 0.5, &xi, &eta);
                ev.moveTo(fe.tri, xi, eta);
                mu = ev.eval(em);
            }
            penalty = 1e8 * (std::isfinite(mu) ? mu : 1.0) / h;
            // (A porous matrix's: its drag's too, (µ/κ + βF U) h - its
            // pressure µUL/κ pushed a bed turned 30° through its slip walls,
            // 18 % of it at κ 1e-12 m², nearly all at 1e-14.)
            const Porous& pm = a_porous[std::size_t(mesh.domain[std::size_t(fe.tri)])];
            if (pm.valid()) {
                double xi = 0, eta = 0;
                edgeReference(fe.tri, fe.edge, 0.5, &xi, &eta);
                ev.moveTo(fe.tri, xi, eta);
                double eps = 1, drag = 0, bf = 0;
                const double rho = erho.isConstant() ? erho.constant() : ev.eval(erho);
                pm.at(ev, rho, std::isfinite(mu) ? mu : 1.0, &eps, &drag, &bf);
                penalty = std::max(penalty / eps, 1e8 * (drag + bf * porousSpeed) * h);
            }
        }
        for (const auto& q : lineRule(4)) {
            QPointF x;
            double jac = 0;
            const QPointF nrm = normalAt(fe, q[0], &x, &jac);
            const double s = q[0];
            const double Ne[3] = {(1 - s) * (1 - 2 * s), s * (2 * s - 1), 4 * s * (1 - s)};
            const double w = q[1] * jac * a_s.weight(x);
            double xi = 0, eta = 0;
            edgeReference(fe.tri, fe.edge, s, &xi, &eta);
            if (pressure) {
                double p0 = c.a.isConstant() ? c.a.constant() : NaN;
                if (!c.a.isConstant()) {
                    ev.moveTo(fe.tri, xi, eta);
                    p0 = ev.eval(c.a);
                }
                if (!std::isfinite(p0)) p0 = 0;
                for (int i = 0; i < 3; ++i) {
                    add(at(0, ed[std::size_t(i)]), w * p0 * nrm.x() * Ne[i]);
                    add(at(1, ed[std::size_t(i)]), w * p0 * nrm.y() * Ne[i]);
                }
            }
            // Where the fluid comes in through a boundary of a pressure (an
            // outlet's backflow, a pressure inlet, a fan on the edge),
            // -ρ/2 (u·n) u on it - the energy it brings in taken out (Braack
            // and Mucha's directional do-nothing): its p0 the total pressure
            // of the fluid at rest outside, ρ(u·n)²/2 less where it comes in.
            // Without it a fan's intake on a board, its free inflow,
            // stalled Newton's method at a 150th of its first residual.
            if (rhoInertia != 0 && (pressure || edgeFan)) {
                double uq[2] = {0, 0};
                for (int i = 0; i < 3; ++i)
                    for (int comp = 0; comp < 2; ++comp) uq[comp] += Ne[i] * f.values[at(comp, ed[std::size_t(i)])];
                const double un = uq[0] * nrm.x() + uq[1] * nrm.y();
                if (un < 0) {
                    double rho = erho.isConstant() ? erho.constant() : NaN;
                    if (!erho.isConstant()) {
                        ev.moveTo(fe.tri, xi, eta);
                        rho = ev.eval(erho);
                    }
                    // (Into a porous matrix: its pores' speed u/εp, ρ/εp² as
                    // its inertia's - a bed fed at 30 Pa once ran at the open
                    // fluid's speed, 0.165 m/s for 0.1 at εp 0.5.)
                    const Porous& pm = a_porous[std::size_t(mesh.domain[std::size_t(fe.tri)])];
                    if (pm.valid()) {
                        ev.moveTo(fe.tri, xi, eta);
                        double eps = 1, drag = 0, bf = 0;
                        pm.at(ev, std::isfinite(rho) ? rho : 0.0, 0, &eps, &drag, &bf);
                        rho /= eps * eps;
                    }
                    const double k = -0.5 * (std::isfinite(rho) ? rho : 0.0) * rhoInertia * w;
                    const double n2[2] = {nrm.x(), nrm.y()};
                    for (int i = 0; i < 3; ++i)
                        for (int ci = 0; ci < 2; ++ci) {
                            const std::size_t v = at(ci, ed[std::size_t(i)]);
                            add(v, k * un * uq[ci] * Ne[i]);
                            const int row = a_eq[v];
                            if (!trip || row < 0) continue;
                            for (int j = 0; j < 3; ++j)
                                for (int cj = 0; cj < 2; ++cj) {
                                    const int col = a_eq[at(cj, ed[std::size_t(j)])];
                                    if (col < 0) continue;
                                    trip->emplace_back(row, col, k * (Ne[j] * n2[cj] * uq[ci] + (ci == cj ? un * Ne[j] : 0.0)) * Ne[i]);
                                }
                        }
                }
            }
            if (fan) {
                // n_f: along the fan's direction; its sense on the edge of
                // the flow: in (+1, an intake) or out.
                const double along = nrm.x() * fan->direction.x() + nrm.y() * fan->direction.y() >= 0 ? 1.0 : -1.0;
                const QPointF nf = nrm * along;
                double pb = 0, sign = 0;
                if (edgeFan) {
                    double p0 = fan->p0.isConstant() ? fan->p0.constant() : NaN;
                    if (!fan->p0.isConstant()) {
                        ev.moveTo(fe.tri, xi, eta);
                        p0 = ev.eval(fan->p0);
                    }
                    if (!std::isfinite(p0)) p0 = 0;
                    // In (n_f against the outward normal): the pressure inside
                    // p0 + Δp; out, p0 - Δp.
                    sign = along < 0 ? 1.0 : -1.0;
                    pb = p0 + sign * fan->dp;
                }
                for (int i = 0; i < 3; ++i) {
                    for (int comp = 0; comp < 2; ++comp) {
                        const std::size_t v = at(comp, ed[std::size_t(i)]);
                        const double no = comp == 0 ? nrm.x() : nrm.y(), nfc = comp == 0 ? nf.x() : nf.y();
                        // On the edge of the flow: the pressure on it, ∫ p_b n·w
                        // (inside: its band's, below). Its flow through it.
                        if (edgeFan) add(v, w * pb * no * Ne[i]);
                        const int row = a_eq[v];
                        if (row < 0) continue;
                        if (B && edgeFan) (*B)(row, fanIndex) += w * sign * no * Ne[i] * fan->slope;
                        if (C) (*C)(row, fanIndex) += w * nfc * Ne[i];
                    }
                }
            }
            // A wall function: the traction ρ uτ/u+ u_t against the fluid's
            // slip along the wall (relative to a moving one), uτ and u+ as
            // they stand (Newton's Jacobian with them held).
            if (wallFn) {
                double uq[2] = {0, 0}, kq = 0;
                for (int i = 0; i < 3; ++i) {
                    for (int comp = 0; comp < 2; ++comp) uq[comp] += Ne[i] * f.values[at(comp, ed[std::size_t(i)])];
                    kq += Ne[i] * f.values[at(3, ed[std::size_t(i)])];
                }
                if (c.a.isValid() || c.b.isValid()) {
                    ev.moveTo(fe.tri, xi, eta);
                    if (c.a.isValid()) uq[0] -= ev.eval(c.a);
                    if (c.b.isValid()) uq[1] -= ev.eval(c.b);
                }
                const double n2[2] = {nrm.x(), nrm.y()};
                const double un = uq[0] * n2[0] + uq[1] * n2[1];
                const double ut[2] = {uq[0] - un * n2[0], uq[1] - un * n2[1]};
                const Expression& em = a_mu[std::size_t(mesh.domain[std::size_t(fe.tri)])];
                double rho = erho.isConstant() ? erho.constant() : NaN, mu = em.isConstant() ? em.constant() : NaN;
                if (!erho.isConstant() || !em.isConstant()) {
                    ev.moveTo(fe.tri, xi, eta);
                    if (!erho.isConstant()) rho = ev.eval(erho);
                    if (!em.isConstant()) mu = ev.eval(em);
                }
                const double cf = std::isfinite(rho) && std::isfinite(mu) ? wallFriction(std::hypot(ut[0], ut[1]), kq, rho, mu, fe.delta) : 0.0;
                for (int i = 0; i < 3; ++i)
                    for (int ci = 0; ci < 2; ++ci) {
                        const std::size_t v = at(ci, ed[std::size_t(i)]);
                        add(v, w * cf * ut[ci] * Ne[i]);
                        const int row = a_eq[v];
                        if (!trip || row < 0) continue;
                        for (int j = 0; j < 3; ++j)
                            for (int cj = 0; cj < 2; ++cj) {
                                const int col = a_eq[at(cj, ed[std::size_t(j)])];
                                if (col < 0) continue;
                                trip->emplace_back(row, col, w * cf * ((ci == cj ? 1.0 : 0.0) - n2[ci] * n2[cj]) * Ne[i] * Ne[j]);
                            }
                    }
            }
            if (slip) {
                double un = 0;
                for (int i = 0; i < 3; ++i)
                    un += Ne[i] * (f.values[at(0, ed[std::size_t(i)])] * nrm.x() + f.values[at(1, ed[std::size_t(i)])] * nrm.y());
                for (int i = 0; i < 3; ++i) {
                    add(at(0, ed[std::size_t(i)]), w * penalty * un * nrm.x() * Ne[i]);
                    add(at(1, ed[std::size_t(i)]), w * penalty * un * nrm.y() * Ne[i]);
                    if (!trip) continue;
                    for (int ci = 0; ci < 2; ++ci) {
                        const int row = a_eq[at(ci, ed[std::size_t(i)])];
                        if (row < 0) continue;
                        const double ni = ci == 0 ? nrm.x() : nrm.y();
                        for (int j = 0; j < 3; ++j)
                            for (int cj = 0; cj < 2; ++cj) {
                                const int col = a_eq[at(cj, ed[std::size_t(j)])];
                                if (col < 0) continue;
                                const double nj = cj == 0 ? nrm.x() : nrm.y();
                                trip->emplace_back(row, col, w * penalty * ni * nj * Ne[i] * Ne[j]);
                            }
                    }
                }
            }
        }
    }
    // An interior fan's jump: the force Δp ∇χ on its band, -∫ Δp ∇χ·w.
    for (int k = 0; k < nf; ++k) {
        const Fan& fan = a_fans[std::size_t(k)];
        for (const auto& [t, chi] : fan.band) {
            const int* dofs = sp.dofs(t);
            Shape s2, s1;
            for (const auto& q : triangleRule(4).points) {
                shapeAt(2, q[0], q[1], s2);
                shapeAt(1, q[0], q[1], s1);
                const Space::Map m = sp.map(t, q[0], q[1]);
                const double w = q[2] * std::abs(m.det) * a_s.weight(m.x);
                double cx = 0, cy = 0;
                for (int c = 0; c < 3; ++c) {
                    double gx = 0, gy = 0;
                    Space::gradient(m, s1.dxi[c], s1.deta[c], gx, gy);
                    cx += chi[std::size_t(c)] * gx;
                    cy += chi[std::size_t(c)] * gy;
                }
                for (int i = 0; i < 6; ++i)
                    for (int comp = 0; comp < 2; ++comp) {
                        const std::size_t v = at(comp, dofs[i]);
                        const double g = (comp == 0 ? cx : cy) * s2.n[i];
                        add(v, -w * fan.dp * g);
                        const int row = a_eq[v];
                        if (B && row >= 0) (*B)(row, k) -= w * g * fan.slope;
                    }
            }
        }
    }
}

bool FlowProblem::factor(const Eigen::SparseMatrix<double>& J, QString* error)
{
    const Eigen::Index n = J.outerSize();
    const bool same = a_lu && Eigen::Index(a_outer.size()) == n + 1 && std::equal(a_outer.begin(), a_outer.end(), J.outerIndexPtr())
                      && Eigen::Index(a_inner.size()) == J.nonZeros() && std::equal(a_inner.begin(), a_inner.end(), J.innerIndexPtr());
    if (!same) {
        a_lu = std::make_unique<SparseLu<double>>();
        a_lu->setSingularChecked(true);
        // (A k-epsilon flow's later Jacobians: Accelerate's fresh
        // factorizations of them grew to minutes, Eigen's took seconds.)
        a_lu->setEigenWhenSlow(true);
        a_lu->analyzePattern(J);
        a_outer.assign(J.outerIndexPtr(), J.outerIndexPtr() + n + 1);
        a_inner.assign(J.innerIndexPtr(), J.innerIndexPtr() + J.nonZeros());
    }
    a_lu->factorize(J);
    if (a_lu->info() != Eigen::Success) {
        *error = tr("%1: its Jacobian is singular (a flow in with nowhere out? a velocity fixed all round and more coming in than "
                    "going out?): %2")
                     .arg(a_node->name(), QString::fromStdString(a_lu->lastErrorMessage()));
        a_lu.reset();
        return false;
    }
    return true;
}

// ------------------------------------------------------------------ Solve

bool FlowProblem::newton(double mass, const std::vector<double>* history, double inertia, int maxIterations, double tolerance, QString* error)
{
    Field& f = field();
    std::vector<std::size_t> unknown(static_cast<std::size_t>(a_neq));
    std::vector<char> isPressure(std::size_t(a_neq), 0);
    const std::size_t N = std::size_t(n());
    for (std::size_t v = 0; v < a_eq.size(); ++v)
        if (a_eq[v] >= 0) {
            unknown[std::size_t(a_eq[v])] = v;
            isPressure[std::size_t(a_eq[v])] = v >= 2 * N;
        }
    // (A porous matrix's Forchheimer or Ergun drag, βF |u| u, is not linear:
    // from rest its one step had none.)
    const bool linear = !a_inertia && !a_varies && std::all_of(a_fans.begin(), a_fans.end(), [](const Fan& fan) { return !fan.curve.table; })
                        && std::none_of(a_porous.begin(), a_porous.end(), [](const Porous& pm) { return pm.nonlinear(); });
    const int maxIt = linear ? 1 : std::max(1, maxIterations);
    const double tol = tolerance > 0 ? tolerance : 1e-6;
    std::vector<Eigen::Triplet<double>> trip;
    Eigen::VectorXd F;
    Eigen::MatrixXd B, C;
    double first = 0;
    for (int it = 0; it < maxIt; ++it) {
        if (cancelled()) {
            *error = tr("cancelled");
            return false;
        }
        fanFlows();
        a_porousOut = 0;
        assemble(mass, history, inertia, F, &trip, &B, &C, nullptr);
        if (const int out = a_porousOut) {
            const QString what[] = {QString(),
                                    tr("its porosity is not in (0, 1]"),
                                    tr("a packed bed's porosity is not under 1"),
                                    tr("its permeability is not more than 0"),
                                    tr("its particle diameter is not more than 0"),
                                    tr("its Forchheimer coefficient is under 0"),
                                    tr("its drag is not finite")};
            *error = tr("%1: %2: %3 somewhere in it").arg(a_node->name(), a_porous[std::size_t(out / 8)].name, what[out % 8]);
            return false;
        }
        // (Its residual gone to rounding: converged - a flow of none, a duct a
        // wall shuts, has no speed for its steps to be measured against.)
        if (it == 0) first = F.norm();
        else if (F.norm() <= 1e-12 * first) return true;
        Eigen::SparseMatrix<double> J(a_neq, a_neq);
        J.setFromTriplets(trip.begin(), trip.end());
        J.makeCompressed();
        trip.clear();
        if (!factor(J, error)) return false;
        Eigen::VectorXd delta = a_lu->solve(-F);
        // The fans' rank-one parts, by Woodbury: (J + B Cᵀ)⁻¹.
        if (B.cols() > 0 && B.cwiseAbs().maxCoeff() > 0) {
            Eigen::MatrixXd X(a_neq, B.cols());
            for (Eigen::Index k = 0; k < B.cols(); ++k) X.col(k) = a_lu->solve(B.col(k));
            const Eigen::MatrixXd S = Eigen::MatrixXd::Identity(B.cols(), B.cols()) + C.transpose() * X;
            delta -= X * S.fullPivLu().solve(C.transpose() * delta);
        }
        if (!delta.allFinite()) {
            *error = tr("%1: Newton's step is not finite").arg(a_node->name());
            return false;
        }
        const double before = F.norm();
        std::vector<double> start(unknown.size());
        for (std::size_t r = 0; r < unknown.size(); ++r) start[r] = f.values[unknown[r]];
        double lambda = 1;
        for (int damp = 0; damp < 10; ++damp) {
            for (std::size_t r = 0; r < unknown.size(); ++r) f.values[unknown[r]] = start[r] + lambda * delta(Eigen::Index(r));
            if (linear || it == 0) break;
            fanFlows();
            Eigen::VectorXd F2;
            assemble(mass, history, inertia, F2, nullptr, nullptr, nullptr, nullptr);
            if (F2.allFinite() && F2.norm() <= before * (1 - 1e-4 * lambda)) break;
            if (damp == 9) break;
            lambda /= 2;
        }
        if (linear) return true;
        // Its steps against the velocity's size and a pressure's scale.
        double du = 0, dp = 0, us = 0, ps = 0;
        for (std::size_t r = 0; r < unknown.size(); ++r) {
            const double step = std::abs(lambda * delta(Eigen::Index(r))), val = std::abs(f.values[unknown[r]]);
            if (isPressure[r]) {
                dp = std::max(dp, step);
                ps = std::max(ps, val);
            } else {
                du = std::max(du, step);
                us = std::max(us, val);
            }
        }
        for (const FlowEdge& fe : a_edges)
            for (int dof : f.space->edgeDofs(fe.edge))
                if (dof >= 0) us = std::max({us, std::abs(f.values[at(0, dof)]), std::abs(f.values[at(1, dof)])});
        double rhoMax = 0, muMax = 0;
        for (std::size_t d = 0; d < a_rho.size(); ++d) {
            if (a_rho[d].isConstant()) rhoMax = std::max(rhoMax, a_rho[d].constant());
            if (a_mu[d].isConstant()) muMax = std::max(muMax, a_mu[d].constant());
        }
        const double pScale = std::max({ps, rhoMax * us * us, muMax * us / a_size, 1e-300});
        if (du <= tol * std::max(us, 1e-300) && dp <= tol * pScale) return true;
    }
    *error = tr("%1: Newton's method did not converge in %2 iterations").arg(a_node->name()).arg(maxIt);
    return false;
}

bool FlowProblem::momentum(double mass, const std::vector<double>* history, const SolveOptions& o, QString* error)
{
    Field& f = field();
    const std::vector<double> start = f.values;
    QString why;
    if (newton(mass, history, 1.0, o.maxIterations, o.tolerance, &why)) return true;
    if (why == tr("cancelled") || !a_inertia || !why.contains(QLatin1String("did not converge"))) {
        *error = why;
        return false;
    }
    // From where it started, its inertia brought in by steps.
    f.values = start;
    for (double share : {0.1, 0.3, 0.6, 1.0}) {
        if (!newton(mass, history, share, o.maxIterations, o.tolerance, &why)) {
            a_converged = false;
            a_s.log << tr("Warning: %1").arg(why);
            *error = why;
            return false;
        }
    }
    a_s.log << tr("%1: its inertia brought in by steps (Newton's method from rest did not converge)").arg(a_node->name());
    return true;
}

void FlowProblem::stepsCrossed() const
{
    if (a_steps.empty()) return;
    const Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    double pmin = std::numeric_limits<double>::infinity(), pmax = -pmin;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
        for (int k = 0; k < 3; ++k) {
            const double p = f.values[pressureAt(t, k)];
            pmin = std::min(pmin, p);
            pmax = std::max(pmax, p);
        }
    }
    PointEvaluator ev(a_s);
    double most = 0;
    const Step* worst = nullptr;
    for (const Step& st : a_steps) {
        const int mid = sp.edgeDofs(st.edge.edge)[2];
        if (mid < 0) continue;
        const QPointF nrm = normalAt(st.edge, 0.5, nullptr, nullptr);
        const double un = f.values[at(0, mid)] * nrm.x() + f.values[at(1, mid)] * nrm.y();
        const int tri = mesh.edges[std::size_t(st.edge.edge)].left;
        double xi = 0, eta = 0;
        edgeReference(tri, st.edge.edge, 0.5, &xi, &eta);
        ev.moveTo(tri, xi, eta);
        const double jump = 0.5 * std::abs(ev.eval(a_rho[std::size_t(mesh.domain[std::size_t(tri)])])) *
                            std::abs(1 / (st.a * st.a) - 1 / (st.b * st.b)) * un * un;
        if (jump > most) {
            most = jump;
            worst = &st;
        }
    }
    if (!worst || !(most > 1e-2 * (pmax - pmin))) return;
    const QString said = tr("Warning: %1: its porosity steps from %2 to %3 between two domains and the flow crosses it - its pores' speed "
                            "jumps there, and its inertia across the step (ρ (u/εp)²/2) is not taken: make it a ramp across a layer "
                            "to take it, or turn the flow's inertia off")
                             .arg(a_node->name())
                             .arg(std::min(worst->a, worst->b))
                             .arg(std::max(worst->a, worst->b));
    if (!a_s.log.contains(said)) a_s.log << said;
}

double FlowProblem::wallFriction(double ut, double k, double rho, double mu, double delta)
{
    // uτ from k (the log layer's equilibrium, k = uτ²/√Cµ) - at least the
    // viscous sublayer's at the slip, √(ν u_t/δw), where k is yet nought;
    // δw+ no less than where the log law meets the sublayer.
    const double nu = mu / rho;
    const double utau = std::max(std::pow(Cmu, 0.25) * std::sqrt(std::max(k, 0.0)), std::sqrt(nu * std::max(ut, 0.0) / delta));
    const double plus = std::max(utau * delta / nu, YPlusLow);
    return rho * utau / (std::log(plus) / Kappa + LogB);
}

bool FlowProblem::turbulence(double mass, const std::vector<double>* history, double slow, double* change, QString* error)
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const bool axi = a_s.axisymmetric();
    const int N = n();
    // Its unknowns: k and ε on the flow's corners.
    std::vector<int> index(std::size_t(N), -1);
    int m = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        for (int c = 0; c < 3; ++c)
            if (index[std::size_t(sp.dofs(t)[c])] < 0) index[std::size_t(sp.dofs(t)[c])] = m++;
    }
    // (Floors: k and ε nought nowhere, µt = ρ Cµ k²/ε of them.)
    const double U = speedScale(), kFloor = 1e-12 * U * U, eFloor = std::pow(Cmu, 0.75) * std::pow(kFloor, 1.5) / a_size;
    // Fixed: an inlet's k and ε, by its intensity and length scale at its
    // speed; an open edge's the flow comes in by. A wall node's ε is the log
    // layer's at its δw, Cµ^¾ k^1.5/(κ δw), an equation of its k; its k free
    // (no flux into the wall), made by the log layer's shear, τw uτ/(κ δw) -
    // not by µt S² of the velocity's slope across its cell, which the slip
    // there makes: that k raised the wall's friction, slowed its slip,
    // steepened the slope and raised k again, and the turns never settled.
    std::vector<char> fixedK(std::size_t(N), 0), fixedE(std::size_t(N), 0);
    std::vector<double> valK(std::size_t(N), 0.0), valE(std::size_t(N), 0.0);
    struct WallSide {
        double ut, rho, mu, delta;
    };
    std::vector<std::vector<WallSide>> wallSides(static_cast<std::size_t>(N));
    // (An inlet's ends: a node on one of its edges, not two - where it
    // meets a wall, its intensity or length scale may fall to nought.)
    std::vector<char> inletEdges(std::size_t(N), 0);
    for (const FlowEdge& fe : a_edges) {
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        const Condition::Kind kind = a_conditions[std::size_t(me.boundary)].kind;
        if (fe.interior || a_axis[std::size_t(me.boundary)] || (kind != Condition::Normal && kind != Condition::Velocity && kind != Condition::Pressure))
            continue;
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        for (int i = 0; i < 2; ++i) ++inletEdges[std::size_t(ed[std::size_t(i)])];
    }
    PointEvaluator ev(a_s);
    for (const FlowEdge& fe : a_edges) {
        if (fe.interior) continue;
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        if (a_axis[std::size_t(me.boundary)]) continue;
        const Condition& c = a_conditions[std::size_t(me.boundary)];
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        const int dom = mesh.domain[std::size_t(fe.tri)];
        const Expression& er = a_rho[std::size_t(dom)];
        const Expression& em = a_mu[std::size_t(dom)];
        for (int i = 0; i < 2; ++i) {
            const int dof = ed[std::size_t(i)];
            double xi = 0, eta = 0;
            edgeReference(fe.tri, fe.edge, i == 0 ? 0.0 : 1.0, &xi, &eta);
            ev.moveTo(fe.tri, xi, eta);
            const double rho = er.isConstant() ? er.constant() : ev.eval(er), mu = em.isConstant() ? em.constant() : ev.eval(em);
            const double ux = f.values[at(0, dof)], uy = f.values[at(1, dof)], speed = std::hypot(ux, uy);
            if (!(rho > 0) || !(mu > 0) || !std::isfinite(speed)) continue;
            if (c.kind == Condition::Wall) {
                // (Its slip relative to the wall, a moving one's.)
                const double wu = c.a.isValid() ? ev.eval(c.a) : 0.0, wv = c.b.isValid() ? ev.eval(c.b) : 0.0;
                const double slip = std::hypot(ux - wu, uy - wv);
                if (fe.delta > 0 && std::isfinite(slip)) wallSides[std::size_t(dof)].push_back({slip, rho, mu, fe.delta});
                continue;
            }
            double k = 0, e = 0;
            if (c.kind == Condition::Outlet || c.kind == Condition::Fan || c.kind == Condition::None) {
                // (Coming in: the usual backflow's, 5 % of its speed and µt
                // 10 times the fluid's. Left free, nothing upstream set them
                // - k rose to 28 uτ² there.)
                const QPointF nrm = normalAt(fe, i == 0 ? 0.0 : 1.0, nullptr, nullptr);
                if (ux * nrm.x() + uy * nrm.y() >= 0 || fixedK[std::size_t(dof)]) continue;
                k = std::max(1.5 * 0.05 * 0.05 * speed * speed, kFloor);
                e = std::max(rho * Cmu * k * k / (10 * mu), eFloor);
            } else if (c.kind == Condition::Normal || c.kind == Condition::Velocity || c.kind == Condition::Pressure) {
                // (An inlet at a pressure: where the flow comes in.)
                if (c.kind == Condition::Pressure) {
                    const QPointF nrm = normalAt(fe, i == 0 ? 0.0 : 1.0, nullptr, nullptr);
                    if (ux * nrm.x() + uy * nrm.y() >= 0) continue;
                }
                const double I = c.ti.isConstant() ? c.ti.constant() : ev.eval(c.ti), L = c.tl.isConstant() ? c.tl.constant() : ev.eval(c.tl);
                // (Varying along it: more than nought all along it too - but
                // at its ends, where it meets a wall, nought: a mixing
                // length's or an intensity of its profile's there.)
                const bool end = inletEdges[std::size_t(dof)] < 2;
                const bool badI = !std::isfinite(I) || I < 0 || (I == 0 && !end), badL = !std::isfinite(L) || L < 0 || (L == 0 && !end);
                if (badI || badL) {
                    *error = tr("%1: its turbulence %2 must be more than 0 all along it (%3 at a point of it)")
                                 .arg(c.named, badI ? tr("intensity") : tr("length scale"))
                                 .arg(badI ? I : L);
                    return false;
                }
                if (!(L > 0)) continue;
                k = std::max(1.5 * (I * speed) * (I * speed), kFloor);
                e = std::max(std::pow(Cmu, 0.75) * std::pow(k, 1.5) / L, eFloor);
            } else
                continue;
            if (!std::isfinite(k) || !std::isfinite(e)) continue;
            fixedK[std::size_t(dof)] = fixedE[std::size_t(dof)] = 1;
            valK[std::size_t(dof)] = k;
            valE[std::size_t(dof)] = e;
        }
    }
    // (Where its turns fail: its walls' y+ the reason when all are under
    // the log law's 11 - its flow too slow, or its wall cells too thin, for
    // wall functions.)
    auto slowWalls = [&]() -> QString {
        double top = 0;
        bool any = false;
        for (int dof = 0; dof < N; ++dof)
            for (const WallSide& w : wallSides[std::size_t(dof)]) {
                const double nu = w.mu / w.rho, k = std::max(f.values[at(3, dof)], 0.0);
                const double utau = std::max(std::pow(Cmu, 0.25) * std::sqrt(k), std::sqrt(nu * w.ut / w.delta));
                const double plus = utau * w.delta / nu;
                if (!std::isfinite(plus)) continue;
                top = std::max(top, plus);
                any = true;
            }
        return any && top < YPlusLow ? tooSlow(top) : QString();
    };
    // (A wall node's ε of its k: Cµ^¾/(κ δw), δw its walls' mean.)
    std::vector<double> wallE(std::size_t(N), 0.0);
    for (int dof = 0; dof < N; ++dof) {
        const std::vector<WallSide>& ws = wallSides[std::size_t(dof)];
        if (ws.empty() || fixedE[std::size_t(dof)]) continue;
        double delta = 0;
        for (const WallSide& w : ws) delta += w.delta / double(ws.size());
        wallE[std::size_t(dof)] = std::pow(Cmu, 0.75) / (Kappa * delta);
    }
    // Each node's share of the flow (lumped), its density, viscosity and
    // shear rate there (its share's mean); each equation's transport -
    // convection and diffusion at the eddies' viscosity as the turn starts,
    // its test functions upwinded along the flow (SUPG, τ ρ u·∇Ni).
    std::vector<double> share(std::size_t(m), 0.0), rhoN(std::size_t(m), 0.0), muN(std::size_t(m), 0.0), shearN(std::size_t(m), 0.0);
    std::vector<Eigen::Triplet<double>> transport[2];
    const TriangleRule& rule = triangleRule(4);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
        const int* dofs = sp.dofs(t);
        double Kc[3], Ec[3], Uv[6], Vv[6];
        for (int c = 0; c < 3; ++c) {
            Kc[c] = std::max(f.values[at(3, dofs[c])], kFloor);
            Ec[c] = std::max(f.values[at(4, dofs[c])], eFloor);
        }
        for (int i = 0; i < 6; ++i) {
            Uv[i] = f.values[at(0, dofs[i])];
            Vv[i] = f.values[at(1, dofs[i])];
        }
        const Expression& er = a_rho[std::size_t(dom)];
        const Expression& em = a_mu[std::size_t(dom)];
        double A[2][9] = {};
        Shape s2, s1;
        double gx[6], gy[6], qx[3], qy[3];
        for (const auto& q : rule.points) {
            shapeAt(2, q[0], q[1], s2);
            shapeAt(1, q[0], q[1], s1);
            const Space::Map mp = sp.map(t, q[0], q[1]);
            const double r = mp.x.x();
            const double w = q[2] * std::abs(mp.det) * a_s.weight(mp.x);
            for (int i = 0; i < 6; ++i) Space::gradient(mp, s2.dxi[i], s2.deta[i], gx[i], gy[i]);
            for (int c = 0; c < 3; ++c) Space::gradient(mp, s1.dxi[c], s1.deta[c], qx[c], qy[c]);
            double u = 0, v = 0, ux = 0, uy = 0, vx = 0, vy = 0;
            for (int i = 0; i < 6; ++i) {
                u += s2.n[i] * Uv[i];
                v += s2.n[i] * Vv[i];
                ux += gx[i] * Uv[i];
                uy += gy[i] * Uv[i];
                vx += gx[i] * Vv[i];
                vy += gy[i] * Vv[i];
            }
            double rho = er.isConstant() ? er.constant() : NaN, mu = em.isConstant() ? em.constant() : NaN;
            if (!er.isConstant() || !em.isConstant()) {
                ev.moveTo(t, q[0], q[1]);
                if (!er.isConstant()) rho = ev.eval(er);
                if (!em.isConstant()) mu = ev.eval(em);
            }
            if (!(rho > 0) || !(mu > 0)) continue;
            double kq = 0, eq = 0;
            for (int c = 0; c < 3; ++c) {
                kq += s1.n[c] * Kc[c];
                eq += s1.n[c] * Ec[c];
            }
            const double inv = axi && r > 0 ? u / r : 0.0;
            const double S2 = 2 * ux * ux + 2 * vy * vy + (uy + vx) * (uy + vx) + 2 * inv * inv;
            const double mut = eddies(rho, mu, kq, eq, S2), gamma = eq / kq;
            const double speed = std::hypot(u, v);
            double along = 0;
            for (int c = 0; c < 3; ++c) along += std::abs(u * qx[c] + v * qy[c]);
            const double h = along > 0 ? 2 * speed / along : std::sqrt(std::abs(mp.det));
            for (int c = 0; c < 3; ++c) {
                const std::size_t row = std::size_t(index[std::size_t(dofs[c])]);
                share[row] += w * s1.n[c];
                rhoN[row] += w * s1.n[c] * rho;
                muN[row] += w * s1.n[c] * mu;
                shearN[row] += w * s1.n[c] * S2;
            }
            for (int e = 0; e < 2; ++e) {
                const double gam = mu + mut / (e ? SigmaE : SigmaK);
                const double reac = (e ? C2e * gamma : gamma) + slow * std::max(gamma, std::sqrt(Cmu * S2));
                const double tau = 1 / (2 * rho * speed / h + 4 * gam / (h * h) + rho * (mass + reac));
                for (int i = 0; i < 3; ++i) {
                    const double up = tau * rho * (u * qx[i] + v * qy[i]);
                    for (int j = 0; j < 3; ++j)
                        A[e][3 * i + j] += w * (rho * (s1.n[i] + up) * (u * qx[j] + v * qy[j]) + gam * (qx[i] * qx[j] + qy[i] * qy[j]));
                }
            }
        }
        for (int e = 0; e < 2; ++e)
            for (int i = 0; i < 3; ++i) {
                const std::size_t di = std::size_t(dofs[i]);
                if (e ? fixedE[di] || wallE[di] > 0 : fixedK[di]) continue;
                for (int j = 0; j < 3; ++j) transport[e].emplace_back(index[di], index[std::size_t(dofs[j])], A[e][3 * i + j]);
            }
    }
    Eigen::SparseMatrix<double> T[2] = {Eigen::SparseMatrix<double>(m, m), Eigen::SparseMatrix<double>(m, m)};
    for (int e = 0; e < 2; ++e) T[e].setFromTriplets(transport[e].begin(), transport[e].end());
    // By node: its dof, k and ε as the turn starts, its history (a step in
    // time's), its pseudo-time's rate - the turn's CFL number over its
    // eddies' own time, k/ε, or 1/(√Cµ S) where the shear is faster.
    std::vector<int> dofOf(std::size_t(m), -1);
    for (int dof = 0; dof < N; ++dof)
        if (index[std::size_t(dof)] >= 0) dofOf[std::size_t(index[std::size_t(dof)])] = dof;
    Eigen::VectorXd z(2 * m), z0(2 * m), hist = Eigen::VectorXd::Zero(2 * m), rate(m);
    for (int i = 0; i < m; ++i) {
        const int dof = dofOf[std::size_t(i)];
        const std::size_t si = std::size_t(i);
        if (share[si] > 0) {
            rhoN[si] /= share[si];
            muN[si] /= share[si];
            shearN[si] /= share[si];
        }
        z(i) = std::max(f.values[at(3, dof)], kFloor);
        z(m + i) = std::max(f.values[at(4, dof)], eFloor);
        if (history && mass > 0) {
            hist(i) = (*history)[at(3, dof)];
            hist(m + i) = (*history)[at(4, dof)];
        }
        rate(i) = slow * std::max(z(m + i) / z(i), std::sqrt(Cmu * shearN[si]));
    }
    z0 = z;
    // Newton's method for both at once: the sources by node, their
    // derivatives exact - production µt S² (µt = ρ Cµ k T, T = k/ε or the
    // realizable bound), k's sink ρε, ε's C1 ε/k P - C2 ρ ε²/k -, but for
    // a wall node's production of k; a wall node's ε its equation of k;
    // the transport as the turn started. A step takes no value below a
    // quarter of itself (k and ε positive), nor above ten times it: a
    // sliding lid's corner at an open end, its k made faster than it
    // went, took k from 0.004 to 10⁶⁷ in one step.
    auto production = [&](int i, double k, double e, double* dk, double* de) {
        const std::size_t si = std::size_t(i);
        const std::vector<WallSide>& ws = wallSides[std::size_t(dofOf[si])];
        if (!ws.empty()) {
            // (Taken as the step found it, its slope left out: it rises
            // as √k, so from a small k Newton's step points down - a wall
            // node walked to k's floor and held there, its neighbours' k
            // near 1 m²/s², and one on the log law's edge, its k 0.05 and
            // 0.2 turn about: a sliding lid's flow never at rest.)
            double sum = 0;
            for (const WallSide& w : ws) sum += wallFriction(w.ut, k, w.rho, w.mu, w.delta) * w.ut * std::pow(Cmu, 0.25) * std::sqrt(k) / (Kappa * w.delta);
            *dk = *de = 0;
            return sum / double(ws.size());
        }
        const double rho = rhoN[si], mu = muN[si], S2 = shearN[si];
        const double mut = eddies(rho, mu, k, e, S2);
        if (mut >= 1e6 * mu) {
            *dk = *de = 0;
        } else if (S2 > 0 && k / e > 0.6 / (std::sqrt(3.0) * Cmu * std::sqrt(S2))) {
            *dk = mut / k * S2;
            *de = 0;
        } else {
            *dk = 2 * mut / k * S2;
            *de = -mut / e * S2;
        }
        return mut * S2;
    };
    Eigen::SparseLU<Eigen::SparseMatrix<double>> lu;
    bool ordered = false;
    for (int it = 0; it < 20; ++it) {
        Eigen::VectorXd R(2 * m);
        R.head(m) = T[0] * z.head(m);
        R.tail(m) = T[1] * z.tail(m);
        std::vector<Eigen::Triplet<double>> J;
        J.reserve(transport[0].size() + transport[1].size() + 4 * std::size_t(m));
        for (const auto& tp : transport[0]) J.emplace_back(tp.row(), tp.col(), tp.value());
        for (const auto& tp : transport[1]) J.emplace_back(m + tp.row(), m + tp.col(), tp.value());
        for (int i = 0; i < m; ++i) {
            const std::size_t si = std::size_t(i), dof = std::size_t(dofOf[si]);
            const double k = z(i), e = z(m + i), W = share[si], rho = rhoN[si], pr = rate(i);
            double Pk = 0, Pe = 0;
            const double P = production(i, k, e, &Pk, &Pe);
            if (fixedK[dof]) {
                R(i) = k - valK[dof];
                J.emplace_back(i, i, 1.0);
            } else {
                R(i) += W * (rho * (mass + pr) * k - rho * hist(i) - rho * pr * z0(i) - P + rho * e);
                J.emplace_back(i, i, W * (rho * (mass + pr) - Pk));
                J.emplace_back(i, m + i, W * (rho - Pe));
            }
            if (fixedE[dof]) {
                R(m + i) = e - valE[dof];
                J.emplace_back(m + i, m + i, 1.0);
            } else if (wallE[dof] > 0) {
                R(m + i) = e - wallE[dof] * std::pow(k, 1.5);
                J.emplace_back(m + i, m + i, 1.0);
                J.emplace_back(m + i, i, -1.5 * wallE[dof] * std::sqrt(k));
            } else {
                const double Q = C1e * e / k * P - C2e * rho * e * e / k;
                const double Qk = C1e * e * (Pk * k - P) / (k * k) + C2e * rho * e * e / (k * k);
                const double Qe = C1e * (P + e * Pe) / k - 2 * C2e * rho * e / k;
                R(m + i) += W * (rho * (mass + pr) * e - rho * hist(m + i) - rho * pr * z0(m + i) - Q);
                J.emplace_back(m + i, m + i, W * (rho * (mass + pr) - Qe));
                J.emplace_back(m + i, i, -W * Qk);
            }
        }
        Eigen::SparseMatrix<double> A(2 * m, 2 * m);
        A.setFromTriplets(J.begin(), J.end());
        if (!ordered) {
            lu.analyzePattern(A);
            ordered = true;
        }
        lu.factorize(A);
        if (lu.info() != Eigen::Success) {
            *error = tr("%1: its k-ε matrix is singular").arg(a_node->name()) + slowWalls();
            return false;
        }
        const Eigen::VectorXd d = lu.solve(-R);
        if (!d.allFinite()) {
            *error = tr("%1: its k and ε are not finite").arg(a_node->name()) + slowWalls();
            return false;
        }
        double moved = 0;
        const double topK = z.head(m).maxCoeff(), topE = z.tail(m).maxCoeff();
        for (int i = 0; i < 2 * m; ++i) {
            const double next = std::min(std::max(z(i) + d(i), 0.25 * z(i)), 10 * z(i));
            moved = std::max(moved, std::abs(next - z(i)) / (i < m ? topK : topE));
            z(i) = next;
        }
        // (ε no less than its eddies' size at the flow's own makes it,
        // Cµ^¾ k^1.5/ℓ: upwinded only along the flow, its values may
        // undershoot, and ε near nought made µt 10⁴ times the fluid's.)
        for (int i = 0; i < m; ++i) {
            z(i) = std::max(z(i), kFloor);
            z(m + i) = std::max({z(m + i), eFloor, std::pow(Cmu, 0.75) * std::pow(z(i), 1.5) / a_size});
        }
        if (moved < 1e-8) break;
    }
    double moved[2] = {0, 0}, largest[2] = {0, 0};
    for (int i = 0; i < m; ++i) {
        const int dof = dofOf[std::size_t(i)];
        for (int e = 0; e < 2; ++e) {
            double& x = f.values[at(3 + e, dof)];
            const double next = z(e * m + i);
            moved[e] = std::max(moved[e], std::abs(next - x));
            largest[e] = std::max(largest[e], next);
            x = next;
        }
    }
    eddyViscosity();
    *change = std::max(moved[0] / std::max(largest[0], 1e-300), moved[1] / std::max(largest[1], 1e-300));
    return true;
}

bool FlowProblem::solve(const SolveOptions& o, QString* error)
{
    Field& f = field();
    dirichletValues();
    const double mass = o.mass;
    const std::vector<double>* history = mass > 0 ? o.history : nullptr;
    a_lastMass = mass;
    if (history) a_lastHistory = *history;
    else a_lastHistory.clear();
    a_converged = true;
    if (a_neq > 0 && !a_turbulent && !momentum(mass, history, o, error)) return false;
    if (a_neq > 0 && !a_turbulent) stepsCrossed();
    if (a_neq > 0 && a_turbulent && mass > 0) {
        // (In time its turns did not settle within a step - the wall
        // functions' switches at a ramp's low speeds -, nor did a step's
        // error measure its fast ε apart from its velocity: not taken.)
        *error = tr("%1: its k-ε turbulence is solved at rest (a stationary step), not in time").arg(a_node->name());
        return false;
    }
    if (a_neq > 0 && a_turbulent) {
        // The mean flow at the eddies' viscosity as it stands, then k-ε at
        // that flow, in turn until a turn moves neither.
        const std::size_t velocities = 2 * std::size_t(n());
        double change = NaN;
        int turn = 1;
        std::vector<double> pseudoHistory;
        // Steps of pseudo-time: k-ε's a CFL number times each point's
        // eddies' own time, 1/max(ε/k, √Cµ S), the momentum's that number
        // times their mean's over the flow - in a leap from rest, µt not yet
        // the flow's, the flow ran to hundreds of m/s and k after it. The
        // number from a half to 2 (an adaptive number's swings kept the
        // turns from settling; past 2 no fewer turns). At rest the steps'
        // terms are nought: the rest is the equations' own.
        constexpr double CflMax = 2.0;
        std::vector<double> changes;
        double left = NaN;
        for (; turn <= a_turns; ++turn) {
            const double cfl = std::min(CflMax, 0.5 * std::pow(1.2, turn - 1));
            const std::vector<double> before(f.values.begin(), f.values.begin() + std::ptrdiff_t(velocities));
            const double pm = a_meanRate / cfl;
            pseudoHistory.assign(f.values.size(), 0.0);
            for (std::size_t v = 0; v < f.values.size(); ++v) pseudoHistory[v] = (history ? (*history)[v] : 0.0) + (v < velocities ? pm * f.values[v] : 0.0);
            if (!momentum(mass + pm, &pseudoHistory, o, error)) return false;
            double moved = 0;
            if (!turbulence(mass, history, 1 / cfl, &moved, error)) return false;
            double du = 0, us = 0;
            for (std::size_t v = 0; v < velocities; ++v) {
                du = std::max(du, std::abs(f.values[v] - before[v]));
                us = std::max(us, std::abs(f.values[v]));
            }
            change = std::max(moved, du / std::max(us, 1e-300));
            changes.push_back(change);
            // What is left to move, by the turns' contraction over the
            // last ten, ρ: its next moves' sum, change ρ/(1 - ρ). Converging
            // slowly (ρ 0.98), a turn moving 10⁻⁴ left 0.5 %.
            left = std::numeric_limits<double>::infinity();
            if (changes.size() > 10) {
                const double was = changes[changes.size() - 11];
                const double rate = was > 0 ? std::pow(change / was, 0.1) : 0.0;
                if (rate < 1) left = change * rate / (1 - rate);
            }
            if (change <= a_turnTolerance && left <= a_turnTolerance) break;
            if (cancelled()) {
                *error = tr("cancelled");
                return false;
            }
        }
        if (!(change <= a_turnTolerance && left <= a_turnTolerance)) {
            a_converged = false;
            *error = tr("%1: its turbulence did not converge in %2 turns - its velocity, k and ε still moving %3 of themselves a turn")
                         .arg(a_node->name())
                         .arg(a_turns)
                         .arg(change, 0, 'g', 3);
            return false;
        }
        // (Its mean flow at the µt it rests with.)
        if (!momentum(mass, history, o, error)) return false;
        if (!(mass > 0))
            a_s.log << tr("%1: its turbulence at rest in %2 turns (their last move %3 of themselves)").arg(a_node->name()).arg(turn).arg(change, 0, 'g', 3);
        // (Its walls all inside the viscous sublayer: wall functions no
        // model of them - a slow flow's, a fine mesh's. A channel at 0.1
        // and 1 m/s, Re 133 and 1333: its wall shear 0.44 and 1.34 times
        // the same channel's solved laminar.)
        if (const double top = wallCells(); top < YPlusLow)
            a_s.log << tr("Warning: %1").arg(a_node->name() + tooSlow(top));
    }
    pressureBetween();
    fanFlows();
    f.solved = true;
    return true;
}

double FlowProblem::wallCells()
{
    // Each wall node's cell height 2 δw (its walls' mean), uτ* = Cµ^¼ √k
    // and ν; each triangle's, its wall corners' mean.
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const int N = n();
    std::vector<double> height(std::size_t(N), 0.0), nu(std::size_t(N), 0.0), count(std::size_t(N), 0.0);
    PointEvaluator ev(a_s);
    for (const FlowEdge& fe : a_edges) {
        if (fe.interior || !(fe.delta > 0)) continue;
        const Mesh::Edge& me = mesh.edges[std::size_t(fe.edge)];
        if (a_axis[std::size_t(me.boundary)] || a_conditions[std::size_t(me.boundary)].kind != Condition::Wall) continue;
        const int dom = mesh.domain[std::size_t(fe.tri)];
        const Expression& er = a_rho[std::size_t(dom)];
        const Expression& em = a_mu[std::size_t(dom)];
        const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
        for (int i = 0; i < 2; ++i) {
            double xi = 0, eta = 0;
            edgeReference(fe.tri, fe.edge, i == 0 ? 0.0 : 1.0, &xi, &eta);
            ev.moveTo(fe.tri, xi, eta);
            const double rho = er.isConstant() ? er.constant() : ev.eval(er), mu = em.isConstant() ? em.constant() : ev.eval(em);
            if (!(rho > 0) || !(mu > 0)) continue;
            const std::size_t dof = std::size_t(ed[std::size_t(i)]);
            height[dof] += 2 * fe.delta;
            nu[dof] += mu / rho;
            count[dof] += 1;
        }
    }
    auto cells = std::make_shared<std::vector<double>>(3 * std::size_t(sp.elements()), 0.0);
    for (int t = 0; t < sp.elements(); ++t) {
        const int* dofs = sp.dofs(t);
        double h = 0, u = 0, v = 0;
        int on = 0;
        for (int c = 0; c < 3; ++c) {
            const std::size_t dof = std::size_t(dofs[c]);
            if (!(count[dof] > 0)) continue;
            h += height[dof] / count[dof];
            u += std::pow(Cmu, 0.25) * std::sqrt(std::max(f.values[at(3, dofs[c])], 0.0));
            v += nu[dof] / count[dof];
            ++on;
        }
        if (on == 0) continue;
        double* cell = &(*cells)[3 * std::size_t(t)];
        cell[0] = h / on;
        cell[1] = u / on;
        cell[2] = v / on;
    }
    f.wallCells = std::move(cells);
    double top = NaN;
    for (int dof = 0; dof < N; ++dof)
        if (count[std::size_t(dof)] > 0) {
            const double c = count[std::size_t(dof)];
            const double plus = std::pow(Cmu, 0.25) * std::sqrt(std::max(f.values[at(3, dof)], 0.0)) * height[std::size_t(dof)] / (2 * c) / (nu[std::size_t(dof)] / c);
            if (std::isfinite(plus)) top = std::isnan(top) ? plus : std::max(top, plus);
        }
    return top;
}

void FlowProblem::setGlobals()
{
    const Field& f = field();
    const QString p = f.tag + QLatin1Char('.');
    const Space& sp = *f.space;
    const Dim velocity = Dim::of(1, 0, -1), flow = Dim::of(3, 0, -1), pressure = Dim::of(-1, 1, -2), force = Dim::of(1, 1, -2);
    double umax = 0;
    for (int dof = 0; dof < sp.size(); ++dof)
        if (a_eq[at(0, dof)] != -1) umax = std::max(umax, std::hypot(f.values[at(0, dof)], f.values[at(1, dof)]));
    a_s.setGlobal(p + QStringLiteral("Umax"), umax, velocity, tr("the largest speed"));
    // What holds each wall: the residual at its nodes, the fixed ones'.
    std::vector<double> full;
    bool walls = false;
    // (A turbulent flow's walls by their pressure and friction, below.)
    for (const FeatureInfo& info : a_features) walls = walls || (info.kind == Condition::Wall && !a_turbulent);
    if (walls) {
        Eigen::VectorXd F;
        assemble(a_lastMass, a_lastHistory.empty() ? nullptr : &a_lastHistory, 1.0, F, nullptr, nullptr, nullptr, &full);
        // A wall's node where it meets a boundary whose velocity is fixed
        // too (an inlet's, another wall's, a slip's): its residual that
        // boundary's traction as well, µ ∂u/∂n - p n on the node's share of
        // it - taken out, from the field there (an inlet's pressure on the
        // corner was a twelfth of a channel's drag on a 4-element inlet).
        const Mesh& mesh = a_s.mesh();
        PointEvaluator ev(a_s);
        for (const FlowEdge& fe : a_edges) {
            if (fe.interior) continue;
            const std::size_t b = std::size_t(mesh.edges[std::size_t(fe.edge)].boundary);
            const Condition& c = a_conditions[b];
            if (a_axis[b] || !(c.kind == Condition::Normal || c.kind == Condition::Velocity || c.kind == Condition::Symmetry || c.kind == Condition::Wall))
                continue;
            const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
            bool corner = false;
            for (int i = 0; i < 3; ++i)
                for (int comp = 0; comp < 2; ++comp) {
                    const int by = a_fixedBy[at(comp, ed[std::size_t(i)])];
                    corner = corner || (by >= 0 && by != c.feature && a_features[std::size_t(by)].kind == Condition::Wall);
                }
            if (!corner) continue;
            const Expression& em = a_mu[std::size_t(mesh.domain[std::size_t(fe.tri)])];
            for (const auto& q : lineRule(4)) {
                QPointF x;
                double jac = 0;
                const QPointF nrm = normalAt(fe, q[0], &x, &jac);
                const double s = q[0];
                const double Ne[3] = {(1 - s) * (1 - 2 * s), s * (2 * s - 1), 4 * s * (1 - s)};
                double xi = 0, eta = 0;
                edgeReference(fe.tri, fe.edge, s, &xi, &eta);
                ev.moveTo(fe.tri, xi, eta);
                double val[3], gx[3], gy[3];
                for (int comp = 0; comp < 3; ++comp) ev.component(a_fi, comp, val[comp], gx[comp], gy[comp]);
                // (The pressure its triangle's own - a thin wall's side's:
                // the nodes' read the other side's half across, a force
                // across a shut duct 3 % of the one along it.)
                {
                    Shape s1;
                    shapeAt(1, xi, eta, s1);
                    val[2] = 0;
                    for (int k = 0; k < 3; ++k) val[2] += s1.n[k] * f.values[pressureAt(fe.tri, k)];
                }
                double mu = em.isConstant() ? em.constant() : ev.eval(em);
                {
                    // (A porous matrix's viscosity µ/εp.)
                    double eps = 1, drag = 0, bf = 0;
                    a_porous[std::size_t(mesh.domain[std::size_t(fe.tri)])].at(ev, 0, mu, &eps, &drag, &bf);
                    mu /= eps;
                }
                const double w = q[1] * jac * a_s.weight(x);
                for (int comp = 0; comp < 2; ++comp) {
                    const double t = mu * (gx[comp] * nrm.x() + gy[comp] * nrm.y()) - val[2] * (comp == 0 ? nrm.x() : nrm.y());
                    for (int i = 0; i < 3; ++i) {
                        const std::size_t v = at(comp, ed[std::size_t(i)]);
                        const int by = a_fixedBy[v];
                        if (by >= 0 && by != c.feature && a_features[std::size_t(by)].kind == Condition::Wall && std::isfinite(t))
                            full[v] -= w * t * Ne[i];
                    }
                }
            }
        }
    }
    for (int k = 0; k < int(a_features.size()); ++k) {
        const FeatureInfo& info = a_features[std::size_t(k)];
        if (info.tag.isEmpty()) continue;
        if (info.kind == Condition::Wall && a_turbulent) {
            // Its pressure and its wall function's friction on it, ∫ p n +
            // ρ uτ/u+ u_t (the slip's u_t).
            const Mesh& mesh = a_s.mesh();
            PointEvaluator ev(a_s);
            double fx = 0, fy = 0;
            for (const FlowEdge& fe : a_edges) {
                const Condition& c = a_conditions[std::size_t(mesh.edges[std::size_t(fe.edge)].boundary)];
                if (fe.interior || c.feature != k || !(fe.delta > 0)) continue;
                const std::array<int, 3> ed = sp.edgeDofs(fe.edge);
                const Expression& er = a_rho[std::size_t(mesh.domain[std::size_t(fe.tri)])];
                const Expression& em = a_mu[std::size_t(mesh.domain[std::size_t(fe.tri)])];
                for (const auto& q : lineRule(4)) {
                    QPointF x;
                    double jac = 0;
                    const QPointF nrm = normalAt(fe, q[0], &x, &jac);
                    const double s = q[0];
                    const double Ne[3] = {(1 - s) * (1 - 2 * s), s * (2 * s - 1), 4 * s * (1 - s)};
                    double xi = 0, eta = 0;
                    edgeReference(fe.tri, fe.edge, s, &xi, &eta);
                    ev.moveTo(fe.tri, xi, eta);
                    double uq[2] = {0, 0}, kq = 0;
                    for (int i = 0; i < 3; ++i) {
                        for (int comp = 0; comp < 2; ++comp) uq[comp] += Ne[i] * f.values[at(comp, ed[std::size_t(i)])];
                        kq += Ne[i] * f.values[at(3, ed[std::size_t(i)])];
                    }
                    if (c.a.isValid()) uq[0] -= ev.eval(c.a);
                    if (c.b.isValid()) uq[1] -= ev.eval(c.b);
                    const double un = uq[0] * nrm.x() + uq[1] * nrm.y();
                    const double ut[2] = {uq[0] - un * nrm.x(), uq[1] - un * nrm.y()};
                    const double rho = er.isConstant() ? er.constant() : ev.eval(er), mu = em.isConstant() ? em.constant() : ev.eval(em);
                    const double cf = wallFriction(std::hypot(ut[0], ut[1]), kq, rho, mu, fe.delta);
                    Shape s1;
                    shapeAt(1, xi, eta, s1);
                    double pw = 0;
                    for (int j = 0; j < 3; ++j) pw += s1.n[j] * f.values[pressureAt(fe.tri, j)];
                    const double w = q[1] * jac * a_s.weight(x);
                    if (!std::isfinite(cf) || !std::isfinite(pw)) continue;
                    fx += w * (pw * nrm.x() + cf * ut[0]);
                    fy += w * (pw * nrm.y() + cf * ut[1]);
                }
            }
            a_s.setGlobal(p + QStringLiteral("Fx_") + info.tag, fx, force, tr("the fluid's force on %1, x").arg(info.tag));
            a_s.setGlobal(p + QStringLiteral("Fy_") + info.tag, fy, force, tr("the fluid's force on %1, y").arg(info.tag));
        } else if (info.kind == Condition::Wall) {
            double fx = 0, fy = 0;
            for (int dof = 0; dof < sp.size(); ++dof) {
                if (a_eq[at(0, dof)] == -3 && a_fixedBy[at(0, dof)] == k) fx -= full[at(0, dof)];
                if (a_eq[at(1, dof)] == -3 && a_fixedBy[at(1, dof)] == k) fy -= full[at(1, dof)];
            }
            a_s.setGlobal(p + QStringLiteral("Fx_") + info.tag, fx, force, tr("the fluid's force on %1, x").arg(info.tag));
            a_s.setGlobal(p + QStringLiteral("Fy_") + info.tag, fy, force, tr("the fluid's force on %1, y").arg(info.tag));
        } else if (info.kind == Condition::Fan) {
            const Fan& fan = a_fans[std::size_t(info.fan)];
            a_s.setGlobal(p + QStringLiteral("Q_") + info.tag, fan.Q, flow, tr("the volume flow through fan %1").arg(info.tag));
            a_s.setGlobal(p + QStringLiteral("dp_") + info.tag, fan.dp, pressure, tr("fan %1's pressure rise at its flow").arg(info.tag));
        } else if (info.kind == Condition::Normal || info.kind == Condition::Velocity || info.kind == Condition::Pressure
                   || info.kind == Condition::Outlet) {
            a_s.setGlobal(p + QStringLiteral("Q_") + info.tag, flowThrough(k), flow,
                          info.kind == Condition::Outlet ? tr("the volume flow out through %1").arg(info.tag) : tr("the volume flow in through %1").arg(info.tag));
        }
    }
}

} // namespace

std::unique_ptr<Problem> makeFlowProblem(Solution& solution, int field)
{
    return std::make_unique<FlowProblem>(solution, field);
}

} // namespace qucs_s::fem::detail
