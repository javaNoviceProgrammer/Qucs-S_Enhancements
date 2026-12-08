/*
 * fem3_acoustics.cpp - pressure acoustics in 3D, in the frequency domain:
 *                      the Helmholtz equation of the acoustic pressure p,
 *                      -∇·(∇p/ρ) - ω² p/(ρ c² (1 + jη)) = 0, complex, on a
 *                      swept mesh's Lagrange prisms; walls hard and soft, a
 *                      pressure, a normal velocity, an impedance, a
 *                      radiation condition (plane waves along the normal,
 *                      cylindrical ones from a vertical axis, spherical ones
 *                      from a centre; a plane wave coming in) - and its
 *                      cavity's modes, K p = ω² M p, its walls hard or soft;
 *                      on a solid's faces (an Acoustic-Structure Boundary)
 *                      solved with the solid as one system, the solid pushed
 *                      by p, the fluid by its acceleration
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_problem.h"

#include "fem_edge.h"
#include "fem_problem.h"
#include "fem_sparse.h"

#include <Eigen/Sparse>

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <unordered_map>

namespace qucs_s::fem::detail3 {

namespace {

using cd = std::complex<double>;
const double NaN = std::numeric_limits<double>::quiet_NaN();

/// A face's condition: the last feature's that holds it.
struct Condition {
    enum Kind { Hard, Soft, Pressure, Velocity, Impedance, Radiation, Structure };
    Kind kind = Hard;
    Expression a, b;   // a pressure's p0, a velocity's vn, an impedance's Z (and b its imaginary part), a radiation's incident pin
    int wave = 0;      // a radiation's: 0 plane, 1 cylindrical (about a vertical axis), 2 spherical
    Vec3 centre;       // its waves' centre (m): a cylinder's axis through it
};

class AcousticProblem3 : public Problem3
{
public:
    using Problem3::Problem3;
    bool setup(QString* error) override;
    void initialize() override
    {
        Field3& f = field();
        f.values.assign(std::size_t(f.space->size()), 0.0);
    }
    bool solve(const Options3& o, QString* error) override;
    void setGlobals() override;
    bool eigenmodes(const Options3& o, int count, double shift, std::vector<double>* frequencies, std::vector<std::vector<double>>* modes,
                    QString* error) override;
    /// Its equations for a solid that solves them with its own (an
    /// Acoustic-Structure Boundary's): divided by ω², their coupling to the
    /// solid's displacement C = ∫ Nu n Np (n out of the solid) with them -
    /// as the plane's.
    bool block(Block* out, QString* error) override;
    void takeSolved(const std::vector<cd>& value, double w) override { store(value, w); }

private:
    /// Its unknowns: by degree of freedom its equation (-1 none, -3 a
    /// pressure given, a_fixed's).
    void numberEquations();
    /// Its matrix at angular frequency \a w - ∫ ∇Ni·∇Nj / ρ - ω² Ni Nj /
    /// (ρ c² (1 + jη)), its impedances' and radiations' ∫ α Ni Nj - and its
    /// right-hand side, the pressures given moved to it.
    void assemble(double w, std::vector<Eigen::Triplet<cd>>& trip, std::vector<cd>& rhs) const;
    /// Its stiffness ∫ ∇Ni·∇Nj / ρ and mass ∫ Ni Nj / (ρ c²) among its
    /// equations, real: a cavity's modes'.
    void assembleModal(Eigen::SparseMatrix<double>& K, Eigen::SparseMatrix<double>& M) const;
    /// Mesh face \a fi's side in the physics where only one side is (a
    /// natural condition's): its domain; -1 where both or neither are.
    int naturalSide(int fi) const;
    /// A boundary's α and β there: (1/ρ) ∂p/∂n = -α p + β pin (n out of the
    /// fluid) - an impedance's jω/Z, a radiation's jk/ρ (its waves'
    /// curvature too), its incident wave's 2jk/ρ.
    void robin(const Condition& c, PointEvaluator3& ev, int dom, const Vec3& x, const Vec3& n, double w, cd* alpha, cd* beta) const;
    /// \a e at \a x (m): of x, y, z and t alone.
    double evalAt(const Expression& e, const Vec3& x) const;
    /// Its field as solved, by degree of freedom, at \a w; Pout from it.
    void store(const std::vector<cd>& p, double w);
    int n() const { return a_s.fields()[std::size_t(a_fi)].space->size(); }

    std::vector<Expression> a_rho, a_c, a_eta;   // by domain
    std::vector<Condition> a_bc;                 // by face of the geometry
    QString a_solidTag;                          // its Acoustic-Structure Boundaries' solid
    bool a_warned = false;                       // that the solid is not solved with it, said
    std::vector<int> a_eq;
    std::vector<cd> a_fixed;
    int a_neq = 0;
    double a_Pout = NaN;
};

bool AcousticProblem3::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field3& f = field();
    const Model& model = a_s.model();
    const Topology3& topo = a_s.topology();
    const std::size_t D = topo.domains.size(), F = topo.faces.size();
    QString why;
    const QVector<int> domains = resolveSelection3(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    f.domains.assign(D, 0);
    for (int d : domains)
        if (d >= 0 && d < int(D)) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    const std::vector<const Node*> material = materials();
    Solution3::Coefficients& coef = a_s.coefficients()[std::size_t(a_fi)];
    coef.c.assign(D, {});
    coef.isotropic.assign(D, 1);
    coef.sources.assign(D, {});
    coef.sourceScale.assign(D, 1.0);
    coef.capacity.assign(D, Expression());
    coef.named.clear();
    for (const char* key : {"rho", "cs", "eta"}) coef.named[QString::fromLatin1(key)].assign(D, Expression());
    a_rho.assign(D, Expression());
    a_c.assign(D, Expression());
    a_eta.assign(D, Expression());
    a_bc.assign(F, Condition());
    a_solidTag.clear();
    a_warned = false;
    const Scope& params = a_s.parameters().scope;
    const double unit = a_s.mesh().unitScale;
    std::vector<const Node*> modelOf(D, nullptr);
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        const QVector<int> picked = resolveSelection3(topo, model, k->selection, feature.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(feature.name(), why));
        const QString t = feature.type;
        if (t == QLatin1String("acoustics/model")) {
            for (int d : picked)
                if (d >= 0 && d < int(D)) modelOf[std::size_t(d)] = &feature;
            continue;
        }
        if (k->selection != Level::Boundary) continue;
        Condition c;
        if (t == QLatin1String("acoustics/soft")) {
            c.kind = Condition::Soft;
        } else if (t == QLatin1String("acoustics/pressure")) {
            c.kind = Condition::Pressure;
            // (Of x, y, z and t: a held value taken at its node, as a
            // solid's prescribed displacement is.)
            c.a = compile(feature.text(QStringLiteral("p0")), feature, QStringLiteral("p0"), false);
        } else if (t == QLatin1String("acoustics/velocity")) {
            c.kind = Condition::Velocity;
            c.a = compile(feature.text(QStringLiteral("vn")), feature, QStringLiteral("vn"));
        } else if (t == QLatin1String("acoustics/impedance")) {
            c.kind = Condition::Impedance;
            c.a = compile(feature.text(QStringLiteral("Z")), feature, QStringLiteral("Z"));
            const QString im = feature.text(QStringLiteral("Zim"));
            if (!im.trimmed().isEmpty()) c.b = compile(im, feature, QStringLiteral("Zim"));
        } else if (t == QLatin1String("acoustics/radiation")) {
            c.kind = Condition::Radiation;
            const QString wave = feature.text(QStringLiteral("wave"));
            c.wave = wave == QLatin1String("cylindrical") ? 1 : wave == QLatin1String("spherical") ? 2 : 0;
            if (c.wave > 0) {
                // Its centre: x and y in the geometry's unit, and a sphere's
                // z.
                const QStringList at = feature.pair(QStringLiteral("center"));
                const QString zText = feature.text(QStringLiteral("cz"));
                const QString texts[3] = {at.value(0, QStringLiteral("0")), at.value(1, QStringLiteral("0")),
                                          zText.trimmed().isEmpty() ? QStringLiteral("0") : zText};
                double xyz[3] = {0, 0, 0};
                for (int i = 0; i < (c.wave == 2 ? 3 : 2); ++i) {
                    Expression::Options inUnit;
                    inUnit.lengthUnit = unit;
                    inUnit.numbersAreLengths = true;
                    const Expression e = Expression::compile(texts[i], params, inUnit);
                    if (!e.isValid() || !e.isConstant())
                        problem(tr("%1: its centre: %2").arg(feature.name(), e.isValid() ? tr("a constant") : e.error()));
                    else
                        xyz[i] = e.constant() * unit;
                }
                c.centre = Vec3{xyz[0], xyz[1], xyz[2]};
            }
            const QString pin = feature.text(QStringLiteral("pin"));
            if (!pin.trimmed().isEmpty()) c.a = compile(pin, feature, QStringLiteral("pin"));
            if (c.wave > 0 && c.a.isValid() && !(c.a.isConstant() && c.a.constant() == 0))
                problem(tr("%1: a wave comes in only through a plane wave's radiation").arg(feature.name()));
        } else if (t == QLatin1String("acoustics/structure")) {
            c.kind = Condition::Structure;
            const QString solid = feature.text(QStringLiteral("solid")).trimmed();
            if (!a_solidTag.isEmpty() && solid != a_solidTag)
                problem(tr("%1: its solid is %2, another's %3 - one solid takes its boundaries").arg(feature.name(), solid, a_solidTag));
            // (A tag that is no solid's refused: not a hard wall said to be
            // a solid not solved with it.)
            const Node* s = model.find(solid);
            if (!s || s->type != QLatin1String("solid"))
                problem(tr("%1: its solid %2 is not a Solid Mechanics of the model").arg(feature.name(), solid.isEmpty() ? tr("(none)") : solid));
            a_solidTag = solid;
        } else if (t != QLatin1String("acoustics/hard")) {
            continue;
        }
        for (int b : picked)
            if (b >= 0 && b < int(F)) a_bc[std::size_t(b)] = c;
    }
    for (int d = 0; d < int(D); ++d) {
        if (!f.domains[std::size_t(d)]) continue;
        const QString object = topo.objectNames.value(topo.domains[std::size_t(d)].owner);
        const Node* feat = modelOf[std::size_t(d)];
        if (!feat) {
            problem(tr("domain %1 (%2) has no Pressure Acoustics Model").arg(d + 1).arg(object));
            continue;
        }
        const bool user = feat->text(QStringLiteral("source")) == QLatin1String("user");
        const Node* m = material[std::size_t(d)];
        const QString rho = user ? feat->text(QStringLiteral("rho")) : m ? detail::Problem::materialText(*m, QStringLiteral("rho"), &params) : QString();
        const QString cs = user ? feat->text(QStringLiteral("cs")) : m ? detail::Problem::materialText(*m, QStringLiteral("cs"), &params) : QString();
        if (rho.trimmed().isEmpty() || cs.trimmed().isEmpty()) {
            problem(tr("domain %1 (%2): its density ρ and speed of sound c are needed - its material's (%3), or given")
                        .arg(d + 1)
                        .arg(object, m ? m->name() : tr("none")));
            continue;
        }
        const Node& from = user ? *feat : *m;
        a_rho[std::size_t(d)] = compile(rho, from, QStringLiteral("rho"));
        a_c[std::size_t(d)] = compile(cs, from, QStringLiteral("cs"));
        const QString eta = feat->text(QStringLiteral("eta"));
        if (!eta.trimmed().isEmpty()) a_eta[std::size_t(d)] = compile(eta, *feat, QStringLiteral("eta"));
        coef.named[QStringLiteral("rho")][std::size_t(d)] = a_rho[std::size_t(d)];
        coef.named[QStringLiteral("cs")][std::size_t(d)] = a_c[std::size_t(d)];
        coef.named[QStringLiteral("eta")][std::size_t(d)] = a_eta[std::size_t(d)];
    }
    if (a_reads.contains(a_fi)) problem(tr("%1: its properties may not read its own pressure").arg(a_node->name()));
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }
    return true;
}

double AcousticProblem3::evalAt(const Expression& e, const Vec3& x) const
{
    if (!e.isValid()) return NaN;
    if (e.isConstant()) return e.constant();
    std::vector<double> values(std::size_t(a_s.pointScope().slotCount()), NaN);
    for (int slot : e.variables()) {
        const Solution3::VariableDef& d = a_s.definitions()[std::size_t(slot)];
        using K = Solution3::VariableDef::Kind;
        values[std::size_t(slot)] = d.kind == K::X ? x.x : d.kind == K::Y ? x.y : d.kind == K::Z ? x.z : d.kind == K::Time ? a_s.time() : NaN;
    }
    return e.eval(values.data());
}

int AcousticProblem3::naturalSide(int fi) const
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const Topology3::Face& tf = a_s.topology().faces[std::size_t(a_s.mesh().faces[std::size_t(fi)].face)];
    const auto in = [&f](int d) { return d >= 0 && d < int(f.domains.size()) && f.domains[std::size_t(d)]; };
    if (in(tf.back) == in(tf.front)) return -1;
    return in(tf.back) ? tf.back : tf.front;
}

void AcousticProblem3::robin(const Condition& c, PointEvaluator3& ev, int dom, const Vec3& x, const Vec3& n, double w, cd* alpha, cd* beta) const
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
    // 1, r from the centre), a cylinder's far off (κ ½, Bayliss and
    // Turkel's first, r from its vertical axis): ∂p/∂n its share along n.
    Vec3 r = x - c.centre;
    if (c.wave == 1) r.z = 0;
    const double rr = std::sqrt(r.dot(r));
    if (!(rr > 0)) return;
    const double g = r.dot(n) / rr;
    *alpha = g * (cd(0, 1) * k + (c.wave == 2 ? 1.0 : 0.5) / rr) / rho;
}

void AcousticProblem3::numberEquations()
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const int nn = sp.size();
    a_eq.assign(std::size_t(nn), -1);
    a_fixed.assign(std::size_t(nn), 0.0);
    for (int e = 0; e < sp.elements(); ++e) {
        const int d = mesh.domain[std::size_t(e)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const int* dofs = sp.dofs(e);
        for (int i = 0; i < sp.perElement(); ++i) a_eq[std::size_t(dofs[i])] = -2;
    }
    // (Its pressures given held on any face of its, inside it too.)
    for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
        const Condition& c = a_bc[std::size_t(mesh.faces[std::size_t(fi)].face)];
        if (c.kind != Condition::Soft && c.kind != Condition::Pressure) continue;
        for (int dof : sp.faceDofs(fi)) {
            if (dof < 0 || a_eq[std::size_t(dof)] == -1) continue;
            a_eq[std::size_t(dof)] = -3;
            double v = c.kind == Condition::Pressure ? evalAt(c.a, sp.point(dof)) : 0.0;
            if (!std::isfinite(v)) v = 0;
            a_fixed[std::size_t(dof)] = v;
        }
    }
    a_neq = 0;
    for (int& q : a_eq)
        if (q == -2) q = a_neq++;
}

void AcousticProblem3::assemble(double w, std::vector<Eigen::Triplet<cd>>& trip, std::vector<cd>& rhs) const
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const int per = sp.perElement(), order = sp.order();
    rhs.assign(std::size_t(a_neq), 0.0);
    trip.clear();
    trip.reserve(std::size_t(sp.elements()) * std::size_t(per * per));
    PointEvaluator3 ev(a_s);
    const auto scatter = [&](const int* dofs, int count, const cd* K, const cd* F) {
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
    const PrismRule& rule = order == 1 ? prismRule(2, 2) : prismRule(4, 3);
    PrismShape sh;
    std::vector<cd> K(std::size_t(per * per));
    for (int e = 0; e < sp.elements(); ++e) {
        const int dom = mesh.domain[std::size_t(e)];
        if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
        std::fill(K.begin(), K.end(), cd(0));
        for (const auto& q : rule.points) {
            const Space3::Map m = sp.map(e, q[0], q[1], q[2]);
            ev.at(e, q[0], q[1], q[2], m.x);
            const double rho = ev.eval(a_rho[std::size_t(dom)]), c = ev.eval(a_c[std::size_t(dom)]);
            const double eta = a_eta[std::size_t(dom)].isValid() ? ev.eval(a_eta[std::size_t(dom)]) : 0.0;
            const cd mass = w * w / (rho * c * c * cd(1, eta));
            prismShapeAt(order, q[0], q[1], q[2], sh);
            double g[18][3];
            for (int i = 0; i < per; ++i) Space3::gradient(m, sh.dxi[i], sh.deta[i], sh.dzeta[i], g[i]);
            const double wt = q[3] * std::abs(m.det);
            for (int i = 0; i < per; ++i)
                for (int j = 0; j < per; ++j)
                    K[std::size_t(i * per + j)] +=
                        wt * ((g[i][0] * g[j][0] + g[i][1] * g[j][1] + g[i][2] * g[j][2]) / rho - mass * (sh.n[i] * sh.n[j]));
        }
        scatter(sp.dofs(e), per, K.data(), nullptr);
    }
    // Its faces: a velocity's jω ∫ Ni vn, an impedance's and a radiation's
    // ∫ α Ni Nj and ∫ β pin Ni - on a face between its fluid and what is not.
    const int degree = order == 1 ? 3 : 5;
    for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
        const Condition& c = a_bc[std::size_t(mesh.faces[std::size_t(fi)].face)];
        if (c.kind != Condition::Velocity && c.kind != Condition::Impedance && c.kind != Condition::Radiation) continue;
        const int side = naturalSide(fi);
        if (side < 0) continue;
        const std::vector<int> fd = sp.faceDofs(fi);
        const int m = int(fd.size());
        std::vector<cd> Kf(std::size_t(m * m), 0.0), Ff(std::size_t(m), 0.0);
        for (const Space3::FacePoint& fp : sp.facePoints(fi, degree, side)) {
            if (fp.prism < 0) continue;
            ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
            if (c.kind == Condition::Velocity) {
                const cd v = cd(0, w) * ev.eval(c.a);
                for (int i = 0; i < m; ++i) Ff[std::size_t(i)] += fp.weight * v * fp.n[i];
                continue;
            }
            cd alpha, beta;
            robin(c, ev, side, fp.x, outwardNormal3(sp, mesh.faces[std::size_t(fi)], fp), w, &alpha, &beta);
            const cd in = beta != 0.0 ? beta * ev.eval(c.a) : 0.0;
            for (int i = 0; i < m; ++i) {
                Ff[std::size_t(i)] += fp.weight * in * fp.n[i];
                for (int j = 0; j < m; ++j) Kf[std::size_t(i * m + j)] += fp.weight * alpha * fp.n[i] * fp.n[j];
            }
        }
        scatter(fd.data(), m, Kf.data(), Ff.data());
    }
}

bool AcousticProblem3::solve(const Options3& o, QString* error)
{
    Field3& f = field();
    const Space3& sp = *f.space;
    const QString name = a_node->name();
    if (!(o.frequency > 0)) {
        *error = tr("%1: pressure acoustics is solved in a Frequency Domain step, at frequencies above 0 (an Eigenfrequency step finds "
                    "its cavity's modes)")
                     .arg(name);
        return false;
    }
    const double w = 2 * M_PI * o.frequency;
    const QString at = formatQuantity(o.frequency, Dim::of(0, 0, -1));
    if (!a_solidTag.isEmpty() && !a_warned) {
        a_s.log << tr("Warning: %1: %2 is not solved with it here - its Acoustic-Structure Boundary a sound hard wall").arg(name, a_solidTag);
        a_warned = true;
    }
    numberEquations();
    if (a_neq == 0) {
        bool any = false;
        for (int q : a_eq) any = any || q == -3;
        if (!any) {
            *error = tr("%1 has nothing to solve").arg(name);
            return false;
        }
    }
    o.tell(tr("%1: assembling at %2").arg(name, at));
    std::vector<Eigen::Triplet<cd>> trip;
    std::vector<cd> F;
    assemble(w, trip, F);
    Eigen::SparseMatrix<cd> A(a_neq, a_neq);
    A.setFromTriplets(trip.begin(), trip.end());
    trip.clear();
    trip.shrink_to_fit();
    const Eigen::VectorXcd b = Eigen::Map<const Eigen::VectorXcd>(F.data(), a_neq);
    Eigen::VectorXcd x = Eigen::VectorXcd::Zero(a_neq);
    if (a_neq > 0) {
        // Each connected part of its fluid - parts apart share no rows -
        // and whether it has a loss anywhere (its rows not all real: a loss
        // factor, an impedance's jω/Z or a radiation's jk/ρ), known before
        // its factorization: a system that fails to factorize is said to be
        // at a resonance of a cavity with no losses only where a part has
        // none. Joined through the unknowns solved for alone: two fluids
        // meeting only at a face held (a pressure, a soft wall) share no
        // rows, each a part of its own.
        std::vector<int> partOf(std::size_t(a_neq), 0);
        {
            const Mesh3& mesh = a_s.mesh();
            const int nn = sp.size(), per = sp.perElement();
            std::vector<int> root(static_cast<std::size_t>(nn));
            for (int i = 0; i < nn; ++i) root[std::size_t(i)] = i;
            const auto find = [&root](int i) {
                while (root[std::size_t(i)] != i) i = root[std::size_t(i)] = root[std::size_t(root[std::size_t(i)])];
                return i;
            };
            for (int e = 0; e < sp.elements(); ++e) {
                const int d = mesh.domain[std::size_t(e)];
                if (d < 0 || !f.domains[std::size_t(d)]) continue;
                const int* dofs = sp.dofs(e);
                int first = -1;
                for (int i = 0; i < per; ++i) {
                    if (a_eq[std::size_t(dofs[i])] < 0) continue;
                    if (first < 0) {
                        first = dofs[i];
                        continue;
                    }
                    const int u = find(first), v = find(dofs[i]);
                    if (u != v) root[std::size_t(std::max(u, v))] = std::min(u, v);
                }
            }
            for (int k = 0; k < nn; ++k)
                if (a_eq[std::size_t(k)] >= 0) partOf[std::size_t(a_eq[std::size_t(k)])] = find(k);
        }
        struct Part {
            bool lossy = false;
            double rr = 0, bb = 0;
        };
        std::unordered_map<int, Part> parts;
        for (int i = 0; i < a_neq; ++i) parts[partOf[std::size_t(i)]];
        for (int c = 0; c < A.outerSize(); ++c)
            for (Eigen::SparseMatrix<cd>::InnerIterator it(A, c); it; ++it)
                if (it.value().imag() != 0) parts[partOf[std::size_t(it.row())]].lossy = true;
        bool anyLossless = false;
        for (const auto& [key, pt] : parts) {
            (void)key;
            anyLossless = anyLossless || !pt.lossy;
        }
        const QString noLoss = tr(" - a resonance of a cavity with no losses (give a loss factor, an impedance or a radiation)");
        o.tell(tr("%1: factorizing").arg(name));
        SparseComplexLdlt ldlt;
        ldlt.compute(A);
        if (ldlt.info() != Eigen::Success) {
            *error = tr("%1: its system at %2 could not be factorized (%3)%4")
                         .arg(name, at, QString::fromStdString(ldlt.lastErrorMessage()), anyLossless ? noLoss : QString());
            return false;
        }
        if (o.cancelled && o.cancelled()) {
            *error = tr("cancelled");
            return false;
        }
        x = ldlt.solve(b);
        // Judged as a 3D solid's harmonic system is: by its backward error
        // |r| / (|A| |x| + |b|), which a stable solve meets however large p
        // grows near a resonance; and each part by itself, by the residual
        // it left against its load. A part with no loss at a resonance its
        // load drives leaves a residual rounding's alone cannot - refused
        // past 1e-6 of its load; a lossy part's |r|/|b| is about its
        // amplitude's relative error at a resonance (|A⁻¹| about |x|/|b|
        // there), refused past 10 %: a loss too small to bound it.
        const double rb = (A * x - b).norm(), nb = b.norm();
        const double backward = rb / std::max(A.norm() * x.norm() + nb, 1e-300);
        bool resonance = false, unbounded = false;
        {
            const Eigen::VectorXcd r = A * x - b;
            for (int i = 0; i < a_neq; ++i) {
                Part& pt = parts[partOf[std::size_t(i)]];
                pt.rr += std::norm(r(i));
                pt.bb += std::norm(b(i));
            }
            for (const auto& [key, pt] : parts) {
                (void)key;
                const double rr = std::sqrt(pt.rr), bb = std::sqrt(pt.bb);
                if (!pt.lossy && !(rr <= 1e-6 * bb)) resonance = true;
                else if (pt.bb > 0 && !(rr <= 0.1 * bb)) unbounded = true;
            }
        }
        if (!x.allFinite() || resonance) {
            *error = resonance ? tr("%1: its system at %2 is singular to rounding%3").arg(name, at, noLoss)
                               : tr("%1: its system at %2 could not be solved (its solve not finite)").arg(name, at);
            return false;
        }
        if (unbounded) {
            *error = tr("%1: its system at %2 is singular to rounding - a resonance its losses are too small to bound").arg(name, at);
            return false;
        }
        if (!(backward <= 1e-10)) {
            *error = tr("%1: its system at %2 was not solved to rounding (a backward error of %3)").arg(name, at).arg(backward, 0, 'g', 2);
            return false;
        }
        a_s.log << tr("%1: %2 unknowns at %3, by %4").arg(name).arg(a_neq).arg(at, ldlt.name());
    }
    std::vector<cd> p(std::size_t(sp.size()), 0.0);
    for (std::size_t k = 0; k < p.size(); ++k)
        p[k] = a_eq[k] >= 0 ? x(a_eq[k]) : a_eq[k] == -3 ? a_fixed[k] : cd(0.0);
    store(p, w);
    return true;
}

bool AcousticProblem3::block(Block* out, QString* error)
{
    const double w = out->w;
    const QString name = a_node->name();
    if (!(w > 0)) {
        *error = tr("%1: pressure acoustics is solved in a Frequency Domain step, at frequencies above 0").arg(name);
        return false;
    }
    const int si = a_s.fieldIndex(a_solidTag);
    if (si < 0 || a_s.fields()[std::size_t(si)].type != QLatin1String("solid")) {
        *error = tr("%1: its Acoustic-Structure Boundary's solid %2 is not a physics").arg(name, a_solidTag);
        return false;
    }
    a_warned = true;
    numberEquations();
    std::vector<Eigen::Triplet<cd>> trip;
    std::vector<cd> F;
    assemble(w, trip, F);
    // Divided by ω²: (K/ω²) p + Cᵀ u = F/ω², as the solid's A u + C p = F
    // is - one complex symmetric system.
    const double w2 = w * w;
    out->space = a_s.fields()[std::size_t(a_fi)].space.get();
    out->neq = a_neq;
    out->eq = a_eq;
    out->fixed = a_fixed;
    out->entries.clear();
    out->entries.reserve(trip.size());
    for (const Eigen::Triplet<cd>& t : trip) out->entries.push_back({int(t.row()), int(t.col()), t.value() / w2});
    out->rhs.assign(F.size(), 0.0);
    for (std::size_t q = 0; q < F.size(); ++q) out->rhs[q] = F[q] / w2;
    // The coupling on its Acoustic-Structure Boundaries: the solid pushed by
    // -p n, the fluid by the solid's acceleration, (1/ρ) ∂p/∂n = ω² u·n (n
    // out of the solid, into the fluid) - on a face between its fluid and
    // the solid's domain. (Both sides' rules of one degree: the same points,
    // in the same order, whichever prism each is read in.)
    const Field3& solid = a_s.fields()[std::size_t(si)];
    const Space3& sp = *out->space;
    const Space3& ss = *solid.space;
    const Mesh3& mesh = a_s.mesh();
    const Topology3& topo = a_s.topology();
    const int ns = ss.size();
    const int degree = std::max(sp.order(), ss.order()) == 1 ? 3 : 5;
    out->coupling.clear();
    int faces = 0;
    for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
        const Mesh3::Face& mf = mesh.faces[std::size_t(fi)];
        if (a_bc[std::size_t(mf.face)].kind != Condition::Structure) continue;
        const int side = naturalSide(fi);
        if (side < 0) continue;
        const Topology3::Face& tf = topo.faces[std::size_t(mf.face)];
        const int other = tf.back == side ? tf.front : tf.back;
        if (other < 0 || other >= int(solid.domains.size()) || !solid.domains[std::size_t(other)]) continue;
        const std::vector<int> fd = sp.faceDofs(fi), sd = ss.faceDofs(fi);
        const std::vector<Space3::FacePoint> pa = sp.facePoints(fi, degree, side), ps = ss.facePoints(fi, degree, other);
        if (pa.size() != ps.size()) continue;
        ++faces;
        const int na = int(fd.size()), nsd = int(sd.size());
        std::vector<double> S(std::size_t(3 * nsd * na), 0.0);
        for (std::size_t k = 0; k < pa.size(); ++k) {
            if (pa[k].prism < 0) continue;
            const Vec3 nf = outwardNormal3(sp, mf, pa[k]);
            const double n3[3] = {nf.x, nf.y, nf.z};
            for (int c = 0; c < 3; ++c)
                for (int i = 0; i < nsd; ++i)
                    for (int j = 0; j < na; ++j) S[std::size_t((c * nsd + i) * na + j)] -= pa[k].weight * ps[k].n[i] * n3[c] * pa[k].n[j];
        }
        for (int c = 0; c < 3; ++c)
            for (int i = 0; i < nsd; ++i)
                for (int j = 0; j < na; ++j) {
                    const double v = S[std::size_t((c * nsd + i) * na + j)];
                    if (sd[std::size_t(i)] >= 0 && fd[std::size_t(j)] >= 0 && v != 0) out->coupling.push_back({c * ns + sd[std::size_t(i)], fd[std::size_t(j)], v});
                }
    }
    if (faces == 0) {
        *error = tr("%1: its Acoustic-Structure Boundary lies between none of its domains and %2's").arg(name, a_solidTag);
        return false;
    }
    return true;
}

void AcousticProblem3::store(const std::vector<cd>& p, double w)
{
    Field3& f = field();
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const int nn = sp.size();
    // Its values: the real parts, then the imaginary ones.
    f.values.assign(std::size_t(2 * nn), 0.0);
    for (int k = 0; k < nn; ++k) {
        f.values[std::size_t(k)] = p[std::size_t(k)].real();
        f.values[std::size_t(nn + k)] = p[std::size_t(k)].imag();
    }
    f.solved = true;
    // What goes out through its impedances and radiations: ½ Re ∮ p v*·n,
    // v·n = -(1/jωρ) ∂p/∂n = (α p - β pin)/jω.
    a_Pout = 0;
    PointEvaluator3 ev(a_s);
    const int degree = sp.order() == 1 ? 3 : 5;
    for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
        const Condition& c = a_bc[std::size_t(mesh.faces[std::size_t(fi)].face)];
        if (c.kind != Condition::Impedance && c.kind != Condition::Radiation) continue;
        const int side = naturalSide(fi);
        if (side < 0) continue;
        const std::vector<int> fd = sp.faceDofs(fi);
        for (const Space3::FacePoint& fp : sp.facePoints(fi, degree, side)) {
            if (fp.prism < 0) continue;
            ev.at(fp.prism, fp.xi, fp.eta, fp.zeta, fp.x);
            cd pq = 0;
            for (std::size_t i = 0; i < fd.size(); ++i)
                if (fd[i] >= 0) pq += fp.n[i] * p[std::size_t(fd[i])];
            cd alpha, beta;
            robin(c, ev, side, fp.x, outwardNormal3(sp, mesh.faces[std::size_t(fi)], fp), w, &alpha, &beta);
            const cd vn = (alpha * pq - (beta != 0.0 ? beta * ev.eval(c.a) : 0.0)) / cd(0, w);
            a_Pout += 0.5 * fp.weight * (pq * std::conj(vn)).real();
        }
    }
}

void AcousticProblem3::assembleModal(Eigen::SparseMatrix<double>& K, Eigen::SparseMatrix<double>& M) const
{
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const Space3& sp = *f.space;
    const Mesh3& mesh = a_s.mesh();
    const int per = sp.perElement(), order = sp.order();
    using T = Eigen::Triplet<double>;
    std::vector<T> tk, tm;
    tk.reserve(std::size_t(sp.elements()) * std::size_t(per * per));
    tm.reserve(tk.capacity());
    PointEvaluator3 ev(a_s);
    const PrismRule& rule = order == 1 ? prismRule(2, 2) : prismRule(4, 3);
    PrismShape sh;
    std::vector<double> Ke(std::size_t(per * per)), Me(std::size_t(per * per));
    for (int e = 0; e < sp.elements(); ++e) {
        const int dom = mesh.domain[std::size_t(e)];
        if (dom < 0 || !f.domains[std::size_t(dom)]) continue;
        std::fill(Ke.begin(), Ke.end(), 0.0);
        std::fill(Me.begin(), Me.end(), 0.0);
        for (const auto& q : rule.points) {
            const Space3::Map m = sp.map(e, q[0], q[1], q[2]);
            ev.at(e, q[0], q[1], q[2], m.x);
            const double rho = ev.eval(a_rho[std::size_t(dom)]), c = ev.eval(a_c[std::size_t(dom)]);
            prismShapeAt(order, q[0], q[1], q[2], sh);
            double g[18][3];
            for (int i = 0; i < per; ++i) Space3::gradient(m, sh.dxi[i], sh.deta[i], sh.dzeta[i], g[i]);
            const double wt = q[3] * std::abs(m.det);
            for (int i = 0; i < per; ++i)
                for (int j = 0; j < per; ++j) {
                    Ke[std::size_t(i * per + j)] += wt * (g[i][0] * g[j][0] + g[i][1] * g[j][1] + g[i][2] * g[j][2]) / rho;
                    Me[std::size_t(i * per + j)] += wt * sh.n[i] * sh.n[j] / (rho * c * c);
                }
        }
        const int* dofs = sp.dofs(e);
        for (int i = 0; i < per; ++i) {
            const int qi = a_eq[std::size_t(dofs[i])];
            if (qi < 0) continue;
            for (int j = 0; j < per; ++j) {
                const int qj = a_eq[std::size_t(dofs[j])];
                if (qj < 0) continue;
                tk.emplace_back(qi, qj, Ke[std::size_t(i * per + j)]);
                tm.emplace_back(qi, qj, Me[std::size_t(i * per + j)]);
            }
        }
    }
    K.resize(a_neq, a_neq);
    K.setFromTriplets(tk.begin(), tk.end());
    M.resize(a_neq, a_neq);
    M.setFromTriplets(tm.begin(), tm.end());
}

bool AcousticProblem3::eigenmodes(const Options3& o, int count, double shift, std::vector<double>* frequencies,
                                  std::vector<std::vector<double>>* modes, QString* error)
{
    Field3& f = field();
    const int nn = f.space->size();
    const QString name = a_node->name();
    // A cavity's modes: its walls hard, soft or of a pressure (held at 0 in
    // a mode); an impedance or a radiation loses what reaches it - its modes
    // complex, not found here.
    QStringList lossy;
    bool driven = false, lossFactor = false;
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        if (feature.type == QLatin1String("acoustics/impedance") || feature.type == QLatin1String("acoustics/radiation")) lossy << feature.name();
        if (feature.type == QLatin1String("acoustics/velocity")) driven = true;
    }
    if (!a_solidTag.isEmpty())
        a_s.log << tr("%1: its Acoustic-Structure Boundary a hard wall in its modes - %2 not solved with it there").arg(name, a_solidTag);
    for (const Expression& e : a_eta) lossFactor = lossFactor || (e.isValid() && !(e.isConstant() && e.constant() == 0));
    if (!lossy.isEmpty()) {
        *error = tr("%1: its modes are a closed cavity's, its walls hard or soft - %2 loses what reaches it (its modes complex, not found); "
                    "disable it for its modes")
                     .arg(name, lossy.join(QLatin1String(", ")));
        return false;
    }
    if (driven) a_s.log << tr("%1: its Normal Velocity drives it - in its modes a hard wall").arg(name);
    if (lossFactor) a_s.log << tr("%1: its loss factor is the frequency domain's - its modes lossless").arg(name);
    numberEquations();
    if (a_neq == 0) {
        *error = tr("%1 has nothing free").arg(name);
        return false;
    }
    Eigen::SparseMatrix<double> K, M;
    assembleModal(K, M);
    // Shift and invert about σ = (2π f)² - 1 s⁻² (a hard-walled cavity's
    // uniform pressure, at nought, then not singular): (K - σ M)⁻¹ M, its
    // largest eigenvalues θ those of K p = λ M p nearest σ, λ = σ + 1/θ.
    const double sigma = std::pow(2 * M_PI * shift, 2) - 1.0;
    const Eigen::SparseMatrix<double> S = K - sigma * M;
    SparseLu<double> lu;
    lu.compute(S);
    if (lu.info() != Eigen::Success) {
        *error = tr("%1: K - σM could not be factorized (%2)").arg(name, QString::fromStdString(lu.lastErrorMessage()));
        return false;
    }
    a_s.log << tr("%1: %2 unknowns, eigenfrequencies by shift and invert about %3 (an LU)")
                   .arg(name)
                   .arg(a_neq)
                   .arg(formatQuantity(shift, Dim::of(0, 0, -1)));
    const auto apply = [&lu, &M](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) {
        const Eigen::VectorXd re = lu.solve(M * x.real()), im = lu.solve(M * x.imag());
        y.resize(x.size());
        for (Eigen::Index i = 0; i < x.size(); ++i) y(i) = cd(re(i), im(i));
    };
    const int wanted = std::clamp(count, 1, a_neq);
    const EigenResult r = largestEigenvalues(a_neq, wanted, apply, 0, std::min(1e-10, o.tolerance), 300, o.cancelled);
    if (r.cancelled) {
        *error = tr("cancelled");
        return false;
    }
    if (r.values.empty()) {
        *error = tr("%1: no eigenfrequency converged%2").arg(name, r.error.isEmpty() ? QString() : QStringLiteral(" (") + r.error + QLatin1Char(')'));
        return false;
    }
    struct Mode {
        double lambda;
        int index;
    };
    std::vector<Mode> found;
    for (int k = 0; k < int(r.values.size()); ++k) {
        const cd theta = r.values[std::size_t(k)];
        if (std::abs(theta) == 0) continue;
        found.push_back({sigma + (1.0 / theta).real(), k});
    }
    std::sort(found.begin(), found.end(), [](const Mode& a, const Mode& b) { return a.lambda < b.lambda; });
    frequencies->clear();
    modes->clear();
    for (const Mode& md : found) {
        const Eigen::VectorXcd& v = r.vectors[std::size_t(md.index)];
        // (Its phase that of its largest entry: a real mode, scaled to a
        // largest pressure of 1.)
        Eigen::Index big = 0;
        for (Eigen::Index i = 0; i < v.size(); ++i)
            if (std::abs(v(i)) > std::abs(v(big))) big = i;
        const cd phase = std::abs(v(big)) > 0 ? std::conj(v(big)) / std::abs(v(big)) : 1.0;
        std::vector<double> values(std::size_t(nn), 0.0);
        double most = 0;
        for (int k = 0; k < nn; ++k)
            if (a_eq[std::size_t(k)] >= 0) {
                values[std::size_t(k)] = (v(a_eq[std::size_t(k)]) * phase).real();
                most = std::max(most, std::abs(values[std::size_t(k)]));
            }
        if (most > 0)
            for (double& x : values) x /= most;
        // (A hard-walled cavity's uniform pressure: ω² a hair either side of
        // nought - 0 Hz.)
        frequencies->push_back((md.lambda < 0 ? -1.0 : 1.0) * std::sqrt(std::abs(md.lambda)) / (2 * M_PI));
        modes->push_back(std::move(values));
    }
    a_Pout = NaN;
    return true;
}

void AcousticProblem3::setGlobals()
{
    Field3& f = field();
    const QString p = f.tag + QLatin1Char('.');
    const int nn = f.space->size();
    const bool harmonic = harmonicLayout(f);
    // (Over its own degrees of freedom: those of its domains.)
    double most = 0;
    const Mesh3& mesh = a_s.mesh();
    const Space3& sp = *f.space;
    std::vector<char> mine(std::size_t(nn), 0);
    for (int e = 0; e < sp.elements(); ++e) {
        const int d = mesh.domain[std::size_t(e)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        for (int i = 0; i < sp.perElement(); ++i) mine[std::size_t(sp.dofs(e)[i])] = 1;
    }
    for (int k = 0; k < nn && std::size_t(k) < f.values.size(); ++k)
        if (mine[std::size_t(k)])
            most = std::max(most, harmonic ? std::hypot(f.values[std::size_t(k)], f.values[std::size_t(nn + k)]) : std::abs(f.values[std::size_t(k)]));
    a_s.setGlobal(p + QStringLiteral("pmax"), most, Dim::of(-1, 1, -2), tr("largest amplitude of the acoustic pressure |p|"));
    a_s.setGlobal(p + QStringLiteral("Pout"), harmonic ? a_Pout : NaN, Dim::of(2, 1, -3),
                  tr("power out through its impedances and radiation conditions, ½ Re ∮ p v*·n"));
}

} // namespace

std::unique_ptr<Problem3> makeAcousticProblem3(Solution3& solution, int field)
{
    return std::make_unique<AcousticProblem3>(solution, field);
}

} // namespace qucs_s::fem::detail3
