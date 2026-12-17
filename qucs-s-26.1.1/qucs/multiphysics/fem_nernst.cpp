/*
 * fem_nernst.cpp - the Nernst-Planck equations: diluted charged species,
 *                  each with its diffusivity D and charge number z, moved
 *                  by diffusion, by migration in the electric field and by
 *                  a velocity, J = -D (∇c + z c ∇V / VT) + u c, reacting
 *                  in the domains; the potential by Poisson's equation of
 *                  their charge (-∇·(ε ∇V) = F Σ z c + ρf) or given - on
 *                  linear triangles, each edge's flux Scharfetter and
 *                  Gummel's weighed as the Laplacian weighs it (edge-
 *                  averaged finite elements: concentrations kept positive
 *                  on a Delaunay mesh), solved together by Newton's method,
 *                  at rest or in time
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_problem.h"

#include <QRegularExpression>

#include <algorithm>
#include <cmath>
#include <map>

namespace qucs_s::fem::detail {

namespace {

constexpr double Faraday = 96485.33212;   // C/mol
constexpr double GasR = 8.314462618;      // J/(mol K)

/// Bernoulli's function x / (e^x - 1) and its derivative, safe at 0 and far
/// from it.
double bern(double x)
{
    if (std::abs(x) < 1e-5) return 1 - x / 2 + x * x / 12;
    if (x > 600) return x * std::exp(-x);
    if (x < -600) return -x;
    return x / std::expm1(x);
}

double dbern(double x)
{
    if (std::abs(x) < 1e-5) return -0.5 + x / 6;
    if (x > 600) return (1 - x) * std::exp(-x);
    if (x < -600) return -1;
    const double em = std::expm1(x);
    return (em - x * (em + 1)) / (em * em);
}

/// A domain's electrolyte: by species its charge number and diffusivity;
/// its permittivity, velocity, reactions, fixed charge, initial values.
struct Medium {
    bool on = false;
    std::vector<double> z;
    std::vector<Expression> D, R, c0;
    Expression epsr, ux, uy, rhof, V0;
};

/// A boundary's conditions: by species a concentration held (invalid:
/// free) or an inward flux; the potential held, or a surface charge.
struct Conditions {
    std::vector<Expression> c, N;
    Expression V, sigma;
};

class NernstPlanckProblem : public Problem
{
public:
    NernstPlanckProblem(Solution& solution, int field) : Problem(solution, field) {}

    bool setup(QString* error) override;
    void initialize() override;
    bool solve(const SolveOptions& options, QString* error) override;
    void setGlobals() override;
    bool hasMass() const override { return true; }
    /// Its concentrations alone measured (the potential follows them).
    std::size_t steppedValues() const override
    {
        const Field& f = a_s.fields()[std::size_t(a_fi)];
        return f.space ? std::size_t(a_ns) * std::size_t(f.space->size()) : 0;
    }
    bool converged() const override { return a_converged; }

private:
    std::size_t at(int c, int node) const { return std::size_t(c) * std::size_t(a_n) + std::size_t(node); }
    /// The geometry's terms by element: the Laplacian's edge weights κ (its
    /// off-diagonal entries' negatives, the model's thickness or 2πr in
    /// them) and each corner's lumped measure; the boundary edges' measures.
    void geometry();
    /// The coefficients now (of t and other physics' fields): by element its
    /// D, ε, velocity; false (and why) where a D is not more than nought.
    bool coefficients(QString* error);
    /// The residual of the values as they stand, its Jacobian where \a jac.
    void assemble(double mass, const std::vector<double>* history, Eigen::VectorXd& F, LinearSystem* jac);
    double VT() const { return GasR * a_T / Faraday; }

    int a_ns = 0;                       // species
    int a_n = 0;                        // nodes (the linear space's)
    bool a_solvedV = true;              // Poisson's (else given)
    Expression a_Vgiven;
    double a_T = 293.15;
    QStringList a_names;
    std::vector<Medium> a_media;        // by domain
    std::vector<Conditions> a_bc;       // by boundary
    std::vector<int> a_eq;              // by component and node: its equation, -1 none, -3 held
    std::vector<double> a_held;         // by component and node: the value held
    int a_neq = 0;
    bool a_patternReady = false;
    bool a_converged = true;
    LinearSystem a_system;
    // By element (the physics'): its corners, the edge weights κ01, κ12, κ20
    // and the corners' measures; its D (by species), ε, velocity now.
    struct Element {
        int t = -1, dom = -1;
        int v[3] = {-1, -1, -1};
        double kappa[3] = {0, 0, 0};
        double m[3] = {0, 0, 0};
        double xy[3][2] = {};
        std::vector<double> D;
        double eps = 0, ux = 0, uy = 0;
    };
    std::vector<Element> a_elements;
    // The boundary edges a flux or a surface charge is on: their nodes, the
    // triangle and its corners there, each end's measure.
    struct BoundaryEdge {
        int edge = -1, boundary = -1, tri = -1;
        int node[2] = {-1, -1};
        int corner[2] = {-1, -1};
        double m[2] = {0, 0};
    };
    std::vector<BoundaryEdge> a_bedges;
    double a_charge = 0;                // the species' charge (C)
    std::vector<double> a_amount;       // by species (mol)
};

/// A property's item for species k: its text split by ';' (one: all alike).
QString itemOf(const Node& n, const QString& key, int k, int count, QStringList* problems, const QString& fallback = QString())
{
    const QString t = n.text(key);
    if (t.trimmed().isEmpty()) return fallback;
    const QStringList parts = t.split(QLatin1Char(';'));
    if (parts.size() != 1 && parts.size() != count) {
        const QString said = tr("%1: its %2 has %3 items, for %4 species (one for each, split by ';', or one for all)")
                                 .arg(n.name(), key)
                                 .arg(parts.size())
                                 .arg(count);
        if (problems && !problems->contains(said)) *problems << said;
        return fallback;
    }
    const QString v = (parts.size() == 1 ? parts.front() : parts[k]).trimmed();
    return v.isEmpty() ? fallback : v;
}

// ------------------------------------------------------------------ Setup

bool NernstPlanckProblem::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field& f = field();
    const Model& model = a_s.model();
    const Topology& topo = a_s.topology();
    const std::size_t nd = topo.domains.size();
    QString why;
    const QVector<int> domains = resolveSelection(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    f.domains.assign(nd, 0);
    for (int d : domains) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    {
        QStringList refused;
        a_names = nernstPlanckSpecies(*a_node, &refused);
        for (const QString& r : refused) problem(tr("%1: its species: %2").arg(a_node->name(), r));
    }
    a_ns = int(a_names.size());
    if (int(f.components.size()) != a_ns + 1) {
        *error = tr("%1: its species changed since it was set up").arg(a_node->name());
        return false;
    }
    if (f.space->order() != 1) problem(tr("%1: its elements are linear (Scharfetter and Gummel's fluxes)").arg(a_node->name()));
    a_n = f.space->size();
    a_solvedV = a_node->text(QStringLiteral("potential")) != QLatin1String("given");
    {
        const std::optional<double> T = evaluateConstant(a_node->text(QStringLiteral("T")), a_s.parameters().scope, Dim::temperature(), &why);
        if (!T || !(*T > 0)) problem(tr("%1: its temperature: %2").arg(a_node->name(), T ? tr("it must be more than 0 K") : why));
        else a_T = *T;
    }
    if (!a_solvedV) a_Vgiven = compile(a_node->text(QStringLiteral("Vgiven")), *a_node, QStringLiteral("Vgiven"));
    a_media.assign(nd, Medium());
    a_bc.assign(topo.boundaries.size(), Conditions());
    for (Conditions& c : a_bc) {
        c.c.resize(std::size_t(a_ns));
        c.N.resize(std::size_t(a_ns));
    }
    std::vector<const Node*> electrolyte(nd, nullptr), init(nd, nullptr);
    std::vector<std::vector<const Node*>> reactions(nd), charges(nd);
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        const QString t = feature.type;
        auto species = [&](const QString& key, const QString& fallback, std::vector<Expression>& out) {
            out.assign(std::size_t(a_ns), Expression());
            for (int s = 0; s < a_ns; ++s) {
                const QString text = itemOf(feature, key, s, a_ns, &a_problems, fallback);
                if (!text.isEmpty()) out[std::size_t(s)] = compile(text, feature, key, true, false);
            }
        };
        if (t == QLatin1String("nernstplanck/electrolyte")) {
            for (int d : picked) electrolyte[std::size_t(d)] = &feature;
        } else if (t == QLatin1String("nernstplanck/init")) {
            for (int d : picked) init[std::size_t(d)] = &feature;
        } else if (t == QLatin1String("nernstplanck/reaction")) {
            for (int d : picked) reactions[std::size_t(d)].push_back(&feature);
        } else if (t == QLatin1String("nernstplanck/charge")) {
            for (int d : picked) charges[std::size_t(d)].push_back(&feature);
        } else if (t == QLatin1String("nernstplanck/concentration")) {
            std::vector<Expression> held;
            // (An item left empty, or a species not among those named: free.)
            const QStringList which = feature.text(QStringLiteral("which")).split(QRegularExpression(QStringLiteral("[,; ]+")), Qt::SkipEmptyParts);
            for (const QString& w : which)
                if (!a_names.contains(w)) problem(tr("%1: there is no species %2").arg(feature.name(), w));
            species(QStringLiteral("c0"), QString(), held);
            // (Each feature over the ones before it on a boundary: a species
            // held here no longer has a Flux before's.)
            for (int b : picked)
                for (int s = 0; s < a_ns; ++s)
                    if (held[std::size_t(s)].isValid() && (which.isEmpty() || which.contains(a_names[s]))) {
                        a_bc[std::size_t(b)].c[std::size_t(s)] = held[std::size_t(s)];
                        a_bc[std::size_t(b)].N[std::size_t(s)] = Expression();
                    }
        } else if (t == QLatin1String("nernstplanck/flux")) {
            std::vector<Expression> in;
            species(QStringLiteral("N0"), QStringLiteral("0"), in);
            for (int b : picked)
                for (int s = 0; s < a_ns; ++s) {
                    a_bc[std::size_t(b)].N[std::size_t(s)] = in[std::size_t(s)];
                    a_bc[std::size_t(b)].c[std::size_t(s)] = Expression();
                }
        } else if (t == QLatin1String("nernstplanck/noflux")) {
            for (int b : picked)
                for (int s = 0; s < a_ns; ++s) {
                    a_bc[std::size_t(b)].c[std::size_t(s)] = Expression();
                    a_bc[std::size_t(b)].N[std::size_t(s)] = Expression();
                }
        } else if (t == QLatin1String("nernstplanck/potential") || t == QLatin1String("nernstplanck/ground")) {
            const Expression v = t == QLatin1String("nernstplanck/ground") ? Expression::compile(QStringLiteral("0"), a_s.pointScope())
                                                                  : compile(feature.text(QStringLiteral("V0")), feature, QStringLiteral("V0"));
            for (int b : picked) {
                a_bc[std::size_t(b)].V = v;
                a_bc[std::size_t(b)].sigma = Expression();
            }
            if (!a_solvedV) problem(tr("%1: the potential is given (%2's Potential) - nothing holds it").arg(feature.name(), a_node->name()));
        } else if (t == QLatin1String("nernstplanck/surfacecharge")) {
            const Expression s = compile(feature.text(QStringLiteral("sigma")), feature, QStringLiteral("sigma"));
            for (int b : picked) {
                a_bc[std::size_t(b)].sigma = s;
                a_bc[std::size_t(b)].V = Expression();
            }
            if (!a_solvedV) problem(tr("%1: the potential is given (%2's Potential) - no charge moves it").arg(feature.name(), a_node->name()));
        }
    }
    // Each domain's electrolyte.
    for (int d : domains) {
        Medium& m = a_media[std::size_t(d)];
        const Node* e = electrolyte[std::size_t(d)];
        if (!e) {
            problem(tr("%1: domain %2 has no Electrolyte").arg(a_node->name()).arg(d + 1));
            continue;
        }
        m.on = true;
        m.z.assign(std::size_t(a_ns), 0);
        m.D.assign(std::size_t(a_ns), Expression());
        m.R.assign(std::size_t(a_ns), Expression());
        m.c0.assign(std::size_t(a_ns), Expression());
        for (int s = 0; s < a_ns; ++s) {
            const QString zt = itemOf(*e, QStringLiteral("z"), s, a_ns, &a_problems, QStringLiteral("0"));
            const std::optional<double> z = evaluateConstant(zt, a_s.parameters().scope, Dim(), &why);
            if (!z) problem(tr("%1: species %2's charge number: %3").arg(e->name(), a_names[s], why));
            else m.z[std::size_t(s)] = *z;
            m.D[std::size_t(s)] = compile(itemOf(*e, QStringLiteral("D"), s, a_ns, &a_problems, QStringLiteral("1e-9[m^2/s]")), *e,
                                          QStringLiteral("D"), true, false);
        }
        m.epsr = compile(e->text(QStringLiteral("epsr")), *e, QStringLiteral("epsr"));
        m.ux = compile(e->text(QStringLiteral("ux")), *e, QStringLiteral("ux"));
        m.uy = compile(e->text(QStringLiteral("uy")), *e, QStringLiteral("uy"));
        if (const Node* i = init[std::size_t(d)]) {
            for (int s = 0; s < a_ns; ++s)
                m.c0[std::size_t(s)] = compile(itemOf(*i, QStringLiteral("c0"), s, a_ns, &a_problems, QStringLiteral("0")), *i,
                                               QStringLiteral("c0"), true, false);
            m.V0 = compile(i->text(QStringLiteral("V0")), *i, QStringLiteral("V0"));
        }
        // Reactions and fixed charges on a domain add.
        for (int s = 0; s < a_ns; ++s) {
            QStringList terms;
            for (const Node* r : reactions[std::size_t(d)])
                terms << QLatin1Char('(') + itemOf(*r, QStringLiteral("R"), s, a_ns, &a_problems, QStringLiteral("0")) + QLatin1Char(')');
            if (!terms.isEmpty()) m.R[std::size_t(s)] = compile(terms.join(QLatin1Char('+')), *reactions[std::size_t(d)].front(), QStringLiteral("R"), true, false);
        }
        QStringList rho;
        for (const Node* c : charges[std::size_t(d)]) rho << QLatin1Char('(') + c->text(QStringLiteral("rho")) + QLatin1Char(')');
        if (!rho.isEmpty()) m.rhof = compile(rho.join(QLatin1Char('+')), *charges[std::size_t(d)].front(), QStringLiteral("rho"));
    }
    // The potential held somewhere (Poisson's equation alone determines it
    // only so).
    if (a_solvedV) {
        bool held = false;
        for (const Conditions& c : a_bc) held = held || c.V.isValid();
        if (!held) problem(tr("%1: nothing sets the potential (no Potential or Ground on a boundary): it is not determined").arg(a_node->name()));
    }
    // For the variables: each domain's D, z by species, its εr, velocity and
    // fixed charge, the thermal voltage.
    Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    coef.c.assign(nd, Expression());
    coef.sources.assign(nd, {});
    coef.sourceScale.assign(nd, 1.0);
    coef.capacity.assign(nd, Expression());
    coef.named.clear();
    for (int s = 0; s < a_ns; ++s) {
        std::vector<Expression>& D = coef.named[QStringLiteral("D_") + a_names[s]];
        std::vector<Expression>& z = coef.named[QStringLiteral("z_") + a_names[s]];
        D.assign(nd, Expression());
        z.assign(nd, Expression());
        for (std::size_t d = 0; d < nd; ++d)
            if (a_media[d].on) {
                D[d] = a_media[d].D[std::size_t(s)];
                z[d] = Expression::compile(QString::number(a_media[d].z[std::size_t(s)], 'g', 17), a_s.pointScope());
            }
    }
    for (const char* key : {"ux", "uy", "rhof"}) coef.named[QString::fromLatin1(key)].assign(nd, Expression());
    for (std::size_t d = 0; d < nd; ++d)
        if (a_media[d].on) {
            coef.c[d] = a_media[d].epsr;
            coef.named[QStringLiteral("ux")][d] = a_media[d].ux;
            coef.named[QStringLiteral("uy")][d] = a_media[d].uy;
            coef.named[QStringLiteral("rhof")][d] = a_media[d].rhof;
        }
    coef.named[QStringLiteral("VT")].assign(nd, Expression::compile(QString::number(VT(), 'g', 17) + QStringLiteral("[V]"), a_s.pointScope()));
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }
    a_patternReady = false;
    return true;
}

// ------------------------------------------------------------------ Geometry

void NernstPlanckProblem::geometry()
{
    const Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    a_elements.clear();
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
        Element e;
        e.t = t;
        e.dom = dom;
        const int* dofs = sp.dofs(t);
        Shape s;
        double gx[3], gy[3];
        double K[3][3] = {};
        for (int i = 0; i < 3; ++i) {
            e.v[i] = dofs[i];
            const QPointF x = sp.point(dofs[i]);   // (m)
            e.xy[i][0] = x.x();
            e.xy[i][1] = x.y();
        }
        // (Exact for a linear weight, 2πr about the axis.)
        for (const auto& q : triangleRule(2).points) {
            shapeAt(1, q[0], q[1], s);
            const Space::Map m = sp.map(t, q[0], q[1]);
            const double w = q[2] * std::abs(m.det) * a_s.weight(m.x);
            for (int i = 0; i < 3; ++i) Space::gradient(m, s.dxi[i], s.deta[i], gx[i], gy[i]);
            for (int i = 0; i < 3; ++i) {
                e.m[i] += w * s.n[i];
                for (int j = 0; j < 3; ++j) K[i][j] += w * (gx[i] * gx[j] + gy[i] * gy[j]);
            }
        }
        for (int k = 0; k < 3; ++k) e.kappa[k] = -K[k][(k + 1) % 3];
        a_elements.push_back(std::move(e));
    }
    // An edge whose weights sum below nought (a boundary's, opposite an
    // obtuse angle; any edge of a mesh not Delaunay's) couples nothing: the
    // scheme an M-matrix still, its concentrations positive. (A blocking
    // wall's double layer, unresolved, drove a corner's chloride below
    // nought, and Newton's method could not follow it.)
    std::map<std::pair<int, int>, double> total;
    for (const Element& e : a_elements)
        for (int k = 0; k < 3; ++k) total[std::minmax(e.v[k], e.v[(k + 1) % 3])] += e.kappa[k];
    int dropped = 0;
    for (const auto& [edge, w] : total) dropped += w < 0 ? 1 : 0;
    if (dropped > 0) {
        for (Element& e : a_elements)
            for (int k = 0; k < 3; ++k)
                if (total[std::minmax(e.v[k], e.v[(k + 1) % 3])] < 0) e.kappa[k] = 0;
        const QString said = tr("%1: %2 of its mesh's %3 edges couple nothing (their weights below nought: obtuse triangles at a boundary)")
                                 .arg(a_node->name())
                                 .arg(dropped)
                                 .arg(total.size());
        if (!a_s.log.contains(said)) a_s.log << said;
    }
    // The boundary edges with a flux or a surface charge.
    a_bedges.clear();
    for (int ei = 0; ei < int(mesh.edges.size()); ++ei) {
        const Mesh::Edge& me = mesh.edges[std::size_t(ei)];
        if (me.boundary < 0) continue;
        const Conditions& c = a_bc[std::size_t(me.boundary)];
        bool any = c.sigma.isValid();
        for (const Expression& n : c.N) any = any || n.isValid();
        if (!any) continue;
        int tri = -1;
        for (int side : {me.left, me.right})
            if (side >= 0 && f.domains[std::size_t(mesh.domain[std::size_t(side)])]) {
                tri = side;
                break;
            }
        if (tri < 0) continue;
        BoundaryEdge b;
        b.edge = ei;
        b.boundary = me.boundary;
        b.tri = tri;
        const std::array<int, 3> dofs = sp.edgeDofs(ei);
        const int* td = sp.dofs(tri);
        for (int k = 0; k < 2; ++k) {
            b.node[k] = dofs[std::size_t(k)];
            for (int i = 0; i < 3; ++i)
                if (td[i] == b.node[k]) b.corner[k] = i;
        }
        for (const auto& q : lineRule(3)) {
            double jac = 0;
            const QPointF x = sp.edgePoint(ei, q[0], &jac);
            const double w = q[1] * jac * a_s.weight(x);
            b.m[0] += w * (1 - q[0]);
            b.m[1] += w * q[0];
        }
        a_bedges.push_back(b);
    }
}

bool NernstPlanckProblem::coefficients(QString* error)
{
    PointEvaluator ev(a_s);
    for (Element& e : a_elements) {
        const Medium& md = a_media[std::size_t(e.dom)];
        ev.moveTo(e.t, 1.0 / 3, 1.0 / 3);
        e.D.assign(std::size_t(a_ns), 0);
        for (int s = 0; s < a_ns; ++s) {
            const double D = md.D[std::size_t(s)].isValid() ? ev.eval(md.D[std::size_t(s)]) : 0.0;
            // (A species that does not move left none of its equations a
            // term: their matrix singular.)
            if (!(std::isfinite(D) && D > 0)) {
                const QPointF x = ev.point();
                *error = tr("%1: species %2's diffusion coefficient is %3 in domain %4 (at %5, %6 m): it must be more than nought")
                             .arg(a_node->name(), a_names[s])
                             .arg(D)
                             .arg(e.dom + 1)
                             .arg(x.x(), 0, 'g', 4)
                             .arg(x.y(), 0, 'g', 4);
                return false;
            }
            e.D[std::size_t(s)] = D;
        }
        const double er = md.epsr.isValid() ? ev.eval(md.epsr) : 1.0;
        e.eps = Eps0 * (std::isfinite(er) ? er : 1.0);
        const double ux = md.ux.isValid() ? ev.eval(md.ux) : 0.0, uy = md.uy.isValid() ? ev.eval(md.uy) : 0.0;
        e.ux = std::isfinite(ux) ? ux : 0.0;
        e.uy = std::isfinite(uy) ? uy : 0.0;
    }
    return true;
}

// ------------------------------------------------------------------ Initial values

void NernstPlanckProblem::initialize()
{
    // From where a step before left it; else its Initial Values.
    Field& f = field();
    const std::size_t size = std::size_t(a_ns + 1) * std::size_t(a_n);
    if (f.solved && f.values.size() == size) return;
    f.values.assign(size, 0.0);
    if (a_elements.empty()) geometry();
    PointEvaluator ev(a_s);
    static const double corner[3][2] = {{0, 0}, {1, 0}, {0, 1}};
    for (const Element& e : a_elements) {
        const Medium& md = a_media[std::size_t(e.dom)];
        for (int i = 0; i < 3; ++i) {
            ev.moveTo(e.t, corner[i][0], corner[i][1]);
            for (int s = 0; s < a_ns; ++s)
                if (md.c0.size() > std::size_t(s) && md.c0[std::size_t(s)].isValid()) {
                    const double c = ev.eval(md.c0[std::size_t(s)]);
                    f.values[at(s, e.v[i])] = std::isfinite(c) ? std::max(c, 0.0) : 0.0;
                }
            if (md.V0.isValid()) {
                const double v = ev.eval(md.V0);
                f.values[at(a_ns, e.v[i])] = std::isfinite(v) ? v : 0.0;
            }
        }
    }
}

// ------------------------------------------------------------------ Assembly

void NernstPlanckProblem::assemble(double mass, const std::vector<double>* history, Eigen::VectorXd& F, LinearSystem* jac)
{
    const Field& f = field();
    const std::vector<double>& u = f.values;
    const double vt = VT();
    F = Eigen::VectorXd::Zero(a_neq);
    if (jac) jac->clear();
    auto add = [&](int row, int col, double v) {
        if (jac && row >= 0 && col >= 0) jac->add(row, col, v);
    };
    PointEvaluator ev(a_s);
    static const double corner[3][2] = {{0, 0}, {1, 0}, {0, 1}};
    const bool readsItself = [&] {
        for (const Medium& m : a_media)
            for (const Expression& r : m.R)
                if (r.isValid() && a_s.reads(r, a_fi)) return true;
        return false;
    }();
    for (const Element& e : a_elements) {
        const Medium& md = a_media[std::size_t(e.dom)];
        // Each edge (a, b) of the triangle: its weight κ, the potential's
        // and each species' flux across it.
        for (int k = 0; k < 3; ++k) {
            const int ia = k, ib = (k + 1) % 3;
            const int a = e.v[ia], b = e.v[ib];
            const double kap = e.kappa[k];
            const double dx = e.xy[ib][0] - e.xy[ia][0], dy = e.xy[ib][1] - e.xy[ia][1];
            const double Va = u[at(a_ns, a)], Vb = u[at(a_ns, b)];
            if (a_solvedV) {
                // Poisson's: κ ε (Va - Vb) in a's row, its negative in b's.
                const int qa = a_eq[at(a_ns, a)], qb = a_eq[at(a_ns, b)];
                const double g = kap * e.eps * (Va - Vb);
                if (qa >= 0) F[qa] += g;
                if (qb >= 0) F[qb] -= g;
                add(qa, a_eq[at(a_ns, a)], kap * e.eps);
                add(qa, a_eq[at(a_ns, b)], -kap * e.eps);
                add(qb, a_eq[at(a_ns, b)], kap * e.eps);
                add(qb, a_eq[at(a_ns, a)], -kap * e.eps);
            }
            for (int s = 0; s < a_ns; ++s) {
                const double D = e.D[std::size_t(s)];
                if (D <= 0) continue;
                const double z = md.z[std::size_t(s)];
                // δ = ψb - ψa: migration's z (Vb - Va)/VT, convection's -u·(xb - xa)/D.
                const double delta = z * (Vb - Va) / vt - (e.ux * dx + e.uy * dy) / D;
                const double ca = u[at(s, a)], cb = u[at(s, b)];
                const double Bp = bern(delta), Bm = bern(-delta);
                // The flux from a to b, its outflow in a's row.
                const double J = kap * D * (Bp * ca - Bm * cb);
                const int qa = a_eq[at(s, a)], qb = a_eq[at(s, b)];
                if (qa >= 0) F[qa] += J;
                if (qb >= 0) F[qb] -= J;
                if (!jac) continue;
                const double dJa = kap * D * Bp, dJb = -kap * D * Bm;
                const double dJd = kap * D * (dbern(delta) * ca + dbern(-delta) * cb);
                const int ca_ = a_eq[at(s, a)], cb_ = a_eq[at(s, b)];
                const int va_ = a_solvedV ? a_eq[at(a_ns, a)] : -1, vb_ = a_solvedV ? a_eq[at(a_ns, b)] : -1;
                for (const auto& [row, sign] : {std::pair{qa, 1.0}, std::pair{qb, -1.0}}) {
                    if (row < 0) continue;
                    add(row, ca_, sign * dJa);
                    add(row, cb_, sign * dJb);
                    add(row, vb_, sign * dJd * z / vt);
                    add(row, va_, -sign * dJd * z / vt);
                }
            }
        }
        // At each corner: its share of the time terms, reactions and charge.
        for (int i = 0; i < 3; ++i) {
            const int a = e.v[i];
            const double m = e.m[i];
            bool moved = false;
            auto move = [&] {
                if (!moved) ev.moveTo(e.t, corner[i][0], corner[i][1]);
                moved = true;
            };
            for (int s = 0; s < a_ns; ++s) {
                const int q = a_eq[at(s, a)];
                if (q < 0) continue;
                if (mass > 0 && history) {
                    const std::size_t k = at(s, a);
                    F[q] += m * (mass * u[k] - (k < history->size() ? (*history)[k] : 0.0));
                    add(q, q, m * mass);
                }
                const Expression& R = md.R[std::size_t(s)];
                if (!R.isValid()) continue;
                move();
                const double r = ev.eval(R);
                if (std::isfinite(r)) F[q] -= m * r;
                // Its derivative in each species here (where it reads them).
                if (!jac || !readsItself || !a_s.reads(R, a_fi)) continue;
                for (int j = 0; j < a_ns; ++j) {
                    const int col = a_eq[at(j, a)];
                    if (col < 0) continue;
                    const double cj = u[at(j, a)];
                    const double h = 1e-7 * std::max(std::abs(cj), 1e-6) + 1e-12;
                    ev.shift(a_fi, j, 0, h);
                    const double r2 = ev.eval(R);
                    ev.shift(a_fi, j, 0, 0);
                    if (std::isfinite(r2) && std::isfinite(r)) add(q, col, -m * (r2 - r) / h);
                }
            }
            if (a_solvedV) {
                const int q = a_eq[at(a_ns, a)];
                if (q < 0) continue;
                double rho = 0;
                for (int s = 0; s < a_ns; ++s) {
                    const double z = md.z[std::size_t(s)];
                    rho += Faraday * z * u[at(s, a)];
                    add(q, a_eq[at(s, a)], -m * Faraday * z);
                }
                if (md.rhof.isValid()) {
                    move();
                    const double r = ev.eval(md.rhof);
                    if (std::isfinite(r)) rho += r;
                }
                F[q] -= m * rho;
            }
        }
    }
    // The boundaries' inward fluxes and surface charges.
    for (const BoundaryEdge& b : a_bedges) {
        const Conditions& c = a_bc[std::size_t(b.boundary)];
        for (int k = 0; k < 2; ++k) {
            const int a = b.node[k];
            if (a < 0 || b.corner[k] < 0) continue;
            ev.moveTo(b.tri, corner[b.corner[k]][0], corner[b.corner[k]][1]);
            for (int s = 0; s < a_ns; ++s) {
                const int q = a_eq[at(s, a)];
                if (q < 0 || !c.N[std::size_t(s)].isValid()) continue;
                const double n0 = ev.eval(c.N[std::size_t(s)]);
                if (std::isfinite(n0)) F[q] -= b.m[k] * n0;
                if (!jac || !a_s.reads(c.N[std::size_t(s)], a_fi)) continue;
                for (int j = 0; j <= a_ns; ++j) {
                    const int col = a_eq[at(j, a)];
                    if (col < 0) continue;
                    const double xj = u[at(j, a)];
                    const double h = j == a_ns ? 1e-6 * vt : 1e-7 * std::max(std::abs(xj), 1e-6) + 1e-12;
                    ev.shift(a_fi, j, 0, h);
                    const double n2 = ev.eval(c.N[std::size_t(s)]);
                    ev.shift(a_fi, j, 0, 0);
                    if (std::isfinite(n2) && std::isfinite(n0)) add(q, col, -b.m[k] * (n2 - n0) / h);
                }
            }
            if (a_solvedV && c.sigma.isValid()) {
                const int q = a_eq[at(a_ns, a)];
                if (q < 0) continue;
                const double sg = ev.eval(c.sigma);
                if (std::isfinite(sg)) F[q] -= b.m[k] * sg;
            }
        }
    }
}

// ------------------------------------------------------------------ Solving

bool NernstPlanckProblem::solve(const SolveOptions& o, QString* error)
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const std::size_t size = std::size_t(a_ns + 1) * std::size_t(a_n);
    if (a_elements.empty()) geometry();
    if (f.values.size() != size) {
        f.solved = false;
        initialize();
    }
    if (!coefficients(error)) return false;
    // The values held: concentrations and the potential on their
    // boundaries (a later feature's over an earlier one's at a node two
    // share is the boundary's own, as set up).
    std::vector<int> eq(size, -1);
    for (const Element& e : a_elements)
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c <= a_ns; ++c) eq[at(c, e.v[i])] = -2;
    if (!a_solvedV)
        for (int a = 0; a < a_n; ++a)
            if (eq[at(a_ns, a)] == -2) eq[at(a_ns, a)] = -3;
    a_held.assign(size, 0.0);
    PointEvaluator ev(a_s);
    static const double corner[3][2] = {{0, 0}, {1, 0}, {0, 1}};
    for (int ei = 0; ei < int(mesh.edges.size()); ++ei) {
        const Mesh::Edge& me = mesh.edges[std::size_t(ei)];
        if (me.boundary < 0) continue;
        const Conditions& c = a_bc[std::size_t(me.boundary)];
        bool any = c.V.isValid();
        for (const Expression& x : c.c) any = any || x.isValid();
        if (!any) continue;
        int tri = -1;
        for (int side : {me.left, me.right})
            if (side >= 0 && f.domains[std::size_t(mesh.domain[std::size_t(side)])]) {
                tri = side;
                break;
            }
        if (tri < 0) continue;
        const std::array<int, 3> dofs = sp.edgeDofs(ei);
        const int* td = sp.dofs(tri);
        for (int k = 0; k < 2; ++k) {
            const int a = dofs[std::size_t(k)];
            int ci = -1;
            for (int i = 0; i < 3; ++i)
                if (td[i] == a) ci = i;
            if (a < 0 || ci < 0) continue;
            ev.moveTo(tri, corner[ci][0], corner[ci][1]);
            for (int s = 0; s < a_ns; ++s)
                if (c.c[std::size_t(s)].isValid()) {
                    const double v = ev.eval(c.c[std::size_t(s)]);
                    eq[at(s, a)] = -3;
                    a_held[at(s, a)] = std::isfinite(v) ? std::max(v, 0.0) : 0.0;
                }
            if (a_solvedV && c.V.isValid()) {
                const double v = ev.eval(c.V);
                eq[at(a_ns, a)] = -3;
                a_held[at(a_ns, a)] = std::isfinite(v) ? v : 0.0;
            }
        }
    }
    // The potential given: its expression at each node.
    if (!a_solvedV)
        for (const Element& e : a_elements)
            for (int i = 0; i < 3; ++i) {
                ev.moveTo(e.t, corner[i][0], corner[i][1]);
                const double v = ev.eval(a_Vgiven);
                a_held[at(a_ns, e.v[i])] = std::isfinite(v) ? v : 0.0;
            }
    int neq = 0;
    for (int& q : eq)
        if (q == -2) q = neq++;
    if (!a_patternReady || eq != a_eq) {
        a_eq = eq;
        a_neq = neq;
        a_system.setPattern(a_neq, [&](const std::function<void(const int*, int)>& element) {
            int local[3 * 32];
            for (const Element& e : a_elements) {
                int count = 0;
                for (int i = 0; i < 3; ++i)
                    for (int c = 0; c <= a_ns && count < 3 * 32; ++c) local[count++] = a_eq[at(c, e.v[i])];
                element(local, count);
            }
        });
        a_patternReady = true;
    }
    if (a_neq == 0) {
        *error = tr("%1: nothing to solve - every value is held").arg(a_node->name());
        return false;
    }
    for (std::size_t k = 0; k < size; ++k)
        if (a_eq[k] == -3) f.values[k] = a_held[k];
        else if (!std::isfinite(f.values[k])) f.values[k] = 0;
    // Newton's steps: a potential's change over VT taken by its logarithm
    // beyond one, a concentration's fall below half of it geometrically -
    // each kept positive, the step near its end Newton's own.
    const double vt = VT();
    const double mass = o.mass > 0 && o.history ? o.mass : 0.0;
    const int iterations = std::max(1, o.maxIterations);
    std::vector<double> cmax(std::size_t(a_ns), 0.0);
    for (int s = 0; s < a_ns; ++s)
        for (int a = 0; a < a_n; ++a) cmax[std::size_t(s)] = std::max(cmax[std::size_t(s)], std::abs(f.values[at(s, a)]));
    a_converged = false;
    int steps = 0;
    for (int it = 0; it < iterations; ++it) {
        Eigen::VectorXd F;
        assemble(mass, o.history, F, &a_system);
        if (!F.allFinite()) {
            *error = tr("%1: its equations are not finite (a coefficient, or a concentration run away)").arg(a_node->name());
            return false;
        }
        if (!a_system.factorize(false, o.solver, o.tolerance, a_node->name(), &a_s.log, error)) return false;
        Eigen::VectorXd delta;
        if (!a_system.solve(-F, delta, a_node->name(), error)) return false;
        if (!delta.allFinite()) {
            *error = tr("%1: Newton's step is not finite").arg(a_node->name());
            return false;
        }
        double worst = 0;
        for (std::size_t k = 0; k < size; ++k) {
            const int q = a_eq[k];
            if (q < 0) continue;
            const int c = int(k / std::size_t(a_n));
            double d = delta[q];
            double& x = f.values[k];
            if (c == a_ns) {
                if (std::abs(d) > vt) d = std::copysign(vt * (1 + std::log(std::abs(d) / vt)), d);
                worst = std::max(worst, std::abs(d) / (vt + 1e-300));
                x += d;
            } else {
                const double scale = std::max(std::abs(x), 1e-9 * std::max(cmax[std::size_t(c)], 1e-30));
                worst = std::max(worst, std::abs(d) / scale);
                x = x + d >= 0.5 * x ? x + d : x * std::exp(std::max(d / std::max(x, 1e-300), -50.0));
                if (!(x >= 0)) x = 0;
            }
        }
        steps = it + 1;
        if (worst <= std::max(o.tolerance, 1e-12)) {
            a_converged = true;
            break;
        }
    }
    if (!a_converged) {
        *error = tr("%1: Newton's method did not converge in %2 steps%3")
                     .arg(a_node->name())
                     .arg(iterations)
                     .arg(mass > 0 ? tr(" at t = %1").arg(formatQuantity(a_s.time(), Dim::of(0, 0, 1))) : QString());
        return false;
    }
    if (mass == 0) a_s.log << tr("%1: Newton converged in %2 steps").arg(a_node->name()).arg(steps);
    f.solved = true;
    // Its amounts and charge.
    a_amount.assign(std::size_t(a_ns), 0.0);
    a_charge = 0;
    for (const Element& e : a_elements) {
        const Medium& md = a_media[std::size_t(e.dom)];
        for (int i = 0; i < 3; ++i)
            for (int s = 0; s < a_ns; ++s) {
                const double n = e.m[i] * f.values[at(s, e.v[i])];
                a_amount[std::size_t(s)] += n;
                a_charge += Faraday * md.z[std::size_t(s)] * n;
            }
    }
    return true;
}

// ------------------------------------------------------------------ Globals

void NernstPlanckProblem::setGlobals()
{
    const QString p = field().tag + QLatin1Char('.');
    // (Of the field as it is: an implicit midpoint step's end moved it.)
    const Field& f = field();
    if (f.values.size() == std::size_t(a_ns + 1) * std::size_t(a_n)) {
        a_amount.assign(std::size_t(a_ns), 0.0);
        a_charge = 0;
        for (const Element& e : a_elements) {
            const Medium& md = a_media[std::size_t(e.dom)];
            for (int i = 0; i < 3; ++i)
                for (int s = 0; s < a_ns; ++s) {
                    const double n = e.m[i] * f.values[at(s, e.v[i])];
                    a_amount[std::size_t(s)] += n;
                    a_charge += Faraday * md.z[std::size_t(s)] * n;
                }
        }
    }
    for (int s = 0; s < a_ns && s < int(a_amount.size()); ++s)
        a_s.setGlobal(p + QStringLiteral("N_") + a_names[s], a_amount[std::size_t(s)], Dim::of(0, 0, 0, 0, 0, 1),
                      tr("species %1's amount (over the thickness; all round the axis)").arg(a_names[s]));
    a_s.setGlobal(p + QStringLiteral("Q"), a_charge, Dim::of(0, 0, 1, 1), tr("the species' charge, F Σ z N (the fixed charge not in it)"));
    a_s.setGlobal(p + QStringLiteral("VT"), VT(), Dim::voltage(), tr("the thermal voltage RT/F"));
}

} // namespace

QStringList nernstPlanckSpecies(const Node& physics, QStringList* refused)
{
    QStringList out;
    // (The physics' own variables and globals: a species named so would
    // hide one, or one of another species' - np.Jx_a, np.N_a.)
    static const QStringList reserved{QStringLiteral("V"),  QStringLiteral("Ex"), QStringLiteral("Ey"),    QStringLiteral("normE"),
                                      QStringLiteral("rho"), QStringLiteral("Ix"), QStringLiteral("Iy"),    QStringLiteral("normI"),
                                      QStringLiteral("Q"),   QStringLiteral("VT"), QStringLiteral("epsr")};
    static const QStringList prefixes{QStringLiteral("Jx_"), QStringLiteral("Jy_"), QStringLiteral("normJ_"), QStringLiteral("N_")};
    static const QRegularExpression name(QStringLiteral("^[A-Za-z][A-Za-z0-9_]*$"));
    for (const QString& n : physics.text(QStringLiteral("species")).split(QRegularExpression(QStringLiteral("[,; ]+")), Qt::SkipEmptyParts)) {
        QString why;
        if (!name.match(n).hasMatch()) why = tr("%1 is not a name (a letter, then letters, digits or '_')").arg(n);
        else if (out.contains(n)) why = tr("%1 is named twice").arg(n);
        else if (reserved.contains(n)) why = tr("%1 is the physics' own variable's name").arg(n);
        else
            for (const QString& p : prefixes)
                if (n.startsWith(p)) why = tr("%1 begins as the physics' own variables' names do (%2)").arg(n, p);
        if (why.isEmpty()) out << n;
        else if (refused) *refused << why;
    }
    if (out.isEmpty()) out << QStringLiteral("c");
    return out;
}

std::unique_ptr<Problem> makeNernstPlanckProblem(Solution& solution, int field)
{
    return std::make_unique<NernstPlanckProblem>(solution, field);
}

} // namespace qucs_s::fem::detail
