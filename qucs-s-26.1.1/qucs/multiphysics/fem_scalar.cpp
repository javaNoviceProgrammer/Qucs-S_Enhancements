/*
 * fem_scalar.cpp - the scalar physics: electrostatics, electric currents,
 *                  heat transfer and the transport of diluted species, each
 *                  -∇·(c ∇u) = f (heat in time: ρCp ∂T/∂t too, a
 *                  species ∂c/∂t; a thermoelectric's Seebeck current and
 *                  Peltier heat a flux of the other), solved for an
 *                  increment of its field -
 *                  once when it is linear, by Newton's method when it reads
 *                  its own field
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_problem.h"

#include "fem_materials.h"

#include <Eigen/Dense>
#include <Eigen/SparseCholesky>
#include <array>
#include <queue>

#include <QCoreApplication>

#include <algorithm>
#include <cmath>

namespace qucs_s::fem::detail {

namespace {

/// What a boundary has: a condition of its own (the last feature's), and
/// the fluxes features add.
struct Condition {
    enum Kind { None, Dirichlet, Group };
    Kind kind = None;
    int feature = -1;      // its order among the physics' features
    Expression value;      // Dirichlet: the value
    int group = -1;        // a terminal's or floating potential's
    int terminal = -1;     // the terminal it is (voltage too)
};

struct Natural {
    Expression g;          // inward flux
    Expression q;          // q u: a Robin term (invalid: none)
    bool made = true;      // g is heat (charge) made there, not exchanged (h Text)
    /// On a turbulent flow's wall (its wall function's coefficient hw): 1
    /// its q in series with hw (g, q times hw/(q + hw)); 2 a temperature g
    /// held beyond it (q hw, g hw g).
    int wall = 0;
};

struct TerminalDef {
    QString name;
    bool floating = false; // a group of one potential
    Expression value;      // V0, or the charge (current) fed
};

class ScalarProblem : public Problem
{
public:
    ScalarProblem(Solution& solution, int field, bool vacuum = false) : Problem(solution, field), a_vacuum(vacuum) {}

    bool setup(QString* error) override;
    void initialize() override;
    bool solve(const SolveOptions& options, QString* error) override;
    void setGlobals() override;
    bool hasMass() const override { return a_heat || a_species || a_displacement; }
    /// Currents with their displacement current start from the solution at
    /// rest (their potential no initial value of its own).
    bool solvedAtRestFirst() const override { return a_displacement; }
    /// Currents with their displacement current: -∇·((σ + jωε) ∇V) = 0.
    bool harmonic() const override { return a_displacement; }
    /// (Currents in time: their potential alone measured, not its rate.)
    std::size_t steppedValues() const override { return a_displacement ? std::size_t(own().space->size()) : std::size_t(-1); }
    bool converged() const override { return a_converged; }
    /// Terminals \a names at 1 V in turn: the charges and (not in vacuum)
    /// the dielectrics' loss integrals (terminalMatrices).
    bool terminalMatrices(const QStringList& names, TerminalMatrices* out, QString* error);
    /// Electrostatics solved with a piezoelectric solid in the frequency
    /// domain (the solid's system): its equations, and its field back.
    bool block(Block* out, QString* error) override;
    void takeSolved(const std::vector<std::complex<double>>& value, const std::vector<std::complex<double>>& reaction, double w) override;

private:
    bool a_converged = true;
    /// K, F, (mass) M and (jacobian) the rest of Newton's matrix, at the
    /// field as it is; \a mass the step's coefficient of M (0: none).
    void elementMatrices(bool jacobian, double mass, const std::vector<double>* history);
    bool buildEquations(QString* error);
    /// The values of the Dirichlet degrees of freedom at the solution's time.
    void dirichletValues();
    void assemble(bool jacobian, double mass);
    /// What is left of the equations at \a u, by equation: F (+ M history)
    /// - (K + mass M) u, the charges fed into floating groups.
    Eigen::VectorXd residual(const std::vector<double>& u, bool withSources, double mass, const std::vector<double>* history) const;
    /// K u - F at each degree of freedom (what flows out of a fixed one); a
    /// step in time's M (\a mass u - \a history) too.
    std::vector<double> reactions(const std::vector<double>& u, bool withSources, double mass = 0, const std::vector<double>* history = nullptr) const;
    /// Currents with their displacement current in the frequency domain:
    /// (K + jωM) V = F, M = ∫ ε ∇Ni·∇Nj; the terminals' currents, and each
    /// voltage terminal at 1 V in turn (\a o.sweep): the admittance matrix.
    bool solveHarmonic(const SolveOptions& o, QString* error);
    bool sweepTerminals(const QString& solver, double tolerance, QString* error);
    /// Its values \a u (by degree of freedom) as the field's - an
    /// electrostatics' imaginary part after them, nought at rest.
    void store(const std::vector<double>& u);
    /// An electrostatics whose gap a solid moves (a_mover): where its mesh
    /// goes (the field's moved) - the solid's displacement on the solid,
    /// the air between stretched to follow; false, and why, where the air
    /// turned inside out (the gap closed).
    bool moveMesh(QString* error);
    /// A Thermoelectric Effect's Seebeck coefficient on domain \a d, in the
    /// model's axes (xx, xy, yx, yy): as given on \a feature, or its
    /// material's \a m (a crystal's turned); false (said) where it is not.
    bool seebeckTexts(const Node& feature, const Node* m, int d, QString out[2][2]);

    bool a_vacuum;
    bool a_es = false, a_ec = false, a_heat = false;
    /// Currents with their displacement current, ε ∂E/∂t (the physics'
    /// choice): M = ∫ ε ∇Ni·∇Nj, their capacity εr.
    bool a_displacement = false;
    double a_harmonicW = 0;                   // (currents) solved at this angular frequency (0: not)
    bool a_zeroFrequency = false;             // (currents) a Frequency Domain step's 0 Hz, solved at rest
    std::vector<double> a_Kd;                 // (currents at rest) the dielectrics' part of K, by element
    double a_builtMass = -1;                  // the mass coefficient the element matrices were made with (-1: the frequency domain's)
    /// A transport of diluted species: heat transfer's equation of c, its
    /// capacity 1, its conductivity D, a flow's eddies' µt/(ρ Sct) - the
    /// thermal law of the wall's Prandtl number its Schmidt number ν/D.
    bool a_species = false;
    bool a_symmetric = true;                  // its coefficient's tensor (a Hall effect's is not)
    bool a_polarized = false;                 // a piezoelectric solid's polarization (es)
    bool a_unpolarized = false;               // its element matrices without it (a coupled solve's)
    double a_coupledW = 0;                    // solved with a solid at this angular frequency (0: on its own)
    int a_mover = -1;                         // the solid whose Electrostatic Force moves its gap (its field), -1 none
    bool a_heldSaid = false;                  // its dielectrics held (moved) said in the log
    /// A heat transfer's thermoelectric effect, by domain: the currents
    /// whose current carries its heat (-1: none), the Seebeck coefficient
    /// (xx, xy, yx, yy), and whether the current's Joule heat is made here.
    struct Thermo {
        int currents = -1;
        Expression S[4];
        bool joule = false;
    };
    std::vector<Thermo> a_thermo;             // (heat) by domain
    std::vector<double> a_heldT;              // (heat) T as its currents' were last solved with: their J held
    bool a_seebeck = false;                   // (currents) a Seebeck current, -σ S ∇T, on some domain
    std::vector<double> a_Fs;                 // (currents) its part of F, by element: for the power J·E
    double a_scale = 1;                       // eps0 for electrostatics
    std::vector<Condition> a_conditions;      // by boundary
    std::vector<std::vector<Natural>> a_natural;   // by boundary
    std::vector<TerminalDef> a_terminals;
    std::vector<Expression> a_init;           // by domain: the initial value (heat)
    /// By domain: a fluid's velocity, the heat it carries (heat's Fluid;
    /// invalid: none).
    std::vector<std::pair<Expression, Expression>> a_velocity;
    /// By domain: a turbulent flow's (k-ε's) part of a fluid's conduction,
    /// its eddies' Cp µt/Prt (flow -1: laminar). Its walls' by the thermal
    /// law of the wall (Natural::wall).
    struct Eddies {
        int flow = -1;
        Expression kt;   // Cp µt/Prt (its coefficient kt too)
    };
    std::vector<Eddies> a_eddies;
    /// Its eddies' conduction added to \a cv (xx, xy, yx, yy) at \a ev's
    /// point.
    void eddyConduction(const Eddies& eddies, PointEvaluator& ev, double cv[4]) const;

    double a_totalSource = 0;
    double a_energy = 0;
    double a_sink = NaN;

    // The equations.
    std::vector<int> a_eq;                    // by dof: its equation, -1 none, -3 Dirichlet
    std::vector<double> a_dirichlet;          // by dof
    std::vector<int> a_dirichletBoundary;     // by dof: the boundary whose value it takes
    std::vector<int> a_dofTerminal;           // by dof: a Dirichlet or group dof's terminal
    int a_neq = 0;
    std::vector<int> a_groupEq;               // by terminal (floating): its equation
    std::vector<double> a_K, a_M, a_J, a_F;   // element matrices (and the Jacobian's other part), by element
    struct EdgeTerm {
        int edge;
        double K[9], J[9], F[3];
        double made = 0;   // what its sources make (not a film's exchange)
        std::array<int, 3> dofs{};   // its dofs (edgeDofsOf)
    };
    std::vector<EdgeTerm> a_edges;
    /// A turbulent flow's wall with a solid beyond it (in this heat
    /// transfer): its fluid's nodes there twins of the solid's, the two
    /// tied by the wall function's hw - ∫ hw (Ts - Tf)(vs - vf).
    struct Interface {
        int edge, solid, fluid;   // the edge, its solid's and fluid's triangles
    };
    std::vector<Interface> a_interfaces;
    struct Tie {
        std::array<int, 6> dofs{};   // the solid's ne, then the fluid's ne
        double K[9];                 // ∫ hw N_i N_j
    };
    std::vector<Tie> a_ties;
    /// Its entry (i, j) over the solid's then the fluid's \a ne dofs.
    static double tieEntry(const Tie& tie, int ne, int i, int j)
    {
        const double v = tie.K[(i % ne) * 3 + j % ne];
        return (i < ne) == (j < ne) ? v : -v;
    }
    std::vector<std::vector<double>> a_Yim;   // (currents) the admittance matrix's imaginary part (its real part the field's matrix)
    std::vector<int> a_dofs;     // by triangle and its element's dof: its dof, a twin's from the space's size on (empty: none)
    std::vector<int> a_twinOf;   // by twin: the space's dof it twins
    const Field& own() const { return a_s.fields()[std::size_t(a_fi)]; }
    int dofCount() const { return own().space->size() + int(a_twinOf.size()); }
    const int* dofsOf(int t) const
    {
        return a_dofs.empty() ? own().space->dofs(t) : &a_dofs[std::size_t(t) * std::size_t(own().space->perElement())];
    }
    /// Edge \a e's dofs as triangle \a tri has them (a twin's on its
    /// fluid's side).
    std::array<int, 3> edgeDofsOf(int e, int tri) const
    {
        const Space& sp = *own().space;
        std::array<int, 3> d = sp.edgeDofs(e);
        if (a_dofs.empty() || tri < 0) return d;
        const int* own = sp.dofs(tri);
        for (int& x : d)
            for (int i = 0; i < sp.perElement(); ++i)
                if (x >= 0 && own[i] == x) {
                    x = a_dofs[std::size_t(tri) * std::size_t(sp.perElement()) + std::size_t(i)];
                    break;
                }
        return d;
    }
    /// The space's dof of \a dof (a twin's, the one it twins).
    int spaceDof(int dof) const
    {
        const int n = own().space->size();
        return dof < n ? dof : a_twinOf[std::size_t(dof - n)];
    }
    /// Edge \a e's triangle on this physics: its first side's - a solid's
    /// against a turbulent flow's wall (its own temperature the wall's).
    int sideOf(int e) const
    {
        const Mesh::Edge& me = a_s.mesh().edges[std::size_t(e)];
        int found = -1;
        for (int side : {me.left, me.right}) {
            if (side < 0) continue;
            const int dom = a_s.mesh().domain[std::size_t(side)];
            if (!own().domains[std::size_t(dom)]) continue;
            const bool turbulent = !a_eddies.empty() && a_eddies[std::size_t(dom)].flow >= 0;
            if (found < 0 || !turbulent) found = side;
            if (!turbulent) break;
        }
        return found;
    }
    LinearSystem a_system;
    bool a_patternReady = false;
    // What the factorization is of: none yet, K + mass M (+ J).
    bool a_factorized = false;
    double a_factorMass = -1;
    bool a_factorJacobian = false;
    bool a_matrixVaries = true;               // a coefficient reads a field or t
    bool a_sourcesVary = true;                // a source, a flux reads a field or t
};

// ------------------------------------------------------------------ Setup

bool ScalarProblem::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field& f = field();
    const Model& model = a_s.model();
    const Topology& topo = a_s.topology();
    const Mesh& mesh = a_s.mesh();
    const QString type = a_node->type;
    a_es = type == QLatin1String("electrostatics");
    a_ec = type == QLatin1String("currents");
    a_displacement = a_ec && a_node->flag(QStringLiteral("displacement"));
    a_harmonicW = 0;
    a_heat = type == QLatin1String("heat");
    a_species = type == QLatin1String("species");
    a_scale = a_es ? Eps0 : 1.0;
    QString why;
    // Its domains.
    const QVector<int> domains = resolveSelection(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    f.domains.assign(topo.domains.size(), 0);
    for (int d : domains) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    const std::vector<const Node*> material = materials();
    // The domain features: the model's (last wins), the sources (they add).
    const QString modelFeature = a_es        ? QStringLiteral("electrostatics/charge")
                                 : a_ec      ? QStringLiteral("currents/conservation")
                                 : a_species ? QStringLiteral("species/transport")
                                             : QStringLiteral("heat/solid");
    const QString property = a_es ? QStringLiteral("epsilonr") : a_ec ? QStringLiteral("sigma") : a_species ? QStringLiteral("D") : QStringLiteral("k");
    const QString propertyName = a_es        ? tr("relative permittivity")
                                 : a_ec      ? tr("electrical conductivity")
                                 : a_species ? tr("diffusion coefficient")
                                             : tr("thermal conductivity");
    std::vector<const Node*> modelOf(topo.domains.size(), nullptr);
    // (A currents' Thermoelectric Effect, by domain - the last; a heat's
    // domains given a heat source of a current's Joule heat.)
    std::vector<const Node*> thermoOf(topo.domains.size(), nullptr);
    std::vector<char> jouleSource(topo.domains.size(), 0);
    std::vector<std::array<QString, 4>> sigmaText(topo.domains.size());   // (currents) σ's, xx, xy, yx, yy
    Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    coef.c.assign(topo.domains.size(), Expression());
    coef.sources.assign(topo.domains.size(), {});
    coef.sourceScale.assign(topo.domains.size(), 1.0);
    coef.capacity.assign(topo.domains.size(), Expression());
    coef.named.clear();
    a_conditions.assign(topo.boundaries.size(), Condition());
    a_natural.assign(topo.boundaries.size(), {});
    a_terminals.clear();
    a_init.assign(topo.domains.size(), Expression());
    a_velocity.assign(topo.domains.size(), {});
    a_eddies.assign(topo.domains.size(), Eddies());
    // The volume of each domain (m³; about the axis, round it), for a total
    // power spread over some.
    std::vector<double> volume(topo.domains.size(), 0);
    {
        const Space& sp = *f.space;
        const TriangleRule& rule = triangleRule(2);
        for (int t = 0; t < sp.elements(); ++t)
            for (const auto& q : rule.points) {
                const Space::Map m = sp.map(t, q[0], q[1]);
                volume[std::size_t(mesh.domain[std::size_t(t)])] += q[2] * std::abs(m.det) * a_s.weight(m.x);
            }
    }
    int order = 0;
    for (const Node& feature : a_node->children) {
        ++order;
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        if (k->selection == Level::Domain) {
            if (feature.type == modelFeature || (a_heat && feature.type == QLatin1String("heat/fluid"))) {
                for (int d : picked) modelOf[std::size_t(d)] = &feature;
                continue;
            }
            if (feature.type == QLatin1String("currents/thermoelectric")) {
                for (int d : picked) thermoOf[std::size_t(d)] = &feature;
                continue;
            }
            if (feature.type == QLatin1String("heat/init") || feature.type == QLatin1String("species/init")) {
                const QString key = a_species ? QStringLiteral("c0") : QStringLiteral("T0");
                const Expression e = compile(feature.text(key), feature, key, false);
                for (int d : picked) a_init[std::size_t(d)] = e;
                continue;
            }
            // A source.
            Expression e;
            double scale = 1;
            if (feature.type == QLatin1String("heat/source") && feature.text(QStringLiteral("kind")) == QLatin1String("power")) {
                const std::optional<double> p = evaluateConstant(feature.text(QStringLiteral("P0")), a_s.parameters().scope, Dim::power(), &why);
                if (!p) {
                    problem(tr("%1: %2").arg(feature.name(), why));
                    continue;
                }
                double total = 0;
                for (int d : picked)
                    if (f.domains[std::size_t(d)]) total += volume[std::size_t(d)];
                if (total <= 0) continue;
                e = Expression::compile(QStringLiteral("1"), a_s.pointScope());
                scale = *p / total;
            } else {
                const QString key = a_es ? QStringLiteral("rho") : a_ec ? QStringLiteral("Qj") : a_species ? QStringLiteral("R") : QStringLiteral("Q0");
                e = compile(feature.text(key), feature, key);
                if (a_heat && feature.text(key).contains(QLatin1String(".Qrh")))
                    for (int d : picked) jouleSource[std::size_t(d)] = 1;
            }
            if (!e.isValid()) continue;
            for (int d : picked) {
                if (!f.domains[std::size_t(d)]) continue;
                coef.sources[std::size_t(d)].push_back(e);
                coef.sourceScale[std::size_t(d)] = scale;   // (one total power a domain)
            }
            continue;
        }
        if (k->selection != Level::Boundary) continue;
        // Boundary features: those with a condition of their own (last wins),
        // and fluxes (they add).
        const QString t = feature.type;
        const bool exclusive = t.endsWith(QLatin1String("/zerocharge")) || t.endsWith(QLatin1String("/insulation"))
                               || t.endsWith(QLatin1String("/ground")) || t.endsWith(QLatin1String("/potential"))
                               || t.endsWith(QLatin1String("/terminal")) || t.endsWith(QLatin1String("/floating"))
                               || t == QLatin1String("heat/temperature") || t == QLatin1String("species/noflux")
                               || t == QLatin1String("species/concentration");
        if (exclusive) {
            Condition c;
            c.feature = order;
            if (t.endsWith(QLatin1String("/ground"))) {
                c.kind = Condition::Dirichlet;
                c.value = Expression::compile(QStringLiteral("0"), a_s.pointScope());
            } else if (t.endsWith(QLatin1String("/potential"))) {
                c.kind = Condition::Dirichlet;
                c.value = compile(feature.text(QStringLiteral("V0")), feature, QStringLiteral("V0"), false);
            } else if (t == QLatin1String("species/concentration")) {
                c.kind = Condition::Dirichlet;
                c.value = compile(feature.text(QStringLiteral("c0")), feature, QStringLiteral("c0"), false);
            } else if (t == QLatin1String("heat/temperature")) {
                c.kind = Condition::Dirichlet;
                c.value = compile(feature.text(QStringLiteral("T0")), feature, QStringLiteral("T0"), false);
                if (c.value.isConstant()) a_sink = std::isnan(a_sink) ? c.value.constant() : std::min(a_sink, c.value.constant());
            } else if (t.endsWith(QLatin1String("/terminal")) || t.endsWith(QLatin1String("/floating"))) {
                TerminalDef term;
                term.name = t.endsWith(QLatin1String("/terminal")) ? feature.text(QStringLiteral("name")) : feature.name();
                term.floating = t.endsWith(QLatin1String("/floating"))
                                || (t == QLatin1String("currents/terminal") && feature.text(QStringLiteral("drive")) == QLatin1String("current"));
                const QString key = !term.floating ? QStringLiteral("V0") : a_es ? QStringLiteral("Q0") : QStringLiteral("I0");
                term.value = compile(feature.text(key), feature, key, false);
                if (term.value.isValid() && !term.value.isConstant() && term.floating)
                    problem(tr("%1 of %2 must be a constant").arg(key, feature.name()));
                c.terminal = int(a_terminals.size());
                if (term.floating) {
                    c.kind = Condition::Group;
                    c.group = c.terminal;
                } else {
                    c.kind = Condition::Dirichlet;
                    c.value = term.value;
                }
                a_terminals.push_back(term);
            }
            for (int b : picked) a_conditions[std::size_t(b)] = c;
            continue;
        }
        Natural n;
        if (t == QLatin1String("electrostatics/surfacecharge")) n.g = compile(feature.text(QStringLiteral("rhos")), feature, QStringLiteral("rhos"));
        else if (t == QLatin1String("currents/normalcurrent")) n.g = compile(feature.text(QStringLiteral("Jn")), feature, QStringLiteral("Jn"));
        else if (t == QLatin1String("heat/linesource")) n.g = compile(feature.text(QStringLiteral("Qb")), feature, QStringLiteral("Qb"));
        else if (t == QLatin1String("species/flux")) {
            if (feature.text(QStringLiteral("kind")) == QLatin1String("masstransfer")) {
                const Expression kc = compile(feature.text(QStringLiteral("kc")), feature, QStringLiteral("kc"));
                const Expression cb = compile(feature.text(QStringLiteral("cb")), feature, QStringLiteral("cb"));
                if (!kc.isValid() || !cb.isValid()) continue;
                n.q = kc;
                n.made = false;
                n.g = Expression::compile(QStringLiteral("(") + feature.text(QStringLiteral("kc")) + QStringLiteral(")*(")
                                              + feature.text(QStringLiteral("cb")) + QLatin1Char(')'),
                                          a_s.pointScope());
            } else
                n.g = compile(feature.text(QStringLiteral("N0")), feature, QStringLiteral("N0"));
        } else if (t == QLatin1String("heat/flux")) {
            if (feature.text(QStringLiteral("kind")) == QLatin1String("general")) {
                n.g = compile(feature.text(QStringLiteral("q0")), feature, QStringLiteral("q0"));
            } else {
                const Expression h = compile(feature.text(QStringLiteral("h")), feature, QStringLiteral("h"));
                const Expression text = compile(feature.text(QStringLiteral("Text")), feature, QStringLiteral("Text"));
                if (!h.isValid() || !text.isValid()) continue;
                n.q = h;
                n.made = false;
                n.g = Expression::compile(QStringLiteral("(") + feature.text(QStringLiteral("h")) + QStringLiteral(")*(")
                                              + feature.text(QStringLiteral("Text")) + QLatin1Char(')'),
                                          a_s.pointScope());
                if (text.isConstant()) a_sink = std::isnan(a_sink) ? text.constant() : std::min(a_sink, text.constant());
            }
        } else if (t == QLatin1String("heat/radiation")) {
            // εσ(Tamb⁴ - T⁴) = h_r (Tamb - T), h_r = εσ(Tamb² + T²)(Tamb + T):
            // a film of h_r (of T itself).
            const Expression eps = compile(feature.text(QStringLiteral("epsilon")), feature, QStringLiteral("epsilon"));
            const Expression amb = compile(feature.text(QStringLiteral("Tamb")), feature, QStringLiteral("Tamb"));
            if (!eps.isValid() || !amb.isValid()) continue;
            const QString T = f.tag + QStringLiteral(".T");
            const QString e = QStringLiteral("(") + feature.text(QStringLiteral("epsilon")) + QLatin1Char(')');
            const QString a = QStringLiteral("(") + feature.text(QStringLiteral("Tamb")) + QLatin1Char(')');
            const QString hr = QStringLiteral("%1*sigma_const*(%2^2+%3^2)*(%2+%3)").arg(e, a, T);
            n.q = Expression::compile(hr, a_s.pointScope());
            n.g = Expression::compile(QStringLiteral("(%1)*%2").arg(hr, a), a_s.pointScope());
            if (!n.q.isValid() || !n.g.isValid()) {
                problem(tr("%1: %2").arg(feature.name(), n.q.isValid() ? n.g.error() : n.q.error()));
                continue;
            }
            a_reads.insert(a_fi);
            n.made = false;
            if (amb.isConstant()) a_sink = std::isnan(a_sink) ? amb.constant() : std::min(a_sink, amb.constant());
        } else {
            continue;
        }
        if (!n.g.isValid() && !n.q.isValid()) continue;
        for (int b : picked) a_natural[std::size_t(b)].push_back(n);
    }
    // Each domain's coefficient: its feature's own, or its material's - one,
    // or a tensor in the plane (xx, xy, yx, yy: the model's axes, a
    // material's turned by its orientation).
    const QString prefix = a_es ? QStringLiteral("eps") : a_ec ? QStringLiteral("sigma") : a_species ? QStringLiteral("D") : QStringLiteral("k");
    const char* parts[4] = {"xx", "xy", "yx", "yy"};
    for (const char* part : parts) coef.named[QStringLiteral("c") + QString::fromLatin1(part)].assign(topo.domains.size(), Expression());
    if (a_es)
        for (const char* part : parts) {
            coef.named[QStringLiteral("epsim") + QString::fromLatin1(part)].assign(topo.domains.size(), Expression());
            coef.named[QStringLiteral("sigma") + QString::fromLatin1(part)].assign(topo.domains.size(), Expression());
        }
    a_symmetric = true;
    for (int d = 0; d < int(topo.domains.size()); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        const Node* feat = modelOf[std::size_t(d)];
        if (!feat) {
            problem(tr("domain %1 has no %2 feature").arg(d + 1).arg(modelFeature.section(QLatin1Char('/'), 1)));
            continue;
        }
        // (A species' D its own feature's: a material holds none.)
        const bool user = a_species || feat->text(QStringLiteral("source")) == QLatin1String("user");
        const Node* m = material[std::size_t(d)];
        const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
        QString ct[2][2];
        QString keys[2][2] = {{property, property}, {property, property}};
        const Node* where = feat;
        if (a_vacuum) {
            ct[0][0] = ct[1][1] = QStringLiteral("1");
            ct[0][1] = ct[1][0] = QStringLiteral("0");
        } else if (user) {
            const QString aniso = feat->text(QStringLiteral("anisotropy"));
            if (aniso == QLatin1String("diagonal") || aniso == QLatin1String("symmetric")) {
                for (int i = 0; i < 2; ++i)
                    for (int j = 0; j < 2; ++j) {
                        const QString key = prefix + (i == j ? (i == 0 ? QStringLiteral("xx") : QStringLiteral("yy")) : QStringLiteral("xy"));
                        keys[i][j] = key;
                        ct[i][j] = i == j || aniso == QLatin1String("symmetric") ? feat->text(key) : QStringLiteral("0");
                    }
            } else {
                ct[0][0] = ct[1][1] = feat->text(property);
                ct[0][1] = ct[1][0] = QStringLiteral("0");
            }
        } else if (!m) {
            problem(tr("domain %1 (%2) has no material: its %3 is needed").arg(d + 1).arg(object, propertyName));
            continue;
        } else {
            where = m;
            const std::optional<TensorText> t = materialTensor(*m, property);
            if (!t) {
                if (materialText(*m, property, &a_s.parameters().scope).trimmed().isEmpty())
                    problem(tr("domain %1 (%2): its material, %3, has no %4").arg(d + 1).arg(object, m->name(), propertyName));
                continue;
            }
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) ct[i][j] = t->c[i][j];
        }
        bool bad = false;
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                if (ct[i][j].trimmed().isEmpty()) {
                    problem(tr("domain %1 (%2): its %3 is not given").arg(d + 1).arg(object, propertyName));
                    bad = true;
                }
            }
        if (bad) continue;
        sigmaText[std::size_t(d)] = {ct[0][0], ct[0][1], ct[1][0], ct[1][1]};
        Expression e[2][2];
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                e[i][j] = i != j && ct[i][j] == QLatin1String("0") ? Expression::compile(QStringLiteral("0"), a_s.pointScope())
                                                                    : compile(ct[i][j], *where, keys[i][j]);
                coef.named[QStringLiteral("c") + QString::fromLatin1(parts[2 * i + j])][std::size_t(d)] = e[i][j];
            }
        for (int i = 0; i < 2; ++i)
            if (e[i][i].isValid() && e[i][i].isConstant() && !(e[i][i].constant() > 0) && !(a_es && e[i][i].constant() != 0)
                && !(a_displacement && e[i][i].constant() == 0))
                problem(tr("domain %1: its %2 must be more than 0").arg(d + 1).arg(propertyName));
        if (ct[0][1] != ct[1][0]) a_symmetric = false;
        // (One value where it is isotropic, the mean of xx and yy where not:
        // es.epsr, ht.k.)
        const bool isotropic = ct[0][0] == ct[1][1] && ct[0][1] == QLatin1String("0") && ct[1][0] == QLatin1String("0");
        coef.c[std::size_t(d)] = isotropic ? e[0][0]
                                           : Expression::compile(QStringLiteral("((%1) + (%2))/2").arg(ct[0][0], ct[1][1]), a_s.pointScope());
        if (a_es && !a_vacuum) {
            // A dielectric's losses, for a line's conductance per metre: its
            // loss tangent and its conductivity (none given: none) - their
            // means, and tensors in the plane: εr tan δ (along the
            // crystal's axes where tan δ is three: εr's along them too), σ.
            for (const QString& key : {QStringLiteral("tand"), QStringLiteral("sigma")}) {
                const QString t = user ? QString() : (m ? materialProperty(*m, key, &a_s.parameters().scope) : QString());
                std::vector<Expression>& list = coef.named[key];
                list.resize(topo.domains.size());
                if (!t.trimmed().isEmpty()) list[std::size_t(d)] = compile(t, *m, key);
            }
            QString im[2][2], sg[2][2];
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) im[i][j] = sg[i][j] = QStringLiteral("0");
            if (!user && m) {
                const QString tand = materialText(*m, QStringLiteral("tand"), &a_s.parameters().scope);
                if (isTensorText(tand)) {
                    const std::optional<TensorText> lt = tensorText(tand, nullptr, {3});
                    const std::optional<TensorText> et = tensorText(materialText(*m, property, &a_s.parameters().scope), nullptr, {1, 3});
                    if (!lt || !et)
                        problem(tr("%1's loss tangent: three along its axes (x; y; z), its permittivity one or three along them").arg(m->name()));
                    else {
                        TensorText loss = *lt;
                        for (int k = 0; k < 3; ++k) loss.c[k][k] = QStringLiteral("(%1)*(%2)").arg(et->c[k][k], lt->c[k][k]);
                        loss = rotated(loss, rotationOf(*m));
                        for (int i = 0; i < 2; ++i)
                            for (int j = 0; j < 2; ++j) im[i][j] = loss.c[i][j];
                    }
                } else if (!tand.trimmed().isEmpty()) {
                    for (int i = 0; i < 2; ++i)
                        for (int j = 0; j < 2; ++j)
                            if (ct[i][j] != QLatin1String("0")) im[i][j] = QStringLiteral("(%1)*(%2)").arg(tand, ct[i][j]);
                }
                if (const std::optional<TensorText> st = materialText(*m, QStringLiteral("sigma"), &a_s.parameters().scope).trimmed().isEmpty()
                                                             ? std::nullopt
                                                             : materialTensor(*m, QStringLiteral("sigma")))
                    for (int i = 0; i < 2; ++i)
                        for (int j = 0; j < 2; ++j) sg[i][j] = st->c[i][j];
            }
            for (int k = 0; k < 4; ++k) {
                const int i = k / 2, j = k % 2;
                coef.named[QStringLiteral("epsim") + QString::fromLatin1(parts[k])][std::size_t(d)] =
                    im[i][j] == QLatin1String("0") ? Expression::compile(QStringLiteral("0"), a_s.pointScope()) : compile(im[i][j], *m, QStringLiteral("tand"), true, false);
                coef.named[QStringLiteral("sigma") + QString::fromLatin1(parts[k])][std::size_t(d)] =
                    sg[i][j] == QLatin1String("0") ? Expression::compile(QStringLiteral("0[S/m]"), a_s.pointScope()) : compile(sg[i][j], *m, QStringLiteral("sigma"));
            }
        }
        if (a_heat) {
            // ρ Cp, for a step in time (said only then: a stationary study
            // needs neither).
            QString rho, cp;
            const Node* r = user ? feat : m;
            if (r) {
                rho = user ? feat->text(QStringLiteral("rho")) : materialProperty(*m, QStringLiteral("rho"), &a_s.parameters().scope);
                cp = user ? feat->text(QStringLiteral("Cp")) : materialProperty(*m, QStringLiteral("Cp"), &a_s.parameters().scope);
            }
            if (!rho.trimmed().isEmpty() && !cp.trimmed().isEmpty()) {
                const Expression er = compile(rho, *r, QStringLiteral("rho"));
                const Expression ec = compile(cp, *r, QStringLiteral("Cp"));
                if (er.isValid() && ec.isValid())
                    coef.capacity[std::size_t(d)] = Expression::compile(QStringLiteral("(") + rho + QStringLiteral(")*(") + cp + QLatin1Char(')'),
                                                                      a_s.pointScope());
            }
            // A fluid: the heat its velocity carries, ρ Cp u·∇T - its ρ Cp
            // needed at rest too.
            if (feat->type == QLatin1String("heat/fluid")) {
                if (!coef.capacity[std::size_t(d)].isValid())
                    problem(tr("domain %1 (%2): a fluid's density and heat capacity are needed - the heat it carries is ρ Cp u·∇T")
                                .arg(d + 1)
                                .arg(object));
                QString ux, uy;
                if (feat->text(QStringLiteral("velocity")) == QLatin1String("user")) {
                    ux = feat->text(QStringLiteral("ux"));
                    uy = feat->text(QStringLiteral("uy"));
                } else {
                    const QStringList tags = feat->list(QStringLiteral("flow"));
                    const QString tag = tags.isEmpty() ? QStringLiteral("spf") : tags.first();
                    const int fi = a_s.fieldIndex(tag);
                    if (fi < 0 || a_s.fields()[std::size_t(fi)].type != QLatin1String("flow")) {
                        problem(tr("%1: there is no laminar flow %2 (enabled) to take its velocity from").arg(feat->name(), tag));
                        continue;
                    }
                    ux = tag + QStringLiteral(".u");
                    uy = tag + QStringLiteral(".v");
                }
                const Expression ex = compile(ux, *feat, QStringLiteral("ux")), ey = compile(uy, *feat, QStringLiteral("uy"));
                if (ex.isValid() && ey.isValid()) {
                    a_velocity[std::size_t(d)] = {ex, ey};
                    a_symmetric = false;
                }
                // A turbulent flow's: its eddies carry heat as they carry
                // momentum, Cp µt/Prt.
                if (feat->text(QStringLiteral("velocity")) != QLatin1String("user") && !cp.trimmed().isEmpty()) {
                    const QStringList tags = feat->list(QStringLiteral("flow"));
                    const QString tag = tags.isEmpty() ? QStringLiteral("spf") : tags.first();
                    for (const Node* fl : model.physics())
                        if (fl->enabled && fl->tag == tag && fl->type == QLatin1String("flow")
                            && fl->text(QStringLiteral("turbulence")) == QLatin1String("kepsilon")) {
                            Eddies& e = a_eddies[std::size_t(d)];
                            const QString prtText = feat->text(QStringLiteral("Prt"));
                            const Expression prt = compile(prtText, *feat, QStringLiteral("Prt"));
                            if (!prt.isValid()) continue;
                            if (prt.isConstant() && !(prt.constant() > 0)) {
                                problem(tr("%1: its turbulent Prandtl number must be more than 0").arg(feat->name()));
                                continue;
                            }
                            e.kt = Expression::compile(QStringLiteral("(%1)*%2.mut/(%3)").arg(cp, tag, prtText), a_s.pointScope());
                            if (!e.kt.isValid()) continue;
                            e.flow = a_s.fieldIndex(tag);
                            coef.named[QStringLiteral("kt")].resize(topo.domains.size());
                            coef.named[QStringLiteral("kt")][std::size_t(d)] = e.kt;
                            coef.named[QStringLiteral("Prt")].resize(topo.domains.size());
                            coef.named[QStringLiteral("Prt")][std::size_t(d)] = prt;
                            a_reads.insert(e.flow);
                        }
                }
            }
        }
        if (a_displacement) {
            // Its permittivity, the displacement current's (read with it alone:
            // a model without it solves as it did): as given, or its material's
            // - a crystal's turned into the plane, its xx, xy, yx, yy - (none:
            // 1, a metal's).
            QString et[2][2] = {{QStringLiteral("1"), QStringLiteral("0")}, {QStringLiteral("0"), QStringLiteral("1")}};
            const Node* from = feat;
            if (user) {
                const QString t = feat->text(QStringLiteral("epsilonr"));
                if (!t.trimmed().isEmpty()) et[0][0] = et[1][1] = t;
            } else if (m && !materialText(*m, QStringLiteral("epsilonr"), &a_s.parameters().scope).trimmed().isEmpty()) {
                from = m;
                if (const std::optional<TensorText> t = materialTensor(*m, QStringLiteral("epsilonr")))
                    for (int i = 0; i < 2; ++i)
                        for (int j = 0; j < 2; ++j) et[i][j] = t->c[i][j].trimmed().isEmpty() ? QStringLiteral("0") : t->c[i][j];
            }
            const char* eparts[4] = {"epsrxx", "epsrxy", "epsryx", "epsryy"};
            for (int k = 0; k < 4; ++k) {
                std::vector<Expression>& list = coef.named[QString::fromLatin1(eparts[k])];
                list.resize(topo.domains.size());
                const QString& t = et[k / 2][k % 2];
                list[std::size_t(d)] = k % 3 != 0 && t == QLatin1String("0") ? Expression::compile(QStringLiteral("0"), a_s.pointScope())
                                                                           : compile(t, *from, QStringLiteral("epsilonr"));
            }
            // (One value: where it is isotropic, it; else the mean of xx and yy.)
            const Expression mean = et[0][0] == et[1][1] ? coef.named[QStringLiteral("epsrxx")][std::size_t(d)]
                                                         : Expression::compile(QStringLiteral("((%1) + (%2))/2").arg(et[0][0], et[1][1]), a_s.pointScope());
            coef.named[QStringLiteral("epsr")].resize(topo.domains.size());
            coef.named[QStringLiteral("epsr")][std::size_t(d)] = mean;
            coef.capacity[std::size_t(d)] = mean;
            for (int k : {0, 3}) {
                const Expression& e = coef.named[QString::fromLatin1(eparts[k])][std::size_t(d)];
                if (e.isValid() && e.isConstant() && !(e.constant() > 0)) problem(tr("domain %1: its relative permittivity must be more than 0").arg(d + 1));
            }
        }
        if (a_species) {
            // ∂c/∂t: its capacity 1. The velocity that carries it, u·∇c - a
            // flow's (its tag's u, v) or as given.
            coef.capacity[std::size_t(d)] = Expression::compile(QStringLiteral("1"), a_s.pointScope());
            const QString velocity = feat->text(QStringLiteral("velocity"));
            QString ux, uy, tag;
            if (velocity == QLatin1String("user")) {
                ux = feat->text(QStringLiteral("ux"));
                uy = feat->text(QStringLiteral("uy"));
            } else if (velocity == QLatin1String("flow")) {
                const QStringList tags = feat->list(QStringLiteral("flow"));
                tag = tags.isEmpty() ? QStringLiteral("spf") : tags.first();
                const int fi = a_s.fieldIndex(tag);
                if (fi < 0 || a_s.fields()[std::size_t(fi)].type != QLatin1String("flow")) {
                    problem(tr("%1: there is no laminar flow %2 (enabled) to take its velocity from").arg(feat->name(), tag));
                    continue;
                }
                ux = tag + QStringLiteral(".u");
                uy = tag + QStringLiteral(".v");
            }
            if (!ux.isEmpty()) {
                const Expression ex = compile(ux, *feat, QStringLiteral("ux")), ey = compile(uy, *feat, QStringLiteral("uy"));
                if (ex.isValid() && ey.isValid()) {
                    a_velocity[std::size_t(d)] = {ex, ey};
                    a_symmetric = false;
                    for (const QString& key : {QStringLiteral("ux"), QStringLiteral("uy")}) coef.named[key].resize(topo.domains.size());
                    coef.named[QStringLiteral("ux")][std::size_t(d)] = ex;
                    coef.named[QStringLiteral("uy")][std::size_t(d)] = ey;
                }
            }
            // A turbulent flow's: its eddies carry c as they carry momentum,
            // µt/(ρ Sct) - heat's Cp µt/Prt of a Cp of 1/ρ.
            if (!tag.isEmpty())
                for (const Node* fl : model.physics())
                    if (fl->enabled && fl->tag == tag && fl->type == QLatin1String("flow")
                        && fl->text(QStringLiteral("turbulence")) == QLatin1String("kepsilon")) {
                        Eddies& e = a_eddies[std::size_t(d)];
                        const QString sctText = feat->text(QStringLiteral("Sct"));
                        const Expression sct = compile(sctText, *feat, QStringLiteral("Sct"));
                        if (!sct.isValid()) continue;
                        if (sct.isConstant() && !(sct.constant() > 0)) {
                            problem(tr("%1: its turbulent Schmidt number must be more than 0").arg(feat->name()));
                            continue;
                        }
                        e.kt = Expression::compile(QStringLiteral("%1.mut/(%1.rho*(%2))").arg(tag, sctText), a_s.pointScope());
                        if (!e.kt.isValid()) {
                            problem(tr("%1: %2").arg(feat->name(), e.kt.error()));
                            continue;
                        }
                        e.flow = a_s.fieldIndex(tag);
                        coef.named[QStringLiteral("kt")].resize(topo.domains.size());
                        coef.named[QStringLiteral("kt")][std::size_t(d)] = e.kt;
                        coef.named[QStringLiteral("Prt")].resize(topo.domains.size());
                        coef.named[QStringLiteral("Prt")][std::size_t(d)] = sct;
                        a_reads.insert(e.flow);
                    }
        }
    }
    // A piezoelectric solid's polarization, e S: where a solid mechanics'
    // Piezoelectric Effect names this electrostatics (its strain a field of
    // that physics, solved in turn with this one).
    a_polarized = false;
    if (a_es && !a_vacuum) {
        coef.named[QStringLiteral("Px")].assign(topo.domains.size(), Expression());
        coef.named[QStringLiteral("Py")].assign(topo.domains.size(), Expression());
        for (const Node* solid : model.physics()) {
            if (!solid->enabled || solid->type != QLatin1String("solid")) continue;
            const bool axi = a_s.axisymmetric();
            // (Its strain, Voigt's engineering one, the model's axes.)
            const QString st = solid->tag + QLatin1Char('.');
            const QString S[6] = {st + (axi ? QStringLiteral("er") : QStringLiteral("ex")), st + (axi ? QStringLiteral("ez") : QStringLiteral("ey")),
                                  axi ? st + QStringLiteral("ephi") : QString(), QString(), QString(),
                                  QStringLiteral("2*") + st + (axi ? QStringLiteral("erz") : QStringLiteral("exy"))};
            for (const Node& pz : solid->children) {
                if (!pz.enabled || pz.type != QLatin1String("solid/piezo")) continue;
                const QStringList tags = pz.list(QStringLiteral("es"));
                if ((tags.isEmpty() ? QStringLiteral("es") : tags.first()) != f.tag) continue;
                const QVector<int> on = resolveSelection(topo, model, Level::Domain, pz.selection(), &why);
                for (int d : on) {
                    if (d < 0 || !f.domains[std::size_t(d)]) continue;
                    QString err;
                    const std::optional<VoigtText> e = piezoMatrix(pz, material[std::size_t(d)], &err);
                    if (!e) {
                        problem(tr("domain %1: %2").arg(d + 1).arg(err));
                        continue;
                    }
                    for (int i = 0; i < 2; ++i) {
                        QStringList terms;
                        for (int J = 0; J < 6; ++J)
                            if (!S[J].isEmpty() && e->c[i][J] != QLatin1String("0")) terms << QStringLiteral("(%1)*%2").arg(e->c[i][J], S[J]);
                        coef.named[i == 0 ? QStringLiteral("Px") : QStringLiteral("Py")][std::size_t(d)] =
                            terms.isEmpty() ? Expression::compile(QStringLiteral("0[C/m^2]"), a_s.pointScope())
                                            : compile(terms.join(QLatin1String(" + ")), pz, QStringLiteral("e"), true, false);
                    }
                    a_polarized = true;
                }
            }
        }
    }
    // A thermoelectric effect - a currents' Thermoelectric Effect naming a
    // heat transfer: the currents' Seebeck current -σ S ∇T; the heat's flux
    // S T J (Peltier's, T Sᵀ J of a tensor) and the Joule heat J·E. The two
    // solved in turn, each reading the other.
    a_seebeck = false;
    a_thermo.assign(a_heat ? topo.domains.size() : 0, Thermo());
    auto seebeckEntries = [](const QString st[2][2]) {
        return std::array<QString, 4>{QStringLiteral("(") + st[0][0] + QLatin1Char(')'), QStringLiteral("(") + st[0][1] + QLatin1Char(')'),
                                      QStringLiteral("(") + st[1][0] + QLatin1Char(')'), QStringLiteral("(") + st[1][1] + QLatin1Char(')')};
    };
    if (a_ec) {
        for (const QString& key : {QStringLiteral("Jsx"), QStringLiteral("Jsy")}) coef.named[key].assign(topo.domains.size(), Expression());
        for (int d = 0; d < int(topo.domains.size()); ++d) {
            if (!f.domains[std::size_t(d)] || !thermoOf[std::size_t(d)]) continue;
            const Node& te = *thermoOf[std::size_t(d)];
            const QStringList tags = te.list(QStringLiteral("heat"));
            const QString tag = tags.isEmpty() ? QStringLiteral("ht") : tags.first();
            const int hf = a_s.fieldIndex(tag);
            if (hf < 0 || a_s.fields()[std::size_t(hf)].type != QLatin1String("heat")) {
                problem(tr("%1: there is no heat transfer %2 (enabled) - its temperature drives the Seebeck current").arg(te.name(), tag));
                continue;
            }
            QString st[2][2];
            if (!seebeckTexts(te, material[std::size_t(d)], d, st)) continue;
            const std::array<QString, 4> S = seebeckEntries(st);
            // J's Seebeck part, -σ S ∇T (σ this physics' own tensor - its
            // text: ec.sigmaxx would have it read its own field).
            const QString gx = tag + QStringLiteral(".gradTx"), gy = tag + QStringLiteral(".gradTy");
            const QString sx = QStringLiteral("(%1*%2 + %3*%4)").arg(S[0], gx, S[1], gy), sy = QStringLiteral("(%1*%2 + %3*%4)").arg(S[2], gx, S[3], gy);
            const std::array<QString, 4>& c = sigmaText[std::size_t(d)];
            if (c[0].isEmpty()) continue;
            coef.named[QStringLiteral("Jsx")][std::size_t(d)] =
                compile(QStringLiteral("-((%1)*%2 + (%3)*%4)").arg(c[0], sx, c[1], sy), te, QStringLiteral("S"), true, false);
            coef.named[QStringLiteral("Jsy")][std::size_t(d)] =
                compile(QStringLiteral("-((%1)*%2 + (%3)*%4)").arg(c[2], sx, c[3], sy), te, QStringLiteral("S"), true, false);
            a_reads.insert(hf);
            a_seebeck = true;
        }
    }
    if (a_heat) {
        for (const QString& key : {QStringLiteral("qPx"), QStringLiteral("qPy")}) coef.named[key].assign(topo.domains.size(), Expression());
        for (const Node* cur : model.physics()) {
            if (!cur->enabled || cur->type != QLatin1String("currents")) continue;
            const int cf = a_s.fieldIndex(cur->tag);
            if (cf < 0) continue;
            const QVector<int> curDomains = resolveSelection(topo, model, Level::Domain, cur->selection(), &why);
            for (const Node& te : cur->children) {
                if (!te.enabled || te.type != QLatin1String("currents/thermoelectric")) continue;
                const QStringList tags = te.list(QStringLiteral("heat"));
                if ((tags.isEmpty() ? QStringLiteral("ht") : tags.first()) != f.tag) continue;
                const QVector<int> on = resolveSelection(topo, model, Level::Domain, te.selection(), &why);
                for (int d : on) {
                    if (d < 0 || !curDomains.contains(d)) continue;
                    if (!f.domains[std::size_t(d)]) {
                        problem(tr("%1: domain %2 is not in %3 - the heat its current carries is that physics'").arg(te.name()).arg(d + 1).arg(a_node->name()));
                        continue;
                    }
                    QString st[2][2];
                    if (!seebeckTexts(te, material[std::size_t(d)], d, st)) continue;
                    const std::array<QString, 4> S = seebeckEntries(st);
                    Thermo th;
                    th.currents = cf;
                    for (int k = 0; k < 4; ++k) th.S[k] = compile(S[std::size_t(k)], te, QStringLiteral("S"));
                    th.joule = te.flag(QStringLiteral("joule"));
                    if (th.joule && jouleSource[std::size_t(d)])
                        problem(tr("domain %1: its Joule heat made twice - by %2 (its Joule heating) and by a heat source of %3.Qrh: one of them")
                                    .arg(d + 1)
                                    .arg(te.name(), cur->tag));
                    a_thermo[std::size_t(d)] = th;
                    // The heat its current carries, T Sᵀ J.
                    const QString T = f.tag + QStringLiteral(".T"), jx = cur->tag + QStringLiteral(".Jx"), jy = cur->tag + QStringLiteral(".Jy");
                    coef.named[QStringLiteral("qPx")][std::size_t(d)] =
                        compile(QStringLiteral("%1*(%2*%3 + %4*%5)").arg(T, S[0], jx, S[2], jy), te, QStringLiteral("S"), true, false);
                    coef.named[QStringLiteral("qPy")][std::size_t(d)] =
                        compile(QStringLiteral("%1*(%2*%3 + %4*%5)").arg(T, S[1], jx, S[3], jy), te, QStringLiteral("S"), true, false);
                    a_reads.insert(cf);
                    a_reads.insert(a_fi);
                }
            }
        }
    }
    // A turbulent flow's walls: its fluid's temperature on them its at δw
    // (as its velocity is), the wall's beyond the thermal law of the wall -
    // a temperature held there held beyond it, a heat transfer coefficient
    // there in series with it (a heat flux given there, as given). A solid
    // beyond such a wall in this heat transfer: the fluid's nodes there
    // twins of the solid's, the solid's the wall's own temperature, the
    // two tied by the same hw, a condition there the solid's (the wall's
    // own temperature held, a heat flux into the wall).
    a_interfaces.clear();
    a_dofs.clear();
    a_twinOf.clear();
    f.twins.reset();
    if (a_heat || a_species) {
        bool any = false;
        for (const Eddies& e : a_eddies) any = any || e.flow >= 0;
        if (any) {
            const std::size_t nb = a_conditions.size();
            std::vector<char> wall(nb, 0), beyond(nb, 0);
            for (int e = 0; e < int(mesh.edges.size()); ++e) {
                const Mesh::Edge& me = mesh.edges[std::size_t(e)];
                const std::size_t b = std::size_t(me.boundary);
                int fluid = -1, other = -1;
                for (int side : {me.left, me.right}) {
                    if (side < 0) continue;
                    const int dom = mesh.domain[std::size_t(side)];
                    if (!f.domains[std::size_t(dom)]) continue;
                    const int fl = a_eddies[std::size_t(dom)].flow;
                    const auto& wb = fl >= 0 ? a_s.fields()[std::size_t(fl)].wallBoundaries : nullptr;
                    if (wb && b < wb->size() && (*wb)[b]) fluid = side;
                    else other = side;
                }
                if (fluid < 0) continue;
                if (other >= 0) {
                    beyond[b] = 1;
                    a_interfaces.push_back({e, other, fluid});
                } else wall[b] = 1;
            }
            for (std::size_t b = 0; b < nb; ++b) {
                const bool held = a_conditions[b].kind != Condition::None, given = !a_natural[b].empty();
                if (wall[b] && beyond[b] && (held || given)) {
                    problem(tr("boundary %1: a turbulent flow's wall, part with a solid beyond it in this heat transfer, part "
                               "not - a condition on it not taken: give each part its own boundary")
                                .arg(b + 1));
                    continue;
                }
                if (!wall[b]) continue;
                for (Natural& n : a_natural[b])
                    if (n.q.isValid()) n.wall = 1;
                Condition& c = a_conditions[b];
                if (c.kind == Condition::Dirichlet) {
                    Natural n;
                    n.g = c.value;
                    n.q = Expression::compile(QStringLiteral("1"), a_s.pointScope());
                    n.made = false;
                    n.wall = 2;
                    a_natural[b].push_back(n);
                    c = Condition();
                }
            }
            if (!a_interfaces.empty()) {
                const Space& sp = *f.space;
                const int n = sp.size(), per = sp.perElement();
                std::vector<int> twin(std::size_t(n), -1);
                for (const Interface& in : a_interfaces)
                    for (int dof : sp.edgeDofs(in.edge))
                        if (dof >= 0 && twin[std::size_t(dof)] < 0) {
                            twin[std::size_t(dof)] = n + int(a_twinOf.size());
                            a_twinOf.push_back(dof);
                        }
                a_dofs.assign(std::size_t(sp.elements()) * std::size_t(per), -1);
                auto twins = std::make_shared<std::vector<int>>(a_dofs.size(), -1);
                for (int t = 0; t < sp.elements(); ++t) {
                    const int dom = mesh.domain[std::size_t(t)];
                    const bool fluid = dom >= 0 && a_eddies[std::size_t(dom)].flow >= 0;
                    for (int i = 0; i < per; ++i) {
                        const int dof = sp.dofs(t)[i];
                        const std::size_t at = std::size_t(t) * std::size_t(per) + std::size_t(i);
                        a_dofs[at] = fluid && twin[std::size_t(dof)] >= 0 ? twin[std::size_t(dof)] : dof;
                        if (a_dofs[at] >= n) (*twins)[at] = a_dofs[at];
                    }
                }
                f.twins = std::move(twins);
            }
        }
    }
    // Whether its matrix changes with the fields or time.
    a_matrixVaries = false;
    for (const char* part : parts)
        for (const Expression& e : coef.named[QStringLiteral("c") + QString::fromLatin1(part)]) a_matrixVaries = a_matrixVaries || (e.isValid() && a_s.varies(e));
    for (const Expression& e : coef.capacity) a_matrixVaries = a_matrixVaries || (e.isValid() && a_s.varies(e));
    for (const auto& [ex, ey] : a_velocity) a_matrixVaries = a_matrixVaries || (ex.isValid() && (a_s.varies(ex) || a_s.varies(ey)));
    for (const Eddies& e : a_eddies) a_matrixVaries = a_matrixVaries || e.flow >= 0;
    for (const auto& list : a_natural)
        for (const Natural& n : list) a_matrixVaries = a_matrixVaries || (n.q.isValid() && a_s.varies(n.q));
    a_sourcesVary = false;
    for (const auto& list : coef.sources)
        for (const Expression& e : list) a_sourcesVary = a_sourcesVary || a_s.varies(e);
    if (a_polarized)
        for (const QString& key : {QStringLiteral("Px"), QStringLiteral("Py")})
            for (const Expression& e : coef.named[key]) a_sourcesVary = a_sourcesVary || (e.isValid() && a_s.varies(e));
    for (const auto& list : a_natural)
        for (const Natural& n : list) a_sourcesVary = a_sourcesVary || (n.g.isValid() && a_s.varies(n.g));
    for (const Thermo& th : a_thermo) a_sourcesVary = a_sourcesVary || th.currents >= 0;
    a_sourcesVary = a_sourcesVary || a_seebeck;
    // A solid whose Electrostatic Force names it moves its gap: solved where
    // the solid has put its boundaries (in turn with it, reading it), its
    // matrix made again each time.
    a_mover = -1;
    f.moved.reset();
    if (a_es && !a_vacuum)
        for (const Node* solid : model.physics()) {
            if (!solid->enabled || solid->type != QLatin1String("solid")) continue;
            for (const Node& ef : solid->children) {
                if (!ef.enabled || ef.type != QLatin1String("solid/esforce")) continue;
                const QStringList tags = ef.list(QStringLiteral("es"));
                if ((tags.isEmpty() ? QStringLiteral("es") : tags.first()) != f.tag) continue;
                const int sf = a_s.fieldIndex(solid->tag);
                if (sf < 0) continue;
                if (a_mover >= 0 && a_mover != sf)
                    problem(tr("%1: its gap moved by two solids, %2 and %3 - by one alone")
                                .arg(a_node->name(), a_s.fields()[std::size_t(a_mover)].tag, solid->tag));
                a_mover = sf;
            }
        }
    if (a_mover >= 0) {
        a_reads.insert(a_mover);
        a_matrixVaries = a_sourcesVary = true;
    }
    a_heldSaid = false;
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }
    a_patternReady = false;
    a_factorized = false;
    return true;
}

bool ScalarProblem::seebeckTexts(const Node& feature, const Node* m, int d, QString out[2][2])
{
    const Topology& topo = a_s.topology();
    const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
    if (feature.text(QStringLiteral("source")) == QLatin1String("user")) {
        const QString aniso = feature.text(QStringLiteral("anisotropy"));
        if (aniso == QLatin1String("diagonal") || aniso == QLatin1String("symmetric")) {
            out[0][0] = feature.text(QStringLiteral("Sxx"));
            out[1][1] = feature.text(QStringLiteral("Syy"));
            out[0][1] = out[1][0] = aniso == QLatin1String("symmetric") ? feature.text(QStringLiteral("Sxy")) : QStringLiteral("0");
        } else {
            out[0][0] = out[1][1] = feature.text(QStringLiteral("S"));
            out[0][1] = out[1][0] = QStringLiteral("0");
        }
    } else if (!m) {
        problem(tr("%1: domain %2 (%3) has no material - its Seebeck coefficient is needed").arg(feature.name()).arg(d + 1).arg(object));
        return false;
    } else {
        const std::optional<TensorText> t = materialTensor(*m, QStringLiteral("S"));
        if (!t) {
            if (materialText(*m, QStringLiteral("S"), &a_s.parameters().scope).trimmed().isEmpty())
                problem(tr("%1: domain %2 (%3): its material, %4, has no Seebeck coefficient S").arg(feature.name()).arg(d + 1).arg(object, m->name()));
            return false;
        }
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) out[i][j] = t->c[i][j];
    }
    for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 2; ++j)
            if (out[i][j].trimmed().isEmpty()) {
                problem(tr("%1: domain %2 (%3): its Seebeck coefficient is not given").arg(feature.name()).arg(d + 1).arg(object));
                return false;
            }
    return true;
}

void ScalarProblem::initialize()
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    f.values.assign(std::size_t(dofCount()), f.initial);
    if (f.count() > 1) f.values.resize(std::size_t(sp.size()) * std::size_t(f.count()), 0.0);
    if (!a_heat && !a_species) return;
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    const auto& defs = a_s.definitions();
    for (int t = 0; t < sp.elements(); ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || d >= int(a_init.size()) || !a_init[std::size_t(d)].isValid()) continue;
        const Expression& e = a_init[std::size_t(d)];
        for (int i = 0; i < sp.perElement(); ++i) {
            const int dof = dofsOf(t)[i];
            double v = e.isConstant() ? e.constant() : NaN;
            if (!e.isConstant()) {
                const QPointF p = sp.point(spaceDof(dof));
                for (int s = 0; s < int(defs.size()); ++s) {
                    const auto k = defs[std::size_t(s)].kind;
                    values[std::size_t(s)] = k == Solution::VariableDef::X ? p.x() : k == Solution::VariableDef::Y ? p.y()
                                             : k == Solution::VariableDef::Time                                 ? a_s.time()
                                                                                                                 : NaN;
                }
                v = e.eval(values.data());
            }
            if (std::isfinite(v)) f.values[std::size_t(dof)] = v;
        }
    }
}

// ------------------------------------------------------------------ Assembly

namespace {
/// The thermal law of the wall's T+ at y+ = \a y (Jayatilleke's, with the
/// flow's κ 0.41 and B 5.2): Pr y+ in the conduction layer, Prt (u+ + P)
/// past it, P = 9.24 ((Pr/Prt)^¾ - 1)(1 + 0.28 e^(-0.007 Pr/Prt)) - the
/// lesser of the two past y+ = Prt/(κ Pr), where the log's slope falls
/// below Pr. (Before it, a Prandtl number below about 0.5 has the log
/// below the conduction line - below nought near y+ 1 - as it rises to
/// cross it: the layer's edge is where it crosses back.)
double thermalPlus(double y, double pr, double prt)
{
    const double conduction = pr * y;
    if (!(y > 1) || !(y > prt / (0.41 * pr))) return conduction;
    const double r = pr / prt;
    const double P = 9.24 * (std::pow(r, 0.75) - 1) * (1 + 0.28 * std::exp(-0.007 * r));
    return std::min(conduction, prt * (std::log(y) / 0.41 + 5.2 + P));
}
} // namespace

void ScalarProblem::eddyConduction(const Eddies& eddies, PointEvaluator& ev, double cv[4]) const
{
    const double kt = ev.eval(eddies.kt);
    if (!(kt > 0) || !std::isfinite(kt)) return;
    cv[0] += kt;
    cv[3] += kt;
}

void ScalarProblem::elementMatrices(bool jacobian, double massCoef, const std::vector<double>* history)
{
    const bool mass = massCoef != 0;
    Field& fld = field();
    const Space& sp = *fld.space;
    const bool lumped = sp.order() == 1;   // (its capacity's: below)
    const Mesh& mesh = a_s.mesh();
    const Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    const int per = sp.perElement();
    const int nt = sp.elements();
    const std::size_t pp = std::size_t(per * per);
    a_K.assign(std::size_t(nt) * pp, 0);
    a_F.assign(std::size_t(nt) * std::size_t(per), 0);
    a_M.assign(mass ? std::size_t(nt) * pp : 0, 0);
    a_J.assign(jacobian ? std::size_t(nt) * pp : 0, 0);
    a_Fs.assign(a_seebeck ? std::size_t(nt) * std::size_t(per) : 0, 0);
    // (Currents with their displacement current at rest: a domain that does
    // not conduct a dielectric there, its ε in K in place of σ - a_Kd that
    // part, which carries no current.)
    const bool dielectric = a_displacement && !mass;
    a_Kd.assign(dielectric ? std::size_t(nt) * pp : 0, 0);
    a_builtMass = massCoef;
    std::array<const std::vector<Expression>*, 4> eps{};
    if (a_displacement) {
        const char* eparts[4] = {"epsrxx", "epsrxy", "epsryx", "epsryy"};
        for (int k = 0; k < 4; ++k) eps[std::size_t(k)] = &coef.named.at(QString::fromLatin1(eparts[k]));
    }
    const bool selfReading = jacobian && a_reads.contains(a_fi);
    const std::vector<Expression>& cxx = coef.named.at(QStringLiteral("cxx"));
    const std::vector<Expression>& cxy = coef.named.at(QStringLiteral("cxy"));
    const std::vector<Expression>& cyx = coef.named.at(QStringLiteral("cyx"));
    const std::vector<Expression>& cyy = coef.named.at(QStringLiteral("cyy"));
    // (Its dielectrics' ε scaled to 1e-9 of the least σ against the most ε:
    // the conductors' potentials theirs, the dielectrics' Laplace's between
    // them - at one to one, a grounded conductor's interface had 1e-4 V of a
    // dielectric's 1 V. None conducting: ε as it is.)
    double lambda = 1;
    if (dielectric) {
        PointEvaluator e(a_s);
        double least = INFINITY, most = 0;
        for (int t = 0; t < nt; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            e.moveTo(t, 1.0 / 3, 1.0 / 3);
            const double sx = e.eval(cxx[std::size_t(dom)]), sy = e.eval(cyy[std::size_t(dom)]);
            if (std::isfinite(sx) && std::isfinite(sy) && std::max(sx, sy) > 0) least = std::min(least, std::max(sx, sy));
            else most = std::max(most, Eps0 * std::max(e.eval((*eps[0])[std::size_t(dom)]), e.eval((*eps[3])[std::size_t(dom)])));
        }
        if (std::isfinite(least) && most > 0) lambda = 1e-9 * least / most;
    }
    static const std::vector<Expression> none;
    const std::vector<Expression>& pxs = a_polarized && !a_unpolarized ? coef.named.at(QStringLiteral("Px")) : none;
    const std::vector<Expression>& pys = a_polarized && !a_unpolarized ? coef.named.at(QStringLiteral("Py")) : none;
    const std::vector<Expression>& jsxs = a_seebeck ? coef.named.at(QStringLiteral("Jsx")) : none;
    const std::vector<Expression>& jsys = a_seebeck ? coef.named.at(QStringLiteral("Jsy")) : none;
    parallelFor(nt, [&](int begin, int end) {
        PointEvaluator ev(a_s);
        for (int t = begin; t < end; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            // (Its coefficient's tensor in the plane: xx, xy, yx, yy.)
            const Expression* c[4] = {&cxx[std::size_t(dom)], &cxy[std::size_t(dom)], &cyx[std::size_t(dom)], &cyy[std::size_t(dom)]};
            const Expression& cap = coef.capacity[std::size_t(dom)];
            const std::vector<Expression>& sources = coef.sources[std::size_t(dom)];
            const double sourceScale = coef.sourceScale[std::size_t(dom)];
            const std::pair<Expression, Expression>& vel = a_velocity[std::size_t(dom)];
            const bool moving = vel.first.isValid();
            // (A thermoelectric's: its heat's Peltier flux and Joule heat, the
            // currents' σ; a currents' Seebeck current.)
            const Thermo* thermo = !a_thermo.empty() && a_thermo[std::size_t(dom)].currents >= 0 ? &a_thermo[std::size_t(dom)] : nullptr;
            const std::vector<Expression>* sigma[4] = {nullptr, nullptr, nullptr, nullptr};
            if (thermo) {
                const Solution::Coefficients& cc = a_s.coefficients()[std::size_t(thermo->currents)];
                const char* parts[4] = {"cxx", "cxy", "cyx", "cyy"};
                for (int k = 0; k < 4; ++k) sigma[k] = &cc.named.at(QString::fromLatin1(parts[k]));
            }
            const bool seebeck = !jsxs.empty() && jsxs[std::size_t(dom)].isValid();
            // (A turbulent flow's: its eddies' conduction.)
            const Eddies* eddies = a_eddies.empty() || a_eddies[std::size_t(dom)].flow < 0 ? nullptr : &a_eddies[std::size_t(dom)];
            bool constant = (!mass || cap.isConstant()) && !moving && !thermo && !seebeck && !eddies && !a_displacement;
            for (const Expression* ce : c) constant = constant && ce->isConstant();
            for (const Expression& s : sources) constant = constant && s.isConstant();
            const int degree = sp.curved(t) || a_s.axisymmetric() ? 5 : constant ? (sp.order() == 1 ? 2 : 4) : (sp.order() == 1 ? 2 : 4);
            const TriangleRule& rule = triangleRule(degree);
            double* K = &a_K[std::size_t(t) * pp];
            double* F = &a_F[std::size_t(t) * std::size_t(per)];
            double* M = mass ? &a_M[std::size_t(t) * pp] : nullptr;
            double* J = jacobian ? &a_J[std::size_t(t) * pp] : nullptr;
            const int* dofs = dofsOf(t);
            Shape s;
            double gx[6], gy[6];
            for (const auto& q : rule.points) {
                shapeAt(sp.order(), q[0], q[1], s);
                const Space::Map m = sp.map(t, q[0], q[1]);
                const double w = q[2] * std::abs(m.det) * a_s.weight(m.x);
                double cv[4] = {0, 0, 0, 0}, dc[4] = {0, 0, 0, 0}, fv = 0, capv = 0, df = 0, dcap = 0;
                if (constant && !selfReading) {
                    for (int k = 0; k < 4; ++k) cv[k] = c[k]->constant();
                    for (const Expression& src : sources) fv += src.constant();
                    if (mass) capv = cap.constant();
                } else {
                    ev.moveTo(t, q[0], q[1]);
                    for (int k = 0; k < 4; ++k) cv[k] = ev.eval(*c[k]);
                    for (const Expression& src : sources) fv += ev.eval(src);
                    if (mass) capv = ev.eval(cap);
                    if (selfReading) {
                        // Their derivatives in the field's value, numerically.
                        double u = 0, ux = 0, uy = 0;
                        ev.field(a_fi, u, ux, uy);
                        const double du = 1e-7 * (std::abs(u) + 1);
                        ev.perturb(a_fi, du);
                        double c2[4], f2 = 0, cap2 = mass ? ev.eval(cap) : 0;
                        for (int k = 0; k < 4; ++k) c2[k] = ev.eval(*c[k]);
                        for (const Expression& src : sources) f2 += ev.eval(src);
                        ev.perturb(a_fi, 0);
                        for (int k = 0; k < 4; ++k) dc[k] = (c2[k] - cv[k]) / du;
                        df = (f2 - fv) / du;
                        dcap = mass ? (cap2 - capv) / du : 0;
                    }
                }
                if (eddies) eddyConduction(*eddies, ev, cv);
                for (int k = 0; k < 4; ++k) {
                    cv[k] *= a_scale;
                    dc[k] *= a_scale;
                }
                fv *= sourceScale;
                df *= sourceScale;
                for (int i = 0; i < per; ++i) Space::gradient(m, s.dxi[i], s.deta[i], gx[i], gy[i]);
                // Solved where its mesh has moved (a solid's Electrostatic
                // Force): its equation pulled back onto the mesh as it is -
                // the coefficient J F⁻¹ C F⁻ᵀ, the charge J ρ, a polarization
                // J F⁻¹ P (J about an axis r/R of the plane's too). Its
                // boundaries' charges and fluxes as given, per length as it was.
                double Fm[2][2], Ji[2][2] = {{1, 0}, {0, 1}}, Jw = 1;
                if (fld.motion(t, s, m, Fm)) {
                    const double J = Fm[0][0] * Fm[1][1] - Fm[0][1] * Fm[1][0];
                    Ji[0][0] = Fm[1][1] / J;
                    Ji[0][1] = -Fm[0][1] / J;
                    Ji[1][0] = -Fm[1][0] / J;
                    Ji[1][1] = Fm[0][0] / J;
                    Jw = J;
                    if (a_s.axisymmetric() && m.x.x() > 0) {
                        double dx = 0;
                        for (int i = 0; i < per; ++i) dx += s.n[i] * (*fld.moved)[std::size_t(dofs[i])];
                        Jw *= (m.x.x() + dx) / m.x.x();
                    }
                    const double c0[2][2] = {{cv[0], cv[1]}, {cv[2], cv[3]}};
                    double pc[2][2];
                    for (int r = 0; r < 2; ++r)
                        for (int c = 0; c < 2; ++c) {
                            double v = 0;
                            for (int a = 0; a < 2; ++a)
                                for (int b = 0; b < 2; ++b) v += Ji[r][a] * c0[a][b] * Ji[c][b];
                            pc[r][c] = Jw * v;
                        }
                    cv[0] = pc[0][0];
                    cv[1] = pc[0][1];
                    cv[2] = pc[1][0];
                    cv[3] = pc[1][1];
                    fv *= Jw;
                }
                // A fluid's: ∫ N_i ρCp u·∇N_j, and streamline upwind (SUPG)
                // - the test function N_i + τ ρCp u·∇N_i on what is not
                // diffusion: τ = h/(2 ρCp |u|) (coth Pe - 1/Pe), Pe = ρCp |u|
                // h / 2k, h the element's size along the flow (a quadratic
                // one's half).
                if (moving) {
                    const double ux = ev.eval(vel.first), uy = ev.eval(vel.second);
                    const double rc = mass ? capv : ev.eval(cap);
                    const double speed = std::hypot(ux, uy);
                    if (std::isfinite(speed) && speed > 0 && std::isfinite(rc) && rc > 0) {
                        Shape s1;
                        shapeAt(1, q[0], q[1], s1);
                        double sum = 0;
                        for (int k = 0; k < 3; ++k) {
                            double g1x = 0, g1y = 0;
                            Space::gradient(m, s1.dxi[k], s1.deta[k], g1x, g1y);
                            sum += std::abs(ux * g1x + uy * g1y);
                        }
                        const double h = (sum > 0 ? 2 * speed / sum : 0) / sp.order();
                        const double kk = std::max(0.5 * (cv[0] + cv[3]), 1e-300);
                        const double pe = rc * speed * h / (2 * kk);
                        const double xi = pe > 1e-3 ? 1 / std::tanh(pe) - 1 / pe : pe / 3;
                        const double tau = h * xi / (2 * rc * speed);
                        // The residual's conduction too, -∇·(k ∇N_j), so the
                        // upwinding is of what is left of the equation alone: a
                        // quadratic element's second derivatives (constant on a
                        // straight one; a curved one's left out). Without them a
                        // layer just resolved (20 mm thick on elements of 40) was
                        // 0.015 off its exponential; with them 0.005.
                        double lap[6] = {0, 0, 0, 0, 0, 0};
                        if (sp.order() == 2 && !sp.curved(t)) {
                            const double d = 1e-3;
                            Shape a, b, c, e;
                            shapeAt(2, q[0] + d, q[1], a);
                            shapeAt(2, q[0] - d, q[1], b);
                            shapeAt(2, q[0], q[1] + d, c);
                            shapeAt(2, q[0], q[1] - d, e);
                            for (int j = 0; j < per; ++j) {
                                // The reference Hessian, then H = invT Href invTᵀ.
                                const double hxx = (a.dxi[j] - b.dxi[j]) / (2 * d), hyy = (c.deta[j] - e.deta[j]) / (2 * d);
                                const double hxy = 0.5 * ((a.deta[j] - b.deta[j]) / (2 * d) + (c.dxi[j] - e.dxi[j]) / (2 * d));
                                const double Href[2][2] = {{hxx, hxy}, {hxy, hyy}};
                                double H[2][2] = {{0, 0}, {0, 0}};
                                for (int r1 = 0; r1 < 2; ++r1)
                                    for (int c1 = 0; c1 < 2; ++c1)
                                        for (int k1 = 0; k1 < 2; ++k1)
                                            for (int k2 = 0; k2 < 2; ++k2) H[r1][c1] += m.invT[r1][k1] * Href[k1][k2] * m.invT[c1][k2];
                                lap[j] = -(cv[0] * H[0][0] + cv[1] * H[0][1] + cv[2] * H[1][0] + cv[3] * H[1][1]);
                            }
                        }
                        // About the axis the divergence has -(k∇N_j)_r / r
                        // too, a linear element's as well: without it a c of
                        // r² carried along the axis was 0.011 off, quadratic
                        // elements that hold it exactly in the plane.
                        if (a_s.axisymmetric() && m.x.x() > 0)
                            for (int j = 0; j < per; ++j) lap[j] -= (cv[0] * gx[j] + cv[1] * gy[j]) / m.x.x();
                        // (The upwinding along ρCp u, the advection's own: along u
                        // alone it was ρCp times too weak - air's a thousandth of
                        // what it should be, water's none, a heat transfer's answer
                        // apart from its species twin's, of ρCp 1.)
                        double adv[6], P[6];
                        for (int j = 0; j < per; ++j) {
                            adv[j] = rc * (ux * gx[j] + uy * gy[j]);
                            P[j] = tau * adv[j];
                        }
                        for (int i = 0; i < per; ++i) {
                            for (int j = 0; j < per; ++j) {
                                K[i * per + j] += w * (s.n[i] * adv[j] + P[i] * (adv[j] + lap[j]));
                                if (mass) M[i * per + j] += w * P[i] * rc * s.n[j];
                            }
                            F[i] += w * P[i] * fv;
                        }
                    }
                }
                // A polarization P's: ∫ P·∇N_i (∇·D = ρ, D = ε0 ε E + P).
                double px = 0, py = 0;
                if (!pxs.empty() && pxs[std::size_t(dom)].isValid()) {
                    ev.moveTo(t, q[0], q[1]);
                    px = ev.eval(pxs[std::size_t(dom)]);
                    py = ev.eval(pys[std::size_t(dom)]);
                    if (!std::isfinite(px)) px = 0;
                    if (!std::isfinite(py)) py = 0;
                    const double qx = Jw * (Ji[0][0] * px + Ji[0][1] * py), qy = Jw * (Ji[1][0] * px + Ji[1][1] * py);
                    px = qx;
                    py = qy;
                }
                // A Seebeck current's: ∫ Js·∇N_i (∇·J = Qj, J = σ E + Js).
                if (seebeck) {
                    ev.moveTo(t, q[0], q[1]);
                    double jx = ev.eval(jsxs[std::size_t(dom)]), jy = ev.eval(jsys[std::size_t(dom)]);
                    if (!std::isfinite(jx)) jx = 0;
                    if (!std::isfinite(jy)) jy = 0;
                    for (int i = 0; i < per; ++i) {
                        const double v = w * (jx * gx[i] + jy * gy[i]);
                        F[i] += v;
                        a_Fs[std::size_t(t) * std::size_t(per) + std::size_t(i)] += v;
                    }
                }
                // A thermoelectric's heat: the flux it carries, P = T Sᵀ J,
                // ∫ P·∇N_i, and its Joule heat ∫ J·E N_i. J the currents' as
                // they were solved, σ (E - S ∇T) of the T they were solved
                // with; E = J/σ + S ∇T of T as it is. (With J of T as it is,
                // its potential held instead, a leg took 24 to 31 rounds to
                // agree to 1e-10, each change ZT/(1 + ZT) of the last's;
                // held, three.) So the heat linear in T, Newton's matrix
                // their derivatives: P's N_j Sᵀ J, the Joule heat's J·S ∇N_j
                // (S and σ held).
                if (thermo) {
                    ev.moveTo(t, q[0], q[1]);
                    double S[4], sg[4];
                    for (int k = 0; k < 4; ++k) {
                        S[k] = ev.eval(thermo->S[k]);
                        const Expression& se = (*sigma[k])[std::size_t(dom)];
                        sg[k] = se.isValid() ? ev.eval(se) : 0;
                    }
                    double V = 0, Vx = 0, Vy = 0, T = 0, Tx = 0, Ty = 0;
                    ev.field(thermo->currents, V, Vx, Vy);
                    ev.field(a_fi, T, Tx, Ty);
                    bool finite = std::isfinite(T) && std::isfinite(Tx) && std::isfinite(Ty) && std::isfinite(Vx) && std::isfinite(Vy);
                    for (int k = 0; k < 4; ++k) finite = finite && std::isfinite(S[k]) && std::isfinite(sg[k]);
                    if (finite) {
                        // (The T its currents were solved with, at the point.)
                        double hx = Tx, hy = Ty;
                        if (int(a_heldT.size()) == dofCount()) {
                            hx = hy = 0;
                            for (int k = 0; k < per; ++k) {
                                hx += gx[k] * a_heldT[std::size_t(dofs[k])];
                                hy += gy[k] * a_heldT[std::size_t(dofs[k])];
                            }
                        }
                        const double Vex = -Vx, Vey = -Vy;
                        const double ex = Vex - (S[0] * hx + S[1] * hy), ey = Vey - (S[2] * hx + S[3] * hy);
                        const double Jx = sg[0] * ex + sg[1] * ey, Jy = sg[2] * ex + sg[3] * ey;
                        const double Ex = Vex + S[0] * (Tx - hx) + S[1] * (Ty - hy), Ey = Vey + S[2] * (Tx - hx) + S[3] * (Ty - hy);
                        const double sjx = S[0] * Jx + S[2] * Jy, sjy = S[1] * Jx + S[3] * Jy;
                        const double heat = thermo->joule ? Jx * Ex + Jy * Ey : 0;
                        for (int i = 0; i < per; ++i) F[i] += w * (T * (sjx * gx[i] + sjy * gy[i]) + heat * s.n[i]);
                        if (selfReading)
                            for (int j = 0; j < per; ++j) {
                                const double dheat = thermo->joule ? Jx * (S[0] * gx[j] + S[1] * gy[j]) + Jy * (S[2] * gx[j] + S[3] * gy[j]) : 0;
                                for (int i = 0; i < per; ++i) J[i * per + j] -= w * (s.n[j] * (sjx * gx[i] + sjy * gy[i]) + dheat * s.n[i]);
                            }
                    }
                }
                // ∇N_i · C ∇N_j; the capacity's ∫ cap N_i N_j - at order 1
                // lumped, each row's sum on its diagonal: consistent, a source
                // switched on pulled its neighbours under where they started at
                // the first steps (and the 3D prisms' are lumped alike).
                // (Currents' displacement current: ∫ ∇N_i·ε ∇N_j, ε0 εr its
                // tensor in the plane; at rest where it does not conduct, in K.)
                double ev4[4] = {0, 0, 0, 0};
                if (a_displacement) {
                    ev.moveTo(t, q[0], q[1]);
                    for (int k = 0; k < 4; ++k) {
                        const double v = ev.eval((*eps[std::size_t(k)])[std::size_t(dom)]);
                        ev4[k] = Eps0 * (std::isfinite(v) ? v : 0.0);
                    }
                }
                const bool insulator = dielectric && cv[0] == 0 && cv[1] == 0 && cv[2] == 0 && cv[3] == 0;
                for (int i = 0; i < per; ++i) {
                    F[i] += w * (px * gx[i] + py * gy[i]);
                    for (int j = 0; j < per; ++j) {
                        K[i * per + j] += w * (gx[i] * (cv[0] * gx[j] + cv[1] * gy[j]) + gy[i] * (cv[2] * gx[j] + cv[3] * gy[j]));
                        const double ee = a_displacement ? w * (gx[i] * (ev4[0] * gx[j] + ev4[1] * gy[j]) + gy[i] * (ev4[2] * gx[j] + ev4[3] * gy[j])) : 0.0;
                        if (mass && a_displacement) M[i * per + j] += ee;
                        else if (mass && !lumped) M[i * per + j] += w * capv * s.n[i] * s.n[j];
                        if (insulator) {
                            K[i * per + j] += lambda * ee;
                            a_Kd[std::size_t(t) * pp + std::size_t(i * per + j)] += lambda * ee;
                        }
                    }
                    if (mass && lumped && !a_displacement) M[i * per + i] += w * capv * s.n[i];
                    F[i] += w * fv * s.n[i];
                }
                if (selfReading) {
                    // (K u - F)' = K + N_j ∇N_i·(dC ∇u) - df N_j N_i (+ the mass term's)
                    double ux = 0, uy = 0, upt = 0, hpt = 0;
                    for (int k = 0; k < per; ++k) {
                        const double v = fld.values[std::size_t(dofs[k])];
                        ux += gx[k] * v;
                        uy += gy[k] * v;
                        upt += s.n[k] * v;
                        if (history) hpt += s.n[k] * (*history)[std::size_t(dofs[k])];
                    }
                    const double fluxx = dc[0] * ux + dc[1] * uy, fluxy = dc[2] * ux + dc[3] * uy;
                    // The mass term's: d/du_j of cap(u) (a u - h) N_i - lumped,
                    // its (a u - h) node i's own.
                    const double massTerm = mass ? dcap * (massCoef * upt - hpt) : 0;
                    for (int i = 0; i < per; ++i) {
                        const double own = mass && lumped
                                               ? dcap * (massCoef * fld.values[std::size_t(dofs[i])] - (history ? (*history)[std::size_t(dofs[i])] : 0))
                                               : massTerm;
                        for (int j = 0; j < per; ++j) {
                            const double v = s.n[j] * (fluxx * gx[i] + fluxy * gy[i]) - df * s.n[j] * s.n[i] + own * s.n[j] * s.n[i];
                            J[i * per + j] += w * v;
                        }
                    }
                }
            }
        }
    });
    // The boundaries' fluxes and Robin terms, edge by edge.
    a_edges.clear();
    PointEvaluator ev(a_s);
    const int lineN = sp.order() + 1 + (a_s.axisymmetric() ? 1 : 0);
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Mesh::Edge& me = mesh.edges[std::size_t(e)];
        const std::vector<Natural>& nat = a_natural[std::size_t(me.boundary)];
        if (nat.empty()) continue;
        // On a domain of this physics (a solid's against a turbulent wall).
        const int tri = sideOf(e);
        if (tri < 0) continue;
        const std::array<int, 3>& tv = mesh.triangles[std::size_t(tri)];
        const int k = Space::localEdge(tv, me.a, me.b);
        const bool same = tv[std::size_t(k)] == me.a;
        EdgeTerm term{e, {}, {}, {}};
        const int ne = sp.order() == 1 ? 2 : 3;
        const std::array<int, 3> edofs = edgeDofsOf(e, tri);
        term.dofs = edofs;
        for (const auto& q : lineRule(lineN)) {
            double jac = 0;
            const QPointF x = sp.edgePoint(e, q[0], &jac);
            // Its reference point in the triangle, for fields there.
            const double s = same ? q[0] : 1 - q[0];
            double xi = 0, eta = 0;
            if (k == 0) {
                xi = s;
                eta = 0;
            } else if (k == 1) {
                xi = 1 - s;
                eta = s;
            } else {
                xi = 0;
                eta = 1 - s;
            }
            ev.moveTo(tri, xi, eta);
            double g = 0, qq = 0, made = 0, dg = 0, dq = 0;
            double hw = NaN;
            auto evaluate = [&](double& gg, double& qv, double* madeOut) {
                gg = 0;
                qv = 0;
                for (const Natural& n : nat) {
                    double gn = n.g.isValid() ? ev.eval(n.g) : 0.0, qn = n.q.isValid() ? ev.eval(n.q) : 0.0;
                    if (n.wall) {
                        if (std::isnan(hw)) hw = detail::wallHeatTransfer(ev, a_fi);
                        if (n.wall == 2) {
                            qn = hw;
                            gn *= hw;
                        } else if (hw > 0 && qn + hw > 0) {
                            const double f = hw / (qn + hw);
                            qn *= f;
                            gn *= f;
                        }
                    }
                    gg += gn;
                    if (madeOut && n.made) *madeOut += gn;
                    qv += qn;
                }
            };
            evaluate(g, qq, &made);
            if (selfReading) {
                double u = 0, ux = 0, uy = 0;
                ev.field(a_fi, u, ux, uy);
                const double du = 1e-7 * (std::abs(u) + 1);
                ev.perturb(a_fi, du);
                double g2 = 0, q2 = 0;
                evaluate(g2, q2, nullptr);
                ev.perturb(a_fi, 0);
                dg = (g2 - g) / du;
                dq = (q2 - qq) / du;
            }
            const double sq = q[0];
            double N[3];
            if (ne == 2) {
                N[0] = 1 - sq;
                N[1] = sq;
            } else {
                N[0] = (1 - sq) * (1 - 2 * sq);
                N[1] = sq * (2 * sq - 1);
                N[2] = 4 * sq * (1 - sq);
            }
            const double w = q[1] * jac * a_s.weight(x);
            term.made += w * made;
            double upt = 0;
            if (selfReading)
                for (int i = 0; i < ne; ++i) upt += N[i] * fld.values[std::size_t(edofs[std::size_t(i)])];
            for (int i = 0; i < ne; ++i) {
                term.F[i] += w * g * N[i];
                for (int j = 0; j < ne; ++j) {
                    term.K[i * 3 + j] += w * qq * N[i] * N[j];
                    // (K u - F)' beyond K: (u dq - dg) N_i N_j
                    if (selfReading) term.J[i * 3 + j] += w * (upt * dq - dg) * N[i] * N[j];
                }
            }
        }
        a_edges.push_back(term);
    }
    // A turbulent flow's wall with a solid beyond: its two sides tied by
    // the wall function's hw, at the fluid's side.
    a_ties.clear();
    for (const Interface& in : a_interfaces) {
        const Mesh::Edge& me = mesh.edges[std::size_t(in.edge)];
        const std::array<int, 3>& tv = mesh.triangles[std::size_t(in.fluid)];
        const int k = Space::localEdge(tv, me.a, me.b);
        const bool same = tv[std::size_t(k)] == me.a;
        const int ne = sp.order() == 1 ? 2 : 3;
        Tie tie;
        const std::array<int, 3> ds = edgeDofsOf(in.edge, in.solid), df = edgeDofsOf(in.edge, in.fluid);
        for (int i = 0; i < ne; ++i) {
            tie.dofs[std::size_t(i)] = ds[std::size_t(i)];
            tie.dofs[std::size_t(ne + i)] = df[std::size_t(i)];
        }
        std::fill(std::begin(tie.K), std::end(tie.K), 0.0);
        for (const auto& q : lineRule(lineN)) {
            double jac = 0;
            const QPointF x = sp.edgePoint(in.edge, q[0], &jac);
            const double sq = same ? q[0] : 1 - q[0];
            const double xi = k == 0 ? sq : k == 1 ? 1 - sq : 0.0, eta = k == 0 ? 0.0 : k == 1 ? sq : 1 - sq;
            ev.moveTo(in.fluid, xi, eta);
            const double hw = detail::wallHeatTransfer(ev, a_fi);
            if (!(hw > 0) || !std::isfinite(hw)) continue;
            const double t = q[0];
            double N[3];
            if (ne == 2) {
                N[0] = 1 - t;
                N[1] = t;
            } else {
                N[0] = (1 - t) * (1 - 2 * t);
                N[1] = t * (2 * t - 1);
                N[2] = 4 * t * (1 - t);
            }
            const double w = q[1] * jac * a_s.weight(x) * hw;
            for (int i = 0; i < ne; ++i)
                for (int j = 0; j < ne; ++j) tie.K[i * 3 + j] += w * N[i] * N[j];
        }
        a_ties.push_back(tie);
    }
}

bool ScalarProblem::buildEquations(QString* error)
{
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int nd = dofCount();
    const int per = sp.perElement();
    a_eq.assign(std::size_t(nd), -1);
    a_dofTerminal.assign(std::size_t(nd), -1);
    std::vector<int> group(std::size_t(nd), -1);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        for (int i = 0; i < per; ++i) a_eq[std::size_t(dofsOf(t)[i])] = -2;
    }
    // The boundaries' own conditions, the latest feature's last: a point
    // two share takes the later's.
    std::vector<int> byOrder;
    for (int b = 0; b < int(a_conditions.size()); ++b)
        if (a_conditions[std::size_t(b)].kind != Condition::None) byOrder.push_back(b);
    std::stable_sort(byOrder.begin(), byOrder.end(), [&](int a, int b) {
        return a_conditions[std::size_t(a)].feature < a_conditions[std::size_t(b)].feature;
    });
    std::vector<std::vector<int>> edgesOf(a_conditions.size());
    for (int e = 0; e < int(mesh.edges.size()); ++e) edgesOf[std::size_t(mesh.edges[std::size_t(e)].boundary)].push_back(e);
    a_dirichletBoundary.assign(std::size_t(nd), -1);
    bool anyFixed = false;
    for (int b : byOrder) {
        const Condition& c = a_conditions[std::size_t(b)];
        for (int e : edgesOf[std::size_t(b)]) {
            const std::array<int, 3> dofs = edgeDofsOf(e, sideOf(e));
            for (int dof : dofs) {
                if (dof < 0 || a_eq[std::size_t(dof)] == -1) continue;
                if (c.kind == Condition::Dirichlet) {
                    a_eq[std::size_t(dof)] = -3;
                    a_dirichletBoundary[std::size_t(dof)] = b;
                    group[std::size_t(dof)] = -1;
                    anyFixed = true;
                } else {
                    a_eq[std::size_t(dof)] = -4;
                    group[std::size_t(dof)] = c.group;
                    a_dirichletBoundary[std::size_t(dof)] = -1;
                }
                a_dofTerminal[std::size_t(dof)] = c.terminal;
            }
        }
    }
    // A species' rate of its own c, in a domain or through a boundary's
    // flux, determines it there as a convective flux does (k (1 - c), say).
    // A rate of its other variables that carry c's value counts too - its
    // total flux, u c; its D or velocity of c, read as tds.D, tds.ux -:
    // Newton's derivative moves c in them as well. c read only by its D or
    // its velocity does not, nor a rate of its gradient alone (nor of other
    // fields): closed, those were singular to rounding.
    const Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    auto readsOwn = [this](const Expression& e) {
        if (!a_species || !e.isValid()) return false;
        using K = Solution::VariableDef;
        for (int slot : e.variables()) {
            const K& d = a_s.definitions()[std::size_t(slot)];
            if (d.field == a_fi && d.kind != K::GradX && d.kind != K::GradY && d.kind != K::GradNorm) return true;
        }
        return false;
    };
    auto leaves = [&readsOwn](const Natural& n) { return n.q.isValid() || readsOwn(n.g); };
    std::vector<char> reacting(coef.sources.size(), 0);
    bool reacts = false;
    for (std::size_t d = 0; d < coef.sources.size(); ++d)
        for (const Expression& e : coef.sources[d])
            if (readsOwn(e)) reacting[d] = 1, reacts = true;
    bool robin = false;
    for (const auto& list : a_natural)
        for (const Natural& n : list) robin = robin || leaves(n);
    if (!anyFixed && !robin && !reacts) {
        if (a_species) {
            *error = tr("%1: no concentration is set and none leaves (no Concentration, no mass transfer Flux, no reaction of "
                        "%2.c): the concentration is not determined")
                         .arg(a_node->name(), own().tag);
            return false;
        }
        *error = a_heat ? tr("%1: no temperature is set and no heat leaves (no Temperature, no convective Heat Flux): the "
                             "temperature is not determined").arg(a_node->name())
                        : tr("%1: no potential is set (no Ground, Electric Potential or Terminal at a voltage): the "
                             "potential is not determined").arg(a_node->name());
        return false;
    }
    // So in each part on its own - domains that touch none of the others (a
    // floating terminal's tying its boundary in one): a value set in it, or
    // a convective flux. Without, its matrix is singular to rounding, and
    // solved its level is anything (an Eigen's LDLT said "solved", -2.9e12 V).
    {
        std::vector<int> root(static_cast<std::size_t>(nd));
        for (int i = 0; i < nd; ++i) root[std::size_t(i)] = i;
        auto find = [&root](int i) {
            while (root[std::size_t(i)] != i) i = root[std::size_t(i)] = root[std::size_t(root[std::size_t(i)])];
            return i;
        };
        auto join = [&root, &find](int a, int b) { root[std::size_t(find(a))] = find(b); };
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            const int* d = dofsOf(t);
            for (int i = 1; i < per; ++i) join(d[0], d[i]);
        }
        // (A wall's twins tied to the solid's nodes.)
        for (int x = 0; x < int(a_twinOf.size()); ++x) join(sp.size() + x, a_twinOf[std::size_t(x)]);
        std::vector<int> firstOf(a_terminals.size(), -1);
        for (int dof = 0; dof < nd; ++dof) {
            const int g = group[std::size_t(dof)];
            if (a_eq[std::size_t(dof)] != -4 || g < 0) continue;
            if (firstOf[std::size_t(g)] < 0) firstOf[std::size_t(g)] = dof;
            else join(firstOf[std::size_t(g)], dof);
        }
        std::vector<char> held(static_cast<std::size_t>(nd), 0);
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] == -3) held[std::size_t(find(dof))] = 1;
        for (int e = 0; e < int(mesh.edges.size()); ++e) {
            bool out = false;
            for (const Natural& n : a_natural[std::size_t(mesh.edges[std::size_t(e)].boundary)]) out = out || leaves(n);
            if (!out) continue;
            for (int dof : edgeDofsOf(e, sideOf(e)))
                if (dof >= 0 && a_eq[std::size_t(dof)] != -1) held[std::size_t(find(dof))] = 1;
        }
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom >= 0 && std::size_t(dom) < reacting.size() && reacting[std::size_t(dom)]) held[std::size_t(find(dofsOf(t)[0]))] = 1;
        }
        QVector<int> loose;
        const Topology& topo = a_s.topology();
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)] || held[std::size_t(find(dofsOf(t)[0]))] || loose.contains(dom)) continue;
            loose << dom;
        }
        if (!loose.isEmpty()) {
            std::sort(loose.begin(), loose.end());
            QStringList named;
            for (int d : loose) {
                const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
                named << (object.isEmpty() ? QString::number(d + 1) : QStringLiteral("%1 (%2)").arg(d + 1).arg(object));
            }
            const QString list = named.join(QLatin1String(", "));
            if (a_species)
                *error = loose.size() == 1 ? tr("%1: domain %2 touches no set concentration and loses none (no Concentration or "
                                                "mass transfer Flux on it or on what it touches, no reaction of %3.c in it): its "
                                                "concentration is not determined")
                                                 .arg(a_node->name(), list, own().tag)
                                           : tr("%1: domains %2 touch no set concentration and lose none (no Concentration or "
                                                "mass transfer Flux on them or on what they touch, no reaction of %3.c in them): "
                                                "their concentration is not determined")
                                                 .arg(a_node->name(), list, own().tag);
            else if (a_heat)
                *error = loose.size() == 1 ? tr("%1: domain %2 touches no set temperature and loses no heat (no Temperature or "
                                                "convective Heat Flux on it or on what it touches): its temperature is not determined")
                                                 .arg(a_node->name(), list)
                                           : tr("%1: domains %2 touch no set temperature and lose no heat (no Temperature or "
                                                "convective Heat Flux on them or on what they touch): their temperature is not "
                                                "determined")
                                                 .arg(a_node->name(), list);
            else
                *error = loose.size() == 1 ? tr("%1: domain %2 touches no set potential (no Ground, Electric Potential or Terminal at "
                                                "a voltage on it or on what it touches): its potential is not determined - left "
                                                "floating")
                                                 .arg(a_node->name(), list)
                                           : tr("%1: domains %2 touch no set potential (no Ground, Electric Potential or Terminal at "
                                                "a voltage on them or on what they touch): their potential is not determined - left "
                                                "floating")
                                                 .arg(a_node->name(), list);
            return false;
        }
    }
    // Numbered: the free degrees of freedom, then one for each group.
    a_neq = 0;
    for (int dof = 0; dof < nd; ++dof)
        if (a_eq[std::size_t(dof)] == -2) a_eq[std::size_t(dof)] = a_neq++;
    a_groupEq.assign(a_terminals.size(), -1);
    for (int g = 0; g < int(a_terminals.size()); ++g)
        if (a_terminals[std::size_t(g)].floating) a_groupEq[std::size_t(g)] = a_neq++;
    for (int dof = 0; dof < nd; ++dof)
        if (a_eq[std::size_t(dof)] == -4) a_eq[std::size_t(dof)] = a_groupEq[std::size_t(group[std::size_t(dof)])];
    if (a_neq == 0) {
        *error = tr("%1: nothing to solve - every value is set").arg(a_node->name());
        return false;
    }
    // The pattern of the matrix.
    a_system.setPattern(a_neq, [&](const std::function<void(const int*, int)>& element) {
        int local[6];
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            for (int i = 0; i < per; ++i) local[i] = a_eq[std::size_t(dofsOf(t)[i])];
            element(local, per);
        }
        // (A wall's ties.)
        const int ne = sp.order() == 1 ? 2 : 3;
        for (const Interface& in : a_interfaces) {
            const std::array<int, 3> ds = edgeDofsOf(in.edge, in.solid), df = edgeDofsOf(in.edge, in.fluid);
            for (int i = 0; i < ne; ++i) {
                local[i] = a_eq[std::size_t(ds[std::size_t(i)])];
                local[ne + i] = a_eq[std::size_t(df[std::size_t(i)])];
            }
            element(local, 2 * ne);
        }
    });
    a_patternReady = true;
    a_factorized = false;
    return true;
}

void ScalarProblem::dirichletValues()
{
    const Space& sp = *field().space;
    const int nd = dofCount();
    a_dirichlet.assign(std::size_t(nd), NaN);
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    const auto& defs = a_s.definitions();
    for (int dof = 0; dof < nd; ++dof) {
        const int b = a_dirichletBoundary[std::size_t(dof)];
        if (a_eq[std::size_t(dof)] != -3 || b < 0) continue;
        const Expression& e = a_conditions[std::size_t(b)].value;
        double v = NaN;
        if (e.isConstant()) v = e.constant();
        else if (e.isValid()) {
            // Of x, y and t alone.
            const QPointF p = sp.point(spaceDof(dof));
            for (int s = 0; s < int(defs.size()); ++s) {
                const auto k = defs[std::size_t(s)].kind;
                values[std::size_t(s)] = k == Solution::VariableDef::X ? p.x() : k == Solution::VariableDef::Y ? p.y()
                                         : k == Solution::VariableDef::Time                                 ? a_s.time()
                                                                                                             : NaN;
            }
            v = e.eval(values.data());
        }
        a_dirichlet[std::size_t(dof)] = v;
    }
}

void ScalarProblem::assemble(bool jacobian, double mass)
{
    const Space& sp = *field().space;
    const int per = sp.perElement();
    const std::size_t pp = std::size_t(per * per);
    const Mesh& mesh = a_s.mesh();
    a_system.clear();
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !field().domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * pp];
        const double* M = mass != 0 && !a_M.empty() ? &a_M[std::size_t(t) * pp] : nullptr;
        const double* J = jacobian && !a_J.empty() ? &a_J[std::size_t(t) * pp] : nullptr;
        const int* dofs = dofsOf(t);
        for (int i = 0; i < per; ++i) {
            const int qi = a_eq[std::size_t(dofs[i])];
            if (qi < 0) continue;
            for (int j = 0; j < per; ++j) {
                const int qj = a_eq[std::size_t(dofs[j])];
                if (qj < 0) continue;
                double v = K[i * per + j];
                if (M) v += mass * M[i * per + j];
                if (J) v += J[i * per + j];
                a_system.add(qi, qj, v);
            }
        }
    }
    const int ne = sp.order() == 1 ? 2 : 3;
    for (const EdgeTerm& et : a_edges) {
        const std::array<int, 3>& dofs = et.dofs;
        for (int i = 0; i < ne; ++i) {
            const int qi = a_eq[std::size_t(dofs[std::size_t(i)])];
            if (qi < 0) continue;
            for (int j = 0; j < ne; ++j) {
                const int qj = a_eq[std::size_t(dofs[std::size_t(j)])];
                if (qj >= 0) a_system.add(qi, qj, et.K[i * 3 + j] + (jacobian ? et.J[i * 3 + j] : 0));
            }
        }
    }
    for (const Tie& tie : a_ties)
        for (int i = 0; i < 2 * ne; ++i) {
            const int qi = a_eq[std::size_t(tie.dofs[std::size_t(i)])];
            if (qi < 0) continue;
            for (int j = 0; j < 2 * ne; ++j) {
                const int qj = a_eq[std::size_t(tie.dofs[std::size_t(j)])];
                if (qj >= 0) a_system.add(qi, qj, tieEntry(tie, ne, i, j));
            }
        }
}

Eigen::VectorXd ScalarProblem::residual(const std::vector<double>& u, bool withSources, double mass, const std::vector<double>* history) const
{
    const Space& sp = *a_s.fields()[std::size_t(a_fi)].space;
    const int per = sp.perElement();
    const std::size_t pp = std::size_t(per * per);
    const Mesh& mesh = a_s.mesh();
    const Field& fld = a_s.fields()[std::size_t(a_fi)];
    Eigen::VectorXd r = Eigen::VectorXd::Zero(a_neq);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * pp];
        const double* F = &a_F[std::size_t(t) * std::size_t(per)];
        const double* M = mass != 0 && !a_M.empty() ? &a_M[std::size_t(t) * pp] : nullptr;
        const int* dofs = dofsOf(t);
        for (int i = 0; i < per; ++i) {
            const int qi = a_eq[std::size_t(dofs[i])];
            if (qi < 0) continue;
            double v = withSources ? F[i] : 0;
            for (int j = 0; j < per; ++j) {
                const double uj = u[std::size_t(dofs[j])];
                v -= K[i * per + j] * uj;
                if (M) v += M[i * per + j] * ((history ? (*history)[std::size_t(dofs[j])] : 0) - mass * uj);
            }
            r[qi] += v;
        }
    }
    const int ne = sp.order() == 1 ? 2 : 3;
    for (const EdgeTerm& et : a_edges) {
        const std::array<int, 3>& dofs = et.dofs;
        for (int i = 0; i < ne; ++i) {
            const int qi = a_eq[std::size_t(dofs[std::size_t(i)])];
            if (qi < 0) continue;
            double v = withSources ? et.F[i] : 0;
            for (int j = 0; j < ne; ++j) v -= et.K[i * 3 + j] * u[std::size_t(dofs[std::size_t(j)])];
            r[qi] += v;
        }
    }
    for (const Tie& tie : a_ties)
        for (int i = 0; i < 2 * ne; ++i) {
            const int qi = a_eq[std::size_t(tie.dofs[std::size_t(i)])];
            if (qi < 0) continue;
            for (int j = 0; j < 2 * ne; ++j) r[qi] -= tieEntry(tie, ne, i, j) * u[std::size_t(tie.dofs[std::size_t(j)])];
        }
    if (withSources)
        for (int g = 0; g < int(a_terminals.size()); ++g)
            if (a_groupEq[std::size_t(g)] >= 0 && a_terminals[std::size_t(g)].value.isConstant())
                r[a_groupEq[std::size_t(g)]] += a_terminals[std::size_t(g)].value.constant();
    return r;
}

std::vector<double> ScalarProblem::reactions(const std::vector<double>& u, bool withSources, double mass, const std::vector<double>* history) const
{
    // K u - F at the fixed degrees of freedom: what flows out there (a
    // displacement current's M u' too).
    const Space& sp = *a_s.fields()[std::size_t(a_fi)].space;
    const Field& fld = a_s.fields()[std::size_t(a_fi)];
    const int per = sp.perElement();
    std::vector<double> r(std::size_t(dofCount()), 0);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = a_s.mesh().domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(per * per)];
        const double* F = &a_F[std::size_t(t) * std::size_t(per)];
        const double* M = mass != 0 && !a_M.empty() ? &a_M[std::size_t(t) * std::size_t(per * per)] : nullptr;
        const int* dofs = dofsOf(t);
        for (int i = 0; i < per; ++i) {
            if (a_eq[std::size_t(dofs[i])] != -3) continue;
            double v = withSources ? -F[i] : 0;
            const double* Kd = a_Kd.empty() ? nullptr : &a_Kd[std::size_t(t) * std::size_t(per * per)];
            for (int j = 0; j < per; ++j) {
                const std::size_t b = std::size_t(dofs[j]);
                v += (K[i * per + j] - (Kd ? Kd[i * per + j] : 0.0)) * u[b];
                if (M) v += M[i * per + j] * (mass * u[b] - (history && b < history->size() ? (*history)[b] : 0.0));
            }
            r[std::size_t(dofs[i])] += v;
        }
    }
    const int ne = sp.order() == 1 ? 2 : 3;
    for (const EdgeTerm& et : a_edges) {
        const std::array<int, 3>& dofs = et.dofs;
        for (int i = 0; i < ne; ++i) {
            if (a_eq[std::size_t(dofs[std::size_t(i)])] != -3) continue;
            double v = withSources ? -et.F[i] : 0;
            for (int j = 0; j < ne; ++j) v += et.K[i * 3 + j] * u[std::size_t(dofs[std::size_t(j)])];
            r[std::size_t(dofs[std::size_t(i)])] += v;
        }
    }
    for (const Tie& tie : a_ties)
        for (int i = 0; i < 2 * ne; ++i) {
            const std::size_t a = std::size_t(tie.dofs[std::size_t(i)]);
            if (a_eq[a] != -3) continue;
            for (int j = 0; j < 2 * ne; ++j) r[a] += tieEntry(tie, ne, i, j) * u[std::size_t(tie.dofs[std::size_t(j)])];
        }
    return r;
}

// ------------------------------------------------------------------ Solving

bool ScalarProblem::moveMesh(QString* error)
{
    Field& fld = field();
    const Field& solid = a_s.fields()[std::size_t(a_mover)];
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const Topology& topo = a_s.topology();
    const int n = sp.size(), per = sp.perElement(), nt = sp.elements();
    auto domainOf = [&](int t) { return t < 0 ? -1 : mesh.domain[std::size_t(t)]; };
    auto onSolid = [&](int t) {
        const int d = domainOf(t);
        return d >= 0 && d < int(solid.domains.size()) && solid.domains[std::size_t(d)];
    };
    // Its dielectrics other than air (εr not 1) that do not touch the solid
    // are held where they are drawn: a capacitive switch's film on its far
    // electrode squeezed with the gap left the air wider - its travel 14 %
    // short at 0.9 of its pull-in voltage. One beside the solid moves with
    // the air, as a fluid's would (said: attached to it, it is the solid's).
    std::vector<char> held(topo.domains.size(), 0);
    {
        std::vector<char> solidNode(mesh.nodes.size(), 0);
        for (int t = 0; t < int(mesh.triangles.size()); ++t)
            if (onSolid(t))
                for (int v : mesh.triangles[std::size_t(t)]) solidNode[std::size_t(v)] = 1;
        std::vector<char> touches(topo.domains.size(), 0);
        for (int t = 0; t < int(mesh.triangles.size()); ++t)
            for (int v : mesh.triangles[std::size_t(t)])
                if (solidNode[std::size_t(v)] && domainOf(t) >= 0) touches[std::size_t(domainOf(t))] = 1;
        const auto& eps = a_s.coefficients()[std::size_t(a_fi)].named;
        for (int dd = 0; dd < int(topo.domains.size()); ++dd) {
            if (!fld.domains[std::size_t(dd)] || (dd < int(solid.domains.size()) && solid.domains[std::size_t(dd)])) continue;
            bool air = true;
            for (const char* part : {"cxx", "cxy", "cyx", "cyy"}) {
                const auto it = eps.find(QString::fromLatin1(part));
                const Expression* e = it == eps.end() || dd >= int(it->second.size()) ? nullptr : &it->second[std::size_t(dd)];
                const double want = part[1] == part[2] ? 1 : 0;
                air = air && e && e->isValid() && e->isConstant() && std::abs(e->constant() - want) <= 1e-3;
            }
            if (air) continue;
            held[std::size_t(dd)] = !touches[std::size_t(dd)];
            if (!a_heldSaid) {
                const QString object = topo.objectNames.value(topo.domains[std::size_t(dd)].owner);
                a_s.log << (held[std::size_t(dd)]
                                ? tr("%1: domain %2 (%3), a dielectric not touching %4, held where it is drawn - the air alone stretched")
                                      .arg(a_node->name())
                                      .arg(dd + 1)
                                      .arg(object, solid.tag)
                                : tr("Warning: %1: domain %2 (%3), a dielectric beside %4, moves with the air - squeezed as a fluid would "
                                     "be (attached to %4, make it part of it)")
                                      .arg(a_node->name())
                                      .arg(dd + 1)
                                      .arg(object, solid.tag));
            }
        }
        a_heldSaid = true;
    }
    // Its air: its domains the solid is not on, nor a dielectric held - they
    // move.
    auto inAir = [&](int t) {
        const int d = domainOf(t);
        return d >= 0 && fld.domains[std::size_t(d)] && !onSolid(t) && !held[std::size_t(d)];
    };
    std::vector<double> d(std::size_t(2 * n), 0.0);
    // By dof: 0 not moved, 1 the solid's, 2 the air's, 3 a held dielectric's.
    std::vector<char> state(std::size_t(n), 0);
    // On the solid: its displacement (none yet before it is solved).
    const bool solidSolved = solid.space && solid.values.size() >= std::size_t(2 * solid.space->size());
    static const double corner[6][2] = {{0, 0}, {1, 0}, {0, 1}, {0.5, 0}, {0.5, 0.5}, {0, 0.5}};
    PointEvaluator ev(a_s);
    for (int t = 0; t < nt; ++t) {
        if (!onSolid(t)) continue;
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i) {
            const int k = dofs[i];
            if (state[std::size_t(k)] == 1) continue;
            state[std::size_t(k)] = 1;
            if (!solidSolved) continue;
            ev.moveTo(t, corner[i][0], corner[i][1]);
            double ux = 0, uy = 0, gx = 0, gy = 0;
            ev.component(a_mover, 0, ux, gx, gy);
            ev.component(a_mover, 1, uy, gx, gy);
            if (std::isfinite(ux) && std::isfinite(uy)) {
                d[std::size_t(k)] = ux;
                d[std::size_t(n + k)] = uy;
            }
        }
    }
    // (A dielectric held: its nodes too, the air's by it among them.)
    for (int t = 0; t < nt; ++t) {
        const int dd = domainOf(t);
        if (dd < 0 || !held[std::size_t(dd)]) continue;
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i)
            if (state[std::size_t(dofs[i])] == 0) state[std::size_t(dofs[i])] = 3;
    }
    bool anyAir = false;
    for (int t = 0; t < nt; ++t) {
        if (!inAir(t)) continue;
        anyAir = true;
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i)
            if (state[std::size_t(dofs[i])] == 0) state[std::size_t(dofs[i])] = 2;
    }
    if (anyAir) {
        // The air's sides that are not the solid's: straight along x, it
        // slides along x (its y held); along y, along y; another, or a
        // corner of two, holds.
        std::vector<char> side(std::size_t(n), 0);   // 1 along x, 2 along y, 4 another
        for (const Mesh::Edge& me : mesh.edges) {
            const bool airL = inAir(me.left), airR = inAir(me.right);
            if (airL == airR) continue;
            const int other = airL ? me.right : me.left;
            if (other >= 0 && onSolid(other)) continue;
            const QPointF a = mesh.nodes[std::size_t(me.a)], b = mesh.nodes[std::size_t(me.b)];
            const double dx = std::abs(b.x() - a.x()), dy = std::abs(b.y() - a.y()), len = std::hypot(dx, dy);
            // (A boundary's edges all lie on its topology's curve; a line's alone are straight.)
            const bool straight = me.curve < 0 || (me.curve < int(topo.curves.size()) && topo.curves[std::size_t(me.curve)].kind == Curve::Line);
            const char kind = !straight ? 4 : dy <= 1e-9 * len ? 1 : dx <= 1e-9 * len ? 2 : 4;
            const int e = int(&me - mesh.edges.data());
            for (int k : sp.edgeDofs(e))
                if (k >= 0) side[std::size_t(k)] |= kind;
        }
        // Each component its own Laplace equation on the air, ∇·(γ ∇d) = 0,
        // γ = 1/(δ + δ0), δ the distance to the solid along the mesh's
        // edges: the air by the solid moves more nearly with it, what it
        // stretches further from it. Plain, γ 1, d's gradient grows without
        // bound at a corner of the solid (r^-1/3 by a right angle - a block
        // moved 2 µm across a gap of 5 turned the air by its corner inside
        // out); so weighted it vanishes there (r^1/3). (With 1/(δ + δ0)² the
        // strain gathers at the far side, three times the mean across a
        // uniform gap - that gap's far side turned inside out; with 1/δ twice.)
        std::vector<double> dist(mesh.nodes.size(), std::numeric_limits<double>::infinity());
        {
            std::vector<std::vector<std::pair<int, double>>> next(mesh.nodes.size());
            auto link = [&](int a, int b) {
                const double l = std::hypot(mesh.nodes[std::size_t(a)].x() - mesh.nodes[std::size_t(b)].x(),
                                            mesh.nodes[std::size_t(a)].y() - mesh.nodes[std::size_t(b)].y());
                next[std::size_t(a)].emplace_back(b, l);
                next[std::size_t(b)].emplace_back(a, l);
            };
            for (int t = 0; t < nt; ++t) {
                if (!inAir(t)) continue;
                const std::array<int, 3>& v = mesh.triangles[std::size_t(t)];
                link(v[0], v[1]);
                link(v[1], v[2]);
                link(v[2], v[0]);
            }
            using Item = std::pair<double, int>;
            std::priority_queue<Item, std::vector<Item>, std::greater<Item>> queue;
            for (const Mesh::Edge& me : mesh.edges)
                if ((inAir(me.left) && onSolid(me.right)) || (inAir(me.right) && onSolid(me.left)))
                    for (int v : {me.a, me.b})
                        if (dist[std::size_t(v)] > 0) {
                            dist[std::size_t(v)] = 0;
                            queue.emplace(0.0, v);
                        }
            while (!queue.empty()) {
                const auto [dv, v] = queue.top();
                queue.pop();
                if (dv > dist[std::size_t(v)]) continue;
                for (const auto& [w, l] : next[std::size_t(v)])
                    if (dv + l < dist[std::size_t(w)]) {
                        dist[std::size_t(w)] = dv + l;
                        queue.emplace(dv + l, w);
                    }
            }
        }
        const QRectF box = mesh.bounds();
        const double d0 = 1e-3 * std::max(box.width(), box.height());
        for (int c = 0; c < 2; ++c) {
            std::vector<int> eq(std::size_t(n), -1);
            int neq = 0;
            for (int k = 0; k < n; ++k) {
                if (state[std::size_t(k)] != 2) continue;
                const char sd = side[std::size_t(k)];
                const bool held = (sd & 4) || (sd & (c == 0 ? 2 : 1));
                if (!held) eq[std::size_t(k)] = neq++;
            }
            if (neq == 0) continue;
            std::vector<Eigen::Triplet<double>> trip;
            Eigen::VectorXd rhs = Eigen::VectorXd::Zero(neq);
            const TriangleRule& rule = triangleRule(sp.order() == 1 ? 1 : 2);
            for (int t = 0; t < nt; ++t) {
                if (!inAir(t)) continue;
                const int* dofs = sp.dofs(t);
                const std::array<int, 3>& v = mesh.triangles[std::size_t(t)];
                double far = 0;
                for (int i = 0; i < 3; ++i) far += dist[std::size_t(v[std::size_t(i)])] / 3;
                const double gamma = std::isfinite(far) ? 1 / (far + d0) : 1 / d0;
                double Ke[36] = {};
                Shape sh;
                double gx[6], gy[6];
                for (const auto& q : rule.points) {
                    shapeAt(sp.order(), q[0], q[1], sh);
                    const Space::Map m = sp.map(t, q[0], q[1]);
                    for (int i = 0; i < per; ++i) Space::gradient(m, sh.dxi[i], sh.deta[i], gx[i], gy[i]);
                    for (int i = 0; i < per; ++i)
                        for (int j = 0; j < per; ++j) Ke[i * per + j] += q[2] * std::abs(m.det) * gamma * (gx[i] * gx[j] + gy[i] * gy[j]);
                }
                for (int i = 0; i < per; ++i) {
                    const int qi = eq[std::size_t(dofs[i])];
                    if (qi < 0) continue;
                    for (int j = 0; j < per; ++j) {
                        const int qj = eq[std::size_t(dofs[j])];
                        if (qj >= 0) trip.emplace_back(qi, qj, Ke[i * per + j]);
                        else rhs[qi] -= Ke[i * per + j] * d[std::size_t(c * n + dofs[j])];
                    }
                }
            }
            Eigen::SparseMatrix<double> K(neq, neq);
            K.setFromTriplets(trip.begin(), trip.end());
            Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt(K);
            const Eigen::VectorXd x = ldlt.info() == Eigen::Success ? Eigen::VectorXd(ldlt.solve(rhs)) : Eigen::VectorXd();
            if (ldlt.info() != Eigen::Success || !x.allFinite()) {
                *error = tr("%1: where its air goes with %2 could not be found").arg(a_node->name(), solid.tag);
                return false;
            }
            for (int k = 0; k < n; ++k)
                if (eq[std::size_t(k)] >= 0) d[std::size_t(c * n + k)] = x[eq[std::size_t(k)]];
        }
    }
    fld.moved = std::make_shared<const std::vector<double>>(std::move(d));
    // The gap closed: an element of the air turned inside out (its J at a
    // point 0 or less) - the solid past its pull-in, or moved through it.
    const TriangleRule& rule = triangleRule(4);
    for (int t = 0; t < nt; ++t) {
        if (!inAir(t)) continue;
        Shape sh;
        for (const auto& q : rule.points) {
            shapeAt(sp.order(), q[0], q[1], sh);
            const Space::Map m = sp.map(t, q[0], q[1]);
            double F[2][2];
            fld.motion(t, sh, m, F);
            if (!(F[0][0] * F[1][1] - F[0][1] * F[1][0] > 0)) {
                *error = tr("%1: its gap has closed under %2 - its air turned inside out: past its pull-in voltage, %2 moved "
                            "further than the gap, or (within a few tenths of a percent of pull-in) the solve in turn ran away from "
                            "where they balance - a looser tolerance stops it there")
                             .arg(a_node->name(), solid.tag);
                return false;
            }
        }
    }
    return true;
}

bool ScalarProblem::solve(const SolveOptions& o, QString* error)
{
    Field& fld = field();
    const Space& sp = *fld.space;
    if (a_displacement && o.harmonic && o.frequency > 0) return solveHarmonic(o, error);
    a_harmonicW = 0;
    a_zeroFrequency = a_displacement && o.harmonic;
    const bool mass = o.mass != 0 && o.history && (a_heat || a_species || a_displacement);
    if (mass && !a_displacement)
        for (int d = 0; d < int(fld.domains.size()); ++d)
            if (fld.domains[std::size_t(d)] && !a_s.coefficients()[std::size_t(a_fi)].capacity[std::size_t(d)].isValid()) {
                *error = tr("%1: domain %2 has no density and heat capacity (rho, Cp): a step in time needs them")
                             .arg(a_node->name())
                             .arg(d + 1);
                return false;
            }
    const bool selfReading = a_reads.contains(a_fi);
    const bool newton = selfReading && o.nonlinear != QLatin1String("picard");
    // (A thermoelectric's: the T its currents were last solved with.)
    a_heldT.clear();
    for (const Thermo& th : a_thermo)
        if (th.currents >= 0) {
            a_heldT = fld.values;
            break;
        }
    // (Its currents set up - their σ - in this step or one before: a step
    // solving the heat transfer alone threw, reading a σ not there.)
    for (const Thermo& th : a_thermo) {
        if (th.currents < 0) continue;
        const auto& named = a_s.coefficients()[std::size_t(th.currents)].named;
        if (named.find(QStringLiteral("cxx")) == named.end()) {
            const QString cur = a_s.fields()[std::size_t(th.currents)].tag;
            *error = tr("%1: the heat a thermoelectric's current carries is %2's, not solved - solve %2 in this step too, or in one before")
                         .arg(a_node->name(), cur);
            return false;
        }
    }
    if (!a_patternReady && !buildEquations(error)) return false;
    if (a_mover >= 0 && !moveMesh(error)) return false;
    dirichletValues();
    a_coupledW = 0;
    // The values to start from: the field's own, the fixed ones as set.
    const int nd = dofCount();
    std::vector<double> u = fld.values;
    if (fld.count() > 1 && int(u.size()) == sp.size() * fld.count()) u.resize(std::size_t(sp.size()));
    if (int(u.size()) != nd) u.assign(std::size_t(nd), fld.initial);
    for (int dof = 0; dof < nd; ++dof) {
        if (a_eq[std::size_t(dof)] == -3) u[std::size_t(dof)] = a_dirichlet[std::size_t(dof)];
        else if (a_eq[std::size_t(dof)] == -1) u[std::size_t(dof)] = fld.initial;
    }
    // A group's values one (they start alike).
    for (int g = 0; g < int(a_terminals.size()); ++g) {
        if (a_groupEq[std::size_t(g)] < 0) continue;
        double first = NaN;
        for (int dof = 0; dof < sp.size(); ++dof)
            if (a_eq[std::size_t(dof)] == a_groupEq[std::size_t(g)]) {
                if (std::isnan(first)) first = u[std::size_t(dof)];
                u[std::size_t(dof)] = first;
            }
    }
    store(u);
    const double m = mass ? o.mass : 0.0;
    const int iterations = newton ? std::max(1, o.maxIterations) : 1;
    bool converged = !newton;
    for (int it = 0; it < iterations; ++it) {
        // Element matrices made again where something in them changes (a
        // coefficient or source of the fields or of t, Newton's); the
        // factorization where the matrix does.
        const bool have = !a_K.empty() && (!mass || !a_M.empty());
        // (Currents with their displacement current: K at rest has its
        // dielectrics in it, in time and the frequency domain not.)
        const bool stale = a_displacement && (a_builtMass < 0 || (a_builtMass == 0) != (m == 0));
        if (stale) a_factorized = false;
        if (!have || a_matrixVaries || a_sourcesVary || newton || stale) elementMatrices(newton, m, o.history);
        if (!a_factorized || a_matrixVaries || newton || a_factorJacobian || a_factorMass != m) {
            assemble(newton, m);
            if (!a_system.factorize(!newton && a_symmetric, o.solver, o.tolerance, a_node->name(), &a_s.log, error)) return false;
            a_factorized = true;
            a_factorMass = m;
            a_factorJacobian = newton;
        }
        const Eigen::VectorXd r = residual(u, true, m, o.history);
        Eigen::VectorXd delta;
        if (!a_system.solve(r, delta, a_node->name(), error)) return false;
        double change = 0, size = 0;
        for (int dof = 0; dof < nd; ++dof) {
            const int q = a_eq[std::size_t(dof)];
            if (q < 0) continue;
            u[std::size_t(dof)] += delta[q];
            change = std::max(change, std::abs(delta[q]));
            size = std::max(size, std::abs(u[std::size_t(dof)]));
        }
        store(u);
        if (newton) {
            if (change <= o.tolerance * (size + 1e-30) || change == 0) {
                converged = true;
                a_s.log << tr("%1: Newton converged in %2 steps").arg(a_node->name()).arg(it + 1);
                break;
            }
        }
    }
    if (!converged) a_s.log << tr("Warning: %1: Newton's method did not converge in %2 steps").arg(a_node->name()).arg(iterations);
    a_converged = converged;
    // Not solved: its initial value there (another physics may read it).
    for (double& v : fld.values)
        if (std::isnan(v)) v = fld.initial;
    fld.solved = true;
    // What flows out of each terminal: its charge (current); K and F at the
    // values found, after Newton's steps.
    if (newton) elementMatrices(false, m, o.history);
    const std::vector<double> rr = reactions(u, true, a_displacement ? m : 0.0, o.history);
    // (Currents in time: their potential's rate ∂V/∂t, the displacement
    // current's, after their imaginary part.)
    if (a_displacement && fld.count() > 2) {
        const std::size_t n = std::size_t(sp.size());
        for (std::size_t k = 0; k < n && k < u.size(); ++k)
            fld.values[2 * n + k] = m > 0 && a_eq[k] != -1 ? m * u[k] - (k < o.history->size() ? (*o.history)[k] : 0.0) : 0.0;
    }
    fld.terminals.clear();
    for (int g = 0; g < int(a_terminals.size()); ++g) {
        const TerminalDef& term = a_terminals[std::size_t(g)];
        Field::Terminal out;
        out.name = term.name;
        out.floating = term.floating;
        double charge = 0, potential = NaN;
        for (int dof = 0; dof < int(u.size()); ++dof) {
            if (a_dofTerminal[std::size_t(dof)] != g) continue;
            if (term.floating) potential = u[std::size_t(dof)];
            else {
                charge += rr[std::size_t(dof)];
                potential = u[std::size_t(dof)];
            }
        }
        if (term.floating) charge = term.value.isConstant() ? term.value.constant() : NaN;
        out.charge = charge;
        out.potential = potential;
        fld.terminals.push_back(out);
    }
    // The energy (es), the power (ec): u K u over the elements.
    double energy = 0;
    const int per = sp.perElement();
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = a_s.mesh().domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(per * per)];
        const double* Kd = a_Kd.empty() ? nullptr : &a_Kd[std::size_t(t) * std::size_t(per * per)];
        const int* dofs = dofsOf(t);
        for (int i = 0; i < per; ++i)
            for (int j = 0; j < per; ++j) energy += u[std::size_t(dofs[i])] * (K[i * per + j] - (Kd ? Kd[i * per + j] : 0.0)) * u[std::size_t(dofs[j])];
    }
    // (A Seebeck current's power too: J·E = σ |E|² + Js·E, Js·E's ∫ -u·Fs.)
    if (a_seebeck)
        for (int t = 0; t < sp.elements(); ++t) {
            const int* dofs = dofsOf(t);
            for (int i = 0; i < per; ++i) energy -= u[std::size_t(dofs[i])] * a_Fs[std::size_t(t) * std::size_t(per) + std::size_t(i)];
        }
    a_energy = energy;
    // The heat made: the sources' integral (F's sum) and the boundaries'
    // (not what a film exchanges with the outside).
    double total = 0;
    for (double f : a_F) total += f;
    for (const EdgeTerm& et : a_edges) total += et.made;
    a_totalSource = total;
    fld.matrix.clear();
    if (o.sweep && !sweepTerminals(o.solver, o.tolerance, error)) return false;
    return true;
}

bool ScalarProblem::solveHarmonic(const SolveOptions& o, QString* error)
{
    using cd = std::complex<double>;
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const QString name = a_node->name();
    const double w = 2 * M_PI * o.frequency;
    if (!a_patternReady && !buildEquations(error)) return false;
    dirichletValues();
    // K (σ), F, M (ε ∇N·∇N) at the fields as they are.
    elementMatrices(false, 1.0, nullptr);
    a_builtMass = -1;
    a_factorized = false;
    a_zeroFrequency = false;
    const int per = sp.perElement(), ne = sp.order() == 1 ? 2 : 3, nd = sp.size();
    const std::size_t pp = std::size_t(per * per);
    ComplexSystem system;
    system.setPattern(a_neq, [&](const std::function<void(const int*, int)>& element) {
        int local[6];
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            for (int i = 0; i < per; ++i) local[i] = a_eq[std::size_t(dofsOf(t)[i])];
            element(local, per);
        }
    });
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * pp];
        const double* M = &a_M[std::size_t(t) * pp];
        const int* dofs = dofsOf(t);
        for (int i = 0; i < per; ++i) {
            const int qi = a_eq[std::size_t(dofs[i])];
            if (qi < 0) continue;
            for (int j = 0; j < per; ++j) {
                const int qj = a_eq[std::size_t(dofs[j])];
                if (qj >= 0) system.add(qi, qj, cd(K[i * per + j], w * M[i * per + j]));
            }
        }
    }
    for (const EdgeTerm& et : a_edges)
        for (int i = 0; i < ne; ++i) {
            const int qi = a_eq[std::size_t(et.dofs[std::size_t(i)])];
            if (qi < 0) continue;
            for (int j = 0; j < ne; ++j) {
                const int qj = a_eq[std::size_t(et.dofs[std::size_t(j)])];
                if (qj >= 0) system.add(qi, qj, et.K[i * 3 + j]);
            }
        }
    if (!system.factorize(name, error, true)) return false;
    // jω M u at each row (its equation's), for the right-hand side and the
    // terminals' currents.
    auto massTimes = [&](const std::vector<double>& u) {
        std::vector<double> mu(std::size_t(nd), 0.0);
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            const double* M = &a_M[std::size_t(t) * pp];
            const int* dofs = dofsOf(t);
            for (int i = 0; i < per; ++i)
                for (int j = 0; j < per; ++j) mu[std::size_t(dofs[i])] += M[i * per + j] * u[std::size_t(dofs[j])];
        }
        return mu;
    };
    // Solved from the held values \a held (by dof; with the sources and the
    // fed currents, \a sources): the potential, real and imaginary.
    auto solveFrom = [&](const std::vector<double>& held, bool sources, std::vector<double>& ur, std::vector<double>& ui) {
        const Eigen::VectorXd r = residual(held, sources, 0, nullptr);
        const std::vector<double> mu = massTimes(held);
        Eigen::VectorXcd rhs(a_neq);
        for (int q = 0; q < a_neq; ++q) rhs[q] = r[q];
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] >= 0) rhs[a_eq[std::size_t(dof)]] -= cd(0, w * mu[std::size_t(dof)]);
        Eigen::VectorXcd x;
        if (!system.solve(rhs, x, name, error)) return false;
        if (!x.allFinite()) {
            *error = tr("%1: its solution at %2 is not finite").arg(name, formatQuantity(o.frequency, Dim::of(0, 0, -1)));
            return false;
        }
        ur = held;
        ui.assign(std::size_t(nd), 0.0);
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] >= 0) {
                ur[std::size_t(dof)] = held[std::size_t(dof)] + x[a_eq[std::size_t(dof)]].real();
                ui[std::size_t(dof)] = x[a_eq[std::size_t(dof)]].imag();
            }
        return true;
    };
    // What flows out where it is held: (K + jωM) u - F.
    auto currents = [&](const std::vector<double>& ur, const std::vector<double>& ui, bool sources, std::vector<double>& rr, std::vector<double>& ri) {
        rr = reactions(ur, sources);
        ri = reactions(ui, false);
        const std::vector<double> mr = massTimes(ur), mi = massTimes(ui);
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] == -3) {
                rr[std::size_t(dof)] -= w * mi[std::size_t(dof)];
                ri[std::size_t(dof)] += w * mr[std::size_t(dof)];
            }
    };
    std::vector<double> held(std::size_t(nd), 0.0);
    for (int dof = 0; dof < nd; ++dof)
        if (a_eq[std::size_t(dof)] == -3) held[std::size_t(dof)] = a_dirichlet[std::size_t(dof)];
    std::vector<double> ur, ui;
    if (!solveFrom(held, true, ur, ui)) return false;
    fld.values.assign(std::size_t(nd) * std::size_t(std::max(1, fld.count())), 0.0);
    std::copy(ur.begin(), ur.end(), fld.values.begin());
    if (fld.count() > 1) std::copy(ui.begin(), ui.end(), fld.values.begin() + nd);
    fld.unknowns = nd;
    fld.solved = true;
    a_harmonicW = w;
    a_converged = true;
    // Its terminals: the current out of each, its potential.
    std::vector<double> rr, ri;
    currents(ur, ui, true, rr, ri);
    fld.terminals.clear();
    for (int g = 0; g < int(a_terminals.size()); ++g) {
        const TerminalDef& term = a_terminals[std::size_t(g)];
        Field::Terminal out;
        out.name = term.name;
        out.floating = term.floating;
        out.potential = out.potentialIm = NaN;
        for (int dof = 0; dof < nd; ++dof) {
            if (a_dofTerminal[std::size_t(dof)] != g) continue;
            out.potential = ur[std::size_t(dof)];
            out.potentialIm = ui[std::size_t(dof)];
            if (!term.floating) {
                out.charge += rr[std::size_t(dof)];
                out.chargeIm += ri[std::size_t(dof)];
            }
        }
        if (term.floating) {
            out.charge = term.value.isConstant() ? term.value.constant() : NaN;
            out.chargeIm = 0;
        }
        fld.terminals.push_back(out);
    }
    // The power dissipated, its time average ½ (ur K ur + ui K ui).
    double power = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * pp];
        const int* dofs = dofsOf(t);
        for (int i = 0; i < per; ++i)
            for (int j = 0; j < per; ++j)
                power += 0.5 * K[i * per + j] * (ur[std::size_t(dofs[i])] * ur[std::size_t(dofs[j])] + ui[std::size_t(dofs[i])] * ui[std::size_t(dofs[j])]);
    }
    a_energy = power;
    // Each voltage terminal at 1 V, the others and every other held value at
    // 0, no sources: the admittance matrix Y = G + jωC.
    fld.matrix.clear();
    a_Yim.clear();
    if (!o.sweep) return true;
    std::vector<int> voltage;
    for (int g = 0; g < int(a_terminals.size()); ++g)
        if (!a_terminals[std::size_t(g)].floating) voltage.push_back(g);
    if (voltage.empty()) return true;
    const std::size_t n = voltage.size();
    fld.matrix.assign(n, std::vector<double>(n, 0.0));
    a_Yim.assign(n, std::vector<double>(n, 0.0));
    for (std::size_t j = 0; j < n; ++j) {
        std::vector<double> one(std::size_t(nd), 0.0);
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] == -3) one[std::size_t(dof)] = a_dofTerminal[std::size_t(dof)] == voltage[j] ? 1 : 0;
        std::vector<double> vr, vi, cr, ci;
        if (!solveFrom(one, false, vr, vi)) return false;
        currents(vr, vi, false, cr, ci);
        for (std::size_t i = 0; i < n; ++i)
            for (int dof = 0; dof < nd; ++dof)
                if (a_dofTerminal[std::size_t(dof)] == voltage[i] && a_eq[std::size_t(dof)] == -3) {
                    fld.matrix[i][j] += cr[std::size_t(dof)];
                    a_Yim[i][j] += ci[std::size_t(dof)];
                }
    }
    std::vector<Field::Terminal> ordered;
    for (int g : voltage) ordered.push_back(fld.terminals[std::size_t(g)]);
    for (int g = 0; g < int(a_terminals.size()); ++g)
        if (a_terminals[std::size_t(g)].floating) ordered.push_back(fld.terminals[std::size_t(g)]);
    fld.terminals = ordered;
    return true;
}

bool ScalarProblem::sweepTerminals(const QString& solver, double tolerance, QString* error)
{
    // Each voltage terminal at 1 V, the others and every other fixed value
    // at 0, no sources: K alone, factorized.
    Field& fld = field();
    std::vector<int> voltage;
    for (int g = 0; g < int(a_terminals.size()); ++g)
        if (!a_terminals[std::size_t(g)].floating) voltage.push_back(g);
    if (voltage.empty()) return true;
    if (!a_factorized || a_factorMass != 0 || a_factorJacobian || a_matrixVaries) {
        assemble(false, 0);
        if (!a_system.factorize(a_symmetric, solver, tolerance, a_node->name(), &a_s.log, error)) return false;
        a_factorized = true;
        a_factorMass = 0;
        a_factorJacobian = false;
    }
    const int n = int(voltage.size());
    fld.matrix.assign(std::size_t(n), std::vector<double>(std::size_t(n), 0));
    const int nd = fld.space->size();
    for (int j = 0; j < n; ++j) {
        std::vector<double> u(std::size_t(nd), 0);
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] == -3) u[std::size_t(dof)] = a_dofTerminal[std::size_t(dof)] == voltage[std::size_t(j)] ? 1 : 0;
        Eigen::VectorXd delta;
        if (!a_system.solve(residual(u, false, 0, nullptr), delta, a_node->name(), error)) return false;
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] >= 0) u[std::size_t(dof)] += delta[a_eq[std::size_t(dof)]];
        const std::vector<double> rj = reactions(u, false);
        for (int i = 0; i < n; ++i) {
            double q = 0;
            for (int dof = 0; dof < nd; ++dof)
                if (a_dofTerminal[std::size_t(dof)] == voltage[std::size_t(i)] && a_eq[std::size_t(dof)] == -3) q += rj[std::size_t(dof)];
            fld.matrix[std::size_t(i)][std::size_t(j)] = q;
        }
    }
    // Its terminals' names in the matrix's order.
    std::vector<Field::Terminal> ordered;
    for (int g : voltage) ordered.push_back(fld.terminals[std::size_t(g)]);
    for (int g = 0; g < int(a_terminals.size()); ++g)
        if (a_terminals[std::size_t(g)].floating) ordered.push_back(fld.terminals[std::size_t(g)]);
    fld.terminals = ordered;
    return true;
}

bool ScalarProblem::terminalMatrices(const QStringList& names, TerminalMatrices* out, QString* error)
{
    // Assembled without sources, factorized once; each terminal at 1 V in
    // turn, every other fixed value at 0.
    elementMatrices(false, 0, nullptr);
    if (!buildEquations(error)) return false;
    std::vector<int> groups;
    for (const QString& name : names) {
        int g = -1;
        for (int i = 0; i < int(a_terminals.size()); ++i)
            if (a_terminals[std::size_t(i)].name == name && !a_terminals[std::size_t(i)].floating) g = i;
        if (g < 0) {
            *error = tr("%1 has no terminal %2 at a voltage").arg(a_node->name(), name);
            return false;
        }
        groups.push_back(g);
    }
    assemble(false, 0);
    if (!a_system.factorize(a_symmetric, QStringLiteral("direct"), 1e-9, a_node->name(), &a_s.log, error)) return false;
    const Field& fld = field();
    const Space& sp = *fld.space;
    const int nd = sp.size();
    const std::size_t n = groups.size();
    std::vector<std::vector<double>> u(n);
    out->C.assign(n, std::vector<double>(n, 0));
    for (std::size_t j = 0; j < n; ++j) {
        std::vector<double>& uj = u[j];
        uj.assign(std::size_t(nd), 0);
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] == -3) uj[std::size_t(dof)] = a_dofTerminal[std::size_t(dof)] == groups[j] ? 1 : 0;
        Eigen::VectorXd delta;
        if (!a_system.solve(residual(uj, false, 0, nullptr), delta, a_node->name(), error)) return false;
        for (int dof = 0; dof < nd; ++dof)
            if (a_eq[std::size_t(dof)] >= 0) uj[std::size_t(dof)] += delta[a_eq[std::size_t(dof)]];
        const std::vector<double> r = reactions(uj, false);
        for (std::size_t i = 0; i < n; ++i)
            for (int dof = 0; dof < nd; ++dof)
                if (a_dofTerminal[std::size_t(dof)] == groups[i] && a_eq[std::size_t(dof)] == -3) out->C[i][j] += r[std::size_t(dof)];
    }
    out->Gd.assign(n, std::vector<double>(n, 0));
    out->Gs.assign(n, std::vector<double>(n, 0));
    if (a_vacuum || !a_es) return true;
    // ∫ ∇φ_i·T ∇φ_j over the physics, T the loss tensors in the plane:
    // ε0 εr tan δ and σ.
    const Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    const char* parts[4] = {"xx", "xy", "yx", "yy"};
    const std::vector<Expression>* loss[2][4];
    for (int k = 0; k < 4; ++k) {
        loss[0][k] = &coef.named.at(QStringLiteral("epsim") + QString::fromLatin1(parts[k]));
        loss[1][k] = &coef.named.at(QStringLiteral("sigma") + QString::fromLatin1(parts[k]));
    }
    const Mesh& mesh = a_s.mesh();
    const int per = sp.perElement();
    PointEvaluator ev(a_s);
    Shape sh;
    double gx[6], gy[6];
    std::vector<double> ex(n), ey(n);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const Expression* e[2][4];
        bool any = false, constant = true;
        for (int m = 0; m < 2; ++m)
            for (int k = 0; k < 4; ++k) {
                e[m][k] = &(*loss[m][k])[std::size_t(dom)];
                if (!e[m][k]->isValid()) continue;
                constant = constant && e[m][k]->isConstant();
                any = any || !e[m][k]->isConstant() || e[m][k]->constant() != 0;
            }
        if (!any) continue;
        const int* dofs = sp.dofs(t);
        const TriangleRule& rule = triangleRule(sp.curved(t) || a_s.axisymmetric() ? 5 : (sp.order() == 1 ? 2 : 4));
        for (const auto& q : rule.points) {
            shapeAt(sp.order(), q[0], q[1], sh);
            const Space::Map m = sp.map(t, q[0], q[1]);
            const double w = q[2] * std::abs(m.det) * a_s.weight(m.x);
            if (!constant) ev.moveTo(t, q[0], q[1]);
            double T[2][4];
            for (int mm = 0; mm < 2; ++mm)
                for (int k = 0; k < 4; ++k) {
                    const Expression& x = *e[mm][k];
                    double v = !x.isValid() ? 0.0 : x.isConstant() ? x.constant() : ev.eval(x);
                    T[mm][k] = std::isfinite(v) ? v : 0.0;
                }
            for (int k = 0; k < 4; ++k) T[0][k] *= Eps0;
            for (int i = 0; i < per; ++i) Space::gradient(m, sh.dxi[i], sh.deta[i], gx[i], gy[i]);
            for (std::size_t a = 0; a < n; ++a) {
                ex[a] = ey[a] = 0;
                for (int i = 0; i < per; ++i) {
                    ex[a] += gx[i] * u[a][std::size_t(dofs[i])];
                    ey[a] += gy[i] * u[a][std::size_t(dofs[i])];
                }
            }
            for (std::size_t a = 0; a < n; ++a)
                for (std::size_t b = 0; b < n; ++b) {
                    for (int mm = 0; mm < 2; ++mm) {
                        const double v = ex[a] * (T[mm][0] * ex[b] + T[mm][1] * ey[b]) + ey[a] * (T[mm][2] * ex[b] + T[mm][3] * ey[b]);
                        (mm == 0 ? out->Gd : out->Gs)[a][b] += w * v;
                    }
                }
        }
    }
    return true;
}

// ------------------------------------------------------------------ Globals

QString matrixName(const QString& tag, const QString& letter, const QString& a, const QString& b)
{
    return tag + QLatin1Char('.') + letter + QLatin1Char('_') + a + QLatin1Char('_') + b;
}

void ScalarProblem::store(const std::vector<double>& u)
{
    Field& fld = field();
    fld.values = u;
    // (An electrostatics' imaginary part, nought: not among its unknowns.)
    if (fld.count() > 1) fld.values.resize(u.size() * std::size_t(fld.count()), 0.0);
    fld.unknowns = fld.count() > 1 ? int(u.size()) : -1;
}

bool ScalarProblem::block(Block* out, QString* error)
{
    if (!a_es) return Problem::block(out, error);
    if (a_reads.contains(a_fi)) {
        *error = tr("%1: its permittivity reads its own field - it cannot be solved with a piezoelectric solid in the frequency domain")
                     .arg(a_node->name());
        return false;
    }
    if (!a_patternReady && !buildEquations(error)) return false;
    dirichletValues();
    // (Its matrices without the solid's polarization: the solid's system
    // has it as its coupling.)
    a_unpolarized = true;
    elementMatrices(false, 0, nullptr);
    a_unpolarized = false;
    a_factorized = false;
    Field& fld = field();
    const Space& sp = *fld.space;
    const int per = sp.perElement();
    const std::size_t pp = std::size_t(per * per);
    const Mesh& mesh = a_s.mesh();
    out->space = &sp;
    out->neq = a_neq;
    out->eq = a_eq;
    out->fixed.assign(std::size_t(sp.size()), NaN);
    std::vector<double> u(std::size_t(sp.size()), 0.0);
    for (int dof = 0; dof < sp.size(); ++dof)
        if (a_eq[std::size_t(dof)] == -3 && std::isfinite(a_dirichlet[std::size_t(dof)])) {
            u[std::size_t(dof)] = a_dirichlet[std::size_t(dof)];
            out->fixed[std::size_t(dof)] = a_dirichlet[std::size_t(dof)];
        }
    // Its rows negated, -Kφφ φ = -F (with the solid's [A, C; Cᵀ, -Kφφ]: σ =
    // C S + eᵀ∇φ, -∇·(ε∇φ) + ∇·(e S) = 0); C the solid's (its e).
    out->entries.clear();
    out->coupling.clear();
    // (Quasi-static: no resonance of its own.)
    out->lossless = false;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * pp];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i) {
            const int qi = a_eq[std::size_t(dofs[i])];
            if (qi < 0) continue;
            for (int j = 0; j < per; ++j) {
                const int qj = a_eq[std::size_t(dofs[j])];
                if (qj >= 0) out->entries.push_back({qi, qj, -K[i * per + j]});
            }
        }
    }
    const int ne = sp.order() == 1 ? 2 : 3;
    for (const EdgeTerm& et : a_edges) {
        const std::array<int, 3>& dofs = et.dofs;
        for (int i = 0; i < ne; ++i) {
            const int qi = a_eq[std::size_t(dofs[std::size_t(i)])];
            if (qi < 0) continue;
            for (int j = 0; j < ne; ++j) {
                const int qj = a_eq[std::size_t(dofs[std::size_t(j)])];
                if (qj >= 0) out->entries.push_back({qi, qj, -et.K[i * 3 + j]});
            }
        }
    }
    // F - K u, u the fixed values (nought elsewhere); a floating group's
    // charge.
    const Eigen::VectorXd r = residual(u, true, 0, nullptr);
    out->rhs.assign(std::size_t(r.size()), 0.0);
    for (Eigen::Index q = 0; q < r.size(); ++q) out->rhs[std::size_t(q)] = -r[q];
    return true;
}

void ScalarProblem::takeSolved(const std::vector<std::complex<double>>& value, const std::vector<std::complex<double>>& reaction, double w)
{
    Field& fld = field();
    const Space& sp = *fld.space;
    const std::size_t n = std::size_t(sp.size());
    std::vector<double> re(n), im(n);
    for (std::size_t k = 0; k < n; ++k) {
        re[k] = std::isfinite(value[k].real()) ? value[k].real() : fld.initial;
        im[k] = std::isfinite(value[k].imag()) ? value[k].imag() : 0.0;
    }
    fld.values = re;
    fld.values.resize(n * std::size_t(std::max(1, fld.count())), 0.0);
    if (fld.count() > 1) std::copy(im.begin(), im.end(), fld.values.begin() + std::ptrdiff_t(n));
    fld.solved = true;
    fld.unknowns = -1;
    a_converged = true;
    a_coupledW = w;
    // Each terminal's charge, in phase and in quadrature: K φ - F at its
    // fixed degrees of freedom (F in phase: the drive's), less the solid's
    // coupling there, Cᵀu.
    const std::vector<double> rr = reactions(re, true), ri = reactions(im, false);
    fld.terminals.clear();
    for (int g = 0; g < int(a_terminals.size()); ++g) {
        const TerminalDef& term = a_terminals[std::size_t(g)];
        Field::Terminal out;
        out.name = term.name;
        out.floating = term.floating;
        std::complex<double> charge = 0, potential = NaN;
        for (std::size_t dof = 0; dof < n; ++dof) {
            if (a_dofTerminal[dof] != g) continue;
            potential = std::complex<double>(re[dof], im[dof]);
            if (!term.floating) charge += std::complex<double>(rr[dof], ri[dof]) - reaction[dof];
        }
        if (term.floating) charge = term.value.isConstant() ? term.value.constant() : NaN;
        out.charge = charge.real();
        out.chargeIm = charge.imag();
        out.potential = potential.real();
        out.potentialIm = potential.imag();
        fld.terminals.push_back(out);
    }
    // Its energy over a cycle: (φr K φr + φi K φi) / 4, here twice that.
    double energy = 0;
    const int per = sp.perElement();
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = a_s.mesh().domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(per * per)];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i)
            for (int j = 0; j < per; ++j) {
                const std::size_t a = std::size_t(dofs[i]), b = std::size_t(dofs[j]);
                energy += 0.5 * (re[a] * K[i * per + j] * re[b] + im[a] * K[i * per + j] * im[b]);
            }
    }
    a_energy = energy;
    fld.matrix.clear();
}

void ScalarProblem::setGlobals()
{
    Solution& s = a_s;
    Field& f = field();
    const QString p = f.tag + QLatin1Char('.');
    const Dim charge = a_es ? Dim::charge() : Dim::current();
    const QString q = a_es ? QStringLiteral("Q") : QStringLiteral("I");
    for (const Field::Terminal& t : f.terminals) {
        if (a_heat || a_species) break;
        s.setGlobal(p + QStringLiteral("V_") + t.name, t.potential, Dim::voltage(), tr("terminal %1's potential").arg(t.name));
        s.setGlobal(p + q + QLatin1Char('_') + t.name, t.charge, charge,
                    a_es ? tr("terminal %1's charge").arg(t.name) : tr("the current out of terminal %1").arg(t.name));
        if (a_harmonicW > 0 || a_zeroFrequency) {
            // Currents in the frequency domain: the imaginary parts, the
            // admittance I/V (at 0 Hz its solution at rest's, real).
            const std::complex<double> V(t.potential, t.potentialIm), I(t.charge, t.chargeIm);
            s.setGlobal(p + QStringLiteral("V_") + t.name + QStringLiteral("_im"), V.imag(), Dim::voltage(),
                        tr("terminal %1's potential, its imaginary part (the frequency domain's)").arg(t.name));
            s.setGlobal(p + QStringLiteral("I_") + t.name + QStringLiteral("_im"), I.imag(), Dim::current(),
                        tr("the current out of terminal %1, its imaginary part (the frequency domain's)").arg(t.name));
            if (!t.floating && std::abs(V) > 0) {
                const std::complex<double> Y = I / V;
                s.setGlobal(p + QStringLiteral("Y_") + t.name, Y.real(), Dim::conductance(), tr("terminal %1's admittance I/V").arg(t.name));
                s.setGlobal(p + QStringLiteral("Y_") + t.name + QStringLiteral("_im"), Y.imag(), Dim::conductance(),
                            tr("terminal %1's admittance, its imaginary part").arg(t.name));
            }
        }
        if (a_coupledW > 0) {
            // Solved with a piezoelectric solid in the frequency domain: the
            // imaginary parts; the current into the terminal, I = jωQ, and
            // its admittance I/V.
            const std::complex<double> V(t.potential, t.potentialIm), Q(t.charge, t.chargeIm);
            const std::complex<double> I = std::complex<double>(0, a_coupledW) * Q;
            s.setGlobal(p + QStringLiteral("V_") + t.name + QStringLiteral("_im"), V.imag(), Dim::voltage(),
                        tr("terminal %1's potential, its imaginary part (the frequency domain's)").arg(t.name));
            s.setGlobal(p + QStringLiteral("Q_") + t.name + QStringLiteral("_im"), Q.imag(), charge,
                        tr("terminal %1's charge, its imaginary part (the frequency domain's)").arg(t.name));
            s.setGlobal(p + QStringLiteral("I_") + t.name, I.real(), Dim::current(), tr("the current into terminal %1, jωQ").arg(t.name));
            s.setGlobal(p + QStringLiteral("I_") + t.name + QStringLiteral("_im"), I.imag(), Dim::current(),
                        tr("the current into terminal %1, its imaginary part").arg(t.name));
            if (!t.floating && std::abs(V) > 0) {
                const std::complex<double> Y = I / V;
                s.setGlobal(p + QStringLiteral("Y_") + t.name, Y.real(), Dim::conductance(), tr("terminal %1's admittance I/V").arg(t.name));
                s.setGlobal(p + QStringLiteral("Y_") + t.name + QStringLiteral("_im"), Y.imag(), Dim::conductance(),
                            tr("terminal %1's admittance, its imaginary part").arg(t.name));
            }
        }
    }
    const int n = int(f.matrix.size());
    if (n > 0 && a_harmonicW > 0 && int(a_Yim.size()) == n) {
        // Currents in the frequency domain: the admittance matrix Y = G + jωC
        // - its real and imaginary parts, G and C.
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) {
                const QString a = f.terminals[std::size_t(i)].name, b = f.terminals[std::size_t(j)].name;
                const double g = f.matrix[std::size_t(i)][std::size_t(j)], b2 = a_Yim[std::size_t(i)][std::size_t(j)];
                s.setGlobal(matrixName(f.tag, QStringLiteral("Y"), a, b), g, Dim::conductance(), tr("admittance matrix, %1 %2").arg(a, b));
                s.setGlobal(matrixName(f.tag, QStringLiteral("Y"), a, b) + QStringLiteral("_im"), b2, Dim::conductance(),
                            tr("admittance matrix, %1 %2, its imaginary part").arg(a, b));
                s.setGlobal(matrixName(f.tag, QStringLiteral("G"), a, b), g, Dim::conductance(), tr("conductance matrix, %1 %2 (the admittance's real part)").arg(a, b));
                s.setGlobal(matrixName(f.tag, QStringLiteral("C"), a, b), b2 / a_harmonicW, Dim::capacitance(),
                            tr("capacitance matrix, %1 %2 (the admittance's imaginary part over ω)").arg(a, b));
                if (a.size() == 1 && b.size() == 1) {
                    s.setGlobal(p + QStringLiteral("G") + a + b, g, Dim::conductance());
                    s.setGlobal(p + QStringLiteral("C") + a + b, b2 / a_harmonicW, Dim::capacitance());
                }
            }
    } else if (n > 0) {
        // (Currents at 0 Hz in the frequency domain: Y the conductance, its
        // imaginary part nought; C, Im Y/ω, none there.)
        if (a_zeroFrequency)
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    const QString a = f.terminals[std::size_t(i)].name, b = f.terminals[std::size_t(j)].name;
                    s.setGlobal(matrixName(f.tag, QStringLiteral("Y"), a, b), f.matrix[std::size_t(i)][std::size_t(j)], Dim::conductance(),
                                tr("admittance matrix, %1 %2").arg(a, b));
                    s.setGlobal(matrixName(f.tag, QStringLiteral("Y"), a, b) + QStringLiteral("_im"), 0.0, Dim::conductance(),
                                tr("admittance matrix, %1 %2, its imaginary part").arg(a, b));
                    s.setGlobal(matrixName(f.tag, QStringLiteral("C"), a, b), NaN, Dim::capacitance(),
                                tr("capacitance matrix, %1 %2 (the admittance's imaginary part over ω: none at 0 Hz)").arg(a, b));
                    if (a.size() == 1 && b.size() == 1) s.setGlobal(p + QStringLiteral("C") + a + b, NaN, Dim::capacitance());
                }
        const QString letter = a_es ? QStringLiteral("C") : QStringLiteral("G");
        const Dim dim = a_es ? Dim::capacitance() : Dim::conductance();
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) {
                const QString a = f.terminals[std::size_t(i)].name, b = f.terminals[std::size_t(j)].name;
                const double v = f.matrix[std::size_t(i)][std::size_t(j)];
                const QString what = a_es ? tr("capacitance matrix, %1 %2").arg(a, b) : tr("conductance matrix, %1 %2").arg(a, b);
                s.setGlobal(matrixName(f.tag, letter, a, b), v, dim, what);
                if (a.size() == 1 && b.size() == 1) s.setGlobal(p + letter + a + b, v, dim, what);
            }
        if (a_ec) {
            // The resistance of the first terminal to the others and the
            // grounds; the matrix's inverse.
            s.setGlobal(p + QStringLiteral("R"), 1.0 / f.matrix[0][0], Dim::resistance(),
                        tr("resistance from terminal %1 to the others and the grounds").arg(f.terminals[0].name));
            Eigen::MatrixXd g(n, n);
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) g(i, j) = f.matrix[std::size_t(i)][std::size_t(j)];
            Eigen::FullPivLU<Eigen::MatrixXd> lu(g);
            if (lu.isInvertible()) {
                const Eigen::MatrixXd r = lu.inverse();
                for (int i = 0; i < n; ++i)
                    for (int j = 0; j < n; ++j) {
                        const QString a = f.terminals[std::size_t(i)].name, b = f.terminals[std::size_t(j)].name;
                        s.setGlobal(matrixName(f.tag, QStringLiteral("R"), a, b), r(i, j), Dim::resistance(),
                                    tr("resistance matrix, %1 %2").arg(a, b));
                        if (a.size() == 1 && b.size() == 1) s.setGlobal(p + QStringLiteral("R") + a + b, r(i, j), Dim::resistance());
                    }
            }
        }
    }
    if (a_es) s.setGlobal(p + QStringLiteral("W"), 0.5 * a_energy, Dim::of(2, 1, -2), tr("electric energy"));
    if (a_ec) s.setGlobal(p + QStringLiteral("P"), a_energy, Dim::power(), tr("power dissipated (in the frequency domain its time average)"));
    if (a_heat || a_species) {
        double tmax = -INFINITY, tmin = INFINITY;
        const Mesh& mesh = s.mesh();
        for (int t = 0; t < f.space->elements(); ++t) {
            const int d = mesh.domain[std::size_t(t)];
            if (d < 0 || !f.domains[std::size_t(d)]) continue;
            for (int i = 0; i < f.space->perElement(); ++i) {
                const double v = f.values[std::size_t(dofsOf(t)[i])];
                tmax = std::max(tmax, v);
                tmin = std::min(tmin, v);
            }
        }
        if (a_species) {
            const Dim conc = Dim::of(-3, 0, 0, 0, 0, 1);
            s.setGlobal(p + QStringLiteral("cmax"), tmax, conc, tr("highest concentration"));
            s.setGlobal(p + QStringLiteral("cmin"), tmin, conc, tr("lowest concentration"));
            return;
        }
        s.setGlobal(p + QStringLiteral("Tmax"), tmax, Dim::temperature(), tr("highest temperature"));
        s.setGlobal(p + QStringLiteral("Tmin"), tmin, Dim::temperature(), tr("lowest temperature"));
        s.setGlobal(p + QStringLiteral("P"), a_totalSource, Dim::power(), tr("heat made by the sources"));
        if (!std::isnan(a_sink) && a_totalSource != 0)
            s.setGlobal(p + QStringLiteral("Rth"), (tmax - a_sink) / a_totalSource, Dim::of(-2, -1, 3, 0, 1),
                        tr("thermal resistance: (Tmax - the coolest boundary temperature) / P"));
    }
}

} // namespace

std::unique_ptr<Problem> makeScalarProblem(Solution& solution, int field)
{
    return std::make_unique<ScalarProblem>(solution, field);
}

bool scalarTerminalMatrices(Solution& s, int fi, const QStringList& terminals, bool vacuum, TerminalMatrices* out, QString* error)
{
    // A field of its own, on the same space; the coefficients put back after.
    const Field saved = s.fields()[std::size_t(fi)];
    const Solution::Coefficients coefficients = s.coefficients()[std::size_t(fi)];
    QString why;
    bool ok = false;
    {
        ScalarProblem p(s, fi, vacuum);
        ok = p.setup(&why) && p.terminalMatrices(terminals, out, &why);
    }
    s.coefficients()[std::size_t(fi)] = coefficients;
    s.fields()[std::size_t(fi)] = saved;
    if (!ok && error) *error = why;
    return ok;
}

double wallHeatTransfer(PointEvaluator& ev, int heat)
{
    // The fluid's on the wall at δw (the flow's velocity there too), the
    // wall's beyond: the law of the wall's ρ Cp uτ*/T+(δw+) between - the
    // flow's whose wall cell its triangle is. Not yet solved, the cell's
    // conduction across it.
    const Solution& s = ev.solution();
    const int tri = ev.triangle();
    if (tri < 0) return NaN;
    const int dom = s.mesh().domain[std::size_t(tri)];
    const Solution::Coefficients& coef = s.coefficients()[std::size_t(heat)];
    const auto prts = coef.named.find(QStringLiteral("Prt"));
    if (dom < 0 || prts == coef.named.end() || dom >= int(prts->second.size()) || !prts->second[std::size_t(dom)].isValid()) return NaN;
    const double k = ev.eval(coef.c[std::size_t(dom)]), prt = ev.eval(prts->second[std::size_t(dom)]);
    const double rhoCp = coef.capacity[std::size_t(dom)].isValid() ? ev.eval(coef.capacity[std::size_t(dom)]) : NaN;
    const double* cell = nullptr;
    for (const Field& f : s.fields())
        if (f.type == QLatin1String("flow") && f.wallCells && f.wallCells->size() >= 3 * std::size_t(tri + 1) && (*f.wallCells)[3 * std::size_t(tri)] > 0)
            cell = &(*f.wallCells)[3 * std::size_t(tri)];
    if (!cell || !(cell[1] > 0) || !(cell[2] > 0) || !(rhoCp > 0) || !(k > 0) || !(prt > 0)) {
        const std::array<int, 3>& tv = s.mesh().triangles[std::size_t(tri)];
        const double scale = s.mesh().unitScale;
        const QPointF a = s.mesh().nodes[std::size_t(tv[0])] * scale, b = s.mesh().nodes[std::size_t(tv[1])] * scale,
                      c = s.mesh().nodes[std::size_t(tv[2])] * scale;
        const double area = 0.5 * std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y()));
        const double longest = std::max({std::hypot(b.x() - a.x(), b.y() - a.y()), std::hypot(c.x() - b.x(), c.y() - b.y()),
                                         std::hypot(a.x() - c.x(), a.y() - c.y())});
        return k > 0 && area > 0 ? k * longest / area : NaN;
    }
    const double delta = cell[0] / 2, ut = cell[1], nu = cell[2];
    return rhoCp * ut / thermalPlus(ut * delta / nu, nu * rhoCp / k, prt);
}

} // namespace qucs_s::fem::detail
