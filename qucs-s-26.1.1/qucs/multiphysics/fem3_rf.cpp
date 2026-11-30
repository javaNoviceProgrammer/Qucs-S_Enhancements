/*
 * fem3_rf.cpp - a 3D model's RF structure by the finite element method in
 *               full (fem3_rf.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * ∇ × µr⁻¹ ∇ × E - k0² εc E = 0, εc = εr (1 - j tan δ) - jσ/(ωε0), E's
 * tangential part nought on metal - the geometry's outside by default, a
 * Perfect Electric Conductor's faces, a metal domain's inside. On the
 * other boundaries what each adds to the weak form, jωµ0 times an
 * admittance of the tangential E:
 *   - a good conductor's surface (Impedance Boundary): 1/Zs ∫ E_t·W_t, Zs =
 *     √(jωµ0µr/(σ + jωε0)) - both sides of a face inside (a thin sheet);
 *   - an absorbing one (Scattering Boundary): 1/η ∫ E_t·W_t, η = η0
 *     √(µr/εc) of the domain behind it - a plane wave at normal incidence
 *     let out;
 *   - a lumped element across a gap: Y c cᵀ, c(W) = (L/A) ∫ ê·W dS - the
 *     gap's voltage of a field (L its length along ê, A its area), its
 *     current spread evenly across it (rank one);
 *   - a lumped port: the same, Y = 1/z0 - each loaded by its reference
 *     impedance, so that no port open leaves a lossless box singular.
 * A Perfect Magnetic Conductor adds nothing (n × H nought: the natural
 * condition). A waveguide port absorbs its cut's modes as the optical
 * full-wave solve's do (fem3_wave.cpp): jωµ0 Σ u_m u_mᵀ, u_m(W) = ∮ (ŝ × h_m)·W
 * dS, by Woodbury's identity - not in the matrix, whose sparsity a port's
 * every mode on its every face would spoil.
 *
 * The S-parameters: with K (the ports' loads in it) and W the ports'
 * columns (the lumped ports' c, the waveguide ports' u), X = K⁻¹ W, G = Wᵀ X
 * and T = G - G_·U (D⁻¹ + G_UU)⁻¹ G_U· (U the waveguide ports' columns, D =
 * jωµ0) - the voltages (and modal amplitudes) at the ports of a unit
 * source at each: S = 2 jωµ0 T_ij / √(z_i z_j) - δ_ij, z a lumped port's
 * reference impedance, a waveguide port's modes 1 (of 1 W). A Norton source
 * of current I behind its port's z0 sends in a = √z0 I/2 and the port's
 * voltage V = jωµ0 T I gives b = (2V - z0 I)/(2√z0) at it, V/√z0 at the
 * others (loaded by their own): S = b/a as above.
 */
#include "fem3_rf.h"
#include "fem3_wave_setup.h"

#include "fem3_fe.h"
#include "fem3_geometry.h"
#include "fem_fe.h"
#include "fem_problem.h"
#include "fem_results.h"
#include "fem_solver.h"
#include "fem_sparse.h"

#include <Eigen/Dense>
#include <Eigen/Sparse>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QRegularExpression>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace qucs_s::fem {

namespace {

using cd = std::complex<double>;
using Column = wave3::Column;
constexpr double C0 = 299792458.0;
constexpr double Mu0 = 1.25663706212e-6;
constexpr double Eps0 = 8.8541878128e-12;
const cd J(0, 1);

QString tr(const char* text)
{
    return QCoreApplication::translate("Rf3", text);
}

long long edgeKey(int a, int b)
{
    return (long long)std::min(a, b) * 2147483647LL + std::max(a, b);
}

int threadCount()
{
    return std::clamp(int(std::thread::hardware_concurrency()), 1, 32);
}

/// A material as the RF solve reads it: εr, tan δ, σ (S/m), µr.
struct Material {
    double epsr = 1, tand = 0, sigma = 0, mur = 1;
    /// εc at angular frequency \a omega: εr (1 - j tan δ) - jσ/(ωε0).
    cd eps(double omega) const { return cd(epsr, -epsr * tand) - J * sigma / (omega * Eps0); }
};

/// \a mat's RF properties in \a scope: false and why where one is not a
/// number (a tensor's its mean).
bool materialOf(const Node& mat, const Scope& scope, Material* out, QString* why)
{
    auto value = [&](const char* key, const Dim& dim, double fallback, double* v) {
        const QString t = detail::Problem::materialProperty(mat, QString::fromLatin1(key), &scope).trimmed();
        if (t.isEmpty()) {
            *v = fallback;
            return true;
        }
        QString err;
        const std::optional<double> x = evaluateConstant(t, scope, dim, &err);
        if (!x || !std::isfinite(*x)) {
            *why = tr("%1's %2: %3").arg(mat.name(), QString::fromLatin1(key), err.isEmpty() ? t : err);
            return false;
        }
        *v = *x;
        return true;
    };
    Material m;
    // (A material of light's - its index alone - read as n²: εr.)
    const QString er = detail::Problem::materialProperty(mat, QStringLiteral("epsilonr"), &scope).trimmed();
    if (er.isEmpty()) {
        double n = 0;
        if (!value("n", Dim(), 0, &n)) return false;
        if (!(n > 0)) {
            *why = tr("%1 has no relative permittivity (εr)").arg(mat.name());
            return false;
        }
        m.epsr = n * n;
    } else if (!value("epsilonr", Dim(), 1, &m.epsr))
        return false;
    if (!value("tand", Dim(), 0, &m.tand) || !value("sigma", Dim::of(-3, -1, 3, 2), 0, &m.sigma) || !value("mur", Dim(), 1, &m.mur)) return false;
    if (!(m.epsr > 0) || !(m.mur > 0) || m.sigma < 0 || m.tand < 0) {
        *why = tr("%1: εr and µr must be more than nought, σ and tan δ nought or more").arg(mat.name());
        return false;
    }
    *out = m;
    return true;
}

/// A point of a boundary face's rule: the prism it is read in, there, its
/// weight (m²), the face's unit normal.
struct FacePoint {
    int prism = -1;
    double xi = 0, eta = 0, zeta = 0, w = 0;
};

/// Mesh face \a f's prisms on each side (-1: none) and its unit normal (a
/// floor's +z; a wall's across its plan edge).
void faceSides(const wave3::Setup& su, const Mesh3::Face& f, int* a, int* b, Vec3* n)
{
    const Mesh3& m3 = *su.mesh;
    const Mesh& plan = *m3.plan;
    *a = *b = -1;
    if (!f.quad) {
        *a = su.prism(f.plan, f.height);
        *b = su.prism(f.plan, f.height - 1);
        *n = Vec3{0, 0, 1};
        return;
    }
    const Mesh::Edge& pe = plan.edges[std::size_t(f.plan)];
    auto it = su.trianglesOf.find(edgeKey(pe.a, pe.b));
    if (it != su.trianglesOf.end())
        for (int t : it->second) {
            const int p = su.prism(t, f.height);
            if (p < 0) continue;
            if (*a < 0) *a = p;
            else *b = p;
        }
    const QPointF A = plan.nodes[std::size_t(pe.a)], B = plan.nodes[std::size_t(pe.b)];
    const double len = std::hypot(B.x() - A.x(), B.y() - A.y());
    *n = Vec3{(B.y() - A.y()) / len, -(B.x() - A.x()) / len, 0};
}

/// Mesh face \a f's rule's points, read in prism \a prism (one of its
/// sides), exact for the products of two of \a order's functions.
void facePoints(const wave3::Setup& su, const Mesh3::Face& f, int prism, int order, std::vector<FacePoint>& out)
{
    out.clear();
    const Mesh3& m3 = *su.mesh;
    const Mesh& plan = *m3.plan;
    const EdgeSpace3& space = *su.space;
    const int t = m3.prismTriangle[std::size_t(prism)];
    const AffineMap am = affineMap(space.planNodes(), t);
    if (!f.quad) {
        const double zeta = m3.prismLayer[std::size_t(prism)] == f.height ? 0.0 : 1.0;
        for (const auto& q : triangleRule(order == 1 ? 2 : 4).points) out.push_back({prism, q[0], q[1], zeta, q[2] * std::abs(am.det)});
        return;
    }
    const double us = m3.unitScale;
    const Mesh::Edge& pe = plan.edges[std::size_t(f.plan)];
    const QPointF A = plan.nodes[std::size_t(pe.a)], B = plan.nodes[std::size_t(pe.b)];
    const double h = space.z(f.height + 1) - space.z(f.height), len = std::hypot(B.x() - A.x(), B.y() - A.y()) * us;
    const double det = (am.p1.x() - am.p0.x()) * (am.p2.y() - am.p0.y()) - (am.p2.x() - am.p0.x()) * (am.p1.y() - am.p0.y());
    const auto& line = lineRule(order + 2);
    for (const auto& s : line)
        for (const auto& z : line) {
            const QPointF P = (A + (B - A) * s[0]) * us;
            const double dx = P.x() - am.p0.x(), dy = P.y() - am.p0.y();
            const double xi = ((am.p2.y() - am.p0.y()) * dx - (am.p2.x() - am.p0.x()) * dy) / det;
            const double eta = (-(am.p1.y() - am.p0.y()) * dx + (am.p1.x() - am.p0.x()) * dy) / det;
            out.push_back({prism, xi, eta, z[0], s[1] * z[1] * len * h});
        }
}

/// A part of the matrix, its coefficient a function of the frequency: the
/// curl's (1), a material's mass (-k0² εc), an absorbing boundary's (jk0
/// √(εc/µr)), a lossy surface's (jωµ0/Zs), a lumped element's (jωµ0 Y), a
/// lumped port's load (jωµ0/z0), the metal's identity (1). Real, each.
struct Piece {
    enum Kind { Curl, Identity, Mass, Absorbing, Surface, Element, Load } kind = Curl;
    int index = -1;            ///< its material, surface or lumped one
    bool dense = false;        ///< aligned with the pattern's storage
    Eigen::VectorXd values;    ///< dense
    std::vector<int> rows, cols, pos;   ///< sparse: its entries (pos: in the pattern's storage)
    std::vector<double> vals;
};

/// An RF structure on its mesh: the full-wave setup (its space, PMLs, the
/// waveguide ports, the metal), its materials, the matrix's pieces on one
/// pattern, the lumped ones' columns.
struct System {
    wave3::Setup su;
    std::vector<Material> material;           ///< by domain (a metal domain's unused)
    std::vector<char> metal;                  ///< by domain
    std::vector<int> group;                   ///< by domain: its mass piece's material (-1: a PML, metal)
    std::vector<Material> groupMaterial;
    std::vector<const Node*> groupNode;
    std::vector<int> pmlPrisms;
    std::vector<int> absorbingDomain;         ///< by Absorbing piece: its domain
    Eigen::SparseMatrix<cd> K;                ///< the pattern, its values the matrix at the last frequency made
    std::vector<Piece> pieces;
    std::vector<Column> lumped;               ///< by settings.lumped: c
    std::vector<int> lumpedPorts;             ///< the lumped ports, in order (their index in settings.lumped)
    std::vector<double> longest;              ///< by domain
    QStringList log, warnings;
};

/// The real sparse matrix of \a elements' matrices by \a element(e, Me) (per
/// x per, whole), the fixed degrees of freedom's rows and columns left out:
/// in chunks, each on the machine's threads, summed - not every triplet held
/// at once. Entries of nought kept (the pattern the mesh's).
Eigen::SparseMatrix<double> assembleReal(const wave3::Setup& su, const std::vector<int>& elements,
                                         const std::function<void(int, Eigen::MatrixXd&)>& element)
{
    const EdgeSpace3& space = *su.space;
    const int per = space.perElement(), N = su.N;
    Eigen::SparseMatrix<double> sum(N, N);
    const int threads = threadCount();
    const int E = int(elements.size()), chunk = std::max(1, 4000000 / (per * per));
    for (int c0 = 0; c0 < E; c0 += chunk) {
        const int c1 = std::min(E, c0 + chunk);
        std::vector<std::vector<Eigen::Triplet<double>>> parts(static_cast<std::size_t>(threads));
        std::atomic<int> next{c0};
        auto work = [&](int part) {
            Eigen::MatrixXd Me(per, per);
            auto& out = parts[std::size_t(part)];
            for (int i0 = next.fetch_add(64); i0 < c1; i0 = next.fetch_add(64))
                for (int i = i0; i < std::min(c1, i0 + 64); ++i) {
                    const int e = elements[std::size_t(i)];
                    element(e, Me);
                    const int* dofs = space.dofs(e);
                    for (int r = 0; r < per; ++r) {
                        if (su.fixed[std::size_t(dofs[r])]) continue;
                        for (int k = 0; k < per; ++k)
                            if (!su.fixed[std::size_t(dofs[k])]) out.emplace_back(dofs[r], dofs[k], Me(r, k));
                    }
                }
        };
        std::vector<std::thread> pool;
        for (int t = 1; t < threads; ++t) pool.emplace_back(work, t);
        work(0);
        for (std::thread& t : pool) t.join();
        std::vector<Eigen::Triplet<double>> all;
        std::size_t total = 0;
        for (const auto& p : parts) total += p.size();
        all.reserve(total);
        for (auto& p : parts) {
            all.insert(all.end(), p.begin(), p.end());
            std::vector<Eigen::Triplet<double>>().swap(p);
        }
        Eigen::SparseMatrix<double> m(N, N);
        m.setFromTriplets(all.begin(), all.end());
        if (c0 == 0) sum = std::move(m);
        else sum += m;
    }
    sum.makeCompressed();
    return sum;
}

/// Where entry (\a r, \a c) is in \a K's storage (-1: not in its pattern).
int positionIn(const Eigen::SparseMatrix<cd>& K, int r, int c)
{
    const int* inner = K.innerIndexPtr();
    const int* outer = K.outerIndexPtr();
    const int* at = std::lower_bound(inner + outer[c], inner + outer[c + 1], r);
    return at != inner + outer[c + 1] && *at == r ? int(at - inner) : -1;
}

/// \a m's values aligned with \a K's storage (its pattern within K's).
Eigen::VectorXd aligned(const Eigen::SparseMatrix<cd>& K, const Eigen::SparseMatrix<double>& m)
{
    Eigen::VectorXd v = Eigen::VectorXd::Zero(K.nonZeros());
    const int N = int(m.outerSize());
    std::atomic<int> next{0};
    auto work = [&] {
        for (int c0 = next.fetch_add(256); c0 < N; c0 = next.fetch_add(256))
            for (int c = c0; c < std::min(N, c0 + 256); ++c)
                for (Eigen::SparseMatrix<double>::InnerIterator it(m, c); it; ++it) {
                    const int p = positionIn(K, int(it.row()), c);
                    if (p >= 0) v(p) += it.value();
                }
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < threadCount(); ++t) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
    return v;
}

/// Element \a e's curl and mass matrices: ∫ µr⁻¹ ∇×W·∇×V, ∫ W·V.
void curlMass(const EdgeSpace3& space, int e, const PrismRule& rule, double muInv, Eigen::MatrixXd* Ce, Eigen::MatrixXd* Me)
{
    const int per = space.perElement();
    EdgeSpace3::Basis b;
    if (Ce) Ce->setZero(per, per);
    if (Me) Me->setZero(per, per);
    for (const auto& q : rule.points) {
        space.basis(e, q[0], q[1], q[2], b);
        const double w = q[3] * b.det;
        for (int i = 0; i < per; ++i)
            for (int k = 0; k <= i; ++k) {
                if (Ce) (*Ce)(i, k) += w * muInv * (b.c[i][0] * b.c[k][0] + b.c[i][1] * b.c[k][1] + b.c[i][2] * b.c[k][2]);
                if (Me) (*Me)(i, k) += w * (b.v[i][0] * b.v[k][0] + b.v[i][1] * b.v[k][1] + b.v[i][2] * b.v[k][2]);
            }
    }
    for (int i = 0; i < per; ++i)
        for (int k = i + 1; k < per; ++k) {
            if (Ce) (*Ce)(i, k) = (*Ce)(k, i);
            if (Me) (*Me)(i, k) = (*Me)(k, i);
        }
}

/// A PML element's whole matrix at k0, ω: ∫ µr⁻¹ Λ⁻¹ ∇×W·∇×V - k0² εc Λ W·V.
void pmlElement(const System& s, int e, double k0, double omega, const PrismRule& rule, Eigen::MatrixXcd& Ke)
{
    const wave3::Setup& su = s.su;
    const EdgeSpace3& space = *su.space;
    const int per = space.perElement();
    const int d = su.mesh->domain[std::size_t(e)];
    const Material& m = s.material[std::size_t(d)];
    const cd er = m.eps(omega);
    EdgeSpace3::Basis b;
    Ke.setZero(per, per);
    for (const auto& q : rule.points) {
        space.basis(e, q[0], q[1], q[2], b);
        double sg[3];
        su.sigma(d, b.x, sg);
        const cd st[3] = {cd(1, -sg[0] / k0), cd(1, -sg[1] / k0), cd(1, -sg[2] / k0)};
        const cd L[3] = {st[1] * st[2] / st[0], st[0] * st[2] / st[1], st[0] * st[1] / st[2]};
        cd epsT[3], muInv[3];
        for (int a = 0; a < 3; ++a) {
            epsT[a] = er * L[a];
            muInv[a] = 1.0 / (m.mur * L[a]);
        }
        const double w = q[3] * b.det;
        for (int i = 0; i < per; ++i)
            for (int k = 0; k <= i; ++k) {
                cd v = 0;
                for (int a = 0; a < 3; ++a) v += b.c[i][a] * muInv[a] * b.c[k][a] - k0 * k0 * b.v[i][a] * epsT[a] * b.v[k][a];
                Ke(i, k) += w * v;
            }
    }
    for (int i = 0; i < per; ++i)
        for (int k = i + 1; k < per; ++k) Ke(i, k) = Ke(k, i);
}

/// The PMLs' matrix at k0, ω, on the pattern of \a s.K.
Eigen::SparseMatrix<cd> pmlMatrix(const System& s, double k0, double omega, int order)
{
    const wave3::Setup& su = s.su;
    const int N = su.N;
    Eigen::SparseMatrix<cd> sum(N, N);
    if (s.pmlPrisms.empty()) return sum;
    const PrismRule& rule = order == 1 ? prismRule(2, 2) : prismRule(4, 3);
    const EdgeSpace3& space = *su.space;
    const int per = space.perElement();
    const int threads = threadCount();
    std::vector<std::vector<Eigen::Triplet<cd>>> parts(static_cast<std::size_t>(threads));
    std::atomic<int> next{0};
    const int E = int(s.pmlPrisms.size());
    auto work = [&](int part) {
        Eigen::MatrixXcd Ke(per, per);
        for (int i0 = next.fetch_add(32); i0 < E; i0 = next.fetch_add(32))
            for (int i = i0; i < std::min(E, i0 + 32); ++i) {
                const int e = s.pmlPrisms[std::size_t(i)];
                pmlElement(s, e, k0, omega, rule, Ke);
                const int* dofs = space.dofs(e);
                for (int r = 0; r < per; ++r) {
                    if (su.fixed[std::size_t(dofs[r])]) continue;
                    for (int k = 0; k < per; ++k)
                        if (!su.fixed[std::size_t(dofs[k])]) parts[std::size_t(part)].emplace_back(dofs[r], dofs[k], Ke(r, k));
                }
            }
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t) pool.emplace_back(work, t);
    work(0);
    for (std::thread& t : pool) t.join();
    std::vector<Eigen::Triplet<cd>> all;
    for (auto& p : parts) all.insert(all.end(), p.begin(), p.end());
    sum.setFromTriplets(all.begin(), all.end());
    sum.makeCompressed();
    return sum;
}

/// Piece \a p's coefficient at angular frequency \a omega.
cd coefficient(const System& s, const Rf3Settings& st, const Piece& p, double omega)
{
    const double k0 = omega / C0;
    switch (p.kind) {
    case Piece::Curl:
    case Piece::Identity:
        return 1.0;
    case Piece::Mass:
        return -k0 * k0 * s.groupMaterial[std::size_t(p.index)].eps(omega);
    case Piece::Absorbing: {
        const Material& m = s.material[std::size_t(s.absorbingDomain[std::size_t(p.index)])];
        return J * k0 * std::sqrt(m.eps(omega) / m.mur);
    }
    case Piece::Surface: {
        const Rf3Impedance& im = st.impedances[std::size_t(p.index)];
        const cd Zs = std::sqrt(J * omega * Mu0 * im.mur / (im.sigma + J * omega * Eps0));
        return J * omega * Mu0 / Zs;
    }
    case Piece::Element:
        return J * omega * Mu0 * st.lumped[std::size_t(p.index)].admittance(omega);
    case Piece::Load:
        return J * omega * Mu0 / st.lumped[std::size_t(p.index)].z0;
    }
    return 0.0;
}

/// \a s.K's values at angular frequency \a omega: every piece's times its
/// coefficient, and the PMLs' (\a pml, given: theirs made already).
void matrixAt(System& s, const Rf3Settings& st, double omega, const Eigen::SparseMatrix<cd>* pml = nullptr)
{
    cd* v = s.K.valuePtr();
    const int nnz = int(s.K.nonZeros());
    std::fill(v, v + nnz, cd(0));
    for (const Piece& p : s.pieces) {
        const cd c = coefficient(s, st, p, omega);
        if (p.dense)
            for (int i = 0; i < nnz; ++i) v[i] += c * p.values(i);
        else
            for (std::size_t i = 0; i < p.pos.size(); ++i) v[p.pos[i]] += c * p.vals[i];
    }
    if (!s.pmlPrisms.empty()) {
        Eigen::SparseMatrix<cd> made;
        if (!pml) made = pmlMatrix(s, omega / C0, omega, st.order);
        const Eigen::SparseMatrix<cd>& P = pml ? *pml : made;
        for (int c = 0; c < int(P.outerSize()); ++c)
            for (Eigen::SparseMatrix<cd>::InnerIterator it(P, c); it; ++it) {
                const int at = positionIn(s.K, int(it.row()), c);
                if (at >= 0) v[at] += it.value();
            }
    }
}

/// \a s set up for \a settings on \a mesh: false and why where it cannot be
/// solved.
bool build(System& s, const Model& model, const ParameterScope& parameters, const Topology3& topology, std::shared_ptr<const Mesh3> mesh,
           const Rf3Settings& st, QString* error)
{
    wave3::Setup& su = s.su;
    if (!mesh || mesh->prisms.empty()) {
        *error = tr("there is no mesh");
        return false;
    }
    if (mesh->byBand()) {
        *error = tr("not solved on a mesh by band of layers - set the mesh's Plan to one for every layer");
        return false;
    }
    su.mesh = mesh;
    const Mesh3& m3 = *mesh;
    const Mesh& plan = *m3.plan;
    const double us = m3.unitScale;
    su.space = std::make_shared<EdgeSpace3>(mesh, st.order);
    su.N = su.space->size();
    wave3::indexPrisms(su);
    const int D = int(topology.domains.size());
    // Each domain's material (the last enabled one that has it) - but a
    // metal domain's, which needs none.
    s.metal.assign(std::size_t(D), 0);
    for (int d : st.metalDomains)
        if (d >= 0 && d < D) s.metal[std::size_t(d)] = 1;
    std::vector<const Node*> ofDomain(std::size_t(D), nullptr);
    for (const Node& mat : model.materials().children) {
        if (!mat.enabled || mat.type != QLatin1String("material")) continue;
        QString why;
        for (int d : resolveSelection3(topology, model, Level::Domain, mat.selection(), &why))
            if (d >= 0 && d < D) ofDomain[std::size_t(d)] = &mat;
    }
    s.material.assign(std::size_t(D), Material());
    std::map<const Node*, Material> read;
    for (int d = 0; d < D; ++d) {
        if (s.metal[std::size_t(d)]) continue;
        bool used = false;
        for (std::size_t e = 0; e < m3.prisms.size() && !used; ++e) used = m3.domain[e] == d;
        if (!used) continue;
        const Node* mat = ofDomain[std::size_t(d)];
        if (!mat) {
            *error = tr("domain %1 has no material (or is it metal? a Metal Domain then)").arg(d + 1);
            return false;
        }
        auto it = read.find(mat);
        if (it == read.end()) {
            Material m;
            QString why;
            if (!materialOf(*mat, parameters.scope, &m, &why)) {
                *error = why;
                return false;
            }
            it = read.emplace(mat, m).first;
        }
        s.material[std::size_t(d)] = it->second;
    }
    // The PMLs: stretched outward from the box of the rest, as the optical
    // solve's (s = 1 - jσ/k0, σ = 1.5 ln(1/R) ξ²/(n d)).
    su.pml = std::set<int>(st.pmlDomains.begin(), st.pmlDomains.end());
    for (int d : su.pml)
        if (d >= 0 && d < D && s.metal[std::size_t(d)]) {
            *error = tr("domain %1 is both a PML and metal").arg(d + 1);
            return false;
        }
    for (std::size_t e = 0; e < m3.prisms.size(); ++e) {
        const int d = m3.domain[e];
        double* box = nullptr;
        if (su.pml.count(d)) {
            auto it = su.pmlBox.find(d);
            if (it == su.pmlBox.end()) it = su.pmlBox.emplace(d, std::array<double, 6>{1e300, -1e300, 1e300, -1e300, 1e300, -1e300}).first;
            box = it->second.data();
        } else
            box = su.inner;
        for (int n : m3.prisms[e]) {
            const Vec3& p = m3.nodes[std::size_t(n)];
            const double c[3] = {p.x * us, p.y * us, p.z * us};
            for (int a = 0; a < 3; ++a) {
                box[2 * a] = std::min(box[2 * a], c[a]);
                box[2 * a + 1] = std::max(box[2 * a + 1], c[a]);
            }
        }
    }
    su.logR = std::log(1 / std::max(st.pmlReflection, 1e-300));
    su.pmlIndex = 0;
    for (int d : su.pml)
        if (d >= 0 && d < D) {
            const double n = std::sqrt(s.material[std::size_t(d)].epsr * s.material[std::size_t(d)].mur);
            su.pmlIndex = su.pmlIndex > 0 ? std::min(su.pmlIndex, n) : n;
        }
    if (!(su.pmlIndex > 0)) su.pmlIndex = 1;
    // Each element's longest edge, by domain: against the wavelength.
    s.longest.assign(std::size_t(D), 0.0);
    for (std::size_t e = 0; e < m3.prisms.size(); ++e) {
        const auto& pr = m3.prisms[e];
        double h = 0;
        for (int a = 0; a < 3; ++a) {
            const Vec3& p = m3.nodes[std::size_t(pr[std::size_t(a)])];
            const Vec3& q = m3.nodes[std::size_t(pr[std::size_t((a + 1) % 3)])];
            const Vec3& t = m3.nodes[std::size_t(pr[std::size_t(a + 3)])];
            h = std::max({h, std::hypot(p.x - q.x, p.y - q.y), std::abs(t.z - p.z)});
        }
        const int d = m3.domain[e];
        if (d >= 0 && d < D) s.longest[std::size_t(d)] = std::max(s.longest[std::size_t(d)], h * us);
    }
    // The boundaries' conditions, by the geometry's face: what a port takes
    // first, then a lossy surface, an absorbing one, a magnetic one, metal.
    enum Cond { Default, Pec, Pmc, Absorb, Surface, Lumped, Wave };
    std::vector<int> cond(topology.faces.size(), Default), surfaceOf(topology.faces.size(), -1), lumpedOf(topology.faces.size(), -1);
    auto claim = [&](const std::vector<int>& faces, int c) {
        for (int f : faces)
            if (f >= 0 && f < int(cond.size()) && cond[std::size_t(f)] != Lumped && cond[std::size_t(f)] != Wave) cond[std::size_t(f)] = c;
    };
    claim(st.pecFaces, Pec);
    claim(st.pmcFaces, Pmc);
    claim(st.scatteringFaces, Absorb);
    for (std::size_t i = 0; i < st.impedances.size(); ++i)
        for (int f : st.impedances[i].faces)
            if (f >= 0 && f < int(cond.size())) {
                cond[std::size_t(f)] = Surface;
                surfaceOf[std::size_t(f)] = int(i);
            }
    for (std::size_t i = 0; i < st.lumped.size(); ++i)
        for (int f : st.lumped[i].faces) {
            if (f < 0 || f >= int(cond.size())) continue;
            if (cond[std::size_t(f)] == Lumped) {
                *error = tr("%1 and %2 share face %3").arg(st.lumped[std::size_t(lumpedOf[std::size_t(f)])].name, st.lumped[i].name).arg(f + 1);
                return false;
            }
            cond[std::size_t(f)] = Lumped;
            lumpedOf[std::size_t(f)] = int(i);
        }
    // The waveguide ports: their faces' quadrilaterals, planes and cuts.
    for (const Rf3WavePort& wp : st.wavePorts) {
        Wave3Port w;
        w.name = wp.name;
        w.faces = wp.faces;
        w.modes = wp.modes;
        w.absorbed = wp.absorbed;
        w.excite = wp.excite;
        for (int f : wp.faces)
            if (f >= 0 && f < int(cond.size())) {
                if (cond[std::size_t(f)] == Lumped || cond[std::size_t(f)] == Wave) {
                    *error = tr("port %1 shares face %2 with another port").arg(wp.name).arg(f + 1);
                    return false;
                }
                cond[std::size_t(f)] = Wave;
            }
        wave3::Port ps;
        QString why;
        if (!wave3::portOnMesh(topology, su, w, false, &ps, &why)) {
            *error = why;
            return false;
        }
        if (ps.backed) {
            *error = tr("port %1: a waveguide port is on the geometry's outside, the end of its guide").arg(wp.name);
            return false;
        }
        su.ports.push_back(std::move(ps));
    }
    // Metal: a metal domain's every degree of freedom - but on a lossy
    // surface's faces (a trace's copper by its skin), its tangential E Zs n ×
    // H there -, then the outside's faces but where something else is, and a
    // Perfect Electric Conductor's inside (where one meets a lossy surface,
    // metal).
    su.fixed.assign(std::size_t(su.N), 0);
    auto faceDofs = [&](const Mesh3::Face& f) {
        return f.quad ? su.space->wallDofs(plan.edges[std::size_t(f.plan)].a, plan.edges[std::size_t(f.plan)].b, f.height)
                      : su.space->floorDofs(f.plan, f.height);
    };
    {
        const int per = su.space->perElement();
        for (int e = 0; e < su.space->elements(); ++e)
            if (s.metal[std::size_t(m3.domain[std::size_t(e)])]) {
                const int* dofs = su.space->dofs(e);
                for (int k = 0; k < per; ++k) su.fixed[std::size_t(dofs[k])] = 1;
            }
        for (const Mesh3::Face& f : m3.faces)
            if (f.face >= 0 && f.face < int(cond.size()) && cond[std::size_t(f.face)] == Surface)
                for (int d : faceDofs(f)) su.fixed[std::size_t(d)] = 0;
    }
    int ignored = 0;
    for (const Mesh3::Face& f : m3.faces) {
        if (f.face < 0 || f.face >= int(topology.faces.size())) continue;
        int a = -1, b = -1;
        Vec3 n;
        faceSides(su, f, &a, &b, &n);
        if (a < 0 && b < 0) continue;
        const bool outside = (a < 0) != (b < 0);
        const int c = cond[std::size_t(f.face)];
        bool fix = false;
        if (outside) fix = c == Default || c == Pec;
        else {
            fix = c == Pec;
            if (c == Pmc || c == Absorb) ++ignored;
        }
        if (!fix) continue;
        for (int d : faceDofs(f)) su.fixed[std::size_t(d)] = 1;
    }
    if (ignored) s.log << tr("%1 faces inside the structure of a magnetic or absorbing boundary left as they are (those are the outside's)").arg(ignored);
    // The lumped ones' columns: c(W) = (L/A) ∫ ê·W dS over their faces.
    s.lumped.assign(st.lumped.size(), Column());
    for (std::size_t i = 0; i < st.lumped.size(); ++i) {
        const Rf3Lumped& lp = st.lumped[i];
        double area = 0, lo = 1e300, hi = -1e300;
        std::map<int, double> c;
        std::vector<FacePoint> pts;
        EdgeSpace3::Basis bs;
        bool anyWall = false, anyFloor = false;
        for (const Mesh3::Face& f : m3.faces) {
            if (f.face < 0 || f.face >= int(lumpedOf.size()) || lumpedOf[std::size_t(f.face)] != int(i)) continue;
            (f.quad ? anyWall : anyFloor) = true;
        }
        if (lp.axis < 0 && anyFloor) {
            *error = tr("%1: give its direction - its faces are not all walls (vertical), along which it would be z").arg(lp.name);
            return false;
        }
        const int axis = lp.axis < 0 ? 2 : lp.axis;
        double e[3] = {0, 0, 0};
        e[axis] = lp.sign < 0 ? -1 : 1;
        for (const Mesh3::Face& f : m3.faces) {
            if (f.face < 0 || f.face >= int(lumpedOf.size()) || lumpedOf[std::size_t(f.face)] != int(i)) continue;
            int a = -1, b = -1;
            Vec3 n;
            faceSides(su, f, &a, &b, &n);
            // (Read in the side not metal.)
            if (a < 0 || (b >= 0 && s.metal[std::size_t(m3.domain[std::size_t(a)])])) a = b;
            if (a < 0) continue;
            if (std::abs(n.x * e[0] + n.y * e[1] + n.z * e[2]) > 1e-6) {
                *error = tr("%1: its direction (%2) is not along its faces - a lumped port's or element's E lies in them")
                             .arg(lp.name, QStringLiteral("%1%2").arg(lp.sign < 0 ? QLatin1Char('-') : QLatin1Char('+')).arg(QLatin1Char("xyz"[axis])));
                return false;
            }
            for (int k = 0; k < (f.quad ? 4 : 3); ++k) {
                const Vec3& p = m3.nodes[std::size_t(f.nodes[std::size_t(k)])];
                const double u = (p.x * e[0] + p.y * e[1] + p.z * e[2]) * us;
                lo = std::min(lo, u);
                hi = std::max(hi, u);
            }
            facePoints(su, f, a, st.order, pts);
            const int* dofs = su.space->dofs(a);
            const int per = su.space->perElement();
            for (const FacePoint& q : pts) {
                su.space->basis(a, q.xi, q.eta, q.zeta, bs);
                area += q.w;
                for (int k = 0; k < per; ++k) {
                    if (su.fixed[std::size_t(dofs[k])]) continue;
                    const double v = bs.v[k][0] * e[0] + bs.v[k][1] * e[1] + bs.v[k][2] * e[2];
                    if (v != 0) c[dofs[k]] += q.w * v;
                }
            }
        }
        if (!(area > 0)) {
            *error = tr("%1 is on no face of the mesh").arg(lp.name);
            return false;
        }
        const double L = hi - lo;
        if (!(L > 0)) {
            *error = tr("%1: its faces have no length along its direction").arg(lp.name);
            return false;
        }
        double norm = 0;
        for (auto& [dof, v] : c) {
            v *= L / area;
            norm = std::max(norm, std::abs(v));
            s.lumped[i].emplace_back(dof, v);
        }
        if (!(norm > 0)) {
            *error = tr("%1: its faces are all on metal - a lumped port bridges a gap between conductors").arg(lp.name);
            return false;
        }
        if (lp.port) s.lumpedPorts.push_back(int(i));
    }
    // The prisms: each material's mass, the PMLs' apart; a metal domain's
    // none.
    s.group.assign(std::size_t(D), -1);
    std::map<const Node*, int> groupOf;
    std::vector<std::vector<int>> groupPrisms;
    std::vector<int> patternPrisms;
    for (int e = 0; e < su.space->elements(); ++e) {
        const int d = m3.domain[std::size_t(e)];
        if (s.metal[std::size_t(d)]) continue;
        patternPrisms.push_back(e);
        if (su.pml.count(d)) {
            s.pmlPrisms.push_back(e);
            continue;
        }
        int g = s.group[std::size_t(d)];
        if (g < 0) {
            const Node* mat = ofDomain[std::size_t(d)];
            auto it = groupOf.find(mat);
            if (it == groupOf.end()) {
                it = groupOf.emplace(mat, int(s.groupMaterial.size())).first;
                s.groupMaterial.push_back(s.material[std::size_t(d)]);
                s.groupNode.push_back(mat);
                groupPrisms.emplace_back();
            }
            g = s.group[std::size_t(d)] = it->second;
        }
        groupPrisms[std::size_t(g)].push_back(e);
    }
    if (patternPrisms.empty()) {
        *error = tr("every domain is metal: nothing for a field to fill");
        return false;
    }
    // The boundaries' pieces: lossy surfaces (by feature), absorbing ones (by
    // the domain behind), lumped ones; and the metal's identity.
    std::vector<Piece> small;
    {
        std::map<int, int> absorbingOf;   // domain -> piece
        std::vector<FacePoint> pts;
        EdgeSpace3::Basis bs;
        const int per = su.space->perElement();
        for (std::size_t i = 0; i < st.impedances.size(); ++i) {
            Piece p;
            p.kind = Piece::Surface;
            p.index = int(i);
            small.push_back(p);
        }
        for (const Mesh3::Face& f : m3.faces) {
            if (f.face < 0 || f.face >= int(cond.size())) continue;
            const int c = cond[std::size_t(f.face)];
            if (c != Surface && c != Absorb) continue;
            int a = -1, b = -1;
            Vec3 n;
            faceSides(su, f, &a, &b, &n);
            const bool outside = (a < 0) != (b < 0);
            if (c == Absorb && !outside) continue;
            // (Read in a side's prism not metal: the tangential E is one.)
            int pr = a >= 0 && !s.metal[std::size_t(m3.domain[std::size_t(a)])] ? a : b;
            if (pr < 0 || s.metal[std::size_t(m3.domain[std::size_t(pr)])]) continue;
            Piece* piece = nullptr;
            double sides = 1;
            if (c == Surface) {
                piece = &small[std::size_t(surfaceOf[std::size_t(f.face)])];
                // (Both sides of a sheet inside; one where the other is metal.)
                const bool metalBehind = (a >= 0 && s.metal[std::size_t(m3.domain[std::size_t(a)])]) || (b >= 0 && s.metal[std::size_t(m3.domain[std::size_t(b)])]);
                sides = outside || metalBehind ? 1 : 2;
            } else {
                const int d = m3.domain[std::size_t(pr)];
                auto it = absorbingOf.find(d);
                if (it == absorbingOf.end()) {
                    Piece p;
                    p.kind = Piece::Absorbing;
                    p.index = int(s.absorbingDomain.size());
                    s.absorbingDomain.push_back(d);
                    small.push_back(p);
                    it = absorbingOf.emplace(d, int(small.size()) - 1).first;
                }
                piece = &small[std::size_t(it->second)];
            }
            facePoints(su, f, pr, st.order, pts);
            const int* dofs = su.space->dofs(pr);
            std::vector<std::array<double, 3>> tw(static_cast<std::size_t>(per));
            std::map<std::pair<int, int>, double> acc;
            for (const FacePoint& q : pts) {
                su.space->basis(pr, q.xi, q.eta, q.zeta, bs);
                for (int k = 0; k < per; ++k) {
                    const double vn = bs.v[k][0] * n.x + bs.v[k][1] * n.y + bs.v[k][2] * n.z;
                    tw[std::size_t(k)] = {bs.v[k][0] - vn * n.x, bs.v[k][1] - vn * n.y, bs.v[k][2] - vn * n.z};
                }
                for (int r = 0; r < per; ++r) {
                    if (su.fixed[std::size_t(dofs[r])]) continue;
                    for (int k = 0; k < per; ++k) {
                        if (su.fixed[std::size_t(dofs[k])]) continue;
                        const double v = tw[std::size_t(r)][0] * tw[std::size_t(k)][0] + tw[std::size_t(r)][1] * tw[std::size_t(k)][1]
                                         + tw[std::size_t(r)][2] * tw[std::size_t(k)][2];
                        if (v != 0) acc[{dofs[r], dofs[k]}] += sides * q.w * v;
                    }
                }
            }
            for (const auto& [rc, v] : acc) {
                piece->rows.push_back(rc.first);
                piece->cols.push_back(rc.second);
                piece->vals.push_back(v);
            }
        }
        for (std::size_t i = 0; i < st.lumped.size(); ++i) {
            Piece p;
            p.kind = st.lumped[i].port ? Piece::Load : Piece::Element;
            p.index = int(i);
            for (const auto& [r, vr] : s.lumped[i])
                for (const auto& [c, vc] : s.lumped[i]) {
                    p.rows.push_back(r);
                    p.cols.push_back(c);
                    p.vals.push_back((vr * vc).real());
                }
            small.push_back(p);
        }
        Piece id;
        id.kind = Piece::Identity;
        for (int d = 0; d < su.N; ++d)
            if (su.fixed[std::size_t(d)]) {
                id.rows.push_back(d);
                id.cols.push_back(d);
                id.vals.push_back(1.0);
            }
        small.push_back(id);
    }
    // The pattern: the curl's over every prism not metal (a PML's entries
    // nought), the boundaries' - its values the curl's.
    {
        const PrismRule& rule = st.order == 1 ? prismRule(2, 2) : prismRule(4, 3);
        const auto& space = *su.space;
        std::vector<char> inPml(std::size_t(D), 0);
        for (int d : su.pml)
            if (d >= 0 && d < D) inPml[std::size_t(d)] = 1;
        Eigen::SparseMatrix<double> curl = assembleReal(su, patternPrisms, [&](int e, Eigen::MatrixXd& Ce) {
            const int d = m3.domain[std::size_t(e)];
            if (inPml[std::size_t(d)]) {
                Ce.setZero(space.perElement(), space.perElement());
                return;
            }
            curlMass(space, e, rule, 1.0 / s.material[std::size_t(d)].mur, &Ce, nullptr);
        });
        std::vector<Eigen::Triplet<double>> extra;
        for (const Piece& p : small)
            for (std::size_t k = 0; k < p.rows.size(); ++k) extra.emplace_back(p.rows[k], p.cols[k], 0.0);
        Eigen::SparseMatrix<double> E(su.N, su.N);
        E.setFromTriplets(extra.begin(), extra.end());
        Eigen::SparseMatrix<double> all = curl + E;
        all.makeCompressed();
        s.K = all.cast<cd>();
        s.K.makeCompressed();
        Piece cp;
        cp.kind = Piece::Curl;
        cp.dense = true;
        cp.values = Eigen::Map<const Eigen::VectorXd>(all.valuePtr(), all.nonZeros());
        s.pieces.push_back(std::move(cp));
        for (std::size_t g = 0; g < groupPrisms.size(); ++g) {
            Eigen::SparseMatrix<double> mass = assembleReal(su, groupPrisms[g], [&](int e, Eigen::MatrixXd& Me) { curlMass(space, e, rule, 1, nullptr, &Me); });
            Piece mp;
            mp.kind = Piece::Mass;
            mp.index = int(g);
            mp.dense = true;
            mp.values = aligned(s.K, mass);
            s.pieces.push_back(std::move(mp));
        }
        for (Piece& p : small) {
            p.pos.resize(p.rows.size());
            for (std::size_t k = 0; k < p.rows.size(); ++k) p.pos[k] = positionIn(s.K, p.rows[k], p.cols[k]);
            s.pieces.push_back(std::move(p));
        }
    }
    return true;
}

/// The mesh against the wavelength at \a frequency: a warning where an
/// element is longer than λ/n/4 (order 2) or /10 (order 1).
void meshCheck(const System& s, const Rf3Settings& st, double frequency, QStringList* warnings)
{
    const double lambda = C0 / frequency, per = st.order == 2 ? 4 : 10;
    double worst = 0;
    int at = -1;
    for (std::size_t d = 0; d < s.longest.size(); ++d) {
        if (s.metal[d] || !(s.longest[d] > 0)) continue;
        const double n = std::sqrt(std::max(1.0, std::abs(s.material[d].eps(2 * M_PI * frequency)) * s.material[d].mur));
        const double ratio = s.longest[d] * n * per / lambda;
        if (ratio > worst) {
            worst = ratio;
            at = int(d);
        }
    }
    if (worst > 1 && at >= 0) {
        const double n = std::sqrt(std::max(1.0, std::abs(s.material[std::size_t(at)].eps(2 * M_PI * frequency)) * s.material[std::size_t(at)].mur));
        *warnings << tr("the mesh is coarse for the wavelength: domain %1's elements reach %2 against λ/n/%3 = %4 at %5 - the S-parameters want "
                        "a finer one there (a size per domain)")
                         .arg(at + 1)
                         .arg(formatQuantity(s.longest[std::size_t(at)], Dim::length()))
                         .arg(per)
                         .arg(formatQuantity(lambda / n / per, Dim::length()))
                         .arg(formatQuantity(frequency, Dim::of(0, 0, -1)));
    }
}

/// A frequency's ports: the columns (the lumped ports' c, then every
/// waveguide port's every mode's u), each one's reference (z0; a mode's 1),
/// whether it carries power, the S-parameters' ports among them.
struct Columns {
    std::vector<Column> w;
    std::vector<double> z;
    std::vector<char> modal, carries;
    std::vector<int> index;                 ///< by S-parameter port: its column
    std::vector<Rf3Result::Port> ports;
    QStringList warnings;
};

Wave3Settings modeSettings(const Rf3Settings& st)
{
    Wave3Settings w;
    w.order = st.order;
    w.portResolution = st.portResolution;
    w.portMeshWavelength = st.portMeshFrequency > 0 ? C0 / st.portMeshFrequency : 0;
    w.pmlDomains = st.pmlDomains;
    w.pmlReflection = st.pmlReflection;
    w.portsThroughPmls = false;
    w.metalDomains = st.metalDomains;
    w.permittivity = true;
    w.portAcross = st.portAcross;
    w.cancelled = st.cancelled;
    return w;
}

/// Of mode \a m of \a modes, the power it carries across its cut beside
/// its norm: Re ∫ (E × H*)·ŝ / |∫ (E × H)·ŝ| - a propagating mode's 1 (a
/// lossy guide's too, nearly), an evanescent one's nought (E and H* in
/// quadrature), a spurious one's from the eigensolver's null cluster (n_eff
/// 0.01 - 0.003j, its β complex in a lossless cut) under a half.
double powerShare(const EmeModes& modes, int m)
{
    const Mesh& mesh = modes.solution->mesh();
    const TriangleRule& rule = triangleRule(4);
    cd bilinear = 0, flux = 0;
    Eigen::MatrixXcd f;
    for (int t = 0; t < int(mesh.triangles.size()); ++t) {
        const auto& tv = mesh.triangles[std::size_t(t)];
        const QPointF p0 = mesh.nodes[std::size_t(tv[0])], p1 = mesh.nodes[std::size_t(tv[1])], p2 = mesh.nodes[std::size_t(tv[2])];
        const double jac = std::abs((p1.x() - p0.x()) * (p2.y() - p0.y()) - (p1.y() - p0.y()) * (p2.x() - p0.x()));
        for (const auto& q : rule.points) {
            modes.fieldsAt(t, q[0], q[1], f);
            const double w = q[2] * jac;
            bilinear += w * (f(0, m) * f(4, m) - f(1, m) * f(3, m));
            flux += w * (f(0, m) * std::conj(f(4, m)) - f(1, m) * std::conj(f(3, m)));
        }
    }
    return std::abs(bilinear) > 0 ? flux.real() / std::abs(bilinear) : 0;
}

/// \a out filled at \a frequency: false and why.
bool columnsAt(const System& s, const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, const Rf3Settings& st,
               double frequency, Columns* out, QString* error)
{
    Columns& c = *out;
    c = Columns();
    for (int i : s.lumpedPorts) {
        const Rf3Lumped& lp = st.lumped[std::size_t(i)];
        std::vector<std::pair<int, cd>> col;
        for (const auto& [d, v] : s.lumped[std::size_t(i)]) col.emplace_back(d, cd(v.real(), 0));
        c.w.push_back(col);
        c.z.push_back(lp.z0);
        c.modal.push_back(0);
        c.carries.push_back(1);
        c.index.push_back(int(c.w.size()) - 1);
        Rf3Result::Port p;
        p.name = lp.name;
        p.lumped = true;
        p.z0 = lp.z0;
        p.excite = lp.excite;
        c.ports.push_back(p);
    }
    if (st.wavePorts.empty()) return true;
    const Wave3Settings ws = modeSettings(st);
    const double k0 = 2 * M_PI * frequency / C0;
    const std::vector<cd> eps;
    for (std::size_t pi = 0; pi < st.wavePorts.size(); ++pi) {
        const Rf3WavePort& wp = st.wavePorts[pi];
        QString why;
        const EmeModes modes = wave3::portModes(model, parameters, topology, s.su, ws, int(pi), frequency, std::max(1, wp.absorbed), &why);
        if (!why.isEmpty() || modes.count() == 0) {
            *error = tr("port %1: %2").arg(wp.name, why.isEmpty() ? tr("no mode found") : why);
            return false;
        }
        if (modes.count() < std::max(1, wp.absorbed))
            c.warnings << tr("port %1 absorbs %2 modes, not the %3 asked: its cut's mode analysis found no more").arg(wp.name).arg(modes.count()).arg(wp.absorbed);
        std::vector<Column> u;
        wave3::portColumns(s.su, s.su.ports[pi], modes, st.order, k0, eps, &u, nullptr);
        const int first = int(c.w.size());
        for (int m = 0; m < modes.count(); ++m) {
            c.w.push_back(u[std::size_t(m)]);
            c.z.push_back(1);
            c.modal.push_back(1);
            // (Carrying power: by its flux, not its β - a lossy guide's
            // propagating mode Im β some 1 % of Re β in a filling of tan δ
            // 0.01, where a bound of 1e-3 had it carry nothing; a spurious
            // mode's β 0.57 - 0.11j in a lossless coax's cut, propagating
            // by Re β against Im β.)
            const double share = powerShare(modes, m);
            c.carries.push_back(share > 0.5 ? 1 : 0);
        }
        for (const QString& l : wp.modes) {
            const int k = modes.find(l);
            if (k < 0) {
                *error = tr("port %1 has no mode %2").arg(wp.name, l);
                return false;
            }
            c.index.push_back(first + k);
            Rf3Result::Port p;
            p.name = wp.name;
            p.lumped = false;
            p.mode = modes.label(k);
            p.z0 = 1;
            p.neff = modes.neff(k);
            p.excite = wp.excite;
            c.ports.push_back(p);
        }
    }
    return true;
}

/// The columns as a dense matrix.
Eigen::MatrixXcd denseColumns(int N, const Columns& c)
{
    Eigen::MatrixXcd B = Eigen::MatrixXcd::Zero(N, int(c.w.size()));
    for (int j = 0; j < int(c.w.size()); ++j)
        for (const auto& [d, v] : c.w[std::size_t(j)]) B(d, j) = v;
    return B;
}

/// \a r's S, balance and fields from X = K⁻¹ W at \a frequency.
void resultOf(const Rf3Settings& st, const Columns& c, double frequency, const Eigen::MatrixXcd& X, Rf3Result* r)
{
    const double omega = 2 * M_PI * frequency;
    const cd jwm = J * omega * Mu0;
    const int P = int(c.w.size());
    Eigen::MatrixXcd G(P, P);
    for (int j = 0; j < P; ++j)
        for (int i = 0; i < P; ++i) {
            cd sum = 0;
            for (const auto& [d, v] : c.w[std::size_t(i)]) sum += v * X(d, j);
            G(i, j) = sum;
        }
    // (The waveguide ports' modes by Woodbury's identity: T = G - G_·U
    // (D⁻¹ + G_UU)⁻¹ G_U·.)
    std::vector<int> U;
    for (int i = 0; i < P; ++i)
        if (c.modal[std::size_t(i)]) U.push_back(i);
    const int nu = int(U.size());
    Eigen::MatrixXcd T = G, Ainv_GU;   // Ainv_GU = (D⁻¹ + G_UU)⁻¹ G_U·
    if (nu > 0) {
        Eigen::MatrixXcd A(nu, nu), GU(nu, P);
        for (int a = 0; a < nu; ++a) {
            for (int b = 0; b < nu; ++b) A(a, b) = G(U[std::size_t(a)], U[std::size_t(b)]);
            A(a, a) += 1.0 / jwm;
            GU.row(a) = G.row(U[std::size_t(a)]);
        }
        Ainv_GU = Eigen::PartialPivLU<Eigen::MatrixXcd>(A).solve(GU);
        Eigen::MatrixXcd GcU(P, nu);
        for (int a = 0; a < nu; ++a) GcU.col(a) = G.col(U[std::size_t(a)]);
        T -= GcU * Ainv_GU;
    }
    Eigen::MatrixXcd Sall(P, P);
    for (int i = 0; i < P; ++i)
        for (int j = 0; j < P; ++j) Sall(i, j) = 2.0 * jwm * T(i, j) / std::sqrt(c.z[std::size_t(i)] * c.z[std::size_t(j)]) - (i == j ? 1.0 : 0.0);
    const int NP = int(c.index.size());
    r->ports = c.ports;
    r->S = Eigen::MatrixXcd::Zero(NP, NP);
    r->balance.assign(std::size_t(NP), 0.0);
    for (int j = 0; j < NP; ++j) {
        for (int i = 0; i < NP; ++i) r->S(i, j) = Sall(c.index[std::size_t(i)], c.index[std::size_t(j)]);
        for (int i = 0; i < P; ++i)
            if (c.carries[std::size_t(i)]) r->balance[std::size_t(j)] += std::norm(Sall(i, c.index[std::size_t(j)]));
    }
    // Each fed port's field, of 1 W sent in: s (X e_j - X_U (D⁻¹ + G_UU)⁻¹
    // G_Uj), s = 2jωµ0/√z.
    for (int j = 0; j < NP; ++j) {
        if (!c.ports[std::size_t(j)].excite) continue;
        if (st.fieldsKept >= 0 && int(r->fields.size()) >= st.fieldsKept) break;
        const int col = c.index[std::size_t(j)];
        Eigen::VectorXcd w = Eigen::VectorXcd::Zero(P);
        w(col) = 1;
        if (nu > 0)
            for (int a = 0; a < nu; ++a) w(U[std::size_t(a)]) -= Ainv_GU(a, col);
        r->fields.push_back((2.0 * jwm / std::sqrt(c.z[std::size_t(col)])) * (X * w));
        r->fed.push_back(j);
    }
}

/// Every piece's coefficient at angular frequency \a omega.
std::vector<cd> coefficients(const System& s, const Rf3Settings& st, double omega)
{
    std::vector<cd> out;
    for (const Piece& p : s.pieces) out.push_back(coefficient(s, st, p, omega));
    return out;
}

/// An exact solve at \a frequency of \a s (built): its result, X kept in \a
/// keep where given (and the matrix's factors used for \a moments more
/// columns: K⁻¹ M X, K⁻¹ M K⁻¹ M X..., M the materials' mass at the
/// frequency).
Rf3Result exactSolve(System& s, const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, const Rf3Settings& st,
                     double frequency, Eigen::MatrixXcd* keep = nullptr, int moments = 0, Eigen::MatrixXcd* momentColumns = nullptr,
                     bool checkMesh = true)
{
    Rf3Result r;
    r.frequency = frequency;
    r.space = s.su.space;
    r.unknowns = s.su.N;
    QElapsedTimer timer;
    timer.start();
    auto tell = [&](double f, const QString& what) {
        if (st.progress) st.progress(f, what);
    };
    auto cancelled = [&] { return st.cancelled && st.cancelled(); };
    const double omega = 2 * M_PI * frequency;
    if (checkMesh) meshCheck(s, st, frequency, &r.warnings);
    // The waveguide ports' modes beside the matrix and its factorization.
    Columns cols;
    QString colsWhy;
    bool colsOk = true;
    std::thread colsThread([&] { colsOk = columnsAt(s, model, parameters, topology, st, frequency, &cols, &colsWhy); });
    struct Joined {
        std::thread& t;
        ~Joined()
        {
            if (t.joinable()) t.join();
        }
    } joined{colsThread};
    tell(0.1, tr("the matrix at %1").arg(formatQuantity(frequency, Dim::of(0, 0, -1))));
    matrixAt(s, st, omega);
    const qint64 assembled = timer.elapsed();
    if (cancelled()) {
        r.error = tr("cancelled");
        return r;
    }
    tell(0.3, tr("factorizing %1 unknowns").arg(s.su.N));
    SparseComplexLdlt lu;
    lu.setMemoryLimit(st.memoryLimit);
    lu.compute(s.K);
    if (lu.info() != Eigen::Success) {
        r.error = tr("the system could not be factorized (%1)").arg(QString::fromStdString(lu.lastErrorMessage()));
        return r;
    }
    const qint64 factorized = timer.elapsed();
    colsThread.join();
    if (!colsOk) {
        r.error = colsWhy;
        return r;
    }
    r.warnings << cols.warnings;
    if (cols.index.empty()) {
        r.error = tr("there is no port");
        return r;
    }
    const Eigen::MatrixXcd B = denseColumns(s.su.N, cols);
    Eigen::MatrixXcd X(s.su.N, B.cols());
    for (int c0 = 0; c0 < int(B.cols()); c0 += 16) {
        if (cancelled()) {
            r.error = tr("cancelled");
            return r;
        }
        const int nb = std::min(16, int(B.cols()) - c0);
        X.middleCols(c0, nb) = lu.solveMany(B.middleCols(c0, nb));
    }
    resultOf(st, cols, frequency, X, &r);
    if (momentColumns && moments > 0) {
        // (The materials' mass at the frequency, the PMLs' left out: its
        // moments K⁻¹ M X - the solution's derivatives in k0² - carry the
        // sweep's basis further from each frequency solved.)
        Eigen::VectorXcd mv = Eigen::VectorXcd::Zero(s.K.nonZeros());
        for (const Piece& p : s.pieces)
            if (p.kind == Piece::Mass) mv += s.groupMaterial[std::size_t(p.index)].eps(omega) * p.values.cast<cd>();
        Eigen::SparseMatrix<cd> Mc = s.K;
        std::copy(mv.data(), mv.data() + mv.size(), Mc.valuePtr());
        Eigen::MatrixXcd Y = X, out(s.su.N, 0);
        for (int k = 0; k < moments; ++k) {
            Eigen::MatrixXcd MY = Mc * Y;
            Y = lu.solveMany(MY);
            Eigen::MatrixXcd grown(s.su.N, out.cols() + Y.cols());
            grown << out, Y;
            out = std::move(grown);
        }
        *momentColumns = std::move(out);
    }
    if (keep) *keep = std::move(X);
    r.log << tr("RF solve at %1: %2 unknowns (order %3), %4 prisms, %5 port columns; %6 s - the matrix %7 s, %8 %9 s%10")
                 .arg(formatQuantity(frequency, Dim::of(0, 0, -1)))
                 .arg(s.su.N)
                 .arg(st.order)
                 .arg(s.su.space->elements())
                 .arg(B.cols())
                 .arg(timer.elapsed() / 1000.0, 0, 'f', 2)
                 .arg(assembled / 1000.0, 0, 'f', 2)
                 .arg(lu.name())
                 .arg((factorized - assembled) / 1000.0, 0, 'f', 2)
                 .arg(lu.reusedAnalysis() ? tr(" (its analysis kept from the last of this mesh)") : QString());
    tell(1.0, tr("done"));
    return r;
}

} // namespace

std::complex<double> Rf3Lumped::admittance(double omega) const
{
    if (parallel) {
        cd y = 0;
        if (R > 0) y += 1.0 / R;
        if (L > 0) y += 1.0 / (J * omega * L);
        if (C > 0) y += J * omega * C;
        return y;
    }
    cd z = R;
    if (L > 0) z += J * omega * L;
    if (C > 0) z += 1.0 / (J * omega * C);
    return std::abs(z) > 0 ? 1.0 / z : cd(1e12);
}

Rf3Result solveRf3(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, std::shared_ptr<const Mesh3> mesh,
                   const Rf3Settings& settings, double frequency)
{
    if (!parameters) parameters = evaluateParameters(model);
    System s;
    QString why;
    if (!build(s, model, *parameters, topology, mesh, settings, &why)) {
        Rf3Result r;
        r.frequency = frequency;
        r.error = why;
        return r;
    }
    Rf3Result r = exactSolve(s, model, parameters, topology, settings, frequency);
    r.log = s.log + s.su.log + r.log;
    r.warnings = s.warnings + r.warnings;
    return r;
}

std::vector<Rf3Result> sweepRf3(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology,
                                std::shared_ptr<const Mesh3> mesh, const Rf3Settings& settings, const std::vector<double>& frequencies,
                                QStringList* log, QString* error, const std::function<void(int, Rf3Result&)>& each)
{
    std::vector<Rf3Result> out(frequencies.size());
    if (frequencies.empty()) return out;
    if (!parameters) parameters = evaluateParameters(model);
    QElapsedTimer timer;
    timer.start();
    System s;
    {
        QString why;
        if (!build(s, model, *parameters, topology, mesh, settings, &why)) {
            *error = why;
            return out;
        }
    }
    if (log) *log << s.log << s.su.log;
    auto cancelled = [&] { return settings.cancelled && settings.cancelled(); };
    const int F = int(frequencies.size());
    // (The mesh against the wavelength once, at the highest frequency: its
    // result's warning.)
    const int highest = int(std::max_element(frequencies.begin(), frequencies.end()) - frequencies.begin());
    auto hand = [&](int k) {
        if (k == highest) meshCheck(s, settings, frequencies[std::size_t(k)], &out[std::size_t(k)].warnings);
        if (each) each(k, out[std::size_t(k)]);
        if (each) std::vector<Eigen::VectorXcd>().swap(out[std::size_t(k)].fields);
    };
    // Each one solved exactly: few frequencies, or asked.
    if (!settings.fastSweep || F <= 3) {
        for (int k = 0; k < F; ++k) {
            Rf3Settings st = settings;
            st.progress = [&](double f, const QString& what) {
                if (settings.progress) settings.progress((k + std::clamp(f, 0.0, 1.0)) / F, what);
            };
            out[std::size_t(k)] = exactSolve(s, model, parameters, topology, st, frequencies[std::size_t(k)], nullptr, 0, nullptr, false);
            if (!out[std::size_t(k)].ok()) {
                *error = out[std::size_t(k)].error;
                return out;
            }
            hand(k);
        }
        if (log) *log << tr("Swept %1 frequencies, each solved exactly: %2 s").arg(F).arg(timer.elapsed() / 1000.0, 0, 'f', 2);
        return out;
    }
    // The fast sweep: the band's ends and middle solved exactly, each with
    // its moments; every other frequency on the space they span (V,
    // orthonormal), its residual |K x - w| of |w| checked; another solved
    // where the largest is, until all are under the tolerance.
    std::vector<int> order(static_cast<std::size_t>(F));
    for (int k = 0; k < F; ++k) order[std::size_t(k)] = k;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return frequencies[std::size_t(a)] < frequencies[std::size_t(b)]; });
    const int N = s.su.N;
    Eigen::MatrixXcd V(N, 0);
    std::vector<char> exact(static_cast<std::size_t>(F), 0), handed(static_cast<std::size_t>(F), 0);
    std::vector<Columns> cols(static_cast<std::size_t>(F));
    std::vector<Eigen::MatrixXcd> reducedY(static_cast<std::size_t>(F));   // a reduced one's solution on V
    const double tol = settings.sweepTolerance > 0 ? settings.sweepTolerance : 1e-4;
    // (The basis grown by columns orthogonalized against it - twice, Gram
    // and Schmidt's - those nearly in it left out.)
    auto grow = [&](const Eigen::MatrixXcd& C) {
        std::vector<Eigen::VectorXcd> added;
        for (int j = 0; j < C.cols(); ++j) {
            Eigen::VectorXcd v = C.col(j);
            const double n0 = v.norm();
            if (!(n0 > 0)) continue;
            for (int pass = 0; pass < 2; ++pass) {
                if (V.cols() > 0) v -= V * (V.adjoint() * v);
                for (const Eigen::VectorXcd& a : added) v -= a * a.dot(v);
            }
            const double n1 = v.norm();
            if (n1 > 1e-8 * n0) added.push_back(v / n1);
        }
        if (added.empty()) return;
        Eigen::MatrixXcd grown(N, V.cols() + int(added.size()));
        grown.leftCols(V.cols()) = V;
        for (std::size_t a = 0; a < added.size(); ++a) grown.col(V.cols() + int(a)) = added[a];
        V = std::move(grown);
    };
    int solved = 0;
    auto solveAt = [&](int k) -> bool {
        Rf3Settings st = settings;
        st.progress = [&](double f, const QString& what) {
            if (settings.progress) settings.progress(std::min(0.95, (solved + std::clamp(f, 0.0, 1.0)) / std::max(4.0, solved + 2.0)), what);
        };
        Eigen::MatrixXcd X, Mx;
        Rf3Result r = exactSolve(s, model, parameters, topology, st, frequencies[std::size_t(k)], &X, 2, &Mx, false);
        if (!r.ok()) {
            *error = r.error;
            return false;
        }
        out[std::size_t(k)] = std::move(r);
        exact[std::size_t(k)] = 1;
        reducedY[std::size_t(k)] = Eigen::MatrixXcd();
        ++solved;
        grow(X);
        grow(Mx);
        hand(k);
        handed[std::size_t(k)] = 1;
        return true;
    };
    for (int k : {order.front(), order.back(), order[std::size_t(F / 2)]})
        if (!exact[std::size_t(k)] && !solveAt(k)) return out;
    // The ports' columns at every frequency (the waveguide ports' modes).
    for (int k = 0; k < F; ++k) {
        if (cancelled()) {
            *error = tr("cancelled");
            return out;
        }
        if (exact[std::size_t(k)]) continue;
        QString why;
        if (!columnsAt(s, model, parameters, topology, settings, frequencies[std::size_t(k)], &cols[std::size_t(k)], &why)) {
            *error = why;
            return out;
        }
    }
    // (A reduced one's S without its field: that made once the basis is
    // final, as it is handed over - not every frequency's held at once.)
    Rf3Settings noFields = settings;
    noFields.fieldsKept = 0;
    double worstResidual = 0;
    for (;;) {
        if (cancelled()) {
            *error = tr("cancelled");
            return out;
        }
        // The pieces projected on V: Vᵀ A V (no conjugate - K's symmetry
        // kept).
        const int m = int(V.cols());
        std::vector<Eigen::MatrixXcd> R(s.pieces.size());
        for (std::size_t p = 0; p < s.pieces.size(); ++p) {
            const Piece& pc = s.pieces[p];
            if (pc.dense) {
                Eigen::Map<const Eigen::SparseMatrix<double>> A(N, N, int(s.K.nonZeros()), s.K.outerIndexPtr(), s.K.innerIndexPtr(), pc.values.data());
                Eigen::MatrixXcd AV(N, m);
                AV.real() = A * V.real();
                AV.imag() = A * V.imag();
                R[p] = V.transpose() * AV;
            } else {
                R[p] = Eigen::MatrixXcd::Zero(m, m);
                for (std::size_t e = 0; e < pc.rows.size(); ++e) R[p] += pc.vals[e] * V.row(pc.rows[e]).transpose() * V.row(pc.cols[e]);
            }
        }
        worstResidual = 0;
        int worst = -1;
        for (int k = 0; k < F; ++k) {
            if (exact[std::size_t(k)]) continue;
            if (cancelled()) {
                *error = tr("cancelled");
                return out;
            }
            if (settings.progress)
                settings.progress(std::min(0.95, (solved + 0.5) / (solved + 2.0)),
                                  tr("the reduced basis (%1 columns) at %2").arg(m).arg(formatQuantity(frequencies[std::size_t(k)], Dim::of(0, 0, -1))));
            const double f = frequencies[std::size_t(k)], omega = 2 * M_PI * f;
            const std::vector<cd> co = coefficients(s, settings, omega);
            Eigen::MatrixXcd Kr = Eigen::MatrixXcd::Zero(m, m);
            for (std::size_t p = 0; p < s.pieces.size(); ++p) Kr += co[p] * R[p];
            Eigen::SparseMatrix<cd> Ppml;
            if (!s.pmlPrisms.empty()) {
                Ppml = pmlMatrix(s, omega / C0, omega, settings.order);
                Kr += V.transpose() * (Ppml * V);
            }
            const Columns& c = cols[std::size_t(k)];
            const Eigen::MatrixXcd B = denseColumns(N, c);
            Eigen::MatrixXcd Y = Eigen::PartialPivLU<Eigen::MatrixXcd>(Kr).solve(V.transpose() * B);
            const Eigen::MatrixXcd X = V * Y;
            // Its residual, of the whole matrix at f.
            matrixAt(s, settings, omega, s.pmlPrisms.empty() ? nullptr : &Ppml);
            const double res = (s.K * X - B).norm() / std::max(B.norm(), 1e-300);
            Rf3Result r;
            r.frequency = f;
            r.space = s.su.space;
            r.unknowns = N;
            r.reduced = true;
            r.residual = res;
            r.warnings << c.warnings;
            resultOf(noFields, c, f, X, &r);
            out[std::size_t(k)] = std::move(r);
            reducedY[std::size_t(k)] = std::move(Y);
            if (res > worstResidual) {
                worstResidual = res;
                worst = k;
            }
        }
        if (worst < 0 || worstResidual <= tol) break;
        if (log) *log << tr("Sweep: the largest residual %1 at %2 - solved exactly there").arg(worstResidual, 0, 'g', 3).arg(formatQuantity(frequencies[std::size_t(worst)], Dim::of(0, 0, -1)));
        if (!solveAt(worst)) return out;
    }
    // The reduced ones' fields, each as it is handed over.
    for (int k = 0; k < F; ++k) {
        if (handed[std::size_t(k)]) continue;
        if (settings.fieldsKept != 0 && reducedY[std::size_t(k)].size() > 0) {
            Rf3Result r = out[std::size_t(k)];
            r.fields.clear();
            r.fed.clear();
            const Eigen::MatrixXcd X = V * reducedY[std::size_t(k)];
            resultOf(settings, cols[std::size_t(k)], frequencies[std::size_t(k)], X, &r);
            out[std::size_t(k)] = std::move(r);
        }
        reducedY[std::size_t(k)] = Eigen::MatrixXcd();
        hand(k);
    }
    if (log)
        *log << tr("Fast sweep: %1 frequencies, %2 solved exactly, the rest on a basis of %3 columns, their largest residual %4 (tolerance %5); %6 s")
                    .arg(F)
                    .arg(solved)
                    .arg(V.cols())
                    .arg(worstResidual, 0, 'g', 3)
                    .arg(tol, 0, 'g', 3)
                    .arg(timer.elapsed() / 1000.0, 0, 'f', 2);
    return out;
}

Estimate3 estimateRf3(std::shared_ptr<const Mesh3> mesh, int order)
{
    return estimateWave3(mesh, order);
}

bool readRf3Settings(const Model& model, const Node& physics, const Topology3& topology, const ParameterScope& parameters, Rf3Settings* out,
                     QString* error)
{
    QStringList problems;
    Rf3Settings& st = *out;
    st = Rf3Settings();
    st.order = physics.text(QStringLiteral("order")) == QLatin1String("1") ? 1 : 2;
    auto number = [&](const Node& n, const QString& key, double fallback, const Dim& dim, const QString& what) {
        const QString text = n.text(key).trimmed();
        if (text.isEmpty()) return fallback;
        QString err;
        const std::optional<double> v = evaluateConstant(text, parameters.scope, dim, &err);
        if (!v || !std::isfinite(*v)) {
            problems << tr("%1: %2 is a number, not %3").arg(n.name(), what, text);
            return std::numeric_limits<double>::quiet_NaN();
        }
        return *v;
    };
    st.portResolution = number(physics, QStringLiteral("portresolution"), 20, Dim(), tr("its waveguide ports' elements per wavelength"));
    if (!(st.portResolution >= 4)) problems << tr("%1: its waveguide ports' elements per wavelength four at least").arg(physics.name());
    st.portAcross = physics.props.contains(QStringLiteral("portacross")) ? physics.integer(QStringLiteral("portacross")) : 12;
    if (st.portAcross < 2 || st.portAcross > 100) problems << tr("%1: its waveguide ports' elements across each rectangle 2 to 100").arg(physics.name());
    st.fastSweep = physics.text(QStringLiteral("sweep")) != QLatin1String("exact");
    if (st.fastSweep) {
        st.sweepTolerance = number(physics, QStringLiteral("sweeptolerance"), 1e-4, Dim(), tr("its sweep's tolerance"));
        if (!(st.sweepTolerance > 0 && st.sweepTolerance < 1)) problems << tr("%1: its sweep's tolerance a number between 0 and 1 (1e-4)").arg(physics.name());
    }
    const QString t = physics.type + QLatin1Char('/');
    auto faces = [&](const Node& c) {
        QString why;
        const QVector<int> picked = resolveSelection3(topology, model, Level::Boundary, c.selection(), &why);
        if (!why.isEmpty()) problems << tr("%1: %2").arg(c.name(), why);
        return std::vector<int>(picked.begin(), picked.end());
    };
    // (A boundary's condition the last feature's that has it - a port's
    // whatever comes after.)
    auto takeFrom = [](std::vector<int>& list, const std::vector<int>& faces) {
        list.erase(std::remove_if(list.begin(), list.end(), [&](int f) { return std::find(faces.begin(), faces.end(), f) != faces.end(); }), list.end());
    };
    auto takeEverywhere = [&](const std::vector<int>& f) {
        takeFrom(st.pecFaces, f);
        takeFrom(st.pmcFaces, f);
        takeFrom(st.scatteringFaces, f);
        for (Rf3Impedance& im : st.impedances) takeFrom(im.faces, f);
    };
    std::set<int> pmls, metals;
    double reflection = 0;
    QSet<QString> names;
    for (const Node& c : physics.children) {
        if (!c.enabled) continue;
        if (c.type == t + QLatin1String("pec")) {
            const std::vector<int> f = faces(c);
            takeEverywhere(f);
            st.pecFaces.insert(st.pecFaces.end(), f.begin(), f.end());
        } else if (c.type == t + QLatin1String("pmc")) {
            const std::vector<int> f = faces(c);
            takeEverywhere(f);
            st.pmcFaces.insert(st.pmcFaces.end(), f.begin(), f.end());
        } else if (c.type == t + QLatin1String("scattering")) {
            const std::vector<int> f = faces(c);
            takeEverywhere(f);
            st.scatteringFaces.insert(st.scatteringFaces.end(), f.begin(), f.end());
        } else if (c.type == t + QLatin1String("impedance")) {
            Rf3Impedance im;
            im.name = c.name();
            im.faces = faces(c);
            takeEverywhere(im.faces);
            im.sigma = number(c, QStringLiteral("sigma"), 5.8e7, Dim::of(-3, -1, 3, 2), tr("its conductivity"));
            im.mur = number(c, QStringLiteral("mur"), 1, Dim(), tr("its relative permeability"));
            if (!(im.sigma > 0)) problems << tr("%1: its conductivity more than nought").arg(c.name());
            if (!(im.mur > 0)) problems << tr("%1: its relative permeability more than nought").arg(c.name());
            st.impedances.push_back(im);
        } else if (c.type == t + QLatin1String("metal")) {
            QString why;
            for (int d : resolveSelection3(topology, model, Level::Domain, c.selection(), &why)) metals.insert(d);
            if (!why.isEmpty()) problems << tr("%1: %2").arg(c.name(), why);
        } else if (c.type == t + QLatin1String("pml")) {
            QString why;
            const QVector<int> picked = resolveSelection3(topology, model, Level::Domain, c.selection(), &why);
            if (!why.isEmpty()) problems << tr("%1: %2").arg(c.name(), why);
            if (picked.isEmpty()) problems << tr("%1 has no domain").arg(c.name());
            for (int d : picked) pmls.insert(d);
            const double R = number(c, QStringLiteral("reflection"), 1e-6, Dim(), tr("its reflection"));
            if (!(R > 0 && R < 1)) problems << tr("%1: its reflection is a number between 0 and 1 (1e-6)").arg(c.name());
            else reflection = std::max(reflection, R);
        } else if (c.type == t + QLatin1String("lumpedport") || c.type == t + QLatin1String("lumpedelement")) {
            Rf3Lumped lp;
            lp.port = c.type == t + QLatin1String("lumpedport");
            lp.name = lp.port ? c.text(QStringLiteral("name")).trimmed() : c.name();
            if (lp.port) {
                if (lp.name.isEmpty()) problems << tr("%1: a port without a name").arg(c.name());
                if (names.contains(lp.name)) problems << tr("two ports named %1: each its own").arg(lp.name);
                names.insert(lp.name);
            }
            lp.faces = faces(c);
            if (lp.faces.empty()) problems << tr("%1 is on no face: select the gap it bridges").arg(lp.port ? tr("port %1").arg(lp.name) : c.name());
            const QString dir = c.text(QStringLiteral("direction"));
            if (dir.size() == 2 && (dir[0] == QLatin1Char('+') || dir[0] == QLatin1Char('-')) && QStringLiteral("xyz").contains(dir[1])) {
                lp.sign = dir[0] == QLatin1Char('-') ? -1 : 1;
                lp.axis = int(QStringLiteral("xyz").indexOf(dir[1]));
            }
            if (lp.port) {
                lp.z0 = number(c, QStringLiteral("z0"), 50, Dim::resistance(), tr("its reference impedance"));
                if (!(lp.z0 > 0)) problems << tr("port %1: its reference impedance more than nought").arg(lp.name);
                lp.excite = c.flag(QStringLiteral("excite"));
            } else {
                lp.parallel = c.text(QStringLiteral("kind")) == QLatin1String("parallel");
                lp.R = number(c, QStringLiteral("R"), lp.parallel ? 0 : 50, Dim::resistance(), tr("its resistance"));
                lp.L = number(c, QStringLiteral("L"), 0, Dim::of(2, 1, -2, -2), tr("its inductance"));
                lp.C = number(c, QStringLiteral("C"), 0, Dim::capacitance(), tr("its capacitance"));
                if (lp.R < 0 || lp.L < 0 || lp.C < 0) problems << tr("%1: R, L and C nought or more").arg(c.name());
                if (lp.parallel && !(lp.R > 0) && !(lp.L > 0) && !(lp.C > 0)) problems << tr("%1: in parallel, give R, L or C").arg(c.name());
                if (!lp.parallel && !(lp.R > 0) && !(lp.L > 0) && !(lp.C > 0)) problems << tr("%1: in series, nought ohms is a short - give R, L or C").arg(c.name());
            }
            takeEverywhere(lp.faces);
            st.lumped.push_back(lp);
        } else if (c.type == t + QLatin1String("port")) {
            Rf3WavePort p;
            p.name = c.text(QStringLiteral("name")).trimmed();
            if (p.name.isEmpty()) problems << tr("%1: a port without a name").arg(c.name());
            if (names.contains(p.name)) problems << tr("two ports named %1: each its own").arg(p.name);
            names.insert(p.name);
            p.faces = faces(c);
            if (p.faces.empty()) problems << tr("port %1 is on no face: select the end of its guide").arg(p.name);
            for (int f : p.faces)
                if (f >= 0 && f < int(topology.faces.size()) && !topology.faces[std::size_t(f)].exterior()) {
                    problems << tr("port %1: a face inside the structure - a waveguide port is on its outside, a guide's end").arg(p.name);
                    break;
                }
            p.modes.clear();
            for (const QString& m : c.text(QStringLiteral("modes")).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                const QString u = m.trimmed().toUpper();
                static const QRegularExpression re(QStringLiteral("^(TE|TM)\\d+$|^\\d+$"));
                if (!re.match(u).hasMatch()) problems << tr("port %1: a mode is a number from 1, or TE0, TM0..., not %2").arg(p.name, m.trimmed());
                else p.modes << u;
            }
            if (p.modes.isEmpty()) problems << tr("port %1 takes no mode").arg(p.name);
            p.absorbed = std::clamp(c.integer(QStringLiteral("absorbed")), 1, 100);
            if (p.absorbed < int(p.modes.size())) p.absorbed = int(p.modes.size());
            p.excite = c.flag(QStringLiteral("excite"));
            takeEverywhere(p.faces);
            st.wavePorts.push_back(p);
        }
    }
    // (Ports take their faces whatever comes after them.)
    for (const Rf3Lumped& lp : st.lumped) takeEverywhere(lp.faces);
    for (const Rf3WavePort& p : st.wavePorts) takeEverywhere(p.faces);
    st.pmlDomains.assign(pmls.begin(), pmls.end());
    st.metalDomains.assign(metals.begin(), metals.end());
    if (reflection > 0) st.pmlReflection = reflection;
    bool anyPort = !st.wavePorts.empty();
    for (const Rf3Lumped& lp : st.lumped) anyPort = anyPort || lp.port;
    if (!anyPort) problems << tr("%1 has no port (a Lumped Port or a Port)").arg(physics.name());
    if (!problems.isEmpty()) {
        *error = problems.join(QLatin1String("; "));
        return false;
    }
    return true;
}

} // namespace qucs_s::fem
