/*
 * fem3_flow.cpp - laminar flow in 3D: an incompressible Newtonian fluid's
 *                 velocity (u, v, w) and pressure p on Taylor-Hood prisms (the
 *                 velocity on the quadratic prism, the pressure on the
 *                 linear one), ρ(∂u/∂t + (u·∇)u) = -∇p + µ∇²u + F, ∇·u = 0
 *                 by Newton's method - walls (moving too), inlets, outlets,
 *                 slip, volume forces and fans by their curves, as the
 *                 plane's (fem_flow.cpp)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_problem.h"

#include "fem_problem.h"

#include <Eigen/Dense>

#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <mutex>
#include <thread>

namespace qucs_s::fem::detail3 {

namespace {

const double NaN = std::numeric_limits<double>::quiet_NaN();

/// A fan's pressure rise at a flow (as the plane's).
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

struct Condition {
    enum Kind { None, Wall, Normal, Velocity, Pressure, Outlet, Symmetry, Fan };
    Kind kind = None;
    int feature = -1;
    Expression a[3];   // Wall: uw, vw, ww (invalid: at rest); Normal: U0; Velocity: u0, v0, w0; Pressure, Outlet: p0
    bool moving = false;
};

struct FeatureInfo {
    QString tag;
    Condition::Kind kind = Condition::None;
    int fan = -1;
};

struct Fan {
    int feature = -1;
    Vec3 direction{1, 0, 0};
    FanCurve curve;
    Expression p0;
    std::vector<char> on;   // by geometry face
    double Q = 0, dp = 0, slope = 0;
    /// Inside the flow: the prisms with a corner on it, χ at their six
    /// corners (0 the side it draws from, ½ on it, 1 the side it blows to) -
    /// its jump the force Δp ∇χ over them, which the linear pressure meets.
    std::vector<std::pair<int, std::array<double, 6>>> band;
};

/// A mesh face the flow has on one side or both: the domain whose prism
/// its points are read in, whether the fluid is on both sides.
struct FlowFace {
    int face = -1;   // Mesh3::faces
    int domain = -1;
    bool interior = false;
};

/// The pressure at a quadratic prism's node, of its linear prism's six
/// corners: its own at a corner, its edge's ends' mean at a middle.
std::array<double, 6> pressureWeights(int l)
{
    std::array<double, 6> w{};
    const int layer = l / 6, k = l % 6;
    auto plane = [&](int offset, double scale) {
        if (k < 3) w[std::size_t(offset + k)] += scale;
        else {
            const int a = k - 3, b = (k - 2) % 3;
            w[std::size_t(offset + a)] += 0.5 * scale;
            w[std::size_t(offset + b)] += 0.5 * scale;
        }
    };
    if (layer == 0) plane(0, 1);
    else if (layer == 2) plane(3, 1);
    else {
        plane(0, 0.5);
        plane(3, 0.5);
    }
    return w;
}

const int Corners[6] = {0, 1, 2, 12, 13, 14};

class FlowProblem3 : public Problem3
{
public:
    using Problem3::Problem3;
    bool setup(QString* error) override;
    void initialize() override;
    bool solve(const Options3& o, QString* error) override;
    void setGlobals() override;
    bool hasMass() const override { return true; }

private:
    int n() const { return a_s.fields()[std::size_t(a_fi)].space->size(); }
    std::size_t at(int c, int dof) const { return std::size_t(c) * std::size_t(n()) + std::size_t(dof); }
    double evalAt(const Expression& e, const Vec3& x) const;
    void dirichletValues();
    void pressureBetween();
    std::size_t pressureAt(int e, int k) const;
    void fanFlows();
    double flowThrough(int feature) const;
    /// Its outward normal at a face point (away from the fluid of the prism
    /// it is read in; an interior face's from its back into its front).
    Vec3 normalAt(const FlowFace& ff, const Space3::FacePoint& fp) const;
    void assemble(double mass, const std::vector<double>* history, double inertia, Eigen::VectorXd& F, std::vector<Eigen::Triplet<double>>* trip,
                  Eigen::MatrixXd* B, Eigen::MatrixXd* C, std::vector<double>* full) const;
    bool factor(const Eigen::SparseMatrix<double>& J, QString* error);
    bool newton(const Options3& o, double inertia, QString* error);

    bool a_inertia = true;
    bool a_open = false;
    bool a_varies = true;
    std::vector<Condition> a_conditions;    // by geometry face
    std::vector<int> a_axisFixed;           // by geometry face: a slip's component held (-1: by a penalty)
    std::vector<FeatureInfo> a_features;
    std::vector<Fan> a_fans;
    std::vector<int> a_fanOf;               // by geometry face: an interior fan's
    std::vector<FlowFace> a_faces;
    std::vector<Expression> a_rho, a_mu;    // by domain
    std::vector<std::vector<std::array<Expression, 3>>> a_force;   // by domain
    std::vector<std::array<Expression, 4>> a_init;   // by domain
    double a_size = 1;
    std::vector<int> a_eq, a_fixedBy;
    /// A thin wall's: by prism and corner, its side's pressure where a wall's
    /// node has one of each (an extra after the field's 4n values; -1 the
    /// node's own), and each extra's dof (as the plane's).
    std::vector<int> a_split, a_extraDof;
    int a_neq = 0;
    std::unique_ptr<SparseLu<double>> a_lu;
    std::vector<int> a_outer, a_inner;
    double a_lastMass = 0;
    std::vector<double> a_lastHistory;
};

// ------------------------------------------------------------------ Setup

bool FlowProblem3::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field3& f = field();
    const Model& model = a_s.model();
    const Topology3& topo = a_s.topology();
    const Mesh3& mesh = a_s.mesh();
    const Space3& sp = *f.space;
    if (sp.order() != 2) {
        *error = tr("%1: its velocity's prisms are quadratic").arg(a_node->name());
        return false;
    }
    a_inertia = a_node->flag(QStringLiteral("inertia"));
    QString why;
    const QVector<int> domains = resolveSelection3(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    const std::size_t nd = topo.domains.size(), nb = topo.faces.size();
    f.domains.assign(nd, 0);
    for (int d : domains) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    const std::vector<const Node*> material = materials();
    Solution3::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    coef.c.assign(nd, {});
    coef.isotropic.assign(nd, 1);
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
    a_axisFixed.assign(nb, -1);
    a_fanOf.assign(nb, -1);
    a_features.clear();
    a_fans.clear();
    auto fluidDomain = [&](int d) { return d >= 0 && d < int(nd) && f.domains[std::size_t(d)]; };
    // The flow's faces: the fluid on one side or both.
    std::vector<int> sides(nb, 0);
    a_faces.clear();
    for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
        const int face = mesh.faces[std::size_t(fi)].face;
        const Topology3::Face& tf = topo.faces[std::size_t(face)];
        const bool b = fluidDomain(tf.back), fr = fluidDomain(tf.front);
        if (!b && !fr) continue;
        FlowFace ff;
        ff.face = fi;
        ff.domain = b ? tf.back : tf.front;
        ff.interior = b && fr;
        a_faces.push_back(ff);
        sides[std::size_t(face)] = std::max(sides[std::size_t(face)], ff.interior ? 2 : 1);
    }
    for (std::size_t b = 0; b < nb; ++b) {
        const Topology3::Face& tf = topo.faces[b];
        if (!tf.planar) continue;
        const double nv[3] = {tf.normal.x, tf.normal.y, tf.normal.z};
        for (int a = 0; a < 3; ++a)
            if (std::abs(std::abs(nv[a]) - 1) < 1e-9) a_axisFixed[b] = a;
    }
    {
        double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
        for (int dof = 0; dof < sp.size(); ++dof) {
            const Vec3 p = sp.point(dof);
            const double c[3] = {p.x, p.y, p.z};
            for (int a = 0; a < 3; ++a) {
                lo[a] = std::min(lo[a], c[a]);
                hi[a] = std::max(hi[a], c[a]);
            }
        }
        a_size = std::max(std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) + (hi[2] - lo[2]) * (hi[2] - lo[2])), 1e-300);
    }
    const Scope& params = a_s.parameters().scope;
    std::vector<const Node*> fluidOf(nd, nullptr);
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection3(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        const QString t = feature.type;
        if (t == QLatin1String("flow/fluid")) {
            for (int d : picked) fluidOf[std::size_t(d)] = &feature;
            continue;
        }
        if (t == QLatin1String("flow/init")) {
            std::array<Expression, 4> e;
            const char* keys[4] = {"u0", "v0", "w0", "p0"};
            for (int c = 0; c < 4; ++c) e[std::size_t(c)] = compile(feature.text(QString::fromLatin1(keys[c])), feature, QString::fromLatin1(keys[c]), false);
            for (int d : picked) a_init[std::size_t(d)] = e;
            continue;
        }
        if (t == QLatin1String("flow/force")) {
            std::array<Expression, 3> e;
            const char* keys[3] = {"Fx", "Fy", "Fz"};
            bool ok = true;
            for (int c = 0; c < 3; ++c) {
                e[std::size_t(c)] = compile(feature.text(QString::fromLatin1(keys[c])), feature, QString::fromLatin1(keys[c]));
                ok = ok && e[std::size_t(c)].isValid();
            }
            if (ok)
                for (int d : picked)
                    if (fluidDomain(d)) a_force[std::size_t(d)].push_back(e);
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
                c.moving = true;
                const char* keys[3] = {"uw", "vw", "ww"};
                for (int a = 0; a < 3; ++a) c.a[a] = compile(feature.text(QString::fromLatin1(keys[a])), feature, QString::fromLatin1(keys[a]), false);
            }
        } else if (t == QLatin1String("flow/inlet")) {
            const QString kind = feature.text(QStringLiteral("kind"));
            if (kind == QLatin1String("velocity")) {
                c.kind = Condition::Velocity;
                const char* keys[3] = {"u0", "v0", "w0"};
                for (int a = 0; a < 3; ++a) c.a[a] = compile(feature.text(QString::fromLatin1(keys[a])), feature, QString::fromLatin1(keys[a]), false);
            } else if (kind == QLatin1String("pressure")) {
                c.kind = Condition::Pressure;
                c.a[0] = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
            } else {
                c.kind = Condition::Normal;
                c.a[0] = compile(feature.text(QStringLiteral("U0")), feature, QStringLiteral("U0"), false);
            }
        } else if (t == QLatin1String("flow/outlet")) {
            c.kind = Condition::Outlet;
            c.a[0] = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
        } else if (t == QLatin1String("flow/symmetry")) {
            c.kind = Condition::Symmetry;
        } else if (t == QLatin1String("flow/fan")) {
            c.kind = Condition::Fan;
            Fan fan;
            fan.feature = c.feature;
            const QJsonArray dir = feature.props.value(QStringLiteral("direction")).toArray();
            double d[3] = {1, 0, 0};
            for (int i = 0; i < 2 && i < dir.size(); ++i) {
                const QJsonValue v = dir.at(i);
                if (v.isDouble()) d[i] = v.toDouble();
                else if (const std::optional<double> x = evaluateConstant(v.toString(), params, Dim(), &why)) d[i] = *x;
                else problem(tr("%1: its direction: %2").arg(feature.name(), why));
            }
            if (const std::optional<double> z = evaluateConstant(feature.text(QStringLiteral("dirz")), params, Dim(), &why)) d[2] = *z;
            else if (!feature.text(QStringLiteral("dirz")).trimmed().isEmpty()) problem(tr("%1: its direction's z: %2").arg(feature.name(), why));
            const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!(len > 0)) {
                problem(tr("%1: its direction is none (0, 0, 0)").arg(feature.name()));
                continue;
            }
            fan.direction = Vec3{d[0] / len, d[1] / len, d[2] / len};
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
                        else if (const std::optional<double> x = evaluateConstant(cell.toString(), params, dims[i], &why)) v[i] = *x;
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
                const std::optional<double> dp0 = evaluateConstant(feature.text(QStringLiteral("dp0")), params, Dim::of(-1, 1, -2), &why);
                if (!dp0) {
                    problem(tr("%1: its Δp0: %2").arg(feature.name(), why));
                    continue;
                }
                const std::optional<double> qmax = evaluateConstant(feature.text(QStringLiteral("Qmax")), params, Dim::of(3, 0, -1), &why);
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
        const bool everywhere = feature.selection().value(QStringLiteral("all")).toBool();
        for (int b : picked) {
            if (b < 0 || b >= int(nb) || sides[std::size_t(b)] == 0) continue;
            if (c.kind == Condition::Wall && everywhere && sides[std::size_t(b)] == 2) continue;
            if (c.kind != Condition::Wall && c.kind != Condition::Fan && sides[std::size_t(b)] == 2) {
                problem(tr("%1: face %2 has the fluid on both sides - an inlet, an outlet or a slip is on the edge of the flow")
                            .arg(feature.name())
                            .arg(b + 1));
                continue;
            }
            // The last feature's: what was there let go (as the plane's).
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
    // An interior fan's band.
    for (int k = 0; k < int(a_fans.size()); ++k) {
        Fan& fan = a_fans[std::size_t(k)];
        std::map<int, Vec3> faceNormal;   // by mesh node on it
        for (const FlowFace& ff : a_faces) {
            const Mesh3::Face& mf = mesh.faces[std::size_t(ff.face)];
            if (!ff.interior || a_fanOf[std::size_t(mf.face)] != k) continue;
            for (const Space3::FacePoint& fp : sp.facePoints(ff.face, 2, ff.domain)) {
                Vec3 nrm = normalAt(ff, fp);
                if (nrm.x * fan.direction.x + nrm.y * fan.direction.y + nrm.z * fan.direction.z < 0) nrm = Vec3{-nrm.x, -nrm.y, -nrm.z};
                for (int v : mf.nodes)
                    if (v >= 0) {
                        Vec3& a = faceNormal[v];
                        a = Vec3{a.x + nrm.x, a.y + nrm.y, a.z + nrm.z};
                    }
                break;
            }
        }
        if (faceNormal.empty()) continue;
        for (int e = 0; e < int(mesh.prisms.size()); ++e) {
            if (!fluidDomain(mesh.domain[std::size_t(e)])) continue;
            const std::array<int, 6>& pv = mesh.prisms[std::size_t(e)];
            int on = -1;
            for (int v : pv)
                if (faceNormal.count(v)) on = v;
            if (on < 0) continue;
            Vec3 c{0, 0, 0};
            for (int v : pv) c = Vec3{c.x + mesh.nodes[std::size_t(v)].x / 6, c.y + mesh.nodes[std::size_t(v)].y / 6, c.z + mesh.nodes[std::size_t(v)].z / 6};
            const Vec3& o = mesh.nodes[std::size_t(on)];
            const Vec3& nf = faceNormal[on];
            const double side = (c.x - o.x) * nf.x + (c.y - o.y) * nf.y + (c.z - o.z) * nf.z > 0 ? 1.0 : 0.0;
            std::array<double, 6> chi{};
            for (int i = 0; i < 6; ++i) chi[std::size_t(i)] = faceNormal.count(pv[std::size_t(i)]) ? 0.5 : side;
            fan.band.emplace_back(e, chi);
        }
    }
    // Each domain's ρ and µ.
    a_varies = false;
    for (int d = 0; d < int(nd); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        const Node* feat = fluidOf[std::size_t(d)];
        if (!feat) {
            problem(tr("domain %1 has no Fluid Properties").arg(d + 1));
            continue;
        }
        const bool user = feat->text(QStringLiteral("source")) == QLatin1String("user");
        const Node* m = material[std::size_t(d)];
        auto property = [&](const QString& key, const QString& name) {
            QString text;
            const Node* where = feat;
            if (user) text = feat->text(key);
            else if (!m) {
                problem(tr("domain %1 has no material: its %2 is needed").arg(d + 1).arg(name));
                return Expression();
            } else {
                text = detail::Problem::materialProperty(*m, key, &params);
                where = m;
            }
            if (text.trimmed().isEmpty()) {
                problem(user ? tr("domain %1: its %2 is not given").arg(d + 1).arg(name)
                             : tr("domain %1: its material, %2, has no %3").arg(d + 1).arg(m->name(), name));
                return Expression();
            }
            return compile(text, *where, key);
        };
        a_rho[std::size_t(d)] = property(QStringLiteral("rho"), tr("density"));
        a_mu[std::size_t(d)] = property(QStringLiteral("mu"), tr("dynamic viscosity"));
        for (const Expression* e : {&a_rho[std::size_t(d)], &a_mu[std::size_t(d)]}) {
            if (e->isValid() && e->isConstant() && !(e->constant() > 0))
                problem(tr("domain %1: its %2 must be more than 0").arg(d + 1).arg(e == &a_rho[std::size_t(d)] ? tr("density") : tr("viscosity")));
            if (e->isValid() && a_s.varies(*e)) a_varies = true;
        }
        coef.named[QStringLiteral("rho")][std::size_t(d)] = a_rho[std::size_t(d)];
        coef.named[QStringLiteral("mu")][std::size_t(d)] = a_mu[std::size_t(d)];
        coef.capacity[std::size_t(d)] = a_rho[std::size_t(d)];
        for (const auto& force : a_force[std::size_t(d)])
            for (const Expression& e : force)
                if (a_s.varies(e)) a_varies = true;
    }
    for (const Fan& fan : a_fans)
        if (fan.p0.isValid() && a_s.varies(fan.p0)) a_varies = true;
    for (const Condition& c : a_conditions)
        if ((c.kind == Condition::Pressure || c.kind == Condition::Outlet) && c.a[0].isValid() && a_s.varies(c.a[0])) a_varies = true;
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }

    // The equations: u, v, w at the flow's nodes, p at its prisms' corners.
    const int N = sp.size();
    // A thin wall: its nodes' pressure one of each side - the prisms round a
    // node apart where the wall parts them, joined round a baffle's edge
    // (as the plane's: one pressure across it, a channel shut by a wall
    // passed 81 % of its open flow).
    a_split.assign(std::size_t(6 * sp.elements()), -1);
    a_extraDof.clear();
    {
        std::set<std::vector<int>> thin;
        std::set<int> wallNodes;
        for (const FlowFace& ff : a_faces) {
            const Mesh3::Face& mf = mesh.faces[std::size_t(ff.face)];
            if (!ff.interior || a_conditions[std::size_t(mf.face)].kind != Condition::Wall) continue;
            std::vector<int> key;
            for (int v : mf.nodes)
                if (v >= 0) {
                    key.push_back(v);
                    wallNodes.insert(v);
                }
            std::sort(key.begin(), key.end());
            thin.insert(key);
        }
        std::map<int, std::vector<int>> around;
        for (int v : wallNodes) around[v];
        for (int e = 0; e < sp.elements(); ++e) {
            if (!fluidDomain(mesh.domain[std::size_t(e)])) continue;
            for (int v : mesh.prisms[std::size_t(e)])
                if (const auto it = around.find(v); it != around.end()) it->second.push_back(e);
        }
        for (const auto& [node, prisms] : around) {
            const int m = int(prisms.size());
            std::vector<int> root(static_cast<std::size_t>(m));
            for (int i = 0; i < m; ++i) root[std::size_t(i)] = i;
            const std::function<int(int)> find = [&](int i) { return root[std::size_t(i)] == i ? i : root[std::size_t(i)] = find(root[std::size_t(i)]); };
            for (int i = 0; i < m; ++i)
                for (int j = i + 1; j < m; ++j) {
                    const auto& a = mesh.prisms[std::size_t(prisms[std::size_t(i)])];
                    const auto& b = mesh.prisms[std::size_t(prisms[std::size_t(j)])];
                    std::vector<int> shared;
                    for (int v : a)
                        if (std::find(b.begin(), b.end(), v) != b.end()) shared.push_back(v);
                    // (A face between them: three nodes or four, one this.)
                    if (shared.size() < 3) continue;
                    std::sort(shared.begin(), shared.end());
                    if (!thin.count(shared)) root[std::size_t(find(i))] = find(j);
                }
            std::map<int, int> extraOf;
            for (int i = 0; i < m; ++i) {
                const int r = find(i);
                if (extraOf.empty()) extraOf[r] = -1;
                const int e = prisms[std::size_t(i)];
                const auto& pv = mesh.prisms[std::size_t(e)];
                int k = 0;
                while (k < 6 && pv[std::size_t(k)] != node) ++k;
                if (!extraOf.count(r)) {
                    extraOf[r] = int(a_extraDof.size());
                    a_extraDof.push_back(sp.dofs(e)[Corners[k]]);
                }
                if (extraOf[r] >= 0 && k < 6) a_split[std::size_t(6 * e + k)] = extraOf[r];
            }
        }
    }
    const int extras = int(a_extraDof.size());
    f.values.resize(std::size_t(4 * N + extras), 0.0);
    f.sides = extras > 0 ? std::make_shared<const std::vector<int>>(a_split) : nullptr;
    a_eq.assign(std::size_t(4 * N + extras), -1);
    a_fixedBy.assign(std::size_t(4 * N + extras), -1);
    for (int e = 0; e < extras; ++e) a_eq[std::size_t(4 * N + e)] = 0;
    for (int e = 0; e < sp.elements(); ++e) {
        if (!fluidDomain(mesh.domain[std::size_t(e)])) continue;
        const int* dofs = sp.dofs(e);
        for (int i = 0; i < 18; ++i)
            for (int c = 0; c < 3; ++c) a_eq[at(c, dofs[i])] = 0;
        for (int k : Corners) a_eq[at(3, dofs[k])] = 0;
    }
    std::vector<int> priority(std::size_t(4 * N), 0);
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
    for (const FlowFace& ff : a_faces) {
        const int b = mesh.faces[std::size_t(ff.face)].face;
        const Condition& c = a_conditions[std::size_t(b)];
        const std::vector<int> fd = sp.faceDofs(ff.face);
        switch (c.kind) {
        case Condition::Symmetry:
            if (a_axisFixed[std::size_t(b)] >= 0)
                for (int dof : fd)
                    if (dof >= 0) fix(a_axisFixed[std::size_t(b)], dof, 1, c.feature);
            break;
        case Condition::Normal:
        case Condition::Velocity:
            for (int dof : fd)
                if (dof >= 0)
                    for (int a = 0; a < 3; ++a) fix(a, dof, 2, c.feature);
            break;
        case Condition::Wall: {
            const int level = c.moving ? 3 : 4;
            for (int dof : fd)
                if (dof >= 0)
                    for (int a = 0; a < 3; ++a) fix(a, dof, level, c.feature);
            break;
        }
        case Condition::Pressure:
        case Condition::Outlet:
        case Condition::Fan:
        case Condition::None:
            if (!ff.interior) a_open = true;
            break;
        }
    }
    // Each part of the flow its thin walls close off (all of it, with none)
    // whose pressure is fixed nowhere: one node's held at 0 (as the plane's).
    {
        std::set<std::vector<int>> thin;
        for (const FlowFace& ff : a_faces) {
            const Mesh3::Face& mf = mesh.faces[std::size_t(ff.face)];
            if (!ff.interior || a_conditions[std::size_t(mf.face)].kind != Condition::Wall) continue;
            std::vector<int> key;
            for (int v : mf.nodes)
                if (v >= 0) key.push_back(v);
            std::sort(key.begin(), key.end());
            thin.insert(key);
        }
        const int E = sp.elements();
        std::vector<int> root(static_cast<std::size_t>(E));
        for (int e = 0; e < E; ++e) root[std::size_t(e)] = e;
        const std::function<int(int)> find = [&](int i) { return root[std::size_t(i)] == i ? i : root[std::size_t(i)] = find(root[std::size_t(i)]); };
        std::map<std::vector<int>, int> byFace;
        static const int sidesOf[5][4] = {{0, 1, 2, -1}, {3, 4, 5, -1}, {0, 1, 4, 3}, {1, 2, 5, 4}, {2, 0, 3, 5}};
        for (int e = 0; e < E; ++e) {
            if (!fluidDomain(mesh.domain[std::size_t(e)])) continue;
            const auto& pv = mesh.prisms[std::size_t(e)];
            for (const auto& fc : sidesOf) {
                std::vector<int> key;
                for (int i : fc)
                    if (i >= 0) key.push_back(pv[std::size_t(i)]);
                std::sort(key.begin(), key.end());
                const auto [it, made] = byFace.emplace(key, e);
                if (!made && !thin.count(key)) root[std::size_t(find(e))] = find(it->second);
            }
        }
        std::set<int> open;
        for (const FlowFace& ff : a_faces) {
            if (ff.interior) continue;
            const Mesh3::Face& mf = mesh.faces[std::size_t(ff.face)];
            const Condition::Kind k = a_conditions[std::size_t(mf.face)].kind;
            if (!(k == Condition::Pressure || k == Condition::Outlet || k == Condition::Fan || k == Condition::None)) continue;
            std::vector<int> key;
            for (int v : mf.nodes)
                if (v >= 0) key.push_back(v);
            std::sort(key.begin(), key.end());
            if (const auto it = byFace.find(key); it != byFace.end()) open.insert(find(it->second));
        }
        std::set<int> held;
        for (int e = 0; e < E; ++e) {
            if (!fluidDomain(mesh.domain[std::size_t(e)]) || open.count(find(e)) || !held.insert(find(e)).second) continue;
            const std::size_t v = pressureAt(e, 0);
            a_eq[v] = -3;
            a_fixedBy[v] = -3;
        }
    }
    a_neq = 0;
    for (int& e : a_eq)
        if (e == 0) e = a_neq++;
    a_lu.reset();
    return true;
}

Vec3 FlowProblem3::normalAt(const FlowFace& ff, const Space3::FacePoint& fp) const
{
    const Space3& sp = *a_s.fields()[std::size_t(a_fi)].space;
    return outwardNormal3(sp, a_s.mesh().faces[std::size_t(ff.face)], fp);
}

double FlowProblem3::evalAt(const Expression& e, const Vec3& x) const
{
    if (!e.isValid()) return 0;
    if (e.isConstant()) return e.constant();
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    const auto& defs = a_s.definitions();
    for (int s = 0; s < int(defs.size()); ++s) {
        const auto k = defs[std::size_t(s)].kind;
        using K = Solution3::VariableDef::Kind;
        values[std::size_t(s)] = k == K::X ? x.x : k == K::Y ? x.y : k == K::Z ? x.z : k == K::Time ? a_s.time() : NaN;
    }
    const double v = e.eval(values.data());
    return std::isfinite(v) ? v : 0.0;
}

// ------------------------------------------------------------------ Values

void FlowProblem3::initialize()
{
    Field3& f = field();
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    for (int e = 0; e < sp.elements(); ++e) {
        const int d = mesh.domain[std::size_t(e)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const std::array<Expression, 4>& init = a_init[std::size_t(d)];
        for (int i = 0; i < 18; ++i) {
            const int dof = sp.dofs(e)[i];
            const Vec3 p = sp.point(dof);
            for (int c = 0; c < 4; ++c) f.values[at(c, dof)] = evalAt(init[std::size_t(c)], p);
        }
    }
    for (std::size_t e = 0; e < a_extraDof.size(); ++e) f.values[std::size_t(4 * sp.size()) + e] = f.values[at(3, a_extraDof[e])];
    dirichletValues();
    pressureBetween();
}

void FlowProblem3::dirichletValues()
{
    Field3& f = field();
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const int N = sp.size();
    // An inlet's inward normal at its nodes, its faces' there.
    std::vector<Vec3> inward(std::size_t(N), Vec3{0, 0, 0});
    for (const FlowFace& ff : a_faces) {
        if (ff.interior) continue;
        const int b = mesh.faces[std::size_t(ff.face)].face;
        if (a_conditions[std::size_t(b)].kind != Condition::Normal) continue;
        const std::vector<int> fd = sp.faceDofs(ff.face);
        for (const Space3::FacePoint& fp : sp.facePoints(ff.face, 4, ff.domain)) {
            const Vec3 nrm = normalAt(ff, fp);
            for (int i = 0; i < int(fd.size()); ++i) {
                if (fd[std::size_t(i)] < 0) continue;
                Vec3& a = inward[std::size_t(fd[std::size_t(i)])];
                const double w = fp.weight * std::abs(fp.n[i]);
                a = Vec3{a.x - w * nrm.x, a.y - w * nrm.y, a.z - w * nrm.z};
            }
        }
    }
    std::map<int, const Condition*> byFeature;
    for (const Condition& c : a_conditions)
        if (c.feature >= 0) byFeature[c.feature] = &c;
    for (int dof = 0; dof < N; ++dof)
        for (int c = 0; c < 3; ++c) {
            const std::size_t v = at(c, dof);
            if (a_eq[v] != -3) continue;
            const int by = a_fixedBy[v];
            const auto it = byFeature.find(by);
            if (it == byFeature.end()) {
                f.values[v] = 0;
                continue;
            }
            const Condition& cond = *it->second;
            const Vec3 p = sp.point(dof);
            double value = 0;
            switch (cond.kind) {
            case Condition::Wall: value = cond.a[c].isValid() ? evalAt(cond.a[c], p) : 0.0; break;
            case Condition::Velocity: value = evalAt(cond.a[c], p); break;
            case Condition::Normal: {
                const Vec3 nin = inward[std::size_t(dof)];
                const double len = std::sqrt(nin.x * nin.x + nin.y * nin.y + nin.z * nin.z);
                const double comp = c == 0 ? nin.x : c == 1 ? nin.y : nin.z;
                value = len > 0 ? evalAt(cond.a[0], p) * comp / len : 0.0;
                break;
            }
            default: value = 0;
            }
            f.values[v] = value;
        }
    for (std::size_t v = at(3, 0); v < f.values.size(); ++v)
        if (a_eq[v] == -3) f.values[v] = 0;
}

std::size_t FlowProblem3::pressureAt(int e, int k) const
{
    const int x = a_split[std::size_t(6 * e + k)];
    return x >= 0 ? std::size_t(4 * n() + x) : at(3, a_s.fields()[std::size_t(a_fi)].space->dofs(e)[Corners[k]]);
}

void FlowProblem3::pressureBetween()
{
    Field3& f = field();
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    static const std::vector<std::array<double, 6>> weights = [] {
        std::vector<std::array<double, 6>> w;
        for (int l = 0; l < 18; ++l) w.push_back(pressureWeights(l));
        return w;
    }();
    for (int e = 0; e < sp.elements(); ++e) {
        const int d = mesh.domain[std::size_t(e)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const int* dofs = sp.dofs(e);
        double corner[6];
        for (int k = 0; k < 6; ++k) corner[k] = f.values[pressureAt(e, k)];
        for (int l = 0; l < 18; ++l) {
            if (l == 0 || l == 1 || l == 2 || l == 12 || l == 13 || l == 14) continue;
            double p = 0;
            for (int k = 0; k < 6; ++k) p += weights[std::size_t(l)][std::size_t(k)] * corner[k];
            f.values[at(3, dofs[l])] = p;
        }
    }
}

void FlowProblem3::fanFlows()
{
    for (Fan& fan : a_fans) {
        fan.Q = flowThrough(fan.feature);
        fan.dp = fan.curve.at(fan.Q, &fan.slope);
    }
}

double FlowProblem3::flowThrough(int feature) const
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const FeatureInfo& info = a_features[std::size_t(feature)];
    const Fan* fan = info.fan >= 0 ? &a_fans[std::size_t(info.fan)] : nullptr;
    double Q = 0;
    for (const FlowFace& ff : a_faces) {
        const int b = mesh.faces[std::size_t(ff.face)].face;
        if (fan ? !fan->on[std::size_t(b)] : a_conditions[std::size_t(b)].feature != feature) continue;
        const std::vector<int> fd = sp.faceDofs(ff.face);
        for (const Space3::FacePoint& fp : sp.facePoints(ff.face, 4, ff.domain)) {
            const Vec3 nrm = normalAt(ff, fp);
            double u[3] = {0, 0, 0};
            for (int i = 0; i < int(fd.size()); ++i)
                for (int c = 0; c < 3; ++c) u[c] += fp.n[i] * f.values[at(c, fd[std::size_t(i)])];
            double sense = 1;
            if (fan) sense = nrm.x * fan->direction.x + nrm.y * fan->direction.y + nrm.z * fan->direction.z >= 0 ? 1 : -1;
            else if (info.kind != Condition::Outlet) sense = -1;
            Q += fp.weight * sense * (u[0] * nrm.x + u[1] * nrm.y + u[2] * nrm.z);
        }
    }
    return Q;
}

// ------------------------------------------------------------------ Assembly

void FlowProblem3::assemble(double mass, const std::vector<double>* history, double inertia, Eigen::VectorXd& F,
                            std::vector<Eigen::Triplet<double>>* trip, Eigen::MatrixXd* B, Eigen::MatrixXd* C, std::vector<double>* full) const
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const double ri0 = a_inertia ? inertia : 0.0;
    F = Eigen::VectorXd::Zero(a_neq);
    if (full) full->assign(f.values.size(), 0.0);
    if (trip) trip->clear();
    std::mutex lock;
    const PrismRule& rule = prismRule(5, 3);
    const int E = sp.elements();
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 16);
    const int parts = E < 500 ? 1 : 4 * threads;
    std::atomic<int> next{0};
    auto work = [&] {
        PointEvaluator3 ev(a_s);
        std::vector<Eigen::Triplet<double>> local;
        std::vector<std::pair<std::size_t, double>> rhs;
        std::vector<double> R(60), K(3600);
        for (int part = next++; part < parts; part = next++) {
            const int from = int(qint64(E) * part / parts), to = int(qint64(E) * (part + 1) / parts);
            for (int e = from; e < to; ++e) {
                const int dom = mesh.domain[std::size_t(e)];
                if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
                const int* dofs = sp.dofs(e);
                std::size_t gi[60];
                for (int i = 0; i < 18; ++i)
                    for (int c = 0; c < 3; ++c) gi[c * 18 + i] = at(c, dofs[i]);
                for (int k = 0; k < 6; ++k) gi[54 + k] = pressureAt(e, k);
                double U[3][18], H[3][18] = {}, P[6];
                for (int i = 0; i < 18; ++i)
                    for (int c = 0; c < 3; ++c) {
                        U[c][i] = f.values[gi[c * 18 + i]];
                        if (history && mass > 0) H[c][i] = (*history)[gi[c * 18 + i]];
                    }
                for (int k = 0; k < 6; ++k) P[k] = f.values[gi[54 + k]];
                const Expression& er = a_rho[std::size_t(dom)];
                const Expression& em = a_mu[std::size_t(dom)];
                const auto& forces = a_force[std::size_t(dom)];
                const bool constant = er.isConstant() && em.isConstant() && forces.empty();
                std::fill(R.begin(), R.end(), 0.0);
                if (trip) std::fill(K.begin(), K.end(), 0.0);
                for (const auto& qp : rule.points) {
                    PrismShape s2, s1;
                    prismShapeAt(2, qp[0], qp[1], qp[2], s2);
                    prismShapeAt(1, qp[0], qp[1], qp[2], s1);
                    const Space3::Map m = sp.map(e, qp[0], qp[1], qp[2]);
                    const double w = qp[3] * std::abs(m.det);
                    double g[18][3], gq[6][3];
                    for (int i = 0; i < 18; ++i) Space3::gradient(m, s2.dxi[i], s2.deta[i], s2.dzeta[i], g[i]);
                    for (int k = 0; k < 6; ++k) Space3::gradient(m, s1.dxi[k], s1.deta[k], s1.dzeta[k], gq[k]);
                    double u[3] = {0, 0, 0}, gu[3][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}}, h[3] = {0, 0, 0}, p = 0;
                    for (int i = 0; i < 18; ++i)
                        for (int c = 0; c < 3; ++c) {
                            u[c] += s2.n[i] * U[c][i];
                            h[c] += s2.n[i] * H[c][i];
                            for (int a = 0; a < 3; ++a) gu[c][a] += g[i][a] * U[c][i];
                        }
                    for (int k = 0; k < 6; ++k) p += s1.n[k] * P[k];
                    double rho = 0, mu = 0, force[3] = {0, 0, 0};
                    if (constant) {
                        rho = er.constant();
                        mu = em.constant();
                    } else {
                        ev.at(e, qp[0], qp[1], qp[2], m.x);
                        rho = ev.eval(er);
                        mu = ev.eval(em);
                        for (const auto& fe : forces)
                            for (int c = 0; c < 3; ++c) {
                                const double v = ev.eval(fe[std::size_t(c)]);
                                if (std::isfinite(v)) force[c] += v;
                            }
                    }
                    const double ri = rho * ri0;
                    const double div = gu[0][0] + gu[1][1] + gu[2][2];
                    double adv[18];
                    for (int j = 0; j < 18; ++j) adv[j] = u[0] * g[j][0] + u[1] * g[j][1] + u[2] * g[j][2];
                    for (int c = 0; c < 3; ++c) {
                        const double conv = ri * (u[0] * gu[c][0] + u[1] * gu[c][1] + u[2] * gu[c][2]);
                        const double mc = mass > 0 ? rho * (mass * u[c] - h[c]) : 0.0;
                        for (int i = 0; i < 18; ++i)
                            R[std::size_t(c * 18 + i)] += w * ((mc + conv - force[c]) * s2.n[i] + mu * (gu[c][0] * g[i][0] + gu[c][1] * g[i][1] + gu[c][2] * g[i][2])
                                                               - p * g[i][c]);
                    }
                    for (int k = 0; k < 6; ++k) R[std::size_t(54 + k)] -= w * s1.n[k] * div;
                    if (!trip) continue;
                    for (int i = 0; i < 18; ++i) {
                        const double Ni = s2.n[i];
                        for (int j = 0; j < 18; ++j) {
                            const double Nj = s2.n[j];
                            const double base = rho * mass * Ni * Nj + mu * (g[i][0] * g[j][0] + g[i][1] * g[j][1] + g[i][2] * g[j][2]) + ri * Ni * adv[j];
                            for (int c = 0; c < 3; ++c)
                                for (int d = 0; d < 3; ++d) K[std::size_t((c * 18 + i) * 60 + d * 18 + j)] += w * ((c == d ? base : 0.0) + ri * Ni * Nj * gu[c][d]);
                        }
                        for (int k = 0; k < 6; ++k) {
                            const double qk = s1.n[k];
                            for (int c = 0; c < 3; ++c) {
                                K[std::size_t((c * 18 + i) * 60 + 54 + k)] -= w * qk * g[i][c];
                                K[std::size_t((54 + k) * 60 + c * 18 + i)] -= w * qk * g[i][c];
                            }
                        }
                    }
                }
                for (int a = 0; a < 60; ++a) {
                    rhs.emplace_back(gi[a], R[std::size_t(a)]);
                    if (!trip) continue;
                    const int row = a_eq[gi[a]];
                    if (row < 0) continue;
                    for (int b = 0; b < 60; ++b) {
                        const int col = a_eq[gi[b]];
                        const double v = K[std::size_t(a * 60 + b)];
                        if (col >= 0 && v != 0) local.emplace_back(row, col, v);
                    }
                }
            }
        }
        const std::lock_guard<std::mutex> hold(lock);
        for (const auto& [v, r] : rhs) {
            if (full) (*full)[v] += r;
            if (a_eq[v] >= 0) F(a_eq[v]) += r;
        }
        if (trip) trip->insert(trip->end(), local.begin(), local.end());
    };
    if (parts == 1) work();
    else {
        // (Threads of 8 MB stacks, the 3D heat's: std::thread's are 512 kB on
        // macOS.)
        detail::Threads pool;
        for (int k = 0; k < threads; ++k) pool.start(work);
        pool.join();
    }

    // The faces: an outlet's and a pressure inlet's pressure, the energy
    // fluid coming in through a boundary of a pressure brings taken out, a
    // fan's, an oblique slip's penalty.
    const int nf = int(a_fans.size());
    if (B) *B = Eigen::MatrixXd::Zero(a_neq, nf);
    if (C) *C = Eigen::MatrixXd::Zero(a_neq, nf);
    PointEvaluator3 ev(a_s);
    auto add = [&](std::size_t v, double r) {
        if (full) (*full)[v] += r;
        if (a_eq[v] >= 0) F(a_eq[v]) += r;
    };
    for (const FlowFace& ff : a_faces) {
        const int b = mesh.faces[std::size_t(ff.face)].face;
        const Condition& c = a_conditions[std::size_t(b)];
        const int interiorFan = ff.interior ? a_fanOf[std::size_t(b)] : -1;
        const bool pressure = !ff.interior && (c.kind == Condition::Outlet || c.kind == Condition::Pressure);
        const bool edgeFan = !ff.interior && c.kind == Condition::Fan;
        const bool slip = !ff.interior && c.kind == Condition::Symmetry && a_axisFixed[std::size_t(b)] < 0;
        if (!pressure && !edgeFan && interiorFan < 0 && !slip) continue;
        const Fan* fan = interiorFan >= 0 ? &a_fans[std::size_t(interiorFan)] : edgeFan ? &a_fans[std::size_t(a_features[std::size_t(c.feature)].fan)] : nullptr;
        const int fanIndex = fan ? int(fan - a_fans.data()) : -1;
        const std::vector<int> fd = sp.faceDofs(ff.face);
        const int nfd = int(fd.size());
        const std::vector<Space3::FacePoint> points = sp.facePoints(ff.face, 4, ff.domain);
        const Expression& erho = a_rho[std::size_t(ff.domain)];
        double penalty = 0;
        if (slip) {
            double area = 0;
            for (const Space3::FacePoint& fp : points) area += fp.weight;
            const Expression& em = a_mu[std::size_t(ff.domain)];
            double mu = em.isConstant() ? em.constant() : NaN;
            if (!std::isfinite(mu) && !points.empty()) {
                ev.at(points.front().prism, points.front().xi, points.front().eta, points.front().zeta, points.front().x);
                mu = ev.eval(em);
            }
            penalty = 1e8 * (std::isfinite(mu) ? mu : 1.0) / std::max(std::sqrt(area), 1e-300);
        }
        for (const Space3::FacePoint& fp : points) {
            const Vec3 nv = normalAt(ff, fp);
            const double nrm[3] = {nv.x, nv.y, nv.z};
            const double w = fp.weight;
            double uq[3] = {0, 0, 0};
            for (int i = 0; i < nfd; ++i)
                for (int cc = 0; cc < 3; ++cc) uq[cc] += fp.n[i] * f.values[at(cc, fd[std::size_t(i)])];
            const double un = uq[0] * nrm[0] + uq[1] * nrm[1] + uq[2] * nrm[2];
            if (pressure) {
                double p0 = c.a[0].isConstant() ? c.a[0].constant() : NaN;
                if (!c.a[0].isConstant()) {
                    ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
                    p0 = ev.eval(c.a[0]);
                }
                if (!std::isfinite(p0)) p0 = 0;
                for (int i = 0; i < nfd; ++i)
                    for (int cc = 0; cc < 3; ++cc) add(at(cc, fd[std::size_t(i)]), w * p0 * nrm[cc] * fp.n[i]);
            }
            if (fan) {
                const double along = nrm[0] * fan->direction.x + nrm[1] * fan->direction.y + nrm[2] * fan->direction.z >= 0 ? 1.0 : -1.0;
                double pb = 0, sign = 0;
                if (edgeFan) {
                    double p0 = fan->p0.isConstant() ? fan->p0.constant() : NaN;
                    if (!fan->p0.isConstant()) {
                        ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
                        p0 = ev.eval(fan->p0);
                    }
                    if (!std::isfinite(p0)) p0 = 0;
                    sign = along < 0 ? 1.0 : -1.0;
                    pb = p0 + sign * fan->dp;
                }
                for (int i = 0; i < nfd; ++i)
                    for (int cc = 0; cc < 3; ++cc) {
                        const std::size_t v = at(cc, fd[std::size_t(i)]);
                        if (edgeFan) add(v, w * pb * nrm[cc] * fp.n[i]);
                        const int row = a_eq[v];
                        if (row < 0) continue;
                        if (B && edgeFan) (*B)(row, fanIndex) += w * sign * nrm[cc] * fp.n[i] * fan->slope;
                        if (C) (*C)(row, fanIndex) += w * along * nrm[cc] * fp.n[i];
                    }
            }
            // The energy coming in through a boundary of a pressure: -ρ/2
            // (u·n) u where u·n < 0 (as the plane's).
            if (ri0 != 0 && (pressure || edgeFan) && un < 0) {
                double rho = erho.isConstant() ? erho.constant() : NaN;
                if (!erho.isConstant()) {
                    ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
                    rho = ev.eval(erho);
                }
                const double k = -0.5 * (std::isfinite(rho) ? rho : 0.0) * ri0 * w;
                for (int i = 0; i < nfd; ++i)
                    for (int ci = 0; ci < 3; ++ci) {
                        const std::size_t v = at(ci, fd[std::size_t(i)]);
                        add(v, k * un * uq[ci] * fp.n[i]);
                        const int row = a_eq[v];
                        if (!trip || row < 0) continue;
                        for (int j = 0; j < nfd; ++j)
                            for (int cj = 0; cj < 3; ++cj) {
                                const int col = a_eq[at(cj, fd[std::size_t(j)])];
                                if (col < 0) continue;
                                trip->emplace_back(row, col, k * (fp.n[j] * nrm[cj] * uq[ci] + (ci == cj ? un * fp.n[j] : 0.0)) * fp.n[i]);
                            }
                    }
            }
            if (slip) {
                for (int i = 0; i < nfd; ++i)
                    for (int ci = 0; ci < 3; ++ci) {
                        const std::size_t v = at(ci, fd[std::size_t(i)]);
                        add(v, w * penalty * un * nrm[ci] * fp.n[i]);
                        const int row = a_eq[v];
                        if (!trip || row < 0) continue;
                        for (int j = 0; j < nfd; ++j)
                            for (int cj = 0; cj < 3; ++cj) {
                                const int col = a_eq[at(cj, fd[std::size_t(j)])];
                                if (col >= 0) trip->emplace_back(row, col, w * penalty * nrm[ci] * nrm[cj] * fp.n[i] * fp.n[j]);
                            }
                    }
            }
        }
    }
    // An interior fan's jump: -∫ Δp ∇χ·w over its band.
    for (int k = 0; k < nf; ++k) {
        const Fan& fan = a_fans[std::size_t(k)];
        for (const auto& [e, chi] : fan.band) {
            const int* dofs = sp.dofs(e);
            for (const auto& qp : prismRule(4, 3).points) {
                PrismShape s2, s1;
                prismShapeAt(2, qp[0], qp[1], qp[2], s2);
                prismShapeAt(1, qp[0], qp[1], qp[2], s1);
                const Space3::Map m = sp.map(e, qp[0], qp[1], qp[2]);
                const double w = qp[3] * std::abs(m.det);
                double gc[3] = {0, 0, 0};
                for (int c = 0; c < 6; ++c) {
                    double g[3];
                    Space3::gradient(m, s1.dxi[c], s1.deta[c], s1.dzeta[c], g);
                    for (int a = 0; a < 3; ++a) gc[a] += chi[std::size_t(c)] * g[a];
                }
                for (int i = 0; i < 18; ++i)
                    for (int cc = 0; cc < 3; ++cc) {
                        const std::size_t v = at(cc, dofs[i]);
                        const double gg = gc[cc] * s2.n[i];
                        add(v, -w * fan.dp * gg);
                        const int row = a_eq[v];
                        if (B && row >= 0) (*B)(row, k) -= w * gg * fan.slope;
                    }
            }
        }
    }
}

bool FlowProblem3::factor(const Eigen::SparseMatrix<double>& J, QString* error)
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

bool FlowProblem3::newton(const Options3& o, double inertia, QString* error)
{
    Field3& f = field();
    const double mass = o.mass;
    const std::vector<double>* history = mass > 0 ? o.history : nullptr;
    std::vector<std::size_t> unknown(static_cast<std::size_t>(a_neq));
    std::vector<char> isPressure(static_cast<std::size_t>(a_neq), 0);
    const std::size_t N = std::size_t(n());
    for (std::size_t v = 0; v < a_eq.size(); ++v)
        if (a_eq[v] >= 0) {
            unknown[std::size_t(a_eq[v])] = v;
            isPressure[std::size_t(a_eq[v])] = v >= 3 * N;
        }
    const bool linear = !a_inertia && !a_varies && std::all_of(a_fans.begin(), a_fans.end(), [](const Fan& fan) { return !fan.curve.table; });
    const int maxIt = linear ? 1 : std::max(1, o.maxIterations);
    const double tol = o.tolerance > 0 ? o.tolerance : 1e-6;
    std::vector<Eigen::Triplet<double>> trip;
    Eigen::VectorXd F;
    Eigen::MatrixXd B, C;
    double first = 0;
    for (int it = 0; it < maxIt; ++it) {
        if (o.cancelled && o.cancelled()) {
            *error = tr("cancelled");
            return false;
        }
        o.tell(tr("%1: Newton's step %2").arg(a_node->name()).arg(it + 1));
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
        for (std::size_t v = 0; v < 3 * N; ++v)
            if (a_eq[v] == -3) us = std::max(us, std::abs(f.values[v]));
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

bool FlowProblem3::solve(const Options3& o, QString* error)
{
    Field3& f = field();
    dirichletValues();
    a_lastMass = o.mass;
    if (o.mass > 0 && o.history) a_lastHistory = *o.history;
    else a_lastHistory.clear();
    if (a_neq > 0) {
        const std::vector<double> start = f.values;
        QString why;
        if (!newton(o, 1.0, &why)) {
            if (why == tr("cancelled") || !a_inertia || !why.contains(QLatin1String("did not converge"))) {
                *error = why;
                return false;
            }
            f.values = start;
            for (double share : {0.1, 0.3, 0.6, 1.0})
                if (!newton(o, share, &why)) {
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

void FlowProblem3::setGlobals()
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const QString p = f.tag + QLatin1Char('.');
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const Dim velocity = Dim::of(1, 0, -1), flow = Dim::of(3, 0, -1), pressure = Dim::of(-1, 1, -2), force = Dim::of(1, 1, -2);
    double umax = 0;
    for (int dof = 0; dof < sp.size(); ++dof)
        if (a_eq[at(0, dof)] != -1) {
            const double a = f.values[at(0, dof)], b = f.values[at(1, dof)], c = f.values[at(2, dof)];
            umax = std::max(umax, std::sqrt(a * a + b * b + c * c));
        }
    a_s.setGlobal(p + QStringLiteral("Umax"), umax, velocity, tr("the largest speed"));
    std::vector<double> full;
    bool walls = false;
    for (const FeatureInfo& info : a_features) walls = walls || info.kind == Condition::Wall;
    if (walls) {
        Eigen::VectorXd F;
        assemble(a_lastMass, a_lastHistory.empty() ? nullptr : &a_lastHistory, 1.0, F, nullptr, nullptr, nullptr, &full);
        // A wall's node shared with a boundary whose velocity is fixed too:
        // that boundary's traction on it taken out (as the plane's).
        PointEvaluator3 ev(a_s);
        for (const FlowFace& ff : a_faces) {
            if (ff.interior) continue;
            const int b = mesh.faces[std::size_t(ff.face)].face;
            const Condition& c = a_conditions[std::size_t(b)];
            if (!(c.kind == Condition::Normal || c.kind == Condition::Velocity || c.kind == Condition::Symmetry || c.kind == Condition::Wall)) continue;
            const std::vector<int> fd = sp.faceDofs(ff.face);
            bool corner = false;
            for (int dof : fd)
                for (int comp = 0; comp < 3 && dof >= 0; ++comp) {
                    const int by = a_fixedBy[at(comp, dof)];
                    corner = corner || (by >= 0 && by != c.feature && a_features[std::size_t(by)].kind == Condition::Wall);
                }
            if (!corner) continue;
            const Expression& em = a_mu[std::size_t(ff.domain)];
            for (const Space3::FacePoint& fp : sp.facePoints(ff.face, 4, ff.domain)) {
                const Vec3 nv = normalAt(ff, fp);
                const double nrm[3] = {nv.x, nv.y, nv.z};
                ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
                double val[4], g[4][3];
                for (int comp = 0; comp < 4; ++comp) ev.field(a_fi, comp, val[comp], g[comp]);
                // (The pressure its prism's own, a thin wall's side's, as the
                // plane's.)
                {
                    PrismShape s1;
                    prismShapeAt(1, fp.xi, fp.eta, fp.zeta, s1);
                    val[3] = 0;
                    for (int k = 0; k < 6; ++k) val[3] += s1.n[k] * f.values[pressureAt(fp.prism, k)];
                }
                const double mu = em.isConstant() ? em.constant() : ev.eval(em);
                for (int comp = 0; comp < 3; ++comp) {
                    const double t = mu * (g[comp][0] * nrm[0] + g[comp][1] * nrm[1] + g[comp][2] * nrm[2]) - val[3] * nrm[comp];
                    if (!std::isfinite(t)) continue;
                    for (int i = 0; i < int(fd.size()); ++i) {
                        if (fd[std::size_t(i)] < 0) continue;
                        const std::size_t v = at(comp, fd[std::size_t(i)]);
                        const int by = a_fixedBy[v];
                        if (by >= 0 && by != c.feature && a_features[std::size_t(by)].kind == Condition::Wall) full[v] -= fp.weight * t * fp.n[i];
                    }
                }
            }
        }
    }
    for (int k = 0; k < int(a_features.size()); ++k) {
        const FeatureInfo& info = a_features[std::size_t(k)];
        if (info.tag.isEmpty()) continue;
        if (info.kind == Condition::Wall) {
            double fo[3] = {0, 0, 0};
            for (int dof = 0; dof < sp.size(); ++dof)
                for (int c = 0; c < 3; ++c)
                    if (a_eq[at(c, dof)] == -3 && a_fixedBy[at(c, dof)] == k) fo[c] -= full[at(c, dof)];
            const char* axis[3] = {"x", "y", "z"};
            for (int c = 0; c < 3; ++c)
                a_s.setGlobal(p + QStringLiteral("F%1_").arg(QString::fromLatin1(axis[c])) + info.tag, fo[c], force,
                              tr("the fluid's force on %1, %2").arg(info.tag, QString::fromLatin1(axis[c])));
        } else if (info.kind == Condition::Fan) {
            const Fan& fan = a_fans[std::size_t(info.fan)];
            a_s.setGlobal(p + QStringLiteral("Q_") + info.tag, fan.Q, flow, tr("the volume flow through fan %1").arg(info.tag));
            a_s.setGlobal(p + QStringLiteral("dp_") + info.tag, fan.dp, pressure, tr("fan %1's pressure rise at its flow").arg(info.tag));
        } else if (info.kind == Condition::Normal || info.kind == Condition::Velocity || info.kind == Condition::Pressure || info.kind == Condition::Outlet) {
            a_s.setGlobal(p + QStringLiteral("Q_") + info.tag, flowThrough(k), flow,
                          info.kind == Condition::Outlet ? tr("the volume flow out through %1").arg(info.tag) : tr("the volume flow in through %1").arg(info.tag));
        }
    }
}

} // namespace

std::unique_ptr<Problem3> makeFlowProblem3(Solution3& solution, int field)
{
    return std::make_unique<FlowProblem3>(solution, field);
}

} // namespace qucs_s::fem::detail3
