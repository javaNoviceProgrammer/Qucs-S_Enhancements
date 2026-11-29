/*
 * fem_flow.cpp - laminar flow: an incompressible Newtonian fluid's velocity
 *                (u, v) and pressure p, ρ(∂u/∂t + (u·∇)u) = -∇p + µ∇²u + F,
 *                ∇·u = 0, on Taylor-Hood elements (the velocity quadratic,
 *                the pressure linear) by Newton's method - in the plane or
 *                about an axis; walls (moving too), inlets, outlets, slip,
 *                volume forces and fans by their curves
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
};

/// A feature whose boundaries have globals: the flow through an inlet, an
/// outlet or a fan, the force on a wall.
struct FeatureInfo {
    QString tag;
    Condition::Kind kind = Condition::None;
    int fan = -1;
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
    std::vector<std::array<Expression, 3>> a_init;   // by domain: u0, v0, p0
    double a_size = 1;                      // the flow's extent (m), for its scales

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
    QString why;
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
    a_init.assign(nd, {});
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
    }
    for (const Fan& fan : a_fans)
        if (fan.p0.isValid() && a_s.varies(fan.p0)) a_varies = true;
    for (const Condition& c : a_conditions)
        if ((c.kind == Condition::Pressure || c.kind == Condition::Outlet) && c.a.isValid() && a_s.varies(c.a)) a_varies = true;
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
    f.values.resize(std::size_t(3 * N + extras), 0.0);
    f.sides = extras > 0 ? std::make_shared<const std::vector<int>>(a_split) : nullptr;
    a_eq.assign(std::size_t(3 * N + extras), -1);
    a_fixedBy.assign(std::size_t(3 * N + extras), -1);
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
    std::vector<int> priority(std::size_t(3 * N), 0);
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
            double U[6], V[6], P[3], HU[6] = {}, HV[6] = {};
            for (int i = 0; i < 6; ++i) {
                U[i] = f.values[gi[i]];
                V[i] = f.values[gi[6 + i]];
                if (history && mass > 0) {
                    HU[i] = (*history)[gi[i]];
                    HV[i] = (*history)[gi[6 + i]];
                }
            }
            for (int k = 0; k < 3; ++k) P[k] = f.values[gi[12 + k]];
            const Expression& er = a_rho[std::size_t(dom)];
            const Expression& em = a_mu[std::size_t(dom)];
            const auto& forces = a_force[std::size_t(dom)];
            const bool constant = er.isConstant() && em.isConstant() && forces.empty();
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
                double u = 0, v = 0, ux = 0, uy = 0, vx = 0, vy = 0, p = 0, hu = 0, hv = 0;
                for (int i = 0; i < 6; ++i) {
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
                const double ri = rho * rhoInertia;
                const double cx = ri * (u * ux + v * uy), cy = ri * (u * vx + v * vy);
                const double mx = mass > 0 ? rho * (mass * u - hu) : 0.0, my = mass > 0 ? rho * (mass * v - hv) : 0.0;
                const double inv = axi && r > 0 ? 1 / r : 0.0;
                const double div = ux + vy + u * inv;
                for (int i = 0; i < 6; ++i) {
                    const double Ni = s2.n[i];
                    R[i] += w * ((mx + cx - fx) * Ni + mu * (ux * gx[i] + uy * gy[i]) - p * gx[i] + (mu * u * inv * inv - p * inv) * Ni);
                    R[6 + i] += w * ((my + cy - fy) * Ni + mu * (vx * gx[i] + vy * gy[i]) - p * gy[i]);
                }
                for (int k = 0; k < 3; ++k) R[12 + k] -= w * s1.n[k] * div;
                if (!trip) continue;
                for (int i = 0; i < 6; ++i) {
                    const double Ni = s2.n[i];
                    for (int j = 0; j < 6; ++j) {
                        const double Nj = s2.n[j];
                        const double base = rho * mass * Ni * Nj + mu * (gx[i] * gx[j] + gy[i] * gy[j]) + ri * Ni * (u * gx[j] + v * gy[j]);
                        K[i * 15 + j] += w * (base + ri * Ni * Nj * ux + mu * Ni * Nj * inv * inv);
                        K[i * 15 + 6 + j] += w * ri * Ni * Nj * uy;
                        K[(6 + i) * 15 + j] += w * ri * Ni * Nj * vx;
                        K[(6 + i) * 15 + 6 + j] += w * (base + ri * Ni * Nj * vy);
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
        const bool slip = !fe.interior && c.kind == Condition::Symmetry && !a_alignedX[b] && !a_alignedY[b] && !a_axis[b];
        if (!pressure && !edgeFan && interiorFan < 0 && !slip) continue;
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
    const bool linear = !a_inertia && !a_varies && std::all_of(a_fans.begin(), a_fans.end(), [](const Fan& fan) { return !fan.curve.table; });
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
        assemble(mass, history, inertia, F, &trip, &B, &C, nullptr);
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
    if (a_neq > 0) {
        const std::vector<double> start = f.values;
        QString why;
        if (!newton(mass, history, 1.0, o.maxIterations, o.tolerance, &why)) {
            if (why == tr("cancelled") || !a_inertia || !why.contains(QLatin1String("did not converge"))) {
                *error = why;
                return false;
            }
            // From where it started, its inertia brought in by steps.
            f.values = start;
            bool ok = true;
            for (double share : {0.1, 0.3, 0.6, 1.0}) {
                if (!newton(mass, history, share, o.maxIterations, o.tolerance, &why)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                a_converged = false;
                a_s.log << tr("Warning: %1").arg(why);
                *error = why;
                return false;
            }
            a_s.log << tr("%1: its inertia brought in by steps (Newton's method from rest did not converge)").arg(a_node->name());
        }
    }
    pressureBetween();
    fanFlows();
    f.solved = true;
    return true;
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
    for (const FeatureInfo& info : a_features) walls = walls || info.kind == Condition::Wall;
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
                const double mu = em.isConstant() ? em.constant() : ev.eval(em);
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
        if (info.kind == Condition::Wall) {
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
