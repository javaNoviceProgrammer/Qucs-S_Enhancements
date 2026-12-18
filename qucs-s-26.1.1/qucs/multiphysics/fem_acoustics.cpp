/*
 * fem_acoustics.cpp - pressure acoustics in the frequency domain: the
 *                     Helmholtz equation of the acoustic pressure p,
 *                     -∇·(∇p/ρ) - ω² p/(ρ c² (1 + jη)) = 0, complex, in the
 *                     plane or about an axis, on Lagrange elements; walls
 *                     hard and soft, a pressure, a normal velocity, an
 *                     impedance, a radiation condition (plane, cylindrical
 *                     or spherical waves going out, a plane wave coming in)
 *                     and a solid's boundary - solved with the solid as one
 *                     system, the solid pushed by p, the fluid by its
 *                     acceleration. In time the wave equation, p/(ρ c²)
 *                     twice differentiated - ∇·(∇p/ρ) = 0, of the pressure's
 *                     integral P = ∫ p dt (v = -∇P/ρ): its loads as given,
 *                     not differentiated
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_problem.h"
#include "fem_sparse.h"

#include <Eigen/Sparse>

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>

namespace qucs_s::fem::detail {

namespace {

using cd = std::complex<double>;

/// A boundary's condition: the last feature's.
struct Condition {
    enum Kind { Hard, Soft, Pressure, Velocity, Impedance, Radiation, Structure };
    Kind kind = Hard;
    Expression a, b;          // a pressure's p0, a velocity's vn, an impedance's Z (and b its imaginary part), a radiation's incident pin
    int wave = 0;             // a radiation's: 0 plane, 1 cylindrical, 2 spherical
    double cx = 0, cy = 0;    // its waves' centre (m)
};

/// A Lagrange edge's shape functions (order 1: a, b; 2: a, b, its middle)
/// at s along it.
void edgeShape(int order, double s, double N[3])
{
    if (order == 1) {
        N[0] = 1 - s;
        N[1] = s;
        N[2] = 0;
    } else {
        N[0] = (1 - s) * (1 - 2 * s);
        N[1] = s * (2 * s - 1);
        N[2] = 4 * s * (1 - s);
    }
}

class AcousticProblem : public Problem
{
public:
    AcousticProblem(Solution& solution, int field) : Problem(solution, field) {}

    bool setup(QString* error) override;
    /// Its values p, p_im, ∂p/∂t, ∫ p dt: nought; in time p its Initial
    /// Values', the fluid at rest.
    void initialize() override;
    bool solve(const SolveOptions& options, QString* error) override;
    void setGlobals() override;
    bool harmonic() const override { return true; }
    /// A step in time's: the wave equation.
    bool hasMass() const override { return true; }
    /// Its pressure alone measured (its rate and integral follow it).
    std::size_t steppedValues() const override { return std::size_t(n()); }
    /// Its equations for a solid that solves them with its own (an
    /// Acoustic-Structure Boundary's): divided by ω², their coupling to the
    /// solid's displacement S = ∫ Nu n Np (n out of the solid) with them.
    bool block(Block* out, QString* error) override;
    void takeSolved(const std::vector<cd>& value, const std::vector<cd>& reaction, double w) override;

private:
    /// Its unknowns: by degree of freedom its equation (-1 none, -3 a
    /// pressure given, a_fixed's).
    void numberEquations();
    /// Its matrix and right-hand side at angular frequency \a w, an
    /// Acoustic-Structure Boundary hard (its coupling the solid's).
    void assemble(double w, std::vector<Eigen::Triplet<cd>>& trip, std::vector<cd>& rhs) const;
    /// Mesh edge \a e's side in the physics: its triangle, and whether it
    /// is the edge's left. False: neither is.
    bool edgeSide(int e, int* tri, bool* left) const;
    /// The point at \a s along mesh edge \a e in triangle \a tri.
    void edgeLocal(int tri, int e, double s, double* xi, double* eta) const;
    /// The normal at \a s along mesh edge \a e, out of the side \a left.
    QPointF edgeNormal(int e, double s, bool left) const;
    /// A boundary's α and β there: (1/ρ) ∂p/∂n = -α p + β pin (n out of the
    /// fluid) - an impedance's jω/Z, a radiation's jk/ρ (its waves'
    /// curvature too), its incident wave's 2jk/ρ.
    void robin(const Condition& c, PointEvaluator& ev, int dom, QPointF x, QPointF n, double w, cd* alpha, cd* beta) const;
    /// Its field as solved, by degree of freedom, at \a w; its globals'
    /// values from it.
    void store(const std::vector<cd>& p, double w);
    /// A step in time: M P'' + C P' + (K + Ks) P = F, P = ∫ p dt - its
    /// boundaries' damping C (an impedance's 1/Z, a radiation's 1/(ρc)) and
    /// stiffness Ks (its waves' curvature), F a normal velocity's and an
    /// incident wave's (2/(ρc) pin) as they are: the equation integrated
    /// once in time, from the fluid at rest.
    bool solveTransient(const SolveOptions& o, QString* error);
    /// By element its K = ∫ ∇Ni·∇Nj / ρ and M = ∫ Ni Nj / (ρ c²); by
    /// boundary edge its C and Ks - in time.
    void timeMatrices();
    /// Its boundaries' loads F now, by degree of freedom.
    std::vector<double> timeLoads() const;
    /// Its globals in time from its values: pmax, Pout, W.
    void timeGlobals();
    int n() const { return field().space->size(); }
    const Field& field() const { return a_s.fields()[std::size_t(a_fi)]; }
    using Problem::field;

    std::vector<Expression> a_rho, a_c, a_eta;   // by domain
    std::vector<Expression> a_p0;                // by domain: an Initial Values' p (in time)
    std::vector<Condition> a_bc;                 // by boundary
    QString a_solidTag;                          // its Acoustic-Structure Boundaries' solid
    std::vector<int> a_eq;
    std::vector<cd> a_fixed;
    int a_neq = 0;
    double a_pmax = NaN, a_Pout = NaN, a_W = NaN;
    bool a_warned = false;
    // In time: whether its values are a time's (else a frequency's); its
    // matrices, rebuilt where ρ, c or an impedance read a field or t.
    bool a_inTime = false, a_timeVaries = false, a_timeReady = false;
    std::vector<double> a_Ke, a_Me;              // by element, per² each
    struct TimeEdge {
        int edge = -1, tri = -1, dom = -1;
        bool left = true;
        double C[9] = {}, Ks[9] = {};
    };
    std::vector<TimeEdge> a_tedges;              // its velocities', impedances' and radiations' edges
    LinearSystem a_system;
    std::vector<int> a_patternEq;
    double a_systemMass = -1;
};

bool AcousticProblem::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field& f = field();
    const Topology& topo = a_s.topology();
    const Model& model = a_s.model();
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
    for (const char* key : {"rho", "cs", "eta"}) coef.named[QString::fromLatin1(key)].assign(nd, Expression());
    a_rho.assign(nd, Expression());
    a_c.assign(nd, Expression());
    a_eta.assign(nd, Expression());
    a_p0.assign(nd, Expression());
    a_bc.assign(topo.boundaries.size(), Condition());
    a_solidTag.clear();
    a_warned = false;
    auto inside = [&](int d) { return d >= 0 && f.domains[std::size_t(d)]; };
    std::vector<const Node*> modelOf(nd, nullptr);
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        const QString t = feature.type;
        if (t == QLatin1String("acoustics/model")) {
            for (int d : picked) modelOf[std::size_t(d)] = &feature;
            continue;
        }
        if (t == QLatin1String("acoustics/init")) {
            const Expression p0 = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
            for (int d : picked) a_p0[std::size_t(d)] = p0;
            continue;
        }
        if (k->selection != Level::Boundary) continue;
        Condition c;
        if (t == QLatin1String("acoustics/soft")) {
            c.kind = Condition::Soft;
        } else if (t == QLatin1String("acoustics/pressure")) {
            c.kind = Condition::Pressure;
            c.a = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"));
        } else if (t == QLatin1String("acoustics/velocity")) {
            c.kind = Condition::Velocity;
            c.a = compile(feature.text(QStringLiteral("vn")), feature, QStringLiteral("vn"));
        } else if (t == QLatin1String("acoustics/impedance")) {
            c.kind = Condition::Impedance;
            c.a = compile(feature.text(QStringLiteral("Z")), feature, QStringLiteral("Z"));
            c.b = compile(feature.text(QStringLiteral("Zim")), feature, QStringLiteral("Zim"));
        } else if (t == QLatin1String("acoustics/radiation")) {
            c.kind = Condition::Radiation;
            const QString wave = feature.text(QStringLiteral("wave"));
            c.wave = wave == QLatin1String("cylindrical") ? 1 : wave == QLatin1String("spherical") ? 2 : 0;
            if (c.wave == 1 && a_s.axisymmetric())
                problem(tr("%1: cylindrical waves are the plane's - about an axis, spherical ones go out").arg(feature.name()));
            if (c.wave == 2 && !a_s.axisymmetric())
                problem(tr("%1: spherical waves are a model's about an axis - in the plane, cylindrical ones go out").arg(feature.name()));
            if (c.wave > 0) {
                const QStringList at = feature.pair(QStringLiteral("center"));
                double xy[2] = {0, 0};
                for (int i = 0; i < 2; ++i) {
                    Expression::Options inUnit;
                    inUnit.lengthUnit = a_s.mesh().unitScale;
                    inUnit.numbersAreLengths = true;
                    const Expression e = Expression::compile(at.value(i, QStringLiteral("0")), a_s.parameters().scope, inUnit);
                    if (!e.isValid() || !e.isConstant())
                        problem(tr("%1: its centre: %2").arg(feature.name(), e.isValid() ? tr("a constant") : e.error()));
                    else
                        xy[i] = e.constant() * a_s.mesh().unitScale;
                }
                c.cx = xy[0];
                c.cy = xy[1];
                if (c.wave == 2 && c.cx != 0) problem(tr("%1: its centre must be on the axis (r = 0)").arg(feature.name()));
            }
            c.a = compile(feature.text(QStringLiteral("pin")), feature, QStringLiteral("pin"));
            if (c.wave > 0 && c.a.isValid() && !(c.a.isConstant() && c.a.constant() == 0))
                problem(tr("%1: a wave comes in only through a plane wave's radiation").arg(feature.name()));
        } else if (t == QLatin1String("acoustics/structure")) {
            c.kind = Condition::Structure;
            const QString solid = feature.text(QStringLiteral("solid")).trimmed();
            if (!a_solidTag.isEmpty() && solid != a_solidTag)
                problem(tr("%1: its solid is %2, another's %3 - one solid takes its boundaries").arg(feature.name(), solid, a_solidTag));
            a_solidTag = solid;
        } else if (t != QLatin1String("acoustics/hard")) {
            continue;
        }
        for (int b : picked) {
            const Topology::Boundary& bd = topo.boundaries[std::size_t(b)];
            if (feature.isDefault && inside(bd.up) == inside(bd.down)) continue;
            a_bc[std::size_t(b)] = c;
        }
    }
    for (int d = 0; d < int(nd); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
        const Node* feat = modelOf[std::size_t(d)];
        if (!feat) {
            problem(tr("domain %1 (%2) has no Pressure Acoustics Model").arg(d + 1).arg(object));
            continue;
        }
        const bool user = feat->text(QStringLiteral("source")) == QLatin1String("user");
        const Node* m = material[std::size_t(d)];
        const Node* r = user ? feat : m;
        const QString rho = !r ? QString() : user ? feat->text(QStringLiteral("rho")) : materialProperty(*m, QStringLiteral("rho"), &a_s.parameters().scope);
        const QString cs = !r ? QString() : user ? feat->text(QStringLiteral("cs")) : materialProperty(*m, QStringLiteral("cs"), &a_s.parameters().scope);
        if (rho.trimmed().isEmpty() || cs.trimmed().isEmpty()) {
            problem(tr("domain %1 (%2): its density ρ and speed of sound c are needed - its material's (%3), or given")
                        .arg(d + 1)
                        .arg(object, m ? m->name() : tr("none")));
            continue;
        }
        a_rho[std::size_t(d)] = compile(rho, *r, QStringLiteral("rho"));
        a_c[std::size_t(d)] = compile(cs, *r, QStringLiteral("cs"));
        a_eta[std::size_t(d)] = compile(feat->text(QStringLiteral("eta")), *feat, QStringLiteral("eta"));
        coef.named[QStringLiteral("rho")][std::size_t(d)] = a_rho[std::size_t(d)];
        coef.named[QStringLiteral("cs")][std::size_t(d)] = a_c[std::size_t(d)];
        coef.named[QStringLiteral("eta")][std::size_t(d)] = a_eta[std::size_t(d)];
    }
    // (In time its matrices kept through a stepping where none of these
    // reads a field or t.)
    a_timeVaries = false;
    for (std::size_t d = 0; d < nd; ++d)
        for (const Expression* e : {&a_rho[d], &a_c[d]}) a_timeVaries = a_timeVaries || (e->isValid() && a_s.varies(*e));
    for (const Condition& c : a_bc)
        if (c.kind == Condition::Impedance) a_timeVaries = a_timeVaries || (c.a.isValid() && a_s.varies(c.a));
    a_timeReady = false;
    a_systemMass = -1;
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }
    return true;
}

bool AcousticProblem::edgeSide(int e, int* tri, bool* left) const
{
    const Mesh& mesh = a_s.mesh();
    const Mesh::Edge& me = mesh.edges[std::size_t(e)];
    for (int side : {me.left, me.right})
        if (side >= 0 && field().domains[std::size_t(mesh.domain[std::size_t(side)])]) {
            *tri = side;
            *left = side == me.left;
            return true;
        }
    return false;
}

void AcousticProblem::edgeLocal(int tri, int e, double s, double* xi, double* eta) const
{
    const Mesh& mesh = a_s.mesh();
    const Mesh::Edge& me = mesh.edges[std::size_t(e)];
    const std::array<int, 3>& tv = mesh.triangles[std::size_t(tri)];
    const int k = Space::localEdge(tv, me.a, me.b);
    const double ss = tv[std::size_t(k)] == me.a ? s : 1 - s;
    *xi = k == 0 ? ss : k == 1 ? 1 - ss : 0;
    *eta = k == 0 ? 0 : k == 1 ? ss : 1 - ss;
}

QPointF AcousticProblem::edgeNormal(int e, double s, bool left) const
{
    // (The edge's direction about s: out of its left side, to its right.)
    const Space& sp = *field().space;
    const double ds = 1e-6;
    QPointF tangent = sp.edgePoint(e, std::min(1.0, s + ds)) - sp.edgePoint(e, std::max(0.0, s - ds));
    const double len = std::hypot(tangent.x(), tangent.y());
    if (len > 0) tangent /= len;
    return left ? QPointF(tangent.y(), -tangent.x()) : QPointF(-tangent.y(), tangent.x());
}

void AcousticProblem::robin(const Condition& c, PointEvaluator& ev, int dom, QPointF x, QPointF n, double w, cd* alpha, cd* beta) const
{
    *alpha = *beta = 0;
    if (c.kind == Condition::Impedance) {
        const cd Z(ev.eval(c.a), c.b.isValid() ? ev.eval(c.b) : 0.0);
        *alpha = cd(0, w) / Z;
        return;
    }
    if (c.kind != Condition::Radiation) return;
    const double rho = ev.eval(a_rho[std::size_t(dom)]);
    const double eta = a_eta[std::size_t(dom)].isValid() ? ev.eval(a_eta[std::size_t(dom)]) : 0.0;
    const cd k = w / (ev.eval(a_c[std::size_t(dom)]) * std::sqrt(cd(1, eta)));
    if (c.wave == 0) {
        *alpha = cd(0, 1) * k / rho;
        if (c.a.isValid()) *beta = 2.0 * cd(0, 1) * k / rho;
        return;
    }
    // Waves from the centre, ∂p/∂r = -(jk + κ/r) p - a sphere's exactly (κ
    // 1), a cylinder's far off (κ ½, Bayliss and Turkel's first): ∂p/∂n
    // its share along n.
    const QPointF r = x - QPointF(c.cx, c.cy);
    const double rr = std::hypot(r.x(), r.y());
    if (!(rr > 0)) return;
    const double g = (r.x() * n.x() + r.y() * n.y()) / rr;
    *alpha = g * (cd(0, 1) * k + (c.wave == 2 ? 1.0 : 0.5) / rr) / rho;
}

void AcousticProblem::numberEquations()
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int nn = n();
    a_eq.assign(std::size_t(nn), -1);
    a_fixed.assign(std::size_t(nn), 0.0);
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        for (int i = 0; i < sp.perElement(); ++i) a_eq[std::size_t(sp.dofs(t)[i])] = -2;
    }
    PointEvaluator ev(a_s);
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Condition& c = a_bc[std::size_t(mesh.edges[std::size_t(e)].boundary)];
        if (c.kind != Condition::Soft && c.kind != Condition::Pressure) continue;
        int tri = -1;
        bool left = true;
        if (!edgeSide(e, &tri, &left)) continue;
        const std::array<int, 3> d = sp.edgeDofs(e);
        const double at[3] = {0, 1, 0.5};
        for (int i = 0; i < 3; ++i) {
            if (d[std::size_t(i)] < 0) continue;
            a_eq[std::size_t(d[std::size_t(i)])] = -3;
            if (c.kind == Condition::Soft) continue;
            double xi = 0, eta = 0;
            edgeLocal(tri, e, at[i], &xi, &eta);
            ev.moveTo(tri, xi, eta);
            a_fixed[std::size_t(d[std::size_t(i)])] = ev.eval(c.a);
        }
    }
    a_neq = 0;
    for (int& q : a_eq)
        if (q == -2) q = a_neq++;
}

void AcousticProblem::assemble(double w, std::vector<Eigen::Triplet<cd>>& trip, std::vector<cd>& rhs) const
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int per = sp.perElement(), order = sp.order();
    rhs.assign(std::size_t(a_neq), 0.0);
    PointEvaluator ev(a_s);
    auto scatter = [&](const int* dofs, int count, const cd* K, const cd* F) {
        for (int a = 0; a < count; ++a) {
            if (dofs[a] < 0) continue;
            const int qa = a_eq[std::size_t(dofs[a])];
            if (qa < 0) continue;
            if (F) rhs[std::size_t(qa)] += F[a];
            for (int b = 0; b < count; ++b) {
                if (dofs[b] < 0) continue;
                const int qb = a_eq[std::size_t(dofs[b])];
                if (qb >= 0) trip.emplace_back(qa, qb, K[a * count + b]);
                else if (qb == -3) rhs[std::size_t(qa)] -= K[a * count + b] * a_fixed[std::size_t(dofs[b])];
            }
        }
    };
    // Its domains: ∫ ∇Ni·∇Nj / ρ - ω² Ni Nj / (ρ c² (1 + jη)).
    Shape sh;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const TriangleRule& rule = triangleRule(sp.curved(t) || a_s.axisymmetric() ? std::min(5, 2 * order + 1) : 2 * order);
        cd K[36] = {};
        for (const auto& q : rule.points) {
            ev.moveTo(t, q[0], q[1]);
            const double rho = ev.eval(a_rho[std::size_t(dom)]), c = ev.eval(a_c[std::size_t(dom)]);
            const double eta = a_eta[std::size_t(dom)].isValid() ? ev.eval(a_eta[std::size_t(dom)]) : 0.0;
            const cd invBulk = 1.0 / (rho * c * c * cd(1, eta));
            const Space::Map mp = sp.map(t, q[0], q[1]);
            shapeAt(order, q[0], q[1], sh);
            double gx[6], gy[6];
            for (int i = 0; i < per; ++i) Space::gradient(mp, sh.dxi[i], sh.deta[i], gx[i], gy[i]);
            const double wt = q[2] * std::abs(mp.det) * a_s.weight(mp.x);
            for (int i = 0; i < per; ++i)
                for (int j = 0; j < per; ++j)
                    K[i * per + j] += wt * ((gx[i] * gx[j] + gy[i] * gy[j]) / rho - w * w * invBulk * sh.n[i] * sh.n[j]);
        }
        scatter(sp.dofs(t), per, K, nullptr);
    }
    // Its boundaries: a velocity's jω ∫ Ni vn, an impedance's and a
    // radiation's ∫ α Ni Nj and ∫ β pin Ni.
    const int ne = order == 1 ? 2 : 3;
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Condition& c = a_bc[std::size_t(mesh.edges[std::size_t(e)].boundary)];
        if (c.kind != Condition::Velocity && c.kind != Condition::Impedance && c.kind != Condition::Radiation) continue;
        int tri = -1;
        bool left = true;
        if (!edgeSide(e, &tri, &left)) continue;
        const int dom = mesh.domain[std::size_t(tri)];
        cd K[9] = {}, F[3] = {};
        for (const auto& q : lineRule(order + 2)) {
            double jac = 0, xi = 0, eta = 0;
            const QPointF x = sp.edgePoint(e, q[0], &jac);
            edgeLocal(tri, e, q[0], &xi, &eta);
            ev.moveTo(tri, xi, eta);
            double N[3];
            edgeShape(order, q[0], N);
            const double wt = q[1] * jac * a_s.weight(x);
            if (c.kind == Condition::Velocity) {
                const cd v = cd(0, w) * ev.eval(c.a);
                for (int i = 0; i < ne; ++i) F[i] += wt * v * N[i];
                continue;
            }
            cd alpha, beta;
            robin(c, ev, dom, x, edgeNormal(e, q[0], left), w, &alpha, &beta);
            const cd in = beta != 0.0 ? beta * ev.eval(c.a) : 0.0;
            for (int i = 0; i < ne; ++i) {
                F[i] += wt * in * N[i];
                for (int j = 0; j < ne; ++j) K[i * ne + j] += wt * alpha * N[i] * N[j];
            }
        }
        const std::array<int, 3> d = sp.edgeDofs(e);
        scatter(d.data(), ne, K, F);
    }
}

bool AcousticProblem::solve(const SolveOptions& o, QString* error)
{
    const QString name = a_node->name();
    if (o.mass > 0 && o.history && !(o.harmonic && o.frequency > 0)) return solveTransient(o, error);
    if (!o.harmonic || !(o.frequency > 0)) {
        *error = tr("%1: pressure acoustics is solved in a Frequency Domain step, at frequencies above 0, or in a Time Dependent step").arg(name);
        return false;
    }
    const double w = 2 * M_PI * o.frequency;
    if (!a_solidTag.isEmpty() && !a_warned) {
        a_s.log << tr("Warning: %1: %2 is not solved with it here - its Acoustic-Structure Boundary a sound hard wall").arg(name, a_solidTag);
        a_warned = true;
    }
    numberEquations();
    std::vector<Eigen::Triplet<cd>> trip;
    std::vector<cd> F;
    assemble(w, trip, F);
    Eigen::SparseMatrix<cd> A(a_neq, a_neq);
    A.setFromTriplets(trip.begin(), trip.end());
    trip.clear();
    const Eigen::VectorXcd rhs = Eigen::Map<const Eigen::VectorXcd>(F.data(), a_neq);
    // No loss anywhere: A real (no loss factor, no impedance's or
    // radiation's jω/Z, jk/ρ). A system that fails to factorize is said to
    // be at a resonance of a cavity with no losses only then.
    bool lossless = true;
    for (int c = 0; c < A.outerSize() && lossless; ++c)
        for (Eigen::SparseMatrix<cd>::InnerIterator it(A, c); it; ++it)
            if (it.value().imag() != 0) {
                lossless = false;
                break;
            }
    const QString noLoss = tr(" - a resonance of a cavity with no losses (give a loss factor, an impedance or a radiation)");
    SparseComplexLdlt ldlt;
    ldlt.compute(A);
    const QString at = formatQuantity(o.frequency, Dim::of(0, 0, -1));
    if (ldlt.info() != Eigen::Success) {
        *error = tr("%1: its system at %2 could not be factorized (%3)%4")
                     .arg(name, at, QString::fromStdString(ldlt.lastErrorMessage()), lossless ? noLoss : QString());
        return false;
    }
    const Eigen::VectorXcd x = ldlt.solve(rhs);
    // Judged as a solid's harmonic system is: by its backward error, which
    // a stable solve meets however large p grows near a resonance; and by
    // the residual it left against its load, |r|/|b| - about the
    // amplitude's relative error at a resonance the load drives -, refused
    // past 10 %: with no loss anywhere at any resonance, with a loss too
    // small to bound it as well. At a very high Q it overstates the
    // error: a duct's pressure has come out right where |r|/|b| said many
    // times the limit, so a loss factor under about 1e-12 can be refused
    // though its answer is right.
    const double na = A.norm(), nx = x.norm(), nr = rhs.norm(), rr = (A * x - rhs).norm();
    const double backward = rr / std::max(na * nx + nr, 1e-300);
    const double unresolved = nr > 0 ? rr / nr : 0.0;
    if (!x.allFinite() || !(backward <= 1e-10) || !(unresolved <= 0.1)) {
        *error = lossless ? tr("%1: its system at %2 is singular to rounding%3").arg(name, at, noLoss)
                 : unresolved <= 0.1 ? tr("%1: its system at %2 is singular to rounding").arg(name, at)
                                     : tr("%1: its system at %2 is singular to rounding - a resonance its losses are too small to bound").arg(name, at);
        return false;
    }
    a_s.log << tr("%1: %2 unknowns at %3, by %4").arg(name).arg(a_neq).arg(at, ldlt.name());
    std::vector<cd> p(std::size_t(n()), 0.0);
    for (std::size_t k = 0; k < p.size(); ++k)
        p[k] = a_eq[k] >= 0 ? x[a_eq[k]] : a_eq[k] == -3 ? a_fixed[k] : cd(0.0);
    store(p, w);
    return true;
}

bool AcousticProblem::block(Block* out, QString* error)
{
    const double w = out->w;
    const QString name = a_node->name();
    if (!(w > 0)) {
        *error = tr("%1: pressure acoustics is solved in a Frequency Domain step, at frequencies above 0").arg(name);
        return false;
    }
    const int fi = a_s.fieldIndex(a_solidTag);
    if (fi < 0) {
        *error = tr("%1: its Acoustic-Structure Boundary's solid %2 is not a physics").arg(name, a_solidTag);
        return false;
    }
    a_warned = true;
    numberEquations();
    std::vector<Eigen::Triplet<cd>> trip;
    std::vector<cd> F;
    assemble(w, trip, F);
    // Divided by ω²: (K/ω²) p + Sᵀ u = F/ω², as the solid's A u + S p = F
    // is - one complex symmetric system.
    const double w2 = w * w;
    out->space = field().space.get();
    out->neq = a_neq;
    out->eq = a_eq;
    out->fixed = a_fixed;
    out->entries.clear();
    out->entries.reserve(trip.size());
    out->lossless = true;
    for (const Eigen::Triplet<cd>& t : trip) {
        out->entries.push_back({int(t.row()), int(t.col()), t.value() / w2});
        // (No loss anywhere: its matrix real, as solve() judges it.)
        if (t.value().imag() != 0) out->lossless = false;
    }
    out->rhs.assign(F.size(), 0.0);
    for (std::size_t q = 0; q < F.size(); ++q) out->rhs[q] = F[q] / w2;
    // The coupling on its Acoustic-Structure Boundaries: the solid pushed by
    // -p n, the fluid by the solid's acceleration, (1/ρ) ∂p/∂n = ω² u·n
    // (n out of the solid, into the fluid).
    const Field& solid = a_s.fields()[std::size_t(fi)];
    const Space& sp = *field().space;
    const Space& ss = *solid.space;
    const Mesh& mesh = a_s.mesh();
    const int ns = ss.size();
    out->coupling.clear();
    int edges = 0;
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Mesh::Edge& me = mesh.edges[std::size_t(e)];
        if (a_bc[std::size_t(me.boundary)].kind != Condition::Structure) continue;
        int tri = -1;
        bool left = true;
        if (!edgeSide(e, &tri, &left)) continue;
        const int other = left ? me.right : me.left;
        if (other < 0 || !solid.domains[std::size_t(mesh.domain[std::size_t(other)])]) continue;
        ++edges;
        const std::array<int, 3> da = sp.edgeDofs(e), ds = ss.edgeDofs(e);
        const int na = sp.order() == 1 ? 2 : 3, nsd = ss.order() == 1 ? 2 : 3;
        double S[2][3][3] = {};
        for (const auto& q : lineRule(std::max(sp.order(), ss.order()) + 2)) {
            double jac = 0;
            const QPointF x = sp.edgePoint(e, q[0], &jac);
            const QPointF nf = edgeNormal(e, q[0], left);
            double Na[3], Ns[3];
            edgeShape(sp.order(), q[0], Na);
            edgeShape(ss.order(), q[0], Ns);
            const double wt = q[1] * jac * a_s.weight(x);
            for (int i = 0; i < nsd; ++i)
                for (int j = 0; j < na; ++j) {
                    S[0][i][j] -= wt * Ns[i] * nf.x() * Na[j];
                    S[1][i][j] -= wt * Ns[i] * nf.y() * Na[j];
                }
        }
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < nsd; ++i)
                for (int j = 0; j < na; ++j)
                    if (ds[std::size_t(i)] >= 0 && da[std::size_t(j)] >= 0 && S[c][i][j] != 0)
                        out->coupling.push_back({c * ns + ds[std::size_t(i)], da[std::size_t(j)], S[c][i][j]});
    }
    if (edges == 0) {
        *error = tr("%1: its Acoustic-Structure Boundary lies between none of its domains and %2's").arg(name, a_solidTag);
        return false;
    }
    return true;
}

void AcousticProblem::takeSolved(const std::vector<cd>& value, const std::vector<cd>& reaction, double w)
{
    (void)reaction;
    std::vector<cd> p(value.size(), 0.0);
    for (std::size_t k = 0; k < p.size(); ++k)
        if (std::isfinite(value[k].real()) && std::isfinite(value[k].imag())) p[k] = value[k];
    store(p, w);
}

void AcousticProblem::store(const std::vector<cd>& p, double w)
{
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int nn = n();
    // (Its rate and integral after them: a step in time's.)
    fld.values.assign(std::size_t(4 * nn), 0.0);
    a_inTime = false;
    a_W = NaN;
    a_pmax = 0;
    for (int k = 0; k < nn; ++k) {
        fld.values[std::size_t(k)] = p[std::size_t(k)].real();
        fld.values[std::size_t(nn + k)] = p[std::size_t(k)].imag();
        if (a_eq[std::size_t(k)] != -1) a_pmax = std::max(a_pmax, std::abs(p[std::size_t(k)]));
    }
    fld.solved = true;
    // What goes out through its impedances and radiations: ½ Re ∮ p v*·n,
    // v·n = -(1/jωρ) ∂p/∂n = (α p - β pin)/jω.
    a_Pout = 0;
    PointEvaluator ev(a_s);
    const int order = sp.order(), ne = order == 1 ? 2 : 3;
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Condition& c = a_bc[std::size_t(mesh.edges[std::size_t(e)].boundary)];
        if (c.kind != Condition::Impedance && c.kind != Condition::Radiation) continue;
        int tri = -1;
        bool left = true;
        if (!edgeSide(e, &tri, &left)) continue;
        const std::array<int, 3> d = sp.edgeDofs(e);
        for (const auto& q : lineRule(order + 2)) {
            double jac = 0, xi = 0, eta = 0;
            const QPointF x = sp.edgePoint(e, q[0], &jac);
            edgeLocal(tri, e, q[0], &xi, &eta);
            ev.moveTo(tri, xi, eta);
            double N[3];
            edgeShape(order, q[0], N);
            cd pq = 0;
            for (int i = 0; i < ne; ++i) pq += N[i] * p[std::size_t(d[std::size_t(i)])];
            cd alpha, beta;
            robin(c, ev, mesh.domain[std::size_t(tri)], x, edgeNormal(e, q[0], left), w, &alpha, &beta);
            const cd vn = (alpha * pq - (beta != 0.0 ? beta * ev.eval(c.a) : 0.0)) / cd(0, w);
            a_Pout += 0.5 * q[1] * jac * a_s.weight(x) * (pq * std::conj(vn)).real();
        }
    }
}

void AcousticProblem::initialize()
{
    Field& f = field();
    const int nn = f.space->size();
    f.values.assign(std::size_t(4 * nn), 0.0);
    a_inTime = true;
    // Its Initial Values' p at each node of its domains (P = ∫ p dt, the
    // velocity, nought).
    const Space& sp = *f.space;
    const Mesh& mesh = a_s.mesh();
    PointEvaluator ev(a_s);
    const int per = sp.perElement();
    // (The reference points of a triangle's nodes: its corners, then its
    // edges' middles.)
    static const double node[6][2] = {{0, 0}, {1, 0}, {0, 1}, {0.5, 0}, {0.5, 0.5}, {0, 0.5}};
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !f.domains[std::size_t(dom)] || std::size_t(dom) >= a_p0.size() || !a_p0[std::size_t(dom)].isValid()) continue;
        for (int i = 0; i < per && i < 6; ++i) {
            ev.moveTo(t, node[i][0], node[i][1]);
            const double v = ev.eval(a_p0[std::size_t(dom)]);
            f.values[std::size_t(sp.dofs(t)[i])] = std::isfinite(v) ? v : 0.0;
        }
    }
}

void AcousticProblem::timeMatrices()
{
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const int per = sp.perElement(), order = sp.order();
    a_Ke.assign(std::size_t(sp.elements()) * std::size_t(per * per), 0.0);
    a_Me.assign(a_Ke.size(), 0.0);
    PointEvaluator ev(a_s);
    Shape sh;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const TriangleRule& rule = triangleRule(sp.curved(t) || a_s.axisymmetric() ? std::min(5, 2 * order + 1) : 2 * order);
        double* K = &a_Ke[std::size_t(t) * std::size_t(per * per)];
        double* M = &a_Me[std::size_t(t) * std::size_t(per * per)];
        for (const auto& q : rule.points) {
            ev.moveTo(t, q[0], q[1]);
            const double rho = ev.eval(a_rho[std::size_t(dom)]), c = ev.eval(a_c[std::size_t(dom)]);
            const Space::Map mp = sp.map(t, q[0], q[1]);
            shapeAt(order, q[0], q[1], sh);
            double gx[6], gy[6];
            for (int i = 0; i < per; ++i) Space::gradient(mp, sh.dxi[i], sh.deta[i], gx[i], gy[i]);
            const double wt = q[2] * std::abs(mp.det) * a_s.weight(mp.x);
            for (int i = 0; i < per; ++i)
                for (int j = 0; j < per; ++j) {
                    K[i * per + j] += wt * (gx[i] * gx[j] + gy[i] * gy[j]) / rho;
                    M[i * per + j] += wt * sh.n[i] * sh.n[j] / (rho * c * c);
                }
        }
    }
    // Its boundaries': an impedance's (1/ρ) ∂p/∂n = -(1/Z) ∂p/∂t, a
    // radiation's -(g/c) ∂p/∂t - (g κ/r) p, g the share of n along r (1 for
    // a plane wave, κ its curvature's: ½ a cylinder's, 1 a sphere's).
    const int ne = order == 1 ? 2 : 3;
    a_tedges.clear();
    for (int e = 0; e < int(mesh.edges.size()); ++e) {
        const Condition& c = a_bc[std::size_t(mesh.edges[std::size_t(e)].boundary)];
        if (c.kind != Condition::Velocity && c.kind != Condition::Impedance && c.kind != Condition::Radiation) continue;
        TimeEdge te;
        te.edge = e;
        if (!edgeSide(e, &te.tri, &te.left)) continue;
        te.dom = mesh.domain[std::size_t(te.tri)];
        if (c.kind != Condition::Velocity)
            for (const auto& q : lineRule(order + 2)) {
                double jac = 0, xi = 0, eta = 0;
                const QPointF x = sp.edgePoint(e, q[0], &jac);
                edgeLocal(te.tri, e, q[0], &xi, &eta);
                ev.moveTo(te.tri, xi, eta);
                double N[3];
                edgeShape(order, q[0], N);
                const double wt = q[1] * jac * a_s.weight(x);
                double damp = 0, stiff = 0;
                if (c.kind == Condition::Impedance) {
                    damp = 1 / ev.eval(c.a);
                } else {
                    const double rho = ev.eval(a_rho[std::size_t(te.dom)]), cs = ev.eval(a_c[std::size_t(te.dom)]);
                    double g = 1;
                    if (c.wave > 0) {
                        const QPointF r = x - QPointF(c.cx, c.cy), n = edgeNormal(e, q[0], te.left);
                        const double rr = std::hypot(r.x(), r.y());
                        if (!(rr > 0)) continue;
                        g = (r.x() * n.x() + r.y() * n.y()) / rr;
                        stiff = g * (c.wave == 2 ? 1.0 : 0.5) / (rr * rho);
                    }
                    damp = g / (rho * cs);
                }
                for (int i = 0; i < ne; ++i)
                    for (int j = 0; j < ne; ++j) {
                        te.C[i * ne + j] += wt * damp * N[i] * N[j];
                        te.Ks[i * ne + j] += wt * stiff * N[i] * N[j];
                    }
            }
        a_tedges.push_back(te);
    }
    a_timeReady = true;
}

std::vector<double> AcousticProblem::timeLoads() const
{
    // A normal velocity's ∫ Ni vn, an incident plane wave's ∫ Ni 2 pin/(ρc)
    // - as they are now (the equation integrated once in time).
    const Space& sp = *field().space;
    std::vector<double> F(std::size_t(n()), 0.0);
    PointEvaluator ev(a_s);
    const int order = sp.order(), ne = order == 1 ? 2 : 3;
    for (const TimeEdge& te : a_tedges) {
        const Condition& c = a_bc[std::size_t(a_s.mesh().edges[std::size_t(te.edge)].boundary)];
        const bool incident = c.kind == Condition::Radiation && c.wave == 0 && c.a.isValid();
        if (c.kind != Condition::Velocity && !incident) continue;
        const std::array<int, 3> d = sp.edgeDofs(te.edge);
        for (const auto& q : lineRule(order + 2)) {
            double jac = 0, xi = 0, eta = 0;
            const QPointF x = sp.edgePoint(te.edge, q[0], &jac);
            edgeLocal(te.tri, te.edge, q[0], &xi, &eta);
            ev.moveTo(te.tri, xi, eta);
            double N[3];
            edgeShape(order, q[0], N);
            double v = ev.eval(c.a);
            if (incident) v *= 2 / (ev.eval(a_rho[std::size_t(te.dom)]) * ev.eval(a_c[std::size_t(te.dom)]));
            if (!std::isfinite(v)) continue;
            const double wt = q[1] * jac * a_s.weight(x);
            for (int i = 0; i < ne; ++i)
                if (d[std::size_t(i)] >= 0) F[std::size_t(d[std::size_t(i)])] += wt * v * N[i];
        }
    }
    return F;
}

bool AcousticProblem::solveTransient(const SolveOptions& o, QString* error)
{
    // Its values p, ∂p/∂t and P: p = c0 P - hP, ∂p/∂t = c0 p - hp by the
    // step (hP, hp their history), so (K + Ks + c0 C + c0² M) ΔP = the
    // residual F - (K + Ks) P - C p - M ∂p/∂t at once, a linear step.
    Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const QString name = a_node->name();
    const int nn = n(), per = sp.perElement(), ne = sp.order() == 1 ? 2 : 3;
    bool lossFactor = false, reactance = false;
    for (std::size_t d = 0; d < a_eta.size(); ++d)
        lossFactor = lossFactor || (fld.domains[d] && a_eta[d].isValid() && !(a_eta[d].isConstant() && a_eta[d].constant() == 0));
    for (const Condition& c : a_bc) reactance = reactance || (c.kind == Condition::Impedance && c.b.isValid() && !(c.b.isConstant() && c.b.constant() == 0));
    for (const auto& [left, said] : {std::pair{lossFactor, tr("%1: a loss factor η is the frequency domain's - left out in time").arg(name)},
                                     std::pair{reactance, tr("%1: an impedance's imaginary part is the frequency domain's - left out in time").arg(name)}})
        if (left && !a_s.log.contains(said)) a_s.log << said;
    if (!a_solidTag.isEmpty() && !a_warned) {
        a_s.log << tr("Warning: %1: %2 is not solved with it in time - its Acoustic-Structure Boundary a sound hard wall").arg(name, a_solidTag);
        a_warned = true;
    }
    numberEquations();
    if (a_neq == 0) {
        *error = tr("%1: nothing to solve - every pressure is held").arg(name);
        return false;
    }
    if (!a_timeReady || a_timeVaries) {
        timeMatrices();
        a_systemMass = -1;
    }
    if (a_patternEq != a_eq) {
        a_system.setPattern(a_neq, [&](const std::function<void(const int*, int)>& element) {
            int local[6];
            for (int t = 0; t < sp.elements(); ++t) {
                const int dom = mesh.domain[std::size_t(t)];
                if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
                for (int i = 0; i < per; ++i) local[i] = a_eq[std::size_t(sp.dofs(t)[i])];
                element(local, per);
            }
        });
        a_patternEq = a_eq;
        a_systemMass = -1;
    }
    const double c0 = o.mass;
    const std::vector<double>& hist = *o.history;
    auto histAt = [&hist](std::size_t k) { return k < hist.size() ? hist[k] : 0.0; };
    const std::size_t N = std::size_t(nn), ptAt = 2 * N, PAt = 3 * N;
    if (fld.values.size() != 4 * N) fld.values.assign(4 * N, 0.0);
    // P as it stands (a held pressure's P its integral: (p0 + hP)/c0), p
    // and its rate as the step has them.
    std::vector<double> P(fld.values.begin() + std::ptrdiff_t(PAt), fld.values.end()), p(N, 0.0), pt(N, 0.0);
    for (std::size_t k = 0; k < N; ++k) {
        if (a_eq[k] == -3) P[k] = (a_fixed[k].real() + histAt(PAt + k)) / c0;
        else if (a_eq[k] == -1 || !std::isfinite(P[k])) P[k] = 0;
    }
    auto rates = [&] {
        for (std::size_t k = 0; k < N; ++k) {
            if (a_eq[k] == -1) {
                p[k] = pt[k] = 0;
                continue;
            }
            p[k] = c0 * P[k] - histAt(PAt + k);
            pt[k] = c0 * p[k] - histAt(k);
        }
    };
    rates();
    // Its matrix, factorized again where c0 changed (an adaptive step's) or
    // a coefficient varies.
    if (a_systemMass != c0) {
        a_system.clear();
        for (int t = 0; t < sp.elements(); ++t) {
            const int dom = mesh.domain[std::size_t(t)];
            if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
            const double* K = &a_Ke[std::size_t(t) * std::size_t(per * per)];
            const double* M = &a_Me[std::size_t(t) * std::size_t(per * per)];
            const int* dofs = sp.dofs(t);
            for (int i = 0; i < per; ++i) {
                const int qa = a_eq[std::size_t(dofs[i])];
                if (qa < 0) continue;
                for (int j = 0; j < per; ++j) {
                    const int qb = a_eq[std::size_t(dofs[j])];
                    if (qb >= 0) a_system.add(qa, qb, K[i * per + j] + c0 * c0 * M[i * per + j]);
                }
            }
        }
        for (const TimeEdge& te : a_tedges) {
            const std::array<int, 3> d = sp.edgeDofs(te.edge);
            for (int i = 0; i < ne; ++i) {
                const int qa = d[std::size_t(i)] < 0 ? -1 : a_eq[std::size_t(d[std::size_t(i)])];
                if (qa < 0) continue;
                for (int j = 0; j < ne; ++j) {
                    const int qb = d[std::size_t(j)] < 0 ? -1 : a_eq[std::size_t(d[std::size_t(j)])];
                    if (qb >= 0) a_system.add(qa, qb, te.Ks[i * ne + j] + c0 * te.C[i * ne + j]);
                }
            }
        }
        a_systemMass = -1;
        if (!a_system.factorize(true, o.solver, o.tolerance, name, &a_s.log, error)) return false;
        a_systemMass = c0;
    }
    // The residual F - (K + Ks) P - C p - M ∂p/∂t.
    std::vector<double> rest = timeLoads();
    for (double& v : rest) v = -v;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_Ke[std::size_t(t) * std::size_t(per * per)];
        const double* M = &a_Me[std::size_t(t) * std::size_t(per * per)];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i) {
            double v = 0;
            for (int j = 0; j < per; ++j) {
                const std::size_t kb = std::size_t(dofs[j]);
                v += K[i * per + j] * P[kb] + M[i * per + j] * pt[kb];
            }
            rest[std::size_t(dofs[i])] += v;
        }
    }
    for (const TimeEdge& te : a_tedges) {
        const std::array<int, 3> d = sp.edgeDofs(te.edge);
        for (int i = 0; i < ne; ++i) {
            if (d[std::size_t(i)] < 0) continue;
            double v = 0;
            for (int j = 0; j < ne; ++j)
                if (d[std::size_t(j)] >= 0) {
                    const std::size_t kb = std::size_t(d[std::size_t(j)]);
                    v += te.Ks[i * ne + j] * P[kb] + te.C[i * ne + j] * p[kb];
                }
            rest[std::size_t(d[std::size_t(i)])] += v;
        }
    }
    Eigen::VectorXd r = Eigen::VectorXd::Zero(a_neq);
    for (std::size_t k = 0; k < N; ++k)
        if (a_eq[k] >= 0) r[a_eq[k]] = -rest[k];
    Eigen::VectorXd delta;
    if (!a_system.solve(r, delta, name, error)) return false;
    if (!delta.allFinite()) {
        *error = tr("%1: the solution at t = %2 is not finite").arg(name, formatQuantity(a_s.time(), Dim::of(0, 0, 1)));
        return false;
    }
    for (std::size_t k = 0; k < N; ++k)
        if (a_eq[k] >= 0) P[k] += delta[a_eq[k]];
    rates();
    fld.values.assign(4 * N, 0.0);
    std::copy(p.begin(), p.end(), fld.values.begin());
    std::copy(pt.begin(), pt.end(), fld.values.begin() + std::ptrdiff_t(ptAt));
    std::copy(P.begin(), P.end(), fld.values.begin() + std::ptrdiff_t(PAt));
    fld.solved = true;
    a_inTime = true;
    return true;
}

void AcousticProblem::timeGlobals()
{
    // Its largest |p|; what goes out through its impedances and radiations,
    // ∮ p v·n, v·n = -(1/ρ) ∂P/∂n = C's p + Ks's P - 2 pin/(ρc); its energy
    // ½ pᵀ M p + ½ Pᵀ K P (ρ v²/2, v = -∇P/ρ).
    const Field& fld = field();
    const Space& sp = *fld.space;
    const Mesh& mesh = a_s.mesh();
    const std::size_t N = std::size_t(n());
    a_pmax = a_Pout = a_W = NaN;
    if (fld.values.size() != 4 * N) return;
    if (!a_timeReady || a_timeVaries) timeMatrices();
    const double* p = fld.values.data();
    const double* P = fld.values.data() + 3 * N;
    a_pmax = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        for (int i = 0; i < sp.perElement(); ++i) a_pmax = std::max(a_pmax, std::abs(p[sp.dofs(t)[i]]));
    }
    const int per = sp.perElement(), order = sp.order(), ne = order == 1 ? 2 : 3;
    a_W = 0;
    for (int t = 0; t < sp.elements(); ++t) {
        const int dom = mesh.domain[std::size_t(t)];
        if (dom < 0 || !fld.domains[std::size_t(dom)]) continue;
        const double* K = &a_Ke[std::size_t(t) * std::size_t(per * per)];
        const double* M = &a_Me[std::size_t(t) * std::size_t(per * per)];
        const int* dofs = sp.dofs(t);
        for (int i = 0; i < per; ++i)
            for (int j = 0; j < per; ++j) a_W += 0.5 * (M[i * per + j] * p[dofs[i]] * p[dofs[j]] + K[i * per + j] * P[dofs[i]] * P[dofs[j]]);
    }
    a_Pout = 0;
    PointEvaluator ev(a_s);
    for (const TimeEdge& te : a_tedges) {
        const Condition& c = a_bc[std::size_t(mesh.edges[std::size_t(te.edge)].boundary)];
        if (c.kind == Condition::Velocity) continue;
        const std::array<int, 3> d = sp.edgeDofs(te.edge);
        // (C p + Ks P - its incident load, against p: ∮ p v·n.)
        for (int i = 0; i < ne; ++i) {
            if (d[std::size_t(i)] < 0) continue;
            for (int j = 0; j < ne; ++j)
                if (d[std::size_t(j)] >= 0) {
                    const double pi = p[d[std::size_t(i)]];
                    a_Pout += pi * (te.C[i * ne + j] * p[d[std::size_t(j)]] + te.Ks[i * ne + j] * P[d[std::size_t(j)]]);
                }
        }
        if (c.kind != Condition::Radiation || c.wave != 0 || !c.a.isValid()) continue;
        for (const auto& q : lineRule(order + 2)) {
            double jac = 0, xi = 0, eta = 0;
            const QPointF x = sp.edgePoint(te.edge, q[0], &jac);
            edgeLocal(te.tri, te.edge, q[0], &xi, &eta);
            ev.moveTo(te.tri, xi, eta);
            double Nq[3];
            edgeShape(order, q[0], Nq);
            double pq = 0;
            for (int i = 0; i < ne; ++i)
                if (d[std::size_t(i)] >= 0) pq += Nq[i] * p[d[std::size_t(i)]];
            const double in = 2 * ev.eval(c.a) / (ev.eval(a_rho[std::size_t(te.dom)]) * ev.eval(a_c[std::size_t(te.dom)]));
            if (std::isfinite(in)) a_Pout -= q[1] * jac * a_s.weight(x) * pq * in;
        }
    }
}

void AcousticProblem::setGlobals()
{
    const QString p = field().tag + QLatin1Char('.');
    if (a_inTime) timeGlobals();
    a_s.setGlobal(p + QStringLiteral("pmax"), a_pmax, Dim::of(-1, 1, -2),
                  tr("largest amplitude of the acoustic pressure |p| (in time: its largest |p| now)"));
    a_s.setGlobal(p + QStringLiteral("Pout"), a_Pout, Dim::of(2, 1, -3),
                  tr("power out through its impedances and radiation conditions, ½ Re ∮ p v*·n - in time ∮ p v·n now (the thickness's in "
                     "the plane; round the axis)"));
    if (a_inTime)
        a_s.setGlobal(p + QStringLiteral("W"), a_W, Dim::of(2, 1, -2),
                      tr("acoustic energy in time, ∫ p²/(2ρc²) + ρ v²/2 (the thickness's in the plane; round the axis)"));
}

} // namespace

std::unique_ptr<Problem> makeAcousticProblem(Solution& solution, int field)
{
    return std::make_unique<AcousticProblem>(solution, field);
}

} // namespace qucs_s::fem::detail
