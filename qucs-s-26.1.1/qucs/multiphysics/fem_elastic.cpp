/*
 * fem_elastic.cpp - solid mechanics: linear elasticity in plane stress,
 *                   plane strain or about an axis, its displacement (u, v)
 *                   on Lagrange elements; loads on boundaries and in
 *                   domains, a thermal strain α (T - Tref), constraints
 *                   fixed, prescribed or rolling; its eigenfrequencies,
 *                   K x = ω² M x, its harmonic response in a Frequency
 *                   Domain step - (K (1 + jη) + jω (αM + βK) - ω² M) u = F
 *                   - and, its inertia taken, its motion in time: M ü +
 *                   (αM + βK) u̇ + K u = F, its velocity stepped with it
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_edge.h"
#include "fem_problem.h"
#include "fem_sparse.h"

#include <Eigen/Dense>
#include <Eigen/Sparse>

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>

namespace qucs_s::fem::detail {

namespace {

/// A boundary's own constraint: the last feature's.
struct Constraint {
    enum Kind { None, Fixed, Displacement, Roller };
    Kind kind = None;
    bool x = false, y = false;   // which components a displacement sets
    Expression u0, v0;
};

/// A load on a boundary: a force per area, or a pressure.
struct Load {
    bool pressure = false;
    Expression fx, fy, p;
};

/// An anisotropic solid's D in the plane - its rows xx, yy, xy (rr, zz,
/// θθ, rz about the axis) - and D ε0 there, from its stiffness \a C (6x6,
/// Voigt's, the model's axes) and free strain \a S0 (engineering shears):
/// plane strain and about an axis its rows and columns, ε0's other
/// components held (C S0's rows); plane stress what is left with no stress
/// out of the plane (D = Cii - Cio Coo⁻¹ Coi, D ε0's in-plane part).
void anisotropicD(const double C[6][6], const double S0[6], bool axi, bool planeStress, double D[4][4], double sigma0[4])
{
    if (planeStress) {
        const int in[3] = {0, 1, 5}, out[3] = {2, 3, 4};
        Eigen::Matrix3d Cii, Cio, Coi, Coo;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) {
                Cii(i, j) = C[in[i]][in[j]];
                Cio(i, j) = C[in[i]][out[j]];
                Coi(i, j) = C[out[i]][in[j]];
                Coo(i, j) = C[out[i]][out[j]];
            }
        const Eigen::Matrix3d Dp = Cii - Cio * Coo.fullPivLu().solve(Coi);
        for (int i = 0; i < 3; ++i) {
            sigma0[i] = 0;
            for (int j = 0; j < 3; ++j) {
                D[i][j] = Dp(i, j);
                sigma0[i] += Dp(i, j) * S0[in[j]];
            }
        }
        return;
    }
    const int idx[4] = {0, 1, axi ? 2 : 5, 5};
    const int rows = axi ? 4 : 3;
    for (int i = 0; i < rows; ++i) {
        sigma0[i] = 0;
        for (int k = 0; k < 6; ++k) sigma0[i] += C[idx[i]][k] * S0[k];
        for (int j = 0; j < rows; ++j) D[i][j] = C[idx[i]][idx[j]];
    }
}

class ElasticProblem : public Problem
{
public:
    ElasticProblem(Solution& solution, int field) : Problem(solution, field) {}

    bool setup(QString* error) override;
    /// Its values: u, v, their imaginary parts and their velocities. Kept as
    /// a step before left them at rest or in time (a study in time goes on
    /// from there); else nought, and a study in time with its inertia solves
    /// it at rest at its start.
    void initialize() override;
    bool solve(const SolveOptions& options, QString* error) override;
    void setGlobals() override;
    /// A Frequency Domain step's: its response at each frequency.
    bool harmonic() const override { return true; }
    /// Its inertia in time (the physics' choice; else at rest at each time).
    bool hasMass() const override { return a_dynamic; }
    bool solvedAtRestFirst() const override { return a_dynamic && a_startAtRest; }
    /// Its natural frequencies, the \a count nearest \a guess (Hz; 0: the
    /// lowest) - an Eigenfrequency step's.
    int solveModes(const SolveOptions& options, int count, double guess, QString* error) override;
    void selectMode(int k) override;
    /// A piezoelectric solid's electrostatics, and the fluid of an
    /// Acoustic-Structure Boundary of it, solved with it as one system in
    /// the frequency domain.
    QStringList solvesWith() const override;
    void coupleWith(Problem* other) override
    {
        if (other) a_coupled.push_back(other);
        else a_coupled.clear();
    }

private:
    /// Its stiffness and loads by element; \a thermal false: no thermal
    /// strain among the loads - the frequency domain's and its modes',
    /// about the state at rest (a piezoelectric drive stays); \a solvedWith:
    /// the electrostatics solved with it, its domains' piezoelectric stress
    /// left out (the system has it as its coupling) - a domain another
    /// drives as that one's field stands.
    void elementMatrices(bool thermal = true, const QStringList& solvedWith = {});
    /// Its boundaries' loads (a_edgeLoads), of the solution's time.
    void boundaryLoads();
    /// A piezoelectric solid and its electrostatics \a es as one system at
    /// angular frequency \a w: the coupling's entries, by element (2 per x
    /// the potential's per).
    void couplingMatrices(const Space& es, std::vector<double>& C) const;
    /// Its mass by element, each component's own ∫ ρ Ni Nj; false and why
    /// where a domain has no density.
    bool elementMasses(QString* error);
    bool solveHarmonic(const SolveOptions& o, QString* error);
    /// A step in time, its inertia taken: the velocity w = c0 u - hu and its
    /// rate c0 w - hw (the step's), so (K (1 + c0 β) + M (c0² + c0 α)) u =
    /// F + ... - one system of the displacement, w after it.
    bool solveTransient(const SolveOptions& o, QString* error);
    /// False and why where a piezoelectric domain's electrostatics is not
    /// solved on it (its field there not finite) - but those of \a solvedWith,
    /// solved with it, judged as their system is assembled.
    bool piezoFieldsCover(QString* error, const QStringList& solvedWith = {}) const;
    /// The geometric stiffness of the stress as solved (the field as it
    /// is), by element and one component's: ∫ ∇Niᵀ σ0 ∇Nj in the plane's
    /// stresses, about the axis its hoop stress's σθθ Ni Nj / r² too
    /// (the radial component's alone).
    void geometricStiffness(std::vector<double>& Kg, std::vector<double>& Khoop) const;
    /// The strain energy ∫ Ws of the field as it is.
    void strainEnergy();
    /// Its kinetic energy ½ wᵀ M w, of the velocity as it is (in time).
    void kineticEnergy();
    /// Its Electrostatic Forces' loads on the boundaries (a_esLoads) and
    /// their sums: Maxwell's stress on each side, pulled back where the gap
    /// moved.
    void electrostaticLoads();
    bool buildEquations(QString* error);
    void constrainedValues();
    int n() const { return field().space->size(); }
    const Field& field() const { return a_s.fields()[std::size_t(a_fi)]; }
    using Problem::field;

    bool a_planeStress = false;
    std::vector<Constraint> a_constraints;      // by boundary
    std::vector<std::vector<Load>> a_loads;     // by boundary
    std::vector<std::vector<std::pair<Expression, Expression>>> a_body;   // by domain
    std::vector<Expression> a_thermalT, a_thermalRef;   // by domain (the expressions dT is made of)
    double a_emax = 0;
    /// An anisotropic domain's: its stiffness (6x6, Voigt's, the model's
    /// axes), its thermal expansion (xx, yy, zz, yz, xz, xy) and a
    /// piezoelectric solid's stress eᵀE - each empty where it has none.
    std::vector<std::array<Expression, 36>> a_C;
    std::vector<std::array<Expression, 6>> a_alpha, a_piezo, a_piezoIm;
    std::vector<char> a_anisotropic, a_hasPiezo;
    /// A piezoelectric domain's constants e, the model's axes: E's x and y
    /// rows (e[k * 6 + I]), and the electrostatics it reads (by domain;
    /// all of them, each once).
    std::vector<std::array<Expression, 12>> a_e;
    std::vector<QString> a_esOf;
    QStringList a_esTags;
    std::vector<Problem*> a_coupled;            // the physics it solves with (none: on its own)

    std::vector<int> a_eq;                      // by component * n + dof: its equation, -1 none, -3 fixed
    std::vector<int> a_constraintOf;            // by component * n + dof: the boundary that fixes it (-2: the axis)
    std::vector<double> a_fixed;                // their values
    int a_neq = 0;
    std::vector<double> a_K, a_F;               // by element: (2 per)² and 2 per
    struct Penalty {
        int edge;
        double K[36];                           // (2 * 3)²: the edge's dofs, x then y of each
    };
    std::vector<Penalty> a_penalties;           // an oblique roller's edges
    struct EdgeLoad {
        int edge;
        double F[6];
    };
    std::vector<EdgeLoad> a_edgeLoads;
    LinearSystem a_system;
    bool a_patternReady = false;
    bool a_varies = true;
    bool a_matrixVaries = true;                 // E, ν, Cij or ρ read a field or t (its matrix with them)
    bool a_dynamic = false;                     // its inertia in time (the physics' "In time")
    bool a_startAtRest = true;
    bool a_inTime = false;                      // its last solve a step in time's
    double a_systemMass = -1;                   // the c0 a_system is factorized for in time (-1: at rest, or none)
    double a_kinetic = 0;                       // ½ wᵀ M w (J), in time
    bool a_termsInTime = false;                 // a_K and a_F a step in time's (kept while nothing in them varies)
    double a_rx = 0, a_ry = 0, a_energy = 0;
    int a_constrained = 0;                      // dofs held and edges on springs
    std::vector<Expression> a_rho;              // by domain: its density (invalid: none given)
    /// A domain's damping (a Damping feature's): its loss factor η and
    /// Rayleigh's αdM (1/s) and βdK (s).
    struct Damping {
        double eta = 0, alpha = 0, beta = 0;
    };
    std::vector<Damping> a_damping;             // by domain
    std::vector<double> a_M;                    // by element: per², one component's
    bool a_harmonic = false;                    // its last solve a frequency domain's
    double a_rxIm = 0, a_ryIm = 0;
    std::vector<double> a_modeFrequencies;      // Hz, its modes found (below 0: ω² below 0)
    std::vector<std::vector<double>> a_modes;   // their values, the field's layout
    /// An Electrostatic Force: its boundaries, and its electrostatics'
    /// field.
    struct EsForce {
        std::vector<char> boundaries;
        int field = -1;
    };
    std::vector<EsForce> a_esForces;
    std::vector<EdgeLoad> a_esLoads;            // at rest alone
    double a_fesx = 0, a_fesy = 0;              // their sum (N)
};

bool ElasticProblem::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field& f = field();
    const Model& model = a_s.model();
    const Topology& topo = a_s.topology();
    a_planeStress = !a_s.axisymmetric() && a_node->text(QStringLiteral("model")) == QLatin1String("planestress");
    QString why;
    const QVector<int> domains = resolveSelection(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    f.domains.assign(topo.domains.size(), 0);
    for (int d : domains) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    const std::vector<const Node*> material = materials();
    Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    const std::size_t nd = topo.domains.size();
    coef.c.assign(nd, Expression());
    coef.sources.assign(nd, {});
    coef.sourceScale.assign(nd, 1.0);
    coef.capacity.assign(nd, Expression());
    for (const char* key : {"E", "nu", "alpha", "dT", "eta", "betadK"}) coef.named[QString::fromLatin1(key)].assign(nd, Expression());
    for (int I = 1; I <= 6; ++I) {
        for (int J = 1; J <= 6; ++J) coef.named[QStringLiteral("C%1%2").arg(I).arg(J)].assign(nd, Expression());
        coef.named[QStringLiteral("alpha%1").arg(I)].assign(nd, Expression());
        coef.named[QStringLiteral("sp%1").arg(I)].assign(nd, Expression());
        coef.named[QStringLiteral("spi%1").arg(I)].assign(nd, Expression());
    }
    a_C.assign(nd, {});
    a_alpha.assign(nd, {});
    a_piezo.assign(nd, {});
    a_piezoIm.assign(nd, {});
    a_e.assign(nd, {});
    a_esOf.assign(nd, QString());
    a_esTags.clear();
    a_coupled.clear();
    a_anisotropic.assign(nd, 0);
    a_hasPiezo.assign(nd, 0);
    a_body.assign(nd, {});
    a_rho.assign(nd, Expression());
    a_damping.assign(nd, Damping());
    a_constraints.assign(topo.boundaries.size(), Constraint());
    a_loads.assign(topo.boundaries.size(), {});
    a_esForces.clear();
    a_esLoads.clear();
    std::vector<const Node*> elasticOf(nd, nullptr), piezoOf(nd, nullptr);
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        const QString t = feature.type;
        if (t == QLatin1String("solid/elastic")) {
            for (int d : picked) elasticOf[std::size_t(d)] = &feature;
        } else if (t == QLatin1String("solid/piezo")) {
            for (int d : picked) piezoOf[std::size_t(d)] = &feature;
        } else if (t == QLatin1String("solid/damping")) {
            // (Constants: its parameters', not the point's.)
            Damping dm;
            auto constant = [&](const QString& key, double* out) {
                const Expression e = compile(feature.text(key), feature, key, false);
                if (!e.isValid()) return;
                if (!e.isConstant()) {
                    problem(tr("%1: its %2 must be a constant").arg(feature.name(), key));
                    return;
                }
                *out = e.constant();
                if (!(*out >= 0) || !std::isfinite(*out)) problem(tr("%1: its %2 must be 0 or more").arg(feature.name(), key));
            };
            if (feature.text(QStringLiteral("kind")) == QLatin1String("rayleigh")) {
                constant(QStringLiteral("alphadM"), &dm.alpha);
                constant(QStringLiteral("betadK"), &dm.beta);
            } else {
                constant(QStringLiteral("eta"), &dm.eta);
            }
            // (Its stress's part, j (η + ωβ) of the elastic one, read where
            // the stress is.)
            for (int d : picked)
                if (d >= 0 && d < int(nd)) {
                    a_damping[std::size_t(d)] = dm;
                    coef.named[QStringLiteral("eta")][std::size_t(d)] = Expression::compile(QString::number(dm.eta, 'g', 17), a_s.pointScope());
                    coef.named[QStringLiteral("betadK")][std::size_t(d)] =
                        Expression::compile(QString::number(dm.beta, 'g', 17) + QStringLiteral("[s]"), a_s.pointScope());
                }
        } else if (t == QLatin1String("solid/bodyload")) {
            const Expression fx = compile(feature.text(QStringLiteral("fx")), feature, QStringLiteral("fx"));
            const Expression fy = compile(feature.text(QStringLiteral("fy")), feature, QStringLiteral("fy"));
            if (fx.isValid() && fy.isValid())
                for (int d : picked) a_body[std::size_t(d)].emplace_back(fx, fy);
        } else if (t == QLatin1String("solid/fixed") || t == QLatin1String("solid/displacement") || t == QLatin1String("solid/roller")
                   || t == QLatin1String("solid/free")) {
            Constraint c;
            if (t == QLatin1String("solid/fixed")) {
                c.kind = Constraint::Fixed;
                c.x = c.y = true;
            } else if (t == QLatin1String("solid/roller")) {
                c.kind = Constraint::Roller;
            } else if (t == QLatin1String("solid/displacement")) {
                c.kind = Constraint::Displacement;
                c.x = feature.flag(QStringLiteral("x"));
                c.y = feature.flag(QStringLiteral("y"));
                if (c.x) c.u0 = compile(feature.text(QStringLiteral("u0")), feature, QStringLiteral("u0"), false);
                if (c.y) c.v0 = compile(feature.text(QStringLiteral("v0")), feature, QStringLiteral("v0"), false);
                if (!c.x && !c.y) continue;
            }
            for (int b : picked) a_constraints[std::size_t(b)] = c;
        } else if (t == QLatin1String("solid/esforce")) {
            const QStringList tags = feature.list(QStringLiteral("es"));
            const QString es = tags.isEmpty() ? QStringLiteral("es") : tags.first();
            const int fi = a_s.fieldIndex(es);
            if (fi < 0 || a_s.fields()[std::size_t(fi)].type != QLatin1String("electrostatics")) {
                problem(tr("%1: there is no electrostatics %2 (enabled) whose field it feels").arg(feature.name(), es));
                continue;
            }
            EsForce ef;
            ef.field = fi;
            ef.boundaries.assign(topo.boundaries.size(), 0);
            for (int b : picked)
                if (b >= 0 && b < int(topo.boundaries.size())) ef.boundaries[std::size_t(b)] = 1;
            a_reads.insert(fi);
            a_esForces.push_back(ef);
        } else if (t == QLatin1String("solid/load")) {
            Load l;
            l.pressure = feature.text(QStringLiteral("kind")) == QLatin1String("pressure");
            if (l.pressure) l.p = compile(feature.text(QStringLiteral("p")), feature, QStringLiteral("p"));
            else {
                l.fx = compile(feature.text(QStringLiteral("Fx")), feature, QStringLiteral("Fx"));
                l.fy = compile(feature.text(QStringLiteral("Fy")), feature, QStringLiteral("Fy"));
            }
            if ((l.pressure && l.p.isValid()) || (!l.pressure && l.fx.isValid() && l.fy.isValid()))
                for (int b : picked) a_loads[std::size_t(b)].push_back(l);
        }
    }
    a_emax = 0;
    a_varies = false;
    for (int d = 0; d < int(nd); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        const Node* feat = elasticOf[std::size_t(d)];
        const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
        if (!feat) {
            problem(tr("domain %1 (%2) has no Linear Elastic Material").arg(d + 1).arg(object));
            continue;
        }
        const bool user = feat->text(QStringLiteral("source")) == QLatin1String("user");
        const Node* m = material[std::size_t(d)];
        auto property = [&](const QString& key, const QString& name, Expression* out) {
            QString text;
            const Node* where = feat;
            if (user) text = feat->text(key);
            else if (!m) {
                problem(tr("domain %1 (%2) has no material: its %3 is needed").arg(d + 1).arg(object, name));
                return;
            } else {
                text = materialProperty(*m, key);
                where = m;
            }
            if (text.trimmed().isEmpty()) {
                problem(user ? tr("domain %1 (%2): its %3 is not given").arg(d + 1).arg(object, name)
                             : tr("domain %1 (%2): its material, %3, has no %4").arg(d + 1).arg(object, m->name(), name));
                return;
            }
            *out = compile(text, *where, key);
        };
        // An anisotropic stiffness: as given (the model's axes), or its
        // material's crystal's turned by its orientation.
        const QString stiffness = user ? (feat->text(QStringLiteral("anisotropy")) == QLatin1String("anisotropic") ? feat->text(QStringLiteral("C")) : QString())
                                       : (m ? materialText(*m, QStringLiteral("C")) : QString());
        if (!stiffness.trimmed().isEmpty()) {
            QString why;
            std::optional<VoigtText> c = voigtText(stiffness, QLatin1Char('C'), 6, 6, true, &why);
            if (!c) {
                problem(tr("domain %1 (%2): its stiffness: %3").arg(d + 1).arg(object, why));
                continue;
            }
            if (!user) *c = rotated(*c, rotationOf(*m), QLatin1Char('C'));
            const Node& from = user ? *feat : *m;
            for (int I = 0; I < 6; ++I)
                for (int J = 0; J < 6; ++J) {
                    Expression& e = a_C[std::size_t(d)][std::size_t(6 * I + J)];
                    e = c->c[I][J] == QLatin1String("0") ? Expression::compile(QStringLiteral("0[Pa]"), a_s.pointScope())
                                                         : compile(c->c[I][J], from, QStringLiteral("C"), true, false);
                    coef.named[QStringLiteral("C%1%2").arg(I + 1).arg(J + 1)][std::size_t(d)] = e;
                    if (I == J && e.isValid() && e.isConstant()) {
                        a_emax = std::max(a_emax, e.constant());
                        if (I < 3 && !(e.constant() > 0)) problem(tr("domain %1 (%2): its C%3%3 must be more than 0").arg(d + 1).arg(object).arg(I + 1));
                    }
                }
            a_anisotropic[std::size_t(d)] = 1;
        } else {
            Expression E, nu;
            property(QStringLiteral("E"), tr("Young's modulus"), &E);
            property(QStringLiteral("nu"), tr("Poisson's ratio"), &nu);
            if (E.isValid() && E.isConstant() && !(E.constant() > 0)) problem(tr("domain %1: its Young's modulus must be more than 0").arg(d + 1));
            if (nu.isValid() && nu.isConstant() && !(nu.constant() > -1 && nu.constant() < 0.5))
                problem(tr("domain %1: its Poisson's ratio must be between -1 and 0.5").arg(d + 1));
            if (E.isValid() && E.isConstant()) a_emax = std::max(a_emax, E.constant());
            coef.named[QStringLiteral("E")][std::size_t(d)] = E;
            coef.named[QStringLiteral("nu")][std::size_t(d)] = nu;
        }
        // Its density, where it is given (its mass: an Eigenfrequency or a
        // Frequency Domain step's, which say so where it is not).
        {
            const QString rho = user ? feat->text(QStringLiteral("rho")) : (m ? materialProperty(*m, QStringLiteral("rho")) : QString());
            if (!rho.trimmed().isEmpty()) a_rho[std::size_t(d)] = compile(rho, user ? *feat : *m, QStringLiteral("rho"));
        }
        if (feat->flag(QStringLiteral("thermal"))) {
            Expression alpha;
            // (A tensor: its components, the model's axes; one value alike.)
            const QString alphaText = user ? feat->text(QStringLiteral("alpha")) : (m ? materialText(*m, QStringLiteral("alpha")) : QString());
            if (isTensorText(alphaText) || a_anisotropic[std::size_t(d)]) {
                QString why;
                std::optional<TensorText> t = tensorText(alphaText.trimmed().isEmpty() ? QStringLiteral("0") : alphaText, &why);
                if (!t) {
                    problem(tr("domain %1 (%2): its thermal expansion: %3").arg(d + 1).arg(object, why));
                    continue;
                }
                if (!user) *t = rotated(*t, rotationOf(*m));
                const int vi[6] = {0, 1, 2, 1, 0, 0}, vj[6] = {0, 1, 2, 2, 2, 1};
                for (int I = 0; I < 6; ++I) {
                    const QString c = t->c[vi[I]][vj[I]];
                    a_alpha[std::size_t(d)][std::size_t(I)] = c == QLatin1String("0") ? Expression::compile(QStringLiteral("0[1/K]"), a_s.pointScope())
                                                                                      : compile(c, user ? *feat : *m, QStringLiteral("alpha"));
                    coef.named[QStringLiteral("alpha%1").arg(I + 1)][std::size_t(d)] = a_alpha[std::size_t(d)][std::size_t(I)];
                }
                if (!a_anisotropic[std::size_t(d)]) {
                    problem(tr("domain %1 (%2): a thermal expansion along axes is an anisotropic solid's (give its stiffness Cij)").arg(d + 1).arg(object));
                    continue;
                }
                alpha = Expression::compile(QStringLiteral("0[1/K]"), a_s.pointScope());
            } else
                property(QStringLiteral("alpha"), tr("coefficient of thermal expansion"), &alpha);
            const QString T = feat->text(QStringLiteral("T")), ref = feat->text(QStringLiteral("Tref"));
            const Expression te = compile(T, *feat, QStringLiteral("T"));
            const Expression re = compile(ref, *feat, QStringLiteral("Tref"), false);
            if (te.isValid() && re.isValid()) {
                coef.named[QStringLiteral("alpha")][std::size_t(d)] = alpha;
                coef.named[QStringLiteral("dT")][std::size_t(d)] =
                    Expression::compile(QStringLiteral("(") + T + QStringLiteral(")-(") + ref + QLatin1Char(')'), a_s.pointScope());
            }
        } else {
            coef.named[QStringLiteral("alpha")][std::size_t(d)] = Expression::compile(QStringLiteral("0"), a_s.pointScope());
            coef.named[QStringLiteral("dT")][std::size_t(d)] = Expression::compile(QStringLiteral("0[K]"), a_s.pointScope());
        }
        // A piezoelectric solid: its stress eᵀ E, E an electrostatics' field.
        if (const Node* pz = piezoOf[std::size_t(d)]) {
            if (a_planeStress) {
                problem(tr("%1: a piezoelectric solid in plane strain or about an axis (not plane stress)").arg(pz->name()));
                continue;
            }
            QString why;
            const std::optional<VoigtText> e = piezoMatrix(*pz, m, &why);
            if (!e) {
                problem(tr("domain %1 (%2): %3").arg(d + 1).arg(object, why));
                continue;
            }
            const QStringList tags = pz->list(QStringLiteral("es"));
            const QString es = tags.isEmpty() ? QStringLiteral("es") : tags.first();
            // (Several read, each domain its own: solved in turn at rest; at
            // a frequency each the step holds solved with it, coupling its
            // domains.)
            a_esOf[std::size_t(d)] = es;
            if (!a_esTags.contains(es)) a_esTags << es;
            for (int I = 0; I < 6; ++I) {
                // (In the plane: E's x and y; its imaginary part's too, the
                // frequency domain's.)
                QStringList terms, imaginary;
                for (int k = 0; k < 2; ++k) {
                    const QString c = e->c[k][I];
                    a_e[std::size_t(d)][std::size_t(k * 6 + I)] = c == QLatin1String("0") ? Expression::compile(QStringLiteral("0[C/m^2]"), a_s.pointScope())
                                                                                         : compile(c, *pz, QStringLiteral("e"), true, false);
                    if (c == QLatin1String("0")) continue;
                    terms << QStringLiteral("(%1)*%2.E%3").arg(c, es, k == 0 ? QStringLiteral("x") : QStringLiteral("y"));
                    imaginary << QStringLiteral("(%1)*%2.E%3_im").arg(c, es, k == 0 ? QStringLiteral("x") : QStringLiteral("y"));
                }
                a_piezo[std::size_t(d)][std::size_t(I)] = terms.isEmpty() ? Expression::compile(QStringLiteral("0[Pa]"), a_s.pointScope())
                                                                          : compile(terms.join(QLatin1String(" + ")), *pz, QStringLiteral("e"), true, false);
                a_piezoIm[std::size_t(d)][std::size_t(I)] = imaginary.isEmpty()
                                                                ? Expression::compile(QStringLiteral("0[Pa]"), a_s.pointScope())
                                                                : compile(imaginary.join(QLatin1String(" + ")), *pz, QStringLiteral("e"), true, false);
                coef.named[QStringLiteral("sp%1").arg(I + 1)][std::size_t(d)] = a_piezo[std::size_t(d)][std::size_t(I)];
                coef.named[QStringLiteral("spi%1").arg(I + 1)][std::size_t(d)] = a_piezoIm[std::size_t(d)][std::size_t(I)];
            }
            a_hasPiezo[std::size_t(d)] = 1;
            if (!a_anisotropic[std::size_t(d)])
                a_s.log << tr("%1: domain %2 (%3) piezoelectric with an isotropic stiffness (E, ν): its crystal's Cij is the one to give")
                               .arg(pz->name())
                               .arg(d + 1)
                               .arg(object);
        }
        for (const char* key : {"E", "nu", "alpha", "dT"}) {
            const Expression& e = coef.named[QString::fromLatin1(key)][std::size_t(d)];
            a_varies = a_varies || (e.isValid() && a_s.varies(e));
        }
        for (int k = 0; k < 36; ++k) a_varies = a_varies || (a_C[std::size_t(d)][std::size_t(k)].isValid() && a_s.varies(a_C[std::size_t(d)][std::size_t(k)]));
        for (int k = 0; k < 6; ++k)
            a_varies = a_varies || (a_piezo[std::size_t(d)][std::size_t(k)].isValid() && a_s.varies(a_piezo[std::size_t(d)][std::size_t(k)]))
                       || (a_alpha[std::size_t(d)][std::size_t(k)].isValid() && a_s.varies(a_alpha[std::size_t(d)][std::size_t(k)]));
        for (const auto& [fx, fy] : a_body[std::size_t(d)]) a_varies = a_varies || a_s.varies(fx) || a_s.varies(fy);
    }
    if (a_emax == 0) a_emax = 1e11;
    a_matrixVaries = false;
    for (int d = 0; d < int(nd); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        for (const char* key : {"E", "nu"}) {
            const Expression& e = coef.named[QString::fromLatin1(key)][std::size_t(d)];
            a_matrixVaries = a_matrixVaries || (e.isValid() && a_s.varies(e));
        }
        for (int k = 0; k < 36; ++k)
            a_matrixVaries = a_matrixVaries || (a_C[std::size_t(d)][std::size_t(k)].isValid() && a_s.varies(a_C[std::size_t(d)][std::size_t(k)]));
        a_matrixVaries = a_matrixVaries || (a_rho[std::size_t(d)].isValid() && a_s.varies(a_rho[std::size_t(d)]));
    }
    a_dynamic = a_node->text(QStringLiteral("time")) == QLatin1String("dynamic");
    // An Electrostatic Force on the solid's boundaries: each one chosen a
    // side of it, its electrostatics on the other or on both.
    for (const Node& feature : a_node->children) {
        if (!feature.enabled || feature.type != QLatin1String("solid/esforce")) continue;
        const QVector<int> picked = resolveSelection(topo, model, Level::Boundary, feature.selection(), &why);
        const QStringList tags = feature.list(QStringLiteral("es"));
        const int fi = a_s.fieldIndex(tags.isEmpty() ? QStringLiteral("es") : tags.first());
        if (fi < 0) continue;
        const Field& es = a_s.fields()[std::size_t(fi)];
        for (int b : picked) {
            const Topology::Boundary& bd = topo.boundaries[std::size_t(b)];
            auto on = [](const std::vector<char>& in, int d) { return d >= 0 && d < int(in.size()) && in[std::size_t(d)]; };
            if (!on(f.domains, bd.up) && !on(f.domains, bd.down))
                problem(tr("%1: boundary %2 is not on the solid").arg(feature.name()).arg(b + 1));
            else if (!on(es.domains, bd.up) && !on(es.domains, bd.down))
                problem(tr("%1: boundary %2 has no %3 on either side (its field is what pulls)").arg(feature.name()).arg(b + 1).arg(es.tag));
        }
        if (picked.isEmpty()) problem(tr("%1 is on no boundary").arg(feature.name()));
    }
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }
    a_patternReady = false;
    return true;
}

bool ElasticProblem::buildEquations(QString* error)
{
    Field& f = field();
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    const Topology& topo = a_s.topology();
    const int nn = n();
    const int per = sp.perElement();
    a_eq.assign(std::size_t(2 * nn), -1);
    a_constraintOf.assign(std::size_t(2 * nn), -1);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
        for (int i = 0; i < per; ++i)
            for (int c = 0; c < 2; ++c) a_eq[std::size_t(c * nn + sp.dofs(t)[i])] = -2;
    }
    a_penalties.clear();
    int constrained = 0;
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Mesh::Edge& me = mesh.edges[std::size_t(e)];
        const Constraint& c = a_constraints[std::size_t(me.boundary)];
        if (c.kind == Constraint::None) continue;
        bool fx = c.x, fy = c.y;
        if (c.kind == Constraint::Roller) {
            // Its normal along an axis: that component fixed; else held by a
            // stiff spring along its normal.
            const Topology::Boundary& b = topo.boundaries[std::size_t(me.boundary)];
            const Curve* curve = b.curve >= 0 ? &topo.curves[std::size_t(b.curve)] : nullptr;
            QPointF dir = mesh.nodes[std::size_t(me.b)] - mesh.nodes[std::size_t(me.a)];
            const double len = std::hypot(dir.x(), dir.y());
            if (len > 0) dir /= len;
            const bool straight = curve && curve->kind == Curve::Line;
            if (straight && std::abs(dir.y()) < 1e-9) fy = true;
            else if (straight && std::abs(dir.x()) < 1e-9) fx = true;
            else {
                // n nᵀ ∫ N_i N_j, scaled to be far stiffer than the solid.
                Penalty p{e, {}};
                const QPointF normal(dir.y(), -dir.x());
                const int ne = sp.order() == 1 ? 2 : 3;
                const double kappa = 1e5 * a_emax / (len * mesh.unitScale);
                for (const auto& q : lineRule(sp.order() + 2)) {
                    double jac = 0;
                    const QPointF x = sp.edgePoint(e, q[0], &jac);
                    const double s = q[0];
                    double N[3];
                    if (ne == 2) {
                        N[0] = 1 - s;
                        N[1] = s;
                    } else {
                        N[0] = (1 - s) * (1 - 2 * s);
                        N[1] = s * (2 * s - 1);
                        N[2] = 4 * s * (1 - s);
                    }
                    const double w = q[1] * jac * a_s.weight(x) * kappa;
                    const double nn2[2][2] = {{normal.x() * normal.x(), normal.x() * normal.y()}, {normal.x() * normal.y(), normal.y() * normal.y()}};
                    for (int i = 0; i < ne; ++i)
                        for (int j = 0; j < ne; ++j)
                            for (int a = 0; a < 2; ++a)
                                for (int bb = 0; bb < 2; ++bb) p.K[(2 * i + a) * 6 + 2 * j + bb] += w * N[i] * N[j] * nn2[a][bb];
                }
                a_penalties.push_back(p);
                ++constrained;
                continue;
            }
        }
        for (int dof : sp.edgeDofs(e)) {
            if (dof < 0) continue;
            for (int comp = 0; comp < 2; ++comp) {
                if (!(comp == 0 ? fx : fy)) continue;
                const std::size_t k = std::size_t(comp * nn + dof);
                if (a_eq[k] == -1) continue;
                a_eq[k] = -3;
                a_constraintOf[k] = me.boundary;
                ++constrained;
            }
        }
    }
    // About the axis: no radial displacement on it.
    if (a_s.axisymmetric()) {
        const QRectF b = mesh.bounds();
        const double tol = 1e-9 * std::max(b.width(), b.height()) * mesh.unitScale;
        for (int dof = 0; dof < nn; ++dof)
            if (a_eq[std::size_t(dof)] != -1 && std::abs(sp.point(dof).x()) <= tol) {
                a_eq[std::size_t(dof)] = -3;
                a_constraintOf[std::size_t(dof)] = -2;
            }
    }
    // (Nothing holding it: a solve at rest says so - a free solid has modes,
    // and a response at a frequency above nought.)
    a_constrained = constrained;
    a_neq = 0;
    for (std::size_t k = 0; k < a_eq.size(); ++k)
        if (a_eq[k] == -2) a_eq[k] = a_neq++;
    if (a_neq == 0) {
        *error = tr("%1: nothing to solve - every displacement is set").arg(a_node->name());
        return false;
    }
    a_system.setPattern(a_neq, [&](const std::function<void(const int*, int)>& element) {
        int local[12];
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
            for (int i = 0; i < per; ++i)
                for (int c = 0; c < 2; ++c) local[2 * i + c] = a_eq[std::size_t(c * nn + sp.dofs(t)[i])];
            element(local, 2 * per);
        }
        for (const Penalty& p : a_penalties) {
            const std::array<int, 3> d = sp.edgeDofs(p.edge);
            int count = 0;
            for (int i = 0; i < 3; ++i) {
                if (d[std::size_t(i)] < 0) continue;
                for (int c = 0; c < 2; ++c) local[count++] = a_eq[std::size_t(c * nn + d[std::size_t(i)])];
            }
            element(local, count);
        }
    });
    a_patternReady = true;
    return true;
}

void ElasticProblem::constrainedValues()
{
    const Space& sp = *field().space;
    const int nn = n();
    a_fixed.assign(a_eq.size(), 0);
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    const auto& defs = a_s.definitions();
    for (std::size_t k = 0; k < a_eq.size(); ++k) {
        if (a_eq[k] != -3 || a_constraintOf[k] < 0) continue;
        const Constraint& c = a_constraints[std::size_t(a_constraintOf[k])];
        if (c.kind != Constraint::Displacement) continue;
        const int comp = int(k) / nn, dof = int(k) % nn;
        const Expression& e = comp == 0 ? c.u0 : c.v0;
        if (!e.isValid()) continue;
        if (e.isConstant()) {
            a_fixed[k] = e.constant();
            continue;
        }
        const QPointF p = sp.point(dof);
        for (int s = 0; s < int(defs.size()); ++s) {
            const auto kd = defs[std::size_t(s)].kind;
            values[std::size_t(s)] = kd == Solution::VariableDef::X ? p.x() : kd == Solution::VariableDef::Y ? p.y()
                                     : kd == Solution::VariableDef::Time                                  ? a_s.time()
                                                                                                           : NaN;
        }
        a_fixed[k] = e.eval(values.data());
    }
}

void ElasticProblem::elementMatrices(bool thermal, const QStringList& solvedWith)
{
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const Solution::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    const std::vector<Expression>& Es = coef.named.at(QStringLiteral("E"));
    const std::vector<Expression>& nus = coef.named.at(QStringLiteral("nu"));
    const std::vector<Expression>& alphas = coef.named.at(QStringLiteral("alpha"));
    const std::vector<Expression>& dTs = coef.named.at(QStringLiteral("dT"));
    const int per = sp.perElement();
    const int m = 2 * per;
    const int nt = sp.elements();
    const bool axi = a_s.axisymmetric();
    const int rows = axi ? 4 : 3;
    a_K.assign(std::size_t(nt) * std::size_t(m * m), 0);
    a_F.assign(std::size_t(nt) * std::size_t(m), 0);
    parallelFor(nt, [&](int begin, int end) {
        PointEvaluator ev(a_s);
        for (int t = begin; t < end; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            const std::size_t d = std::size_t(dom);
            const TriangleRule& rule = triangleRule(sp.curved(t) || axi ? 5 : sp.order() == 1 ? 2 : 4);
            double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
            double* F = &a_F[std::size_t(t) * std::size_t(m)];
            Shape s;
            double gx[6], gy[6];
            for (const auto& q : rule.points) {
                shapeAt(sp.order(), q[0], q[1], s);
                const Space::Map map = sp.map(t, q[0], q[1]);
                const double r = map.x.x();
                const double w = q[2] * std::abs(map.det) * a_s.weight(map.x);
                ev.moveTo(t, q[0], q[1]);
                const double dT = dTs[d].isValid() ? ev.eval(dTs[d]) : 0;
                double fx = 0, fy = 0;
                for (const auto& [ex, ey] : a_body[d]) {
                    fx += ev.eval(ex);
                    fy += ev.eval(ey);
                }
                // D, and σ0 = D ε0 of the free thermal strain ε0 (σ = D ε - σ0).
                double D[4][4] = {};
                double sigma0[4] = {};
                if (a_anisotropic[d]) {
                    double C[6][6], S0[6] = {0, 0, 0, 0, 0, 0};
                    for (int k = 0; k < 36; ++k) C[k / 6][k % 6] = ev.eval(a_C[d][std::size_t(k)]);
                    for (int k = 0; k < 6 && std::isfinite(dT); ++k)
                        if (a_alpha[d][std::size_t(k)].isValid()) S0[k] = (k < 3 ? 1.0 : 2.0) * ev.eval(a_alpha[d][std::size_t(k)]) * dT;
                    anisotropicD(C, S0, axi, a_planeStress, D, sigma0);
                } else {
                    const double E = ev.eval(Es[d]), nu = ev.eval(nus[d]);
                    const double alpha = alphas[d].isValid() ? ev.eval(alphas[d]) : 0;
                    const double th = (std::isfinite(alpha) ? alpha : 0) * (std::isfinite(dT) ? dT : 0);
                    double e0[4] = {};
                    const double mu = E / (2 * (1 + nu));
                    if (a_planeStress) {
                        const double f = E / (1 - nu * nu);
                        D[0][0] = D[1][1] = f;
                        D[0][1] = D[1][0] = f * nu;
                        D[2][2] = mu;
                        e0[0] = e0[1] = th;
                    } else {
                        const double lambda = E * nu / ((1 + nu) * (1 - 2 * nu));
                        for (int i = 0; i < (axi ? 3 : 2); ++i)
                            for (int j = 0; j < (axi ? 3 : 2); ++j) D[i][j] = lambda + (i == j ? 2 * mu : 0);
                        D[rows - 1][rows - 1] = mu;
                        if (axi) e0[0] = e0[1] = e0[2] = th;
                        else e0[0] = e0[1] = (1 + nu) * th;
                    }
                    for (int i = 0; i < rows; ++i)
                        for (int j = 0; j < rows; ++j) sigma0[i] += D[i][j] * e0[j];
                }
                // A response at a frequency has no thermal strain (the
                // temperature is held), but a piezoelectric drive stays.
                if (!thermal) std::fill(sigma0, sigma0 + 4, 0.0);
                // A piezoelectric solid's stress eᵀE (σ = C S - eᵀE): its rows'.
                if (a_hasPiezo[d] && !solvedWith.contains(a_esOf[d])) {
                    const int idx[4] = {0, 1, axi ? 2 : 5, 5};
                    for (int i = 0; i < rows; ++i) sigma0[i] += ev.eval(a_piezo[d][std::size_t(idx[i])]);
                }
                // B: a column for each (node, component).
                double B[4][12] = {};
                for (int i = 0; i < per; ++i) {
                    Space::gradient(map, s.dxi[i], s.deta[i], gx[i], gy[i]);
                    B[0][2 * i] = gx[i];
                    B[1][2 * i + 1] = gy[i];
                    if (axi) {
                        B[2][2 * i] = r > 0 ? s.n[i] / r : 0;
                        B[3][2 * i] = gy[i];
                        B[3][2 * i + 1] = gx[i];
                    } else {
                        B[2][2 * i] = gy[i];
                        B[2][2 * i + 1] = gx[i];
                    }
                }
                double DB[4][12];
                for (int i = 0; i < rows; ++i)
                    for (int c = 0; c < m; ++c) {
                        double v = 0;
                        for (int k = 0; k < rows; ++k) v += D[i][k] * B[k][c];
                        DB[i][c] = v;
                    }
                for (int a = 0; a < m; ++a) {
                    for (int b = a; b < m; ++b) {
                        double v = 0;
                        for (int k = 0; k < rows; ++k) v += B[k][a] * DB[k][b];
                        K[a * m + b] += w * v;
                        if (b != a) K[b * m + a] += w * v;
                    }
                    double ft = 0;
                    for (int k = 0; k < rows; ++k) ft += B[k][a] * sigma0[k];
                    F[a] += w * ft;
                }
                for (int i = 0; i < per; ++i) {
                    F[2 * i] += w * fx * s.n[i];
                    F[2 * i + 1] += w * fy * s.n[i];
                }
            }
        }
    });
    boundaryLoads();
}

void ElasticProblem::boundaryLoads()
{
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    a_edgeLoads.clear();
    PointEvaluator ev(a_s);
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Mesh::Edge& me = mesh.edges[std::size_t(e)];
        const std::vector<Load>& loads = a_loads[std::size_t(me.boundary)];
        if (loads.empty()) continue;
        int tri = -1;
        bool left = true;
        for (int side : {me.left, me.right})
            if (side >= 0 && fld.domains[std::size_t(mesh.domain[std::size_t(side)])]) {
                tri = side;
                left = side == me.left;
                break;
            }
        if (tri < 0) continue;
        const std::array<int, 3>& tv = mesh.triangles[std::size_t(tri)];
        const int k = Space::localEdge(tv, me.a, me.b);
        const bool same = tv[std::size_t(k)] == me.a;
        EdgeLoad el{e, {}};
        const int ne = sp.order() == 1 ? 2 : 3;
        for (const auto& q : lineRule(sp.order() + 2)) {
            double jac = 0;
            const QPointF x = sp.edgePoint(e, q[0], &jac);
            // The outward normal: the solid on the edge's left, it points right.
            const double ds = 1e-6;
            const QPointF x2 = sp.edgePoint(e, std::min(1.0, q[0] + ds));
            const QPointF x1 = sp.edgePoint(e, std::max(0.0, q[0] - ds));
            QPointF tangent = x2 - x1;
            const double len = std::hypot(tangent.x(), tangent.y());
            if (len > 0) tangent /= len;
            const QPointF normal = left ? QPointF(tangent.y(), -tangent.x()) : QPointF(-tangent.y(), tangent.x());
            const double s = same ? q[0] : 1 - q[0];
            const double xi = k == 0 ? s : k == 1 ? 1 - s : 0;
            const double eta = k == 0 ? 0 : k == 1 ? s : 1 - s;
            ev.moveTo(tri, xi, eta);
            double tx = 0, ty = 0;
            for (const Load& l : loads) {
                if (l.pressure) {
                    const double p = ev.eval(l.p);
                    tx -= p * normal.x();
                    ty -= p * normal.y();
                } else {
                    tx += ev.eval(l.fx);
                    ty += ev.eval(l.fy);
                }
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
            for (int i = 0; i < ne; ++i) {
                el.F[2 * i] += w * tx * N[i];
                el.F[2 * i + 1] += w * ty * N[i];
            }
        }
        a_edgeLoads.push_back(el);
    }
}

bool ElasticProblem::solve(const SolveOptions& o, QString* error)
{
    Field& fld = field();
    const Space& sp = *fld.space;
    const int nn = n();
    const int per = sp.perElement();
    const int m = 2 * per;
    if (!a_patternReady && !buildEquations(error)) return false;
    if (int(fld.values.size()) != 6 * nn) fld.values.assign(std::size_t(6 * nn), 0.0);
    a_inTime = false;
    // (A Frequency Domain step's, above nought: its harmonic response; a
    // step in time's, its inertia taken: its motion.)
    if (o.mass > 0 && o.history && a_dynamic && !(o.harmonic && o.frequency > 0)) return solveTransient(o, error);
    a_termsInTime = false;
    if (o.harmonic && o.frequency > 0) return solveHarmonic(o, error);
    if (a_constrained == 0) {
        *error = tr("%1: nothing holds the solid (no Fixed Constraint, Prescribed Displacement or Roller): it may move as a whole")
                     .arg(a_node->name());
        return false;
    }
    if (!piezoFieldsCover(error)) return false;
    elementMatrices();
    electrostaticLoads();
    constrainedValues();
    a_system.clear();
    a_systemMass = -1;
    const Mesh& mesh = a_s.mesh();
    auto eqOf = [&](int dof, int c) { return a_eq[std::size_t(c * nn + dof)]; };
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
        const int* dofs = sp.dofs(t);
        for (int a = 0; a < m; ++a) {
            const int qa = eqOf(dofs[a / 2], a % 2);
            if (qa < 0) continue;
            for (int b = 0; b < m; ++b) {
                const int qb = eqOf(dofs[b / 2], b % 2);
                if (qb >= 0) a_system.add(qa, qb, K[a * m + b]);
            }
        }
    }
    auto penaltyDofs = [&](const Penalty& p, int* local) {
        const std::array<int, 3> d = sp.edgeDofs(p.edge);
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c < 2; ++c) local[2 * i + c] = d[std::size_t(i)] < 0 ? -1 : c * nn + d[std::size_t(i)];
    };
    for (const Penalty& p : a_penalties) {
        int local[6];
        penaltyDofs(p, local);
        for (int a = 0; a < 6; ++a) {
            if (local[a] < 0 || a_eq[std::size_t(local[a])] < 0) continue;
            for (int b = 0; b < 6; ++b)
                if (local[b] >= 0 && a_eq[std::size_t(local[b])] >= 0) a_system.add(a_eq[std::size_t(local[a])], a_eq[std::size_t(local[b])], p.K[a * 6 + b]);
        }
    }
    if (!a_system.factorize(true, o.solver, o.tolerance, a_node->name(), &a_s.log, error)) {
        if (error->contains(QLatin1String("singular")))
            *error = tr("%1: the solid is not held enough - it can move or turn as a whole (fix more of it, or a Roller more)")
                         .arg(a_node->name());
        return false;
    }
    // u: the constrained values, the rest from the residual F - K u.
    std::vector<double> u(std::size_t(2 * nn), 0);
    for (std::size_t k = 0; k < u.size(); ++k)
        if (a_eq[k] == -3) u[k] = a_fixed[k];
    Eigen::VectorXd r = Eigen::VectorXd::Zero(a_neq);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
        const double* F = &a_F[std::size_t(t) * std::size_t(m)];
        const int* dofs = sp.dofs(t);
        for (int a = 0; a < m; ++a) {
            const int qa = eqOf(dofs[a / 2], a % 2);
            if (qa < 0) continue;
            double v = F[a];
            for (int b = 0; b < m; ++b) v -= K[a * m + b] * u[std::size_t((b % 2) * nn + dofs[b / 2])];
            r[qa] += v;
        }
    }
    for (const std::vector<EdgeLoad>* loads : {&a_edgeLoads, &a_esLoads})
        for (const EdgeLoad& el : *loads) {
            const std::array<int, 3> d = sp.edgeDofs(el.edge);
            for (int i = 0; i < 3; ++i) {
                if (d[std::size_t(i)] < 0) continue;
                for (int c = 0; c < 2; ++c) {
                    const int q = eqOf(d[std::size_t(i)], c);
                    if (q >= 0) r[q] += el.F[2 * i + c];
                }
            }
        }
    Eigen::VectorXd delta;
    if (!a_system.solve(r, delta, a_node->name(), error)) return false;
    for (std::size_t k = 0; k < u.size(); ++k)
        if (a_eq[k] >= 0) u[k] += delta[a_eq[k]];
    // (Its imaginary parts and velocity nought: at rest.)
    fld.values.assign(std::size_t(6 * nn), 0.0);
    std::copy(u.begin(), u.end(), fld.values.begin());
    fld.extra.assign(1, 0.0);
    fld.solved = true;
    a_harmonic = false;
    a_rxIm = a_ryIm = 0;
    // The reactions: K u - F where it is held (springs too), summed.
    a_rx = a_ry = 0;
    std::vector<double> reaction(u.size(), 0);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
        const double* F = &a_F[std::size_t(t) * std::size_t(m)];
        const int* dofs = sp.dofs(t);
        for (int a = 0; a < m; ++a) {
            const std::size_t ka = std::size_t((a % 2) * nn + dofs[a / 2]);
            if (a_eq[ka] != -3) continue;
            double v = -F[a];
            for (int b = 0; b < m; ++b) v += K[a * m + b] * u[std::size_t((b % 2) * nn + dofs[b / 2])];
            reaction[ka] += v;
        }
    }
    for (const std::vector<EdgeLoad>* loads : {&a_edgeLoads, &a_esLoads})
        for (const EdgeLoad& el : *loads) {
            const std::array<int, 3> d = sp.edgeDofs(el.edge);
            for (int i = 0; i < 3; ++i)
                for (int c = 0; c < 2; ++c)
                    if (d[std::size_t(i)] >= 0 && a_eq[std::size_t(c * nn + d[std::size_t(i)])] == -3)
                        reaction[std::size_t(c * nn + d[std::size_t(i)])] -= el.F[2 * i + c];
        }
    for (std::size_t k = 0; k < u.size(); ++k) (int(k) < nn ? a_rx : a_ry) += reaction[k];
    for (const Penalty& p : a_penalties) {
        int local[6];
        penaltyDofs(p, local);
        for (int a = 0; a < 6; ++a) {
            if (local[a] < 0) continue;
            double v = 0;
            for (int b = 0; b < 6; ++b)
                if (local[b] >= 0) v += p.K[a * 6 + b] * u[std::size_t(local[b])];
            (a % 2 == 0 ? a_rx : a_ry) += v;
        }
    }
    strainEnergy();
    return true;
}

void ElasticProblem::initialize()
{
    Field& f = field();
    const std::size_t nn = std::size_t(f.space->size());
    a_startAtRest = !(f.solved && !a_harmonic && f.values.size() == 6 * nn && (f.extra.empty() || f.extra.front() == 0));
    if (a_startAtRest) f.values.assign(6 * nn, 0.0);
}

bool ElasticProblem::solveTransient(const SolveOptions& o, QString* error)
{
    // M ü + C u̇ + K u = F, C = αdM M + βdK K: its velocity w a value of its
    // own, w = c0 u - hu and ẇ = c0 w - hw by the step (hu, hw their
    // history), so (K + c0 C + c0² M) u = F + ... at once - the residual of
    // the last values solved, a linear step.
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int nn = n();
    const int per = sp.perElement();
    const int m = 2 * per;
    if (a_constrained == 0) {
        *error = tr("%1: nothing holds the solid (no Fixed Constraint, Prescribed Displacement or Roller): it may move as a whole")
                     .arg(a_node->name());
        return false;
    }
    if (!piezoFieldsCover(error)) return false;
    // (Its mass once a stepping, where ρ reads no field nor t.)
    if ((a_matrixVaries || a_M.size() != std::size_t(sp.elements()) * std::size_t(per * per) || a_systemMass < 0) && !elementMasses(error))
        return false;
    bool lossFactor = false;
    for (std::size_t d = 0; d < a_damping.size(); ++d) lossFactor = lossFactor || (fld.domains[d] && a_damping[d].eta > 0);
    if (lossFactor) {
        const QString said = tr("%1: a loss factor η is the frequency domain's - left out in time (Rayleigh's αdM and βdK are taken)")
                                 .arg(a_node->name());
        if (!a_s.log.contains(said)) a_s.log << said;
    }
    // (Its stiffness and domains' loads kept through a stepping where none
    // reads a field or t; its boundaries' loads of each time.)
    if (a_varies || !a_termsInTime) elementMatrices();
    else boundaryLoads();
    a_termsInTime = true;
    electrostaticLoads();
    constrainedValues();
    const double c0 = o.mass;
    const std::vector<double>& hist = *o.history;
    auto histAt = [&hist](std::size_t k) { return k < hist.size() ? hist[k] : 0.0; };
    const std::size_t n2 = std::size_t(2 * nn), wAt = std::size_t(4 * nn);
    // The last values (the held ones as they are now), their velocity and
    // its rate as the step has them.
    std::vector<double> u(fld.values.begin(), fld.values.begin() + std::ptrdiff_t(n2));
    for (std::size_t k = 0; k < n2; ++k) {
        if (a_eq[k] == -3) u[k] = a_fixed[k];
        else if (a_eq[k] == -1 || !std::isfinite(u[k])) u[k] = 0;
    }
    std::vector<double> w(n2, 0.0), a(n2, 0.0);
    auto rates = [&] {
        for (std::size_t k = 0; k < n2; ++k) {
            if (a_eq[k] == -1) {
                w[k] = a[k] = 0;
                continue;
            }
            w[k] = c0 * u[k] - histAt(k);
            a[k] = c0 * w[k] - histAt(wAt + k);
        }
    };
    rates();
    auto dofOf = [&](const int* dofs, int b) { return std::size_t((b % 2) * nn + dofs[b / 2]); };
    auto massAt = [&](const double* M, int a1, int b1) { return a1 % 2 == b1 % 2 ? M[(a1 / 2) * per + b1 / 2] : 0.0; };
    // Its matrix K (1 + c0 β) + M (c0² + c0 α), and the oblique rollers'
    // springs: factorized again where c0 changed (an adaptive step's) or it
    // reads a field or t.
    if (a_systemMass != c0 || a_matrixVaries) {
        a_system.clear();
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            const Damping& dm = a_damping[std::size_t(dom)];
            const double kf = 1 + c0 * dm.beta, mf = c0 * c0 + c0 * dm.alpha;
            const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
            const double* M = &a_M[std::size_t(t) * std::size_t(per * per)];
            const int* dofs = sp.dofs(t);
            for (int i = 0; i < m; ++i) {
                const int qa = a_eq[dofOf(dofs, i)];
                if (qa < 0) continue;
                for (int j = 0; j < m; ++j) {
                    const int qb = a_eq[dofOf(dofs, j)];
                    if (qb >= 0) a_system.add(qa, qb, kf * K[i * m + j] + mf * massAt(M, i, j));
                }
            }
        }
        for (const Penalty& pe : a_penalties) {
            const std::array<int, 3> d = sp.edgeDofs(pe.edge);
            int local[6];
            for (int i = 0; i < 3; ++i)
                for (int c = 0; c < 2; ++c) local[2 * i + c] = d[std::size_t(i)] < 0 ? -1 : a_eq[std::size_t(c * nn + d[std::size_t(i)])];
            for (int i = 0; i < 6; ++i)
                if (local[i] >= 0)
                    for (int j = 0; j < 6; ++j)
                        if (local[j] >= 0) a_system.add(local[i], local[j], pe.K[i * 6 + j]);
        }
        a_systemMass = -1;
        if (!a_system.factorize(true, o.solver, o.tolerance, a_node->name(), &a_s.log, error)) return false;
        a_systemMass = c0;
    }
    // The residual F - K u - C w - M ẇ, held dofs' rows apart: their
    // reactions.
    Eigen::VectorXd r = Eigen::VectorXd::Zero(a_neq);
    std::vector<double> rest(n2, 0.0);   // K u + C w + M ẇ - F of each dof
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const Damping& dm = a_damping[std::size_t(dom)];
        const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
        const double* M = &a_M[std::size_t(t) * std::size_t(per * per)];
        const double* F = &a_F[std::size_t(t) * std::size_t(m)];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < m; ++i) {
            double v = -F[i];
            for (int j = 0; j < m; ++j) {
                const std::size_t kb = dofOf(dofs, j);
                const double mm = massAt(M, i, j);
                v += K[i * m + j] * (u[kb] + dm.beta * w[kb]) + mm * (a[kb] + dm.alpha * w[kb]);
            }
            rest[dofOf(dofs, i)] += v;
        }
    }
    for (const std::vector<EdgeLoad>* loads : {&a_edgeLoads, &a_esLoads})
        for (const EdgeLoad& el : *loads) {
            const std::array<int, 3> d = sp.edgeDofs(el.edge);
            for (int i = 0; i < 3; ++i)
                for (int c = 0; c < 2; ++c)
                    if (d[std::size_t(i)] >= 0) rest[std::size_t(c * nn + d[std::size_t(i)])] -= el.F[2 * i + c];
        }
    for (const Penalty& pe : a_penalties) {
        const std::array<int, 3> d = sp.edgeDofs(pe.edge);
        for (int i = 0; i < 6; ++i) {
            if (d[std::size_t(i / 2)] < 0) continue;
            double v = 0;
            for (int j = 0; j < 6; ++j)
                if (d[std::size_t(j / 2)] >= 0) v += pe.K[i * 6 + j] * u[std::size_t((j % 2) * nn + d[std::size_t(j / 2)])];
            rest[std::size_t((i % 2) * nn + d[std::size_t(i / 2)])] += v;
        }
    }
    for (std::size_t k = 0; k < n2; ++k)
        if (a_eq[k] >= 0) r[a_eq[k]] = -rest[k];
    Eigen::VectorXd delta;
    if (!a_system.solve(r, delta, a_node->name(), error)) return false;
    if (!delta.allFinite()) {
        *error = tr("%1: the solution at t = %2 is not finite").arg(a_node->name(), formatQuantity(a_s.time(), Dim::of(0, 0, 1)));
        return false;
    }
    for (std::size_t k = 0; k < n2; ++k)
        if (a_eq[k] >= 0) u[k] += delta[a_eq[k]];
    rates();
    // Its values: u, v, no imaginary parts, the velocities.
    fld.values.assign(std::size_t(6 * nn), 0.0);
    std::copy(u.begin(), u.end(), fld.values.begin());
    std::copy(w.begin(), w.end(), fld.values.begin() + std::ptrdiff_t(wAt));
    fld.extra.assign(1, 0.0);
    fld.solved = true;
    a_harmonic = false;
    a_rxIm = a_ryIm = 0;
    a_inTime = true;
    // (Its energies at the output times: setGlobals().)
    // The reactions where it is held: K u + C w + M ẇ - F there (its own
    // inertia in them), the springs' too; the kinetic energy ½ wᵀ M w.
    a_rx = a_ry = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
        const double* M = &a_M[std::size_t(t) * std::size_t(per * per)];
        const double* F = &a_F[std::size_t(t) * std::size_t(m)];
        const Damping& dm = a_damping[std::size_t(dom)];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < m; ++i) {
            if (a_eq[dofOf(dofs, i)] != -3) continue;
            double v = -F[i];
            for (int j = 0; j < m; ++j) {
                const std::size_t kb = dofOf(dofs, j);
                v += K[i * m + j] * (u[kb] + dm.beta * w[kb]) + massAt(M, i, j) * (a[kb] + dm.alpha * w[kb]);
            }
            (i % 2 == 0 ? a_rx : a_ry) += v;
        }
    }
    for (const std::vector<EdgeLoad>* loads : {&a_edgeLoads, &a_esLoads})
        for (const EdgeLoad& el : *loads) {
            const std::array<int, 3> d = sp.edgeDofs(el.edge);
            for (int i = 0; i < 3; ++i)
                for (int c = 0; c < 2; ++c)
                    if (d[std::size_t(i)] >= 0 && a_eq[std::size_t(c * nn + d[std::size_t(i)])] == -3) (c == 0 ? a_rx : a_ry) -= el.F[2 * i + c];
        }
    for (const Penalty& pe : a_penalties) {
        const std::array<int, 3> d = sp.edgeDofs(pe.edge);
        for (int i = 0; i < 6; ++i) {
            if (d[std::size_t(i / 2)] < 0) continue;
            double v = 0;
            for (int j = 0; j < 6; ++j)
                if (d[std::size_t(j / 2)] >= 0) v += pe.K[i * 6 + j] * u[std::size_t((j % 2) * nn + d[std::size_t(j / 2)])];
            (i % 2 == 0 ? a_rx : a_ry) += v;
        }
    }
    return true;
}

void ElasticProblem::kineticEnergy()
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int nn = n();
    const int per = sp.perElement();
    a_kinetic = 0;
    if (fld.values.size() < std::size_t(6 * nn) || a_M.size() < std::size_t(sp.elements()) * std::size_t(per * per)) return;
    const double* w = fld.values.data() + 4 * nn;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* M = &a_M[std::size_t(t) * std::size_t(per * per)];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i)
            for (int j = 0; j < per; ++j)
                for (int c = 0; c < 2; ++c) a_kinetic += 0.5 * M[i * per + j] * w[c * nn + dofs[i]] * w[c * nn + dofs[j]];
    }
}

void ElasticProblem::electrostaticLoads()
{
    a_esLoads.clear();
    a_fesx = a_fesy = 0;
    if (a_esForces.empty()) return;
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    PointEvaluator ev(a_s);
    const int ne = sp.order() == 1 ? 2 : 3;
    const bool axi = a_s.axisymmetric();
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Mesh::Edge& me = mesh.edges[std::size_t(e)];
        if (me.boundary < 0) continue;
        auto domainOf = [&](int t) { return t < 0 ? -1 : mesh.domain[std::size_t(t)]; };
        auto in = [](const std::vector<char>& on, int d) { return d >= 0 && d < int(on.size()) && on[std::size_t(d)]; };
        if (!in(fld.domains, domainOf(me.left)) && !in(fld.domains, domainOf(me.right))) continue;
        for (const EsForce& ef : a_esForces) {
            if (me.boundary >= int(ef.boundaries.size()) || !ef.boundaries[std::size_t(me.boundary)]) continue;
            const Field& es = a_s.fields()[std::size_t(ef.field)];
            if (!es.solved || es.values.size() < std::size_t(es.space->size())) continue;
            const Space& esp = *es.space;
            EdgeLoad el{e, {}};
            for (const auto& q : lineRule(std::max(sp.order(), esp.order()) + 2)) {
                double jac = 0;
                const QPointF x = sp.edgePoint(e, q[0], &jac);
                // The edge's right-hand normal, as the mesh is: the left
                // triangle's outward one.
                const double ds = 1e-6;
                QPointF tangent = sp.edgePoint(e, std::min(1.0, q[0] + ds)) - sp.edgePoint(e, std::max(0.0, q[0] - ds));
                const double len = std::hypot(tangent.x(), tangent.y());
                if (len > 0) tangent /= len;
                const double nr[2] = {tangent.y(), -tangent.x()};
                double tx = 0, ty = 0;
                // Each side's Maxwell stress T = E Dᵀ - (E·D)/2 I, where the
                // field is, pulled back to the mesh as it is (P = J T F⁻ᵀ):
                // the boundary pulled by T n out of each side, -P n_out.
                for (const int side : {me.left, me.right}) {
                    if (side < 0 || !in(es.domains, domainOf(side))) continue;
                    const std::array<int, 3>& tv = mesh.triangles[std::size_t(side)];
                    const int k = Space::localEdge(tv, me.a, me.b);
                    if (k < 0) continue;
                    const bool same = tv[std::size_t(k)] == me.a;
                    const double sq = same ? q[0] : 1 - q[0];
                    const double xi = k == 0 ? sq : k == 1 ? 1 - sq : 0;
                    const double eta = k == 0 ? 0 : k == 1 ? sq : 1 - sq;
                    ev.moveTo(side, xi, eta);
                    double V = 0, gx = 0, gy = 0;
                    ev.component(ef.field, 0, V, gx, gy);
                    const double E[2] = {-gx, -gy};
                    const double ex[4] = {ev.coefficient(ef.field, QStringLiteral("cxx")), ev.coefficient(ef.field, QStringLiteral("cxy")),
                                          ev.coefficient(ef.field, QStringLiteral("cyx")), ev.coefficient(ef.field, QStringLiteral("cyy"))};
                    bool finite = std::isfinite(E[0]) && std::isfinite(E[1]);
                    for (double v : ex) finite = finite && std::isfinite(v);
                    if (!finite) continue;
                    const double D[2] = {Eps0 * (ex[0] * E[0] + ex[1] * E[1]), Eps0 * (ex[2] * E[0] + ex[3] * E[1])};
                    const double half = 0.5 * (E[0] * D[0] + E[1] * D[1]);
                    const double T[2][2] = {{E[0] * D[0] - half, E[0] * D[1]}, {E[1] * D[0], E[1] * D[1] - half}};
                    Shape sh;
                    shapeAt(esp.order(), xi, eta, sh);
                    const Space::Map m = esp.map(side, xi, eta);
                    double F[2][2];
                    double J = 1;
                    double mn[2] = {nr[0], nr[1]};
                    if (es.motion(side, sh, m, F)) {
                        J = F[0][0] * F[1][1] - F[0][1] * F[1][0];
                        // F⁻ᵀ n.
                        mn[0] = (F[1][1] * nr[0] - F[1][0] * nr[1]) / J;
                        mn[1] = (-F[0][1] * nr[0] + F[0][0] * nr[1]) / J;
                        if (axi && m.x.x() > 0) {
                            double dx = 0;
                            const int* dofs = esp.dofs(side);
                            for (int i = 0; i < sh.count; ++i) dx += sh.n[i] * (*es.moved)[std::size_t(dofs[i])];
                            J *= (m.x.x() + dx) / m.x.x();
                        }
                    }
                    const double sign = side == me.left ? -1 : 1;
                    tx += sign * J * (T[0][0] * mn[0] + T[0][1] * mn[1]);
                    ty += sign * J * (T[1][0] * mn[0] + T[1][1] * mn[1]);
                }
                double N[3];
                const double sq = q[0];
                if (ne == 2) {
                    N[0] = 1 - sq;
                    N[1] = sq;
                } else {
                    N[0] = (1 - sq) * (1 - 2 * sq);
                    N[1] = sq * (2 * sq - 1);
                    N[2] = 4 * sq * (1 - sq);
                }
                const double w = q[1] * jac * a_s.weight(x);
                for (int i = 0; i < ne; ++i) {
                    el.F[2 * i] += w * tx * N[i];
                    el.F[2 * i + 1] += w * ty * N[i];
                }
                a_fesx += w * tx;
                a_fesy += w * ty;
            }
            a_esLoads.push_back(el);
        }
    }
}

void ElasticProblem::strainEnergy()
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    a_energy = 0;
    const Expression ws = Expression::compile(fld.tag + QStringLiteral(".Ws"), a_s.pointScope());
    if (!ws.isValid()) return;
    PointEvaluator ev(a_s);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        for (const auto& q : triangleRule(sp.order() == 1 ? 2 : 4).points) {
            const Space::Map map = sp.map(t, q[0], q[1]);
            ev.moveTo(t, q[0], q[1]);
            const double v = ev.eval(ws);
            if (std::isfinite(v)) a_energy += q[2] * std::abs(map.det) * a_s.weight(map.x) * v;
        }
    }
}

// ------------------------------------------------------------------- Mass

bool ElasticProblem::elementMasses(QString* error)
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const Topology& topo = a_s.topology();
    for (std::size_t d = 0; d < fld.domains.size() && d < a_rho.size(); ++d)
        if (fld.domains[d] && !a_rho[d].isValid()) {
            *error = tr("%1: domain %2 (%3) has no density rho: its mass is needed (an Eigenfrequency or a Frequency Domain step, or "
                        "its inertia in time)")
                         .arg(a_node->name())
                         .arg(d + 1)
                         .arg(topo.objectNames.value(topo.domains[d].owner));
            return false;
        }
    const int per = sp.perElement();
    const int nt = sp.elements();
    const bool axi = a_s.axisymmetric();
    a_M.assign(std::size_t(nt) * std::size_t(per * per), 0.0);
    parallelFor(nt, [&](int begin, int end) {
        PointEvaluator ev(a_s);
        Shape s;
        for (int t = begin; t < end; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            const Expression& rho = a_rho[std::size_t(dom)];
            double* M = &a_M[std::size_t(t) * std::size_t(per * per)];
            for (const auto& q : triangleRule(sp.curved(t) || axi ? 5 : sp.order() == 1 ? 2 : 4).points) {
                shapeAt(sp.order(), q[0], q[1], s);
                const Space::Map map = sp.map(t, q[0], q[1]);
                double r = 0;
                if (rho.isConstant()) r = rho.constant();
                else {
                    ev.moveTo(t, q[0], q[1]);
                    r = ev.eval(rho);
                }
                const double w = q[2] * std::abs(map.det) * a_s.weight(map.x) * (std::isfinite(r) ? r : 0.0);
                for (int i = 0; i < per; ++i)
                    for (int j = 0; j < per; ++j) M[i * per + j] += w * s.n[i] * s.n[j];
            }
        }
    });
    return true;
}

bool ElasticProblem::piezoFieldsCover(QString* error, const QStringList& solvedWith) const
{
    for (std::size_t d = 0; d < a_esOf.size(); ++d) {
        if (!a_hasPiezo[d] || solvedWith.contains(a_esOf[d])) continue;
        const int fi = a_s.fieldIndex(a_esOf[d]);
        const Field* f = fi >= 0 ? &a_s.fields()[std::size_t(fi)] : nullptr;
        if (!f || d >= f->domains.size() || !f->domains[d]) {
            *error = tr("%1: domain %2 is piezoelectric, but %3 is not solved on it").arg(a_node->name()).arg(d + 1).arg(a_esOf[d]);
            return false;
        }
    }
    return true;
}

// ----------------------------------------------------- Frequency domain

QStringList ElasticProblem::solvesWith() const
{
    QStringList tags;
    tags << a_esTags;
    // (A fluid whose Acoustic-Structure Boundary is this solid's.)
    for (const Node* p : a_s.model().physics())
        if (p->enabled && p->type == QLatin1String("acoustics"))
            for (const Node& f : p->children)
                if (f.enabled && f.type == QLatin1String("acoustics/structure") && f.text(QStringLiteral("solid")).trimmed() == field().tag
                    && !tags.contains(p->tag))
                    tags << p->tag;
    return tags;
}

void ElasticProblem::couplingMatrices(const Space& es, std::vector<double>& C) const
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int per = sp.perElement(), m = 2 * per, pe = es.perElement();
    const int nt = sp.elements();
    const bool axi = a_s.axisymmetric();
    const int rows = axi ? 4 : 3;
    // (B's rows - εx, εy, γxy; about the axis εr, εz, εθ, γrz - as Voigt's.)
    const int idx[4] = {0, 1, axi ? 2 : 5, 5};
    C.assign(std::size_t(nt) * std::size_t(m * pe), 0.0);
    parallelFor(nt, [&](int begin, int end) {
        PointEvaluator ev(a_s);
        for (int t = begin; t < end; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)] || !a_hasPiezo[std::size_t(dom)]) continue;
            const std::array<Expression, 12>& e = a_e[std::size_t(dom)];
            const TriangleRule& rule = triangleRule(sp.curved(t) || es.curved(t) || axi ? 5 : 4);
            double* Ct = &C[std::size_t(t) * std::size_t(m * pe)];
            Shape s, se;
            for (const auto& q : rule.points) {
                shapeAt(sp.order(), q[0], q[1], s);
                shapeAt(es.order(), q[0], q[1], se);
                const Space::Map map = sp.map(t, q[0], q[1]);
                const Space::Map emap = es.map(t, q[0], q[1]);
                const double r = map.x.x();
                const double w = q[2] * std::abs(map.det) * a_s.weight(map.x);
                ev.moveTo(t, q[0], q[1]);
                double ek[2][6];
                for (int k = 0; k < 2; ++k)
                    for (int I = 0; I < 6; ++I) {
                        const double v = ev.eval(e[std::size_t(k * 6 + I)]);
                        ek[k][I] = std::isfinite(v) ? v : 0.0;
                    }
                double B[4][12] = {};
                for (int i = 0; i < per; ++i) {
                    double gx = 0, gy = 0;
                    Space::gradient(map, s.dxi[i], s.deta[i], gx, gy);
                    B[0][2 * i] = gx;
                    B[1][2 * i + 1] = gy;
                    if (axi) {
                        B[2][2 * i] = r > 0 ? s.n[i] / r : 0;
                        B[3][2 * i] = gy;
                        B[3][2 * i + 1] = gx;
                    } else {
                        B[2][2 * i] = gy;
                        B[2][2 * i + 1] = gx;
                    }
                }
                for (int j = 0; j < pe; ++j) {
                    double gx = 0, gy = 0;
                    Space::gradient(emap, se.dxi[j], se.deta[j], gx, gy);
                    // eᵀ ∇Nj, by B's row.
                    double eg[4];
                    for (int k = 0; k < rows; ++k) eg[k] = ek[0][idx[k]] * gx + ek[1][idx[k]] * gy;
                    for (int a = 0; a < m; ++a) {
                        double v = 0;
                        for (int k = 0; k < rows; ++k) v += B[k][a] * eg[k];
                        Ct[a * pe + j] += w * v;
                    }
                }
            }
        }
    });
}

bool ElasticProblem::solveHarmonic(const SolveOptions& o, QString* error)
{
    using cd = std::complex<double>;
    Field& fld = field();
    const Space& sp = *fld.space;
    if (!a_esForces.empty()) {
        const QString said = tr("Warning: %1: its Electrostatic Force is felt at rest alone - its frequency response without it").arg(a_node->name());
        if (!a_s.log.contains(said)) a_s.log << said;
    }
    const Mesh& mesh = a_s.mesh();
    const int nn = n();
    const int per = sp.perElement();
    const int m = 2 * per;
    const double w = 2 * M_PI * o.frequency;
    const QString name = a_node->name();
    // Its loads are amplitudes, in phase - a piezoelectric drive's among
    // them -, its thermal strain a state at rest's, not. With the physics
    // it solves with, one system: their unknowns after its own - a
    // piezoelectric solid's electrostatics, the drive its terminals'
    // voltages through the coupling; an Acoustic-Structure Boundary's
    // fluid.
    struct Coupled {
        Problem* problem = nullptr;
        Block block;
        bool piezo = false;
        double scale = 1;
        int off = 0;
    };
    // Each electrostatics solved with it couples the domains that read it;
    // a domain whose own is not (solved at rest before it, in another step)
    // is driven by that one's field as it stands.
    std::vector<Coupled> with(a_coupled.size());
    QStringList solvedWith;
    for (std::size_t c = 0; c < a_coupled.size(); ++c) {
        with[c].problem = a_coupled[c];
        with[c].block.w = w;
        if (!a_coupled[c]->block(&with[c].block, error)) return false;
        with[c].piezo = a_esTags.contains(a_coupled[c]->field().tag);
        if (with[c].piezo) solvedWith << a_coupled[c]->field().tag;
    }
    if (!piezoFieldsCover(error, solvedWith)) return false;
    elementMatrices(false, solvedWith);
    if (!elementMasses(error)) return false;
    constrainedValues();
    // The held dofs' amplitudes (a prescribed displacement's: a base
    // shaken), in phase.
    std::vector<cd> u(std::size_t(2 * nn), 0.0);
    for (std::size_t k = 0; k < u.size(); ++k)
        if (a_eq[k] == -3) u[k] = a_fixed[k];
    auto eqOf = [&](int dof, int c) { return a_eq[std::size_t(c * nn + dof)]; };
    // An element's entry of K (1 + jη) + jω (αM + βK) - ω² M: its stiffness
    // and its mass (a component's own, along the block's diagonal).
    const auto entry = [&](int t, int a, int b) {
        const Damping& dm = a_damping[std::size_t(mesh.domain[std::size_t(t)])];
        const double k = a_K[std::size_t(t) * std::size_t(m * m) + std::size_t(a * m + b)];
        const double mm = a % 2 == b % 2 ? a_M[std::size_t(t) * std::size_t(per * per) + std::size_t((a / 2) * per + b / 2)] : 0.0;
        return k * cd(1.0, dm.eta + w * dm.beta) + mm * cd(-w * w, w * dm.alpha);
    };
    std::vector<Eigen::Triplet<cd>> trip;
    Eigen::VectorXcd rhs = Eigen::VectorXcd::Zero(a_neq);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* F = &a_F[std::size_t(t) * std::size_t(m)];
        const int* dofs = sp.dofs(t);
        for (int a = 0; a < m; ++a) {
            const int qa = eqOf(dofs[a / 2], a % 2);
            if (qa < 0) continue;
            rhs[qa] += F[a];
            for (int b = 0; b < m; ++b) {
                const std::size_t kb = std::size_t((b % 2) * nn + dofs[b / 2]);
                const int qb = a_eq[kb];
                if (qb >= 0) trip.emplace_back(qa, qb, entry(t, a, b));
                else if (qb == -3 && u[kb] != 0.0) rhs[qa] -= entry(t, a, b) * u[kb];
            }
        }
    }
    for (const EdgeLoad& el : a_edgeLoads) {
        const std::array<int, 3> d = sp.edgeDofs(el.edge);
        for (int i = 0; i < 3; ++i) {
            if (d[std::size_t(i)] < 0) continue;
            for (int c = 0; c < 2; ++c) {
                const int q = eqOf(d[std::size_t(i)], c);
                if (q >= 0) rhs[q] += el.F[2 * i + c];
            }
        }
    }
    // (An oblique roller's springs: stiffness alone, undamped.)
    auto penaltyDofs = [&](const Penalty& p, int* local) {
        const std::array<int, 3> d = sp.edgeDofs(p.edge);
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c < 2; ++c) local[2 * i + c] = d[std::size_t(i)] < 0 ? -1 : c * nn + d[std::size_t(i)];
    };
    for (const Penalty& p : a_penalties) {
        int local[6];
        penaltyDofs(p, local);
        for (int a = 0; a < 6; ++a) {
            if (local[a] < 0 || a_eq[std::size_t(local[a])] < 0) continue;
            const int qa = a_eq[std::size_t(local[a])];
            for (int b = 0; b < 6; ++b) {
                if (local[b] < 0) continue;
                const int qb = a_eq[std::size_t(local[b])];
                if (qb >= 0) trip.emplace_back(qa, qb, cd(p.K[a * 6 + b], 0.0));
                else if (qb == -3) rhs[qa] -= p.K[a * 6 + b] * u[std::size_t(local[b])];
            }
        }
    }
    // The coupling, [A, C; Cᵀ, B] [u; φ] = [F; b]: a piezoelectric solid's
    // C = ∫ Bᵀ eᵀ ∇Nφ, B = -Kφφ (σ = C S + eᵀ∇φ, -∇·(ε∇φ) + ∇·(e S) = 0); a
    // fluid's C = ∫ Nu n Np (the solid pushed by -p n), B its own over ω².
    // Each block's unknowns scaled, φ = s ψ, s² the ratio of the
    // stiffness's diagonal to its own (1e11 Pa to the permittivity's
    // 1e-10 F/m): the entries of one size, so the backward error the solve
    // is judged by weighs its rows as it does the displacement's
    // (unscaled, a potential's are 1e-21 of its norm, a wrong one unseen).
    double kd = 0;
    for (int t = 0; t < sp.elements(); ++t)
        for (int a = 0; a < m && !a_K.empty(); ++a) kd = std::max(kd, std::abs(a_K[std::size_t(t) * std::size_t(m * m) + std::size_t(a * m + a)]));
    int unknowns = a_neq;
    for (Coupled& c : with) {
        Block& bk = c.block;
        if (c.piezo) {
            // (Each piezoelectric element's potential solved there; its C,
            // 2 per x the potential's per, as the block's coupling.)
            const Space& esp = *bk.space;
            const int pe = esp.perElement();
            std::vector<double> C;
            couplingMatrices(esp, C);
            const QString tag = c.problem->field().tag;
            for (int t = 0; t < sp.elements(); ++t) {
                const int dom = mesh.domain[std::size_t(t)];
                if (dom < 0 || !fld.domains[std::size_t(dom)] || !a_hasPiezo[std::size_t(dom)] || a_esOf[std::size_t(dom)] != tag) continue;
                const int* dofs = sp.dofs(t);
                const int* edofs = esp.dofs(t);
                for (int j = 0; j < pe; ++j)
                    if (bk.eq[std::size_t(edofs[j])] == -1) {
                        *error = tr("%1: domain %2 is piezoelectric, but %3 is not solved on it").arg(name).arg(dom + 1).arg(tag);
                        return false;
                    }
                const double* Ct = &C[std::size_t(t) * std::size_t(m * pe)];
                for (int a = 0; a < m; ++a)
                    for (int j = 0; j < pe; ++j)
                        if (Ct[a * pe + j] != 0) bk.coupling.push_back({(a % 2) * nn + dofs[a / 2], edofs[j], Ct[a * pe + j]});
            }
        }
        double bd = 0;
        for (const Block::Entry& e : bk.entries)
            if (e.row == e.col) bd = std::max(bd, std::abs(e.value));
        c.scale = kd > 0 && bd > 0 ? std::sqrt(kd / bd) : 1.0;
        c.off = unknowns;
        unknowns += bk.neq;
    }
    rhs.conservativeResize(unknowns);
    for (const Coupled& c : with) {
        const Block& bk = c.block;
        const double sc = c.scale;
        for (int q = 0; q < bk.neq; ++q) rhs[c.off + q] = sc * bk.rhs[std::size_t(q)];
        for (const Block::Entry& e : bk.entries) trip.emplace_back(c.off + e.row, c.off + e.col, sc * sc * e.value);
        for (const Block::Coupling& cp : bk.coupling) {
            const int qa = a_eq[std::size_t(cp.other)], qj = bk.eq[std::size_t(cp.own)];
            if (qa >= 0 && qj >= 0) {
                trip.emplace_back(qa, c.off + qj, cd(sc * cp.value, 0.0));
                trip.emplace_back(c.off + qj, qa, cd(sc * cp.value, 0.0));
            } else if (qa >= 0 && qj == -3) {
                rhs[qa] -= cp.value * bk.fixed[std::size_t(cp.own)];
            } else if (qa == -3 && qj >= 0) {
                rhs[c.off + qj] -= sc * cp.value * u[std::size_t(cp.other)];
            }
        }
    }
    Eigen::SparseMatrix<cd> A(unknowns, unknowns);
    A.setFromTriplets(trip.begin(), trip.end());
    trip.clear();
    trip.shrink_to_fit();
    // A domain with no damping: at its resonance the system is singular.
    // (With a damping in every domain it never is: xᴴAx has the imaginary
    // part (η + ωβ) xᴴKx + ωα xᴴMx.)
    QStringList undamped;
    for (std::size_t d = 0; d < a_damping.size(); ++d)
        if (fld.domains[d] && a_damping[d].eta == 0 && a_damping[d].alpha == 0 && a_damping[d].beta == 0)
            undamped << QString::number(d + 1);
    // A physics solved with it with no loss of its own (a fluid with no
    // loss factor, impedance or radiation): its resonance undamped however
    // the solid is - a mode the coupling does not reach.
    QStringList lossless;
    for (std::size_t c = 0; c < with.size(); ++c)
        if (with[c].block.lossless) lossless << a_coupled[c]->field().tag;
    // (The others solved with it, their losses some of the system's: a
    // fluid's.)
    QStringList fluids;
    for (std::size_t c = 0; c < with.size(); ++c)
        if (!with[c].piezo) fluids << a_coupled[c]->field().tag;
    QString atResonance;
    if (!undamped.isEmpty())
        atResonance = tr(" - at a resonance, with no damping in domain %1 (give a Damping)").arg(undamped.join(QStringLiteral(", ")));
    else if (!lossless.isEmpty())
        atResonance = tr(" - at a resonance, with no loss in %1 (give a loss factor, an impedance or a radiation)").arg(lossless.join(QStringLiteral(", ")));
    SparseComplexLdlt ldlt;
    ldlt.compute(A);
    if (ldlt.info() != Eigen::Success) {
        *error = tr("%1: its harmonic system at %2 could not be factorized (%3)%4")
                     .arg(name, formatQuantity(o.frequency, Dim::of(0, 0, -1)), QString::fromStdString(ldlt.lastErrorMessage()), atResonance);
        return false;
    }
    if (cancelled()) {
        *error = tr("cancelled");
        return false;
    }
    const Eigen::VectorXcd x = ldlt.solve(rhs);
    // The solve judged by its backward error |r|/(|A||x| + |b|): a stable
    // one's is rounding's, however large |x| is near a resonance. Also by
    // the residual it left against its load, |r|/|b|: the amplitude's
    // error is A⁻¹r, and at a resonance the load drives |A⁻¹| is about
    // |x|/|b|, so |r|/|b| is about its relative error - refused past 10 %.
    // About, not exactly: a cantilever's error from a fifth of it to twice
    // it; a fluid's at a very high Q far under it, right answers there
    // refused. (Not ε|A||x|/|b|, the residual rounding might leave: the
    // factorization leaves far less - a cantilever's Q 1e5 its tip's
    // amplitude to 4e-6, its response to 3e-3, where that bound said 0.5,
    // the more so the finer the mesh.) Every solve: where a domain has no
    // damping, or a physics solved with it no loss, at any resonance; where
    // the damping is too small to bound one, too (the message says which).
    const double rr = (A * x - rhs).norm(), nr = rhs.norm(), na = A.norm(), nx = x.norm();
    const double backward = rr / std::max(na * nx + nr, 1e-300);
    const double unresolved = nr > 0 ? rr / nr : 0.0;
    if (!x.allFinite() || !(backward <= 1e-10) || !(unresolved <= 0.1)) {
        *error = tr("%1: its harmonic system at %2 is singular to rounding%3")
                     .arg(name, formatQuantity(o.frequency, Dim::of(0, 0, -1)),
                          !atResonance.isEmpty() || unresolved <= 0.1 ? atResonance
                          : fluids.isEmpty()                          ? tr(" - at a resonance its damping is too small to bound")
                                                                      : tr(" - at a resonance its damping, or the losses of %1, too small to bound")
                                                                            .arg(fluids.join(QStringLiteral(", "))));
        return false;
    }
    QStringList tags;
    int others = 0;
    for (const Coupled& c : with) {
        tags << c.problem->field().tag;
        others += c.block.neq;
    }
    a_s.log << (with.empty() ? tr("%1: %2 unknowns at %3, by %4").arg(name).arg(a_neq).arg(formatQuantity(o.frequency, Dim::of(0, 0, -1)), ldlt.name())
                             : tr("%1: %2 unknowns at %3 with %4 (%5 of them theirs), by %6")
                                   .arg(name)
                                   .arg(unknowns)
                                   .arg(formatQuantity(o.frequency, Dim::of(0, 0, -1)), tags.join(QStringLiteral(", ")))
                                   .arg(others)
                                   .arg(ldlt.name()));
    for (std::size_t k = 0; k < u.size(); ++k)
        if (a_eq[k] >= 0) u[k] = x[a_eq[k]];
    // Each block's field, by its degree of freedom: solved (unscaled),
    // fixed, or (off its domains) not a number.
    std::vector<std::vector<cd>> theirs(with.size());
    for (std::size_t c = 0; c < with.size(); ++c) {
        const Block& bk = with[c].block;
        theirs[c].assign(std::size_t(bk.space->size()), cd(NaN, NaN));
        for (int dof = 0; dof < bk.space->size(); ++dof) {
            const int q = bk.eq[std::size_t(dof)];
            if (q >= 0) theirs[c][std::size_t(dof)] = with[c].scale * x[with[c].off + q];
            else if (q == -3) theirs[c][std::size_t(dof)] = bk.fixed[std::size_t(dof)];
        }
    }
    // Its values: the real parts by component, then the imaginary ones (no
    // velocity).
    fld.values.assign(std::size_t(6 * nn), 0.0);
    for (std::size_t k = 0; k < u.size(); ++k) {
        fld.values[k] = u[k].real();
        fld.values[k + std::size_t(2 * nn)] = u[k].imag();
    }
    fld.extra.assign(1, 1.0);
    fld.solved = true;
    // The reactions, in phase and in quadrature: the held dofs' rows of the
    // whole system, less their loads.
    cd rx = 0, ry = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* F = &a_F[std::size_t(t) * std::size_t(m)];
        const int* dofs = sp.dofs(t);
        for (int a = 0; a < m; ++a) {
            if (a_eq[std::size_t((a % 2) * nn + dofs[a / 2])] != -3) continue;
            cd v = -F[a];
            for (int b = 0; b < m; ++b) v += entry(t, a, b) * u[std::size_t((b % 2) * nn + dofs[b / 2])];
            (a % 2 == 0 ? rx : ry) += v;
        }
    }
    for (const EdgeLoad& el : a_edgeLoads) {
        const std::array<int, 3> d = sp.edgeDofs(el.edge);
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c < 2; ++c)
                if (d[std::size_t(i)] >= 0 && a_eq[std::size_t(c * nn + d[std::size_t(i)])] == -3) (c == 0 ? rx : ry) -= el.F[2 * i + c];
    }
    for (const Penalty& p : a_penalties) {
        int local[6];
        penaltyDofs(p, local);
        for (int a = 0; a < 6; ++a) {
            if (local[a] < 0) continue;
            cd v = 0;
            for (int b = 0; b < 6; ++b)
                if (local[b] >= 0) v += p.K[a * 6 + b] * u[std::size_t(local[b])];
            (a % 2 == 0 ? rx : ry) += v;
        }
    }
    // Coupled: the held dofs' rows' coupling, C φ; and each block's rows'
    // part, Cᵀ u (a terminal's charge from it), given back with its field.
    for (std::size_t c = 0; c < with.size(); ++c) {
        std::vector<cd> back(theirs[c].size(), 0.0);
        for (const Block::Coupling& cp : with[c].block.coupling) {
            const cd ph = theirs[c][std::size_t(cp.own)];
            if (a_eq[std::size_t(cp.other)] == -3 && std::isfinite(ph.real())) (cp.other < nn ? rx : ry) += cp.value * ph;
            back[std::size_t(cp.own)] += cp.value * u[std::size_t(cp.other)];
        }
        with[c].problem->takeSolved(theirs[c], back, w);
    }
    a_rx = rx.real();
    a_ry = ry.real();
    a_rxIm = rx.imag();
    a_ryIm = ry.imag();
    a_harmonic = true;
    strainEnergy();
    return true;
}

// ------------------------------------------------------- Eigenfrequencies

int ElasticProblem::solveModes(const SolveOptions& o, int count, double guess, QString* error)
{
    a_termsInTime = false;
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    if (!a_esForces.empty()) {
        const QString said = tr("Warning: %1: its Electrostatic Force is felt at rest alone - its modes without it (no softening by the field)")
                                 .arg(a_node->name());
        if (!a_s.log.contains(said)) a_s.log << said;
    }
    const int nn = n();
    const int per = sp.perElement();
    const int m = 2 * per;
    const QString name = a_node->name();
    if (!a_patternReady && !buildEquations(error)) return -1;
    elementMatrices(false);
    if (!elementMasses(error)) return -1;
    // Prestressed: its geometric stiffness, of the stress as solved at rest
    // (before its modes take the field).
    std::vector<double> Kg, Khoop;
    if (o.prestress) {
        if (!fld.solved || fld.values.size() < std::size_t(2 * nn) || (!fld.extra.empty() && fld.extra.front() != 0)) {
            *error = tr("%1: prestressed, but not solved at rest first").arg(name);
            return -1;
        }
        geometricStiffness(Kg, Khoop);
    }
    // Its stiffness (what holds it: those dofs nought; an oblique roller's
    // springs) and its consistent mass, each component's own.
    using T = Eigen::Triplet<double>;
    std::vector<T> tk, tm;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_K[std::size_t(t) * std::size_t(m * m)];
        const double* M = &a_M[std::size_t(t) * std::size_t(per * per)];
        const double* G = Kg.empty() ? nullptr : &Kg[std::size_t(t) * std::size_t(per * per)];
        const double* H = Khoop.empty() ? nullptr : &Khoop[std::size_t(t) * std::size_t(per * per)];
        const int* dofs = sp.dofs(t);
        for (int a = 0; a < m; ++a) {
            const int qa = a_eq[std::size_t((a % 2) * nn + dofs[a / 2])];
            if (qa < 0) continue;
            for (int b = 0; b < m; ++b) {
                const int qb = a_eq[std::size_t((b % 2) * nn + dofs[b / 2])];
                if (qb < 0) continue;
                double k = K[a * m + b];
                if (a % 2 == b % 2) {
                    const int ij = (a / 2) * per + b / 2;
                    tm.emplace_back(qa, qb, M[ij]);
                    if (G) k += G[ij];
                    if (H && a % 2 == 0) k += H[ij];
                }
                tk.emplace_back(qa, qb, k);
            }
        }
    }
    for (const Penalty& p : a_penalties) {
        const std::array<int, 3> d = sp.edgeDofs(p.edge);
        int local[6];
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c < 2; ++c) local[2 * i + c] = d[std::size_t(i)] < 0 ? -1 : a_eq[std::size_t(c * nn + d[std::size_t(i)])];
        for (int a = 0; a < 6; ++a)
            for (int b = 0; b < 6; ++b)
                if (local[a] >= 0 && local[b] >= 0) tk.emplace_back(local[a], local[b], p.K[a * 6 + b]);
    }
    Eigen::SparseMatrix<double> K(a_neq, a_neq), M(a_neq, a_neq);
    K.setFromTriplets(tk.begin(), tk.end());
    M.setFromTriplets(tm.begin(), tm.end());
    // Shift and invert about σ = (2π f)² - δ: (K - σ M)⁻¹ M, its largest
    // eigenvalues θ those of K x = λ M x nearest σ, λ = σ + 1/θ. δ, 1e-12
    // of the largest Kii/Mii (about the mesh's highest ω²), is well above
    // K's rounding, ε of it, so that a free solid's rigid motions, at
    // nought, leave K - σM not singular; and far below the modes sought.
    double ratio = 0;
    for (int k = 0; k < K.outerSize(); ++k)
        if (M.coeff(k, k) > 0) ratio = std::max(ratio, K.coeff(k, k) / M.coeff(k, k));
    const double sigma = std::pow(2 * M_PI * std::max(guess, 0.0), 2) - 1e-12 * ratio;
    const Eigen::SparseMatrix<double> S = K - sigma * M;
    SparseLu<double> lu;
    lu.compute(S);
    if (lu.info() != Eigen::Success) {
        *error = tr("%1: K - σM could not be factorized (%2)").arg(name, QString::fromStdString(lu.lastErrorMessage()));
        return -1;
    }
    a_s.log << tr("%1: %2 unknowns, eigenfrequencies by shift and invert about %3 (an LU)")
                   .arg(name)
                   .arg(a_neq)
                   .arg(formatQuantity(std::max(guess, 0.0), Dim::of(0, 0, -1)));
    const auto apply = [&lu, &M](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) {
        const Eigen::VectorXd re = lu.solve(M * x.real()), im = lu.solve(M * x.imag());
        y.resize(x.size());
        for (Eigen::Index i = 0; i < x.size(); ++i) y(i) = std::complex<double>(re(i), im(i));
    };
    const int wanted = std::clamp(count, 1, a_neq);
    const EigenResult r = largestEigenvalues(a_neq, wanted, apply, 0, std::min(1e-10, o.tolerance), 300, [this] { return cancelled(); });
    if (r.cancelled) {
        *error = tr("cancelled");
        return -1;
    }
    if (r.values.empty()) {
        *error = tr("%1: no eigenfrequency converged%2").arg(name, r.error.isEmpty() ? QString() : QStringLiteral(" (") + r.error + QLatin1Char(')'));
        return -1;
    }
    struct Mode {
        double lambda;
        int index;
    };
    std::vector<Mode> found;
    for (int k = 0; k < int(r.values.size()); ++k) {
        const std::complex<double> theta = r.values[std::size_t(k)];
        if (std::abs(theta) == 0) continue;
        // (Within K's rounding, a rigid motion's: nought, not buckled.)
        const double lambda = sigma + (1.0 / theta).real();
        found.push_back({std::abs(lambda) <= 1e-14 * ratio ? 0.0 : lambda, k});
    }
    std::sort(found.begin(), found.end(), [](const Mode& x, const Mode& y) { return x.lambda < y.lambda; });
    a_modeFrequencies.clear();
    a_modes.clear();
    for (const Mode& md : found) {
        const Eigen::VectorXcd& v = r.vectors[std::size_t(md.index)];
        // (Its phase that of its largest entry: a real mode, scaled to a
        // largest displacement component of 1.)
        Eigen::Index big = 0;
        for (Eigen::Index i = 0; i < v.size(); ++i)
            if (std::abs(v(i)) > std::abs(v(big))) big = i;
        const std::complex<double> phase = std::abs(v(big)) > 0 ? std::conj(v(big)) / std::abs(v(big)) : 1.0;
        std::vector<double> values(std::size_t(6 * nn), 0.0);
        double most = 0;
        for (std::size_t k = 0; k < std::size_t(2 * nn); ++k)
            if (a_eq[k] >= 0) {
                values[k] = (v(a_eq[k]) * phase).real();
                most = std::max(most, std::abs(values[k]));
            }
        if (most > 0)
            for (double& x : values) x /= most;
        a_modeFrequencies.push_back((md.lambda < 0 ? -1.0 : 1.0) * std::sqrt(std::abs(md.lambda)) / (2 * M_PI));
        a_modes.push_back(std::move(values));
    }
    a_rx = a_ry = a_rxIm = a_ryIm = 0;
    a_harmonic = false;
    return int(a_modes.size());
}

void ElasticProblem::geometricStiffness(std::vector<double>& Kg, std::vector<double>& Khoop) const
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int per = sp.perElement();
    const int nt = sp.elements();
    const bool axi = a_s.axisymmetric();
    // (Its stresses as its variables have them: thermal and piezoelectric
    // ones in, as solved.)
    const QString p = fld.tag + QLatin1Char('.');
    const Expression sxx = Expression::compile(p + (axi ? QStringLiteral("sr") : QStringLiteral("sx")), a_s.pointScope());
    const Expression syy = Expression::compile(p + (axi ? QStringLiteral("sz") : QStringLiteral("sy")), a_s.pointScope());
    const Expression sxy = Expression::compile(p + (axi ? QStringLiteral("srz") : QStringLiteral("sxy")), a_s.pointScope());
    const Expression shoop = axi ? Expression::compile(p + QStringLiteral("sphi"), a_s.pointScope()) : Expression();
    Kg.assign(std::size_t(nt) * std::size_t(per * per), 0.0);
    if (axi) Khoop.assign(Kg.size(), 0.0);
    else Khoop.clear();
    parallelFor(nt, [&](int begin, int end) {
        PointEvaluator ev(a_s);
        Shape s;
        double gx[6], gy[6];
        for (int t = begin; t < end; ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            double* G = &Kg[std::size_t(t) * std::size_t(per * per)];
            double* H = axi ? &Khoop[std::size_t(t) * std::size_t(per * per)] : nullptr;
            for (const auto& q : triangleRule(sp.curved(t) || axi ? 5 : sp.order() == 1 ? 2 : 4).points) {
                shapeAt(sp.order(), q[0], q[1], s);
                const Space::Map map = sp.map(t, q[0], q[1]);
                ev.moveTo(t, q[0], q[1]);
                const double a = ev.eval(sxx), b = ev.eval(syy), c = ev.eval(sxy);
                if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c)) continue;
                const double w = q[2] * std::abs(map.det) * a_s.weight(map.x);
                for (int i = 0; i < per; ++i) Space::gradient(map, s.dxi[i], s.deta[i], gx[i], gy[i]);
                for (int i = 0; i < per; ++i) {
                    const double sgx = a * gx[i] + c * gy[i], sgy = c * gx[i] + b * gy[i];
                    for (int j = 0; j < per; ++j) G[i * per + j] += w * (sgx * gx[j] + sgy * gy[j]);
                }
                if (H) {
                    const double r = map.x.x(), h = ev.eval(shoop);
                    if (!(r > 0) || !std::isfinite(h)) continue;
                    for (int i = 0; i < per; ++i)
                        for (int j = 0; j < per; ++j) H[i * per + j] += w * h * s.n[i] * s.n[j] / (r * r);
                }
            }
        }
    });
}

void ElasticProblem::selectMode(int k)
{
    if (k < 0 || k >= int(a_modes.size())) return;
    Field& fld = field();
    fld.values = a_modes[std::size_t(k)];
    // (A mode's strain alone: no free strain in its stress. Its frequency
    // after, signed: below 0 ω² below 0.)
    fld.extra = {1.0, a_modeFrequencies[std::size_t(k)]};
    fld.solved = true;
    a_s.setMode(k + 1);
    a_s.setFrequency(std::max(a_modeFrequencies[std::size_t(k)], 0.0));
    strainEnergy();
}

void ElasticProblem::setGlobals()
{
    const Field& f = field();
    const QString p = f.tag + QLatin1Char('.');
    const int nn = n();
    // (Its amplitude in the frequency domain: the imaginary parts too.)
    double dmax = 0;
    const bool parts = f.values.size() >= std::size_t(4 * nn);
    for (int dof = 0; dof < nn; ++dof) {
        double d2 = 0;
        for (int c = 0; c < (parts ? 4 : 2); ++c) d2 += f.values[std::size_t(c * nn + dof)] * f.values[std::size_t(c * nn + dof)];
        const double d = std::sqrt(d2);
        if (std::isfinite(d)) dmax = std::max(dmax, d);
    }
    const bool axi = a_s.axisymmetric();
    a_s.setGlobal(p + QStringLiteral("dmax"), dmax, Dim::length(), tr("largest displacement"));
    // (In time of the field as it is: an implicit midpoint step's end moved
    // it after its solve.)
    if (a_inTime) {
        strainEnergy();
        kineticEnergy();
    }
    a_s.setGlobal(p + QStringLiteral("W"), a_energy, Dim::of(2, 1, -2), tr("strain energy"));
    if (a_dynamic)
        a_s.setGlobal(p + QStringLiteral("Wk"), a_inTime ? a_kinetic : 0.0, Dim::of(2, 1, -2),
                      tr("kinetic energy, ½ ∫ ρ |∂u/∂t|² (its inertia in time; nought at rest)"));
    if (!axi) a_s.setGlobal(p + QStringLiteral("Rx"), a_rx, Dim::of(1, 1, -2), tr("reaction force where it is held, x component (over the thickness)"));
    a_s.setGlobal(p + (axi ? QStringLiteral("Rz") : QStringLiteral("Ry")), a_ry, Dim::of(1, 1, -2),
                  axi ? tr("reaction force where it is held, along the axis (all round it)")
                      : tr("reaction force where it is held, y component (over the thickness)"));
    if (!a_esForces.empty()) {
        if (!axi) a_s.setGlobal(p + QStringLiteral("Fesx"), a_fesx, Dim::of(1, 1, -2), tr("electrostatic force on it, x component (over the thickness)"));
        a_s.setGlobal(p + (axi ? QStringLiteral("Fesz") : QStringLiteral("Fesy")), a_fesy, Dim::of(1, 1, -2),
                      axi ? tr("electrostatic force on it, along the axis (all round it)")
                          : tr("electrostatic force on it, y component (over the thickness)"));
    }
    if (a_harmonic) {
        if (!axi)
            a_s.setGlobal(p + QStringLiteral("Rx_im"), a_rxIm, Dim::of(1, 1, -2),
                          tr("reaction force where it is held, x component, its imaginary part (the frequency domain's)"));
        a_s.setGlobal(p + (axi ? QStringLiteral("Rz_im") : QStringLiteral("Ry_im")), a_ryIm, Dim::of(1, 1, -2),
                      axi ? tr("reaction force where it is held, along the axis, its imaginary part (the frequency domain's)")
                          : tr("reaction force where it is held, y component, its imaginary part (the frequency domain's)"));
    }
}

} // namespace

std::unique_ptr<Problem> makeElasticProblem(Solution& solution, int field)
{
    return std::make_unique<ElasticProblem>(solution, field);
}

} // namespace qucs_s::fem::detail
