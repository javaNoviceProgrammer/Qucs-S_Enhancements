/*
 * fem3_wave.cpp - light through a 3D model's devices by the finite element
 *                 method (fem3_wave.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_wave.h"
#include "fem3_wave_setup.h"

#include "fem3_fe.h"
#include "fem3_geometry.h"
#include "fem_material_plot.h"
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
constexpr double C0 = 299792458.0;
constexpr double Mu0 = 1.25663706212e-6;
const cd J(0, 1);
const double NaN = std::numeric_limits<double>::quiet_NaN();

QString tr(const char* text)
{
    return QCoreApplication::translate("Wave3", text);
}

long long edgeKey(int a, int b)
{
    return (long long)std::min(a, b) * 2147483647LL + std::max(a, b);
}

/// Lagrange's polynomials in ζ of \a order (nodes 0, 1/2, 1 for order 2) and
/// their derivatives; E_z's one order lower (order 2: 1 - ζ and ζ).
void zFunctions(int order, double z, double L[3], double dL[3], double M[2])
{
    if (order == 1) {
        L[0] = 1 - z;
        L[1] = z;
        dL[0] = -1;
        dL[1] = 1;
        M[0] = 1;
    } else {
        L[0] = (1 - z) * (1 - 2 * z);
        L[1] = 4 * z * (1 - z);
        L[2] = z * (2 * z - 1);
        dL[0] = 4 * z - 3;
        dL[1] = 4 - 8 * z;
        dL[2] = 4 * z - 1;
        M[0] = 1 - z;
        M[1] = z;
    }
}

/// Gauss-Legendre's points and weights on [0, 1].
void gauss01(int n, std::vector<double>& x, std::vector<double>& w)
{
    static const double x2[] = {-0.5773502691896257, 0.5773502691896257}, w2[] = {1, 1};
    static const double x3[] = {-0.7745966692414834, 0, 0.7745966692414834}, w3[] = {0.5555555555555556, 0.8888888888888888, 0.5555555555555556};
    static const double x4[] = {-0.8611363115940526, -0.3399810435848563, 0.3399810435848563, 0.8611363115940526},
                        w4[] = {0.3478548451374538, 0.6521451548625461, 0.6521451548625461, 0.3478548451374538};
    const double* px = n <= 2 ? x2 : n == 3 ? x3 : x4;
    const double* pw = n <= 2 ? w2 : n == 3 ? w3 : w4;
    const int m = n <= 2 ? 2 : n == 3 ? 3 : 4;
    x.resize(std::size_t(m));
    w.resize(std::size_t(m));
    for (int i = 0; i < m; ++i) {
        x[std::size_t(i)] = 0.5 * (px[i] + 1);
        w[std::size_t(i)] = 0.5 * pw[i];
    }
}

} // namespace

// ------------------------------------------------------------- the space

EdgeSpace3::EdgeSpace3(std::shared_ptr<const Mesh3> mesh, int order) : a_mesh(std::move(mesh)), a_order(order == 1 ? 1 : 2)
{
    // (By band: each band's plan's spaces, and its degrees of freedom its own
    // - at an interface each band's apart, the finer's constrained.)
    const int NB = std::max(1, int(a_mesh->bands.size()));
    for (int b = 0; b < NB; ++b) {
        const std::shared_ptr<const Mesh> plan = a_mesh->bands.empty() ? a_mesh->plan : a_mesh->bands[std::size_t(b)].plan;
        a_nodesBy.push_back(std::make_shared<Space>(plan, a_order));
        a_edgesBy.push_back(std::make_shared<EdgeSpace>(plan, a_order));
    }
    a_nodes = a_nodesBy.front();
    a_edges = a_edgesBy.front();
    a_layers = std::max(0, int(a_mesh->heights.size()) - 1);
    a_levels = a_order == 1 ? a_layers + 1 : 2 * a_layers + 1;
    a_across.resize(std::size_t(NB));
    a_along.resize(std::size_t(NB));
    a_middle.resize(std::size_t(NB));
    if (a_order == 2)
        for (int b = 0; b < NB; ++b) {
            const Mesh& plan = planMesh(b);
            for (int t = 0; t < int(plan.triangles.size()); ++t) {
                const int* nd = a_nodesBy[std::size_t(b)]->dofs(t);
                for (int l = 0; l < 3; ++l) {
                    const int p = plan.triangles[std::size_t(t)][std::size_t(l)], q = plan.triangles[std::size_t(t)][std::size_t((l + 1) % 3)];
                    a_middle[std::size_t(b)][(unsigned long long)edgeKey(p, q)] = nd[3 + l];
                }
            }
        }
    const int nk = a_order + 1, mc = a_order;
    const int per = perElement();
    a_dofs.assign(std::size_t(elements()) * std::size_t(per), -1);
    for (int e = 0; e < elements(); ++e) {
        const int b = bandOf(e), t = a_mesh->prismTriangle[std::size_t(e)], j = a_mesh->prismLayer[std::size_t(e)];
        const EdgeSpace& edges = *a_edgesBy[std::size_t(b)];
        const Space& nodes = *a_nodesBy[std::size_t(b)];
        const int pe = edges.perElement(), pn = nodes.perElement();
        const int* ed = edges.dofs(t);
        const int* nd = nodes.dofs(t);
        int* out = &a_dofs[std::size_t(e) * std::size_t(per)];
        auto& across = a_across[std::size_t(b)];
        auto& along = a_along[std::size_t(b)];
        for (int k = 0; k < nk; ++k)
            for (int i = 0; i < pe; ++i) {
                const long long key = (long long)ed[i] * a_levels + levelOf(j, k);
                auto it = across.find(key);
                if (it == across.end()) {
                    it = across.emplace(key, a_size++).first;
                    a_dofBand.push_back(b);
                }
                out[k * pe + i] = it->second;
            }
        for (int m = 0; m < mc; ++m)
            for (int n = 0; n < pn; ++n) {
                const long long key = ((long long)nd[n] * a_layers + j) * 2 + m;
                auto it = along.find(key);
                if (it == along.end()) {
                    it = along.emplace(key, a_size++).first;
                    a_dofBand.push_back(b);
                }
                out[pe * nk + m * pn + n] = it->second;
            }
    }
}

int EdgeSpace3::bandOf(int e) const
{
    return a_mesh->prismBand.empty() ? 0 : a_mesh->prismBand[std::size_t(e)];
}

const Mesh& EdgeSpace3::planMesh(int band) const
{
    return a_mesh->bands.empty() ? *a_mesh->plan : *a_mesh->bands[std::size_t(band)].plan;
}

int EdgeSpace3::acrossDof(int band, int planEdgeDof, int level) const
{
    if (band < 0 || band >= int(a_across.size())) return -1;
    auto it = a_across[std::size_t(band)].find((long long)planEdgeDof * a_levels + level);
    return it == a_across[std::size_t(band)].end() ? -1 : it->second;
}

void EdgeSpace3::basis(int e, double xi, double eta, double zeta, Basis& b) const
{
    const int band = bandOf(e), t = a_mesh->prismTriangle[std::size_t(e)], j = a_mesh->prismLayer[std::size_t(e)];
    const AffineMap am = affineMap(*a_nodesBy[std::size_t(band)], t);
    EdgeSpace::Basis eb;
    a_edgesBy[std::size_t(band)]->basis(t, am, xi, eta, eb);
    Shape sh;
    shapeAt(a_order, xi, eta, sh);
    const double z0 = z(j), h = z(j + 1) - z0;
    double L[3], dL[3], M[2];
    zFunctions(a_order, zeta, L, dL, M);
    const int pe = eb.count, nk = a_order + 1, mc = a_order;
    b.count = perElement();
    b.det = std::abs(am.det) * h;
    const QPointF p = am.at(xi, eta);
    b.x = Vec3{p.x(), p.y(), z0 + zeta * h};
    for (int k = 0; k < nk; ++k)
        for (int i = 0; i < pe; ++i) {
            const int a = k * pe + i;
            b.v[a][0] = eb.vx[i] * L[k];
            b.v[a][1] = eb.vy[i] * L[k];
            b.v[a][2] = 0;
            b.c[a][0] = -dL[k] / h * eb.vy[i];
            b.c[a][1] = dL[k] / h * eb.vx[i];
            b.c[a][2] = L[k] * eb.curl[i];
        }
    for (int m = 0; m < mc; ++m)
        for (int n = 0; n < sh.count; ++n) {
            const int a = pe * nk + m * sh.count + n;
            const double gx = sh.dxi[n] * am.grad[1][0] + sh.deta[n] * am.grad[2][0];
            const double gy = sh.dxi[n] * am.grad[1][1] + sh.deta[n] * am.grad[2][1];
            b.v[a][0] = 0;
            b.v[a][1] = 0;
            b.v[a][2] = sh.n[n] * M[m];
            b.c[a][0] = M[m] * gy;
            b.c[a][1] = -M[m] * gx;
            b.c[a][2] = 0;
        }
}

std::vector<int> EdgeSpace3::floorDofs(int t, int height) const
{
    return floorDofs(0, t, height);
}

std::vector<int> EdgeSpace3::floorDofs(int band, int t, int height) const
{
    std::vector<int> out;
    const EdgeSpace& edges = *a_edgesBy[std::size_t(band)];
    const int* ed = edges.dofs(t);
    for (int i = 0; i < edges.perElement(); ++i) {
        const int d = acrossDof(band, ed[i], levelOf(height, 0));
        if (d >= 0) out.push_back(d);
    }
    return out;
}

std::vector<int> EdgeSpace3::wallDofs(int a, int b, int layer) const
{
    return wallDofs(0, a, b, layer);
}

std::vector<int> EdgeSpace3::wallDofs(int band, int a, int b, int layer) const
{
    std::vector<int> out;
    for (int g : a_edgesBy[std::size_t(band)]->edgeDofs(a, b))
        for (int k = 0; k <= a_order; ++k) {
            const int d = acrossDof(band, g, levelOf(layer, k));
            if (d >= 0) out.push_back(d);
        }
    std::vector<int> nodes{a, b};
    if (a_order == 2) {
        auto mid = a_middle[std::size_t(band)].find((unsigned long long)edgeKey(a, b));
        if (mid != a_middle[std::size_t(band)].end()) nodes.push_back(mid->second);
    }
    for (int n : nodes)
        for (int m = 0; m < a_order; ++m) {
            auto it = a_along[std::size_t(band)].find(((long long)n * a_layers + layer) * 2 + m);
            if (it != a_along[std::size_t(band)].end()) out.push_back(it->second);
        }
    return out;
}

// ------------------------------------------------------------ materials

cd relativePermittivity(const Node& material, double lambda, const Scope& scope)
{
    MaterialSweep sw;
    sw.variable = QStringLiteral("lambda");
    sw.from = sw.to = lambda;
    sw.points = 1;
    sw.lambda = lambda;
    const MaterialCurves c = materialCurves(material, {QStringLiteral("n"), QStringLiteral("kappa"), QStringLiteral("epsilonr")}, sw, scope);
    double n = NAN, k = 0, er = NAN;
    for (const MaterialCurve& curve : c.curves) {
        if (curve.values.empty() || curve.axis > 0) continue;
        const double v = curve.values.front();
        if (!std::isfinite(v)) continue;
        if (curve.key == QLatin1String("n")) n = v;
        else if (curve.key == QLatin1String("kappa")) k = v;
        else if (curve.key == QLatin1String("epsilonr")) er = v;
    }
    if (std::isfinite(n) && n > 0) return cd(n, -std::max(0.0, k)) * cd(n, -std::max(0.0, k));
    if (std::isfinite(er) && er > 0) return er;
    return 1.0;
}

// ------------------------------------------------------- what is shared

namespace wave3 {

void Setup::sigma(int domain, const Vec3& x, double out[3]) const
{
    out[0] = out[1] = out[2] = 0;
    auto it = pmlBox.find(domain);
    if (it == pmlBox.end()) return;
    const double c[3] = {x.x, x.y, x.z};
    const double n = pmlIndex;
    for (int a = 0; a < 3; ++a) {
        const double lo = inner[2 * a], hi = inner[2 * a + 1];
        double depth = 0, xi = 0;
        if (c[a] > hi && it->second[std::size_t(2 * a + 1)] > hi) {
            depth = it->second[std::size_t(2 * a + 1)] - hi;
            xi = (c[a] - hi) / depth;
        } else if (c[a] < lo && it->second[std::size_t(2 * a)] < lo) {
            depth = lo - it->second[std::size_t(2 * a)];
            xi = (lo - c[a]) / depth;
        } else
            continue;
        xi = std::clamp(xi, 0.0, 1.0);
        out[a] = 1.5 * logR * xi * xi / (n * depth);
    }
}

int Setup::prism(int t, int j) const
{
    if (t < 0 || j < 0 || j >= layers) return -1;
    auto it = prismAt.find((long long)t * layers + j);
    return it == prismAt.end() ? -1 : it->second;
}

void portPlane(const Setup& su, Port& ps)
{
    const Mesh3& m3 = *su.mesh;
    const Mesh& plan = *m3.plan;
    std::vector<char> on(std::size_t(su.N), 0);
    std::set<int> wall;
    for (const Port::Quad& q : ps.quads)
        for (int d : su.space->wallDofs(q.a, q.b, q.layer))
            if (!su.fixed[std::size_t(d)]) wall.insert(d);
    ps.wall.assign(wall.begin(), wall.end());
    ps.side.clear();
    for (int d : ps.wall) on[std::size_t(d)] = 1;
    const int per = su.space->perElement();
    for (int e = 0; e < su.space->elements(); ++e) {
        const int* dofs = su.space->dofs(e);
        bool holds = false;
        for (int k = 0; k < per && !holds; ++k) holds = on[std::size_t(dofs[k])] != 0;
        if (!holds) continue;
        const auto& tv = plan.triangles[std::size_t(m3.prismTriangle[std::size_t(e)])];
        const QPointF c = (plan.nodes[std::size_t(tv[0])] + plan.nodes[std::size_t(tv[1])] + plan.nodes[std::size_t(tv[2])]) / 3.0 - ps.origin;
        if (c.x() * ps.s.x() + c.y() * ps.s.y() > 0) ps.side.push_back(e);
    }
}

void indexPrisms(Setup& su)
{
    const Mesh3& m3 = *su.mesh;
    const Mesh& plan = *m3.plan;
    su.layers = int(m3.heights.size()) - 1;
    su.prismAt.clear();
    su.trianglesOf.clear();
    for (std::size_t e = 0; e < m3.prisms.size(); ++e) su.prismAt[(long long)m3.prismTriangle[e] * su.layers + m3.prismLayer[e]] = int(e);
    for (int t = 0; t < int(plan.triangles.size()); ++t)
        for (int l = 0; l < 3; ++l)
            su.trianglesOf[edgeKey(plan.triangles[std::size_t(t)][std::size_t(l)], plan.triangles[std::size_t(t)][std::size_t((l + 1) % 3)])].push_back(t);
}

bool portOnMesh(const Topology3& topology, Setup& su, const Wave3Port& wp, bool throughPmls, Port* out, QString* error)
{
    const Mesh3& m3 = *su.mesh;
    const Mesh& plan = *m3.plan;
    Port& ps = *out;
    ps = Port();
    std::set<int> mine;
    int dropped = 0, inside = 0, outside = 0;
    for (int f : wp.faces) {
        if (f < 0 || f >= int(topology.faces.size())) continue;
        const Topology3::Face& tf = topology.faces[std::size_t(f)];
        const bool backPml = su.pml.count(tf.back) != 0, frontPml = su.pml.count(tf.front) != 0;
        if (!tf.exterior()) {
            if (backPml && frontPml) {
                ++dropped;
                continue;
            }
            if (!backPml && !frontPml) {
                *error = tr("port %1: a face inside the device - a port is on the geometry's outside, or inside it with a PML behind it")
                             .arg(wp.name);
                return false;
            }
            ++inside;
        } else {
            if (!throughPmls && (backPml || frontPml)) {
                ++dropped;
                continue;
            }
            ++outside;
        }
        mine.insert(f);
    }
    if (inside && outside) {
        *error = tr("port %1: some of its faces on the outside, some inside with a PML behind them - one or the other").arg(wp.name);
        return false;
    }
    ps.backed = inside > 0;
    if (dropped)
        su.log << (ps.backed ? tr("Port %1: %2 of its faces between PMLs left out").arg(wp.name).arg(dropped)
                             : tr("Port %1: %2 of its faces on a PML left out (metal behind the PML there)").arg(wp.name).arg(dropped));
    su.portFaces.insert(mine.begin(), mine.end());
    double nx = 0, ny = 0;
    for (const Mesh3::Face& f : m3.faces) {
        if (!mine.count(f.face)) continue;
        if (!f.quad) {
            *error = tr("port %1: a port is a wall - a vertical face -, not a floor").arg(wp.name);
            return false;
        }
        const Mesh::Edge& pe = plan.edges[std::size_t(f.plan)];
        Port::Quad q;
        q.a = pe.a;
        q.b = pe.b;
        q.layer = f.height;
        // (The prism on the device's side: the one not in a PML.)
        for (int t : su.trianglesOf[edgeKey(pe.a, pe.b)]) {
            const int p = su.prism(t, f.height);
            if (p >= 0 && !su.pml.count(m3.domain[std::size_t(p)])) q.prism = p;
            else if (p >= 0 && q.prism < 0 && !ps.backed) q.prism = p;
        }
        if (q.prism < 0) continue;
        // (Outward: from the prism inside toward the face.)
        const QPointF A = plan.nodes[std::size_t(pe.a)], B = plan.nodes[std::size_t(pe.b)];
        QPointF n(B.y() - A.y(), -(B.x() - A.x()));
        const auto& tv = plan.triangles[std::size_t(m3.prismTriangle[std::size_t(q.prism)])];
        const QPointF c = (plan.nodes[std::size_t(tv[0])] + plan.nodes[std::size_t(tv[1])] + plan.nodes[std::size_t(tv[2])]) / 3.0;
        if ((A.x() - c.x()) * n.x() + (A.y() - c.y()) * n.y() < 0) n = -n;
        const double len = std::hypot(n.x(), n.y());
        nx += n.x() / len;
        ny += n.y() / len;
        if (ps.quads.empty()) ps.origin = A;
        ps.quads.push_back(q);
    }
    if (ps.quads.empty()) {
        *error = tr("port %1 is on no face of the mesh").arg(wp.name);
        return false;
    }
    const double nl = std::hypot(nx, ny);
    ps.s = QPointF(-nx / nl, -ny / nl);
    ps.across = QPointF(-ps.s.y(), ps.s.x());
    double u0 = 1e300, u1 = -1e300, z0 = 1e300, z1 = -1e300, off = 0;
    for (const Port::Quad& q : ps.quads)
        for (int node : {q.a, q.b}) {
            const QPointF d = plan.nodes[std::size_t(node)] - ps.origin;
            const double u = d.x() * ps.across.x() + d.y() * ps.across.y();
            off = std::max(off, std::abs(d.x() * ps.s.x() + d.y() * ps.s.y()));
            u0 = std::min(u0, u);
            u1 = std::max(u1, u);
            z0 = std::min(z0, m3.heights[std::size_t(q.layer)]);
            z1 = std::max(z1, m3.heights[std::size_t(q.layer) + 1]);
        }
    if (off > 1e-6 * std::max(1.0, u1 - u0)) {
        *error = tr("port %1: its faces are not in one plane").arg(wp.name);
        return false;
    }
    QString why;
    const double inward = 1e-6 * std::max(u1 - u0, z1 - z0);
    ps.cut = cutAcross(topology, ps.origin + ps.s * inward, ps.across, u0, u1, z0, z1, &why);
    if (!why.isEmpty()) {
        *error = tr("port %1: %2").arg(wp.name, why);
        return false;
    }
    return true;
}

bool setUp(const Model& model, const ParameterScope& parameters, const Topology3& topology, std::shared_ptr<const Mesh3> mesh,
           const Wave3Settings& settings, double lambda, Setup* out, QString* error)
{
    Setup& su = *out;
    su = Setup();
    if (!mesh || mesh->prisms.empty()) {
        *error = tr("there is no mesh");
        return false;
    }
    su.mesh = mesh;
    const Mesh3& m3 = *mesh;
    const Mesh& plan = *m3.plan;
    const double us = m3.unitScale;
    su.layers = int(m3.heights.size()) - 1;
    su.space = std::make_shared<EdgeSpace3>(mesh, settings.order);
    su.N = su.space->size();
    // Each domain's material: the last enabled one that has it.
    su.material.assign(topology.domains.size(), nullptr);
    for (const Node& mat : model.materials().children) {
        if (!mat.enabled || mat.type != QLatin1String("material")) continue;
        QString why;
        for (int d : resolveSelection3(topology, model, Level::Domain, mat.selection(), &why))
            if (d >= 0 && d < int(su.material.size())) su.material[std::size_t(d)] = &mat;
    }
    su.eps.assign(topology.domains.size(), 1.0);
    for (std::size_t d = 0; d < su.material.size(); ++d)
        if (su.material[d]) su.eps[d] = relativePermittivity(*su.material[d], lambda, parameters.scope);
    for (std::size_t e = 0; e < m3.prisms.size(); ++e) {
        const int d = m3.domain[e];
        if (d < 0 || d >= int(su.material.size()) || !su.material[std::size_t(d)]) {
            *error = tr("a domain has no material (domain %1)").arg(d + 1);
            return false;
        }
    }
    // The mesh against the wavelength in each material: its longest edge a
    // quarter of λ0/n or less for order 2 (a junction's |S21|² 0.8999 with
    // silicon's at a fifth, 0.8995 at an eighth; 0.914 at a half), a tenth
    // for order 1.
    {
        std::vector<double> longest(topology.domains.size(), 0.0);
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
            if (d >= 0 && d < int(longest.size())) longest[std::size_t(d)] = std::max(longest[std::size_t(d)], h * us);
        }
        const double per = settings.order == 2 ? 4 : 10;
        double worst = 0;
        int at = -1;
        for (std::size_t d = 0; d < longest.size(); ++d) {
            const double n = std::sqrt(std::max(1.0, su.eps[d].real()));
            const double ratio = longest[d] * n * per / lambda;
            if (ratio > worst) {
                worst = ratio;
                at = int(d);
            }
        }
        if (worst > 1 && at >= 0)
            su.warnings << tr("the mesh is coarse for the wavelength: domain %1's elements reach %2 against λ0/n/%3 = %4 - the S-parameters "
                              "want a finer one there (a size per domain)")
                               .arg(at + 1)
                               .arg(formatQuantity(longest[std::size_t(at)], Dim::length()))
                               .arg(per)
                               .arg(formatQuantity(lambda / std::sqrt(std::max(1.0, su.eps[std::size_t(at)].real())) / per, Dim::length()));
    }
    // The PMLs: stretched outward from the box of the rest, by axis, as far as
    // each PML domain reaches past it.
    su.pml = std::set<int>(settings.pmlDomains.begin(), settings.pmlDomains.end());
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
    su.logR = std::log(1 / std::max(settings.pmlReflection, 1e-300));
    // (One index for every PML's stretching - the lowest of their materials',
    // a cladding's: σ the same across a layer, as a stretching of a
    // coordinate is. Each domain's own index made σ jump across a layer
    // where a core goes on into it: a little reflection in the frequency
    // domain, a mode growing without end in the time domain.)
    su.pmlIndex = 0;
    for (int d : su.pml)
        if (d >= 0 && d < int(su.eps.size())) {
            const double n = std::sqrt(std::max(1.0, su.eps[std::size_t(d)].real()));
            su.pmlIndex = su.pmlIndex > 0 ? std::min(su.pmlIndex, n) : n;
        }
    if (!(su.pmlIndex > 0)) su.pmlIndex = 1;
    // Prisms by plan triangle and layer; triangles by plan edge.
    indexPrisms(su);
    auto& trianglesOf = su.trianglesOf;
    // The ports: their faces, their planes, their cuts.
    // (A port on the outside: its faces on a PML left out - metal behind the
    // PML there, its modes those of the window inside -, unless the ports go
    // through them: the same S of a wire, its modes a thirtieth of the time,
    // the PML's own crowding a cut's about the index searched. A port inside,
    // a PML behind it: its faces between the device and that PML, those
    // between PMLs left out.)
    su.ports.resize(settings.ports.size());
    for (std::size_t pi = 0; pi < settings.ports.size(); ++pi)
        if (!portOnMesh(topology, su, settings.ports[pi], settings.portsThroughPmls, &su.ports[pi], error)) return false;
    if (su.ports.empty()) {
        *error = tr("there is no port");
        return false;
    }
    // Metal on every outer face but the ports': tangential E nought there.
    su.fixed.assign(std::size_t(su.N), 0);
    for (const Mesh3::Face& f : m3.faces) {
        if (su.portFaces.count(f.face)) continue;
        if (!f.quad) {
            const int below = su.prism(f.plan, f.height - 1), above = su.prism(f.plan, f.height);
            if ((below >= 0) == (above >= 0)) continue;
            for (int d : su.space->floorDofs(f.plan, f.height)) su.fixed[std::size_t(d)] = 1;
        } else {
            const Mesh::Edge& pe = plan.edges[std::size_t(f.plan)];
            int sides = 0;
            for (int t : trianglesOf[edgeKey(pe.a, pe.b)]) sides += su.prism(t, f.height) >= 0 ? 1 : 0;
            if (sides != 1) continue;
            for (int d : su.space->wallDofs(pe.a, pe.b, f.height)) su.fixed[std::size_t(d)] = 1;
        }
    }
    // Each port's plane: its degrees of freedom there, the prisms on the
    // device's side holding any.
    for (Port& ps : su.ports) portPlane(su, ps);
    return true;
}

EmeModes portModes(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, const Setup& setup,
                   const Wave3Settings& settings, int index, double frequency, int count, QString* why)
{
    const Port& ps = setup.ports[std::size_t(index)];
    EmeSettings st;
    st.modes = std::max(1, count);
    st.resolution = settings.portResolution;
    st.meshWavelength = settings.portMeshWavelength;
    st.order = settings.order;
    st.sides = st.floors = QStringLiteral("pec");
    if (settings.portsThroughPmls && !ps.backed) st.pmlDomains = settings.pmlDomains;
    st.metalDomains = settings.metalDomains;
    st.permittivity = settings.permittivity;
    st.across = std::max(1, settings.portAcross);
    st.pmlReflection = settings.pmlReflection;
    st.cancelled = settings.cancelled;
    EmeModes modes = solveSectionModes(model, parameters, topology, ps.cut, frequency, st, why);
    // (Signed as one frame sees every port - its lateral axis toward +y,
    // or +x where it lies along x -, so that a straight guide's modes
    // reach its far end as they left: S21 e^-jβL.)
    if (why->isEmpty() && modes.count() > 0) orientModes(modes, ps.across.y() < -1e-9 || (std::abs(ps.across.y()) <= 1e-9 && ps.across.x() < 0));
    return modes;
}

void elementMatrix(const Setup& setup, int e, double k0, const std::vector<cd>& eps, const PrismRule& rule, Eigen::MatrixXcd& Ke)
{
    const EdgeSpace3& space = *setup.space;
    const int per = space.perElement();
    const int d = setup.mesh->domain[std::size_t(e)];
    const cd er = eps[std::size_t(d)];
    const bool inPml = setup.pml.count(d) != 0;
    EdgeSpace3::Basis b;
    Ke.setZero(per, per);
    for (const auto& q : rule.points) {
        space.basis(e, q[0], q[1], q[2], b);
        cd epsT[3] = {er, er, er}, muInv[3] = {1.0, 1.0, 1.0};
        if (inPml) {
            double sg[3];
            setup.sigma(d, b.x, sg);
            const cd s[3] = {cd(1, -sg[0] / k0), cd(1, -sg[1] / k0), cd(1, -sg[2] / k0)};
            const cd L[3] = {s[1] * s[2] / s[0], s[0] * s[2] / s[1], s[0] * s[1] / s[2]};
            for (int a = 0; a < 3; ++a) {
                epsT[a] = er * L[a];
                muInv[a] = 1.0 / L[a];
            }
        }
        const double w = q[3] * b.det;
        for (int i = 0; i < per; ++i)
            for (int k = 0; k <= i; ++k) {
                cd v = 0;
                for (int a = 0; a < 3; ++a) v += b.c[i][a] * muInv[a] * b.c[k][a] - k0 * k0 * b.v[i][a] * epsT[a] * b.v[k][a];
                Ke(i, k) += w * v;
            }
    }
}

void portColumns(const Setup& setup, const Port& ps, const EmeModes& modes, int order, double k0, const std::vector<cd>& eps, std::vector<Column>* u,
                 std::vector<Column>* v)
{
    const Mesh3& m3 = *setup.mesh;
    const Mesh& plan = *m3.plan;
    const double us = m3.unitScale;
    const EdgeSpace3& space = *setup.space;
    const int per = space.perElement();
    const int M = modes.count();
    std::vector<std::unordered_map<int, cd>> cu(static_cast<std::size_t>(M));
    // (The monitor's: the plane's degrees of freedom numbered; its mass and
    // each mode's e projected on it.)
    std::unordered_map<int, int> local;
    for (std::size_t i = 0; i < ps.wall.size(); ++i) local[ps.wall[i]] = int(i);
    const int W = int(ps.wall.size());
    std::vector<Eigen::Triplet<double>> mass;
    Eigen::MatrixXcd g = Eigen::MatrixXcd::Zero(v ? W : 0, M);
    Locator loc(modes.solution->mesh());
    std::vector<double> gx, gw;
    gauss01(order + 2, gx, gw);
    EdgeSpace3::Basis b;
    Eigen::MatrixXcd F;
    const Vec3 s3{ps.s.x(), ps.s.y(), 0}, a3{ps.across.x(), ps.across.y(), 0};
    auto cross = [&](const cd x[3], cd out[3]) {   // ŝ × x
        out[0] = s3.y * x[2];
        out[1] = -s3.x * x[2];
        out[2] = s3.x * x[1] - s3.y * x[0];
    };
    for (const Port::Quad& q : ps.quads) {
        const int t = m3.prismTriangle[std::size_t(q.prism)];
        const AffineMap am = affineMap(space.planNodes(), t);
        const QPointF A = plan.nodes[std::size_t(q.a)], B = plan.nodes[std::size_t(q.b)];
        const double h = space.z(q.layer + 1) - space.z(q.layer), len = std::hypot(B.x() - A.x(), B.y() - A.y()) * us;
        const double det = (am.p1.x() - am.p0.x()) * (am.p2.y() - am.p0.y()) - (am.p2.x() - am.p0.x()) * (am.p1.y() - am.p0.y());
        const int* dofs = space.dofs(q.prism);
        int at[36];
        for (int i = 0; i < per; ++i) {
            auto it = local.find(dofs[i]);
            at[i] = it == local.end() ? -1 : it->second;
        }
        for (std::size_t it = 0; it < gx.size(); ++it)
            for (std::size_t iz = 0; iz < gx.size(); ++iz) {
                const QPointF P = (A + (B - A) * gx[it]) * us;   // m
                const double dx = P.x() - am.p0.x(), dy = P.y() - am.p0.y();
                const double xi = ((am.p2.y() - am.p0.y()) * dx - (am.p2.x() - am.p0.x()) * dy) / det;
                const double eta = (-(am.p1.y() - am.p0.y()) * dx + (am.p1.x() - am.p0.x()) * dy) / det;
                space.basis(q.prism, xi, eta, gx[iz], b);
                const double w = gw[it] * gw[iz] * len * h;
                // (ŝ × W: W's tangential part, turned.)
                double tw[36][3];
                for (int i = 0; i < per; ++i) {
                    tw[i][0] = s3.y * b.v[i][2];
                    tw[i][1] = -s3.x * b.v[i][2];
                    tw[i][2] = s3.x * b.v[i][1] - s3.y * b.v[i][0];
                }
                if (v)
                    for (int i = 0; i < per; ++i) {
                        if (at[i] < 0) continue;
                        for (int k = 0; k < per; ++k) {
                            if (at[k] < 0) continue;
                            const double val = w * (tw[i][0] * tw[k][0] + tw[i][1] * tw[k][1] + tw[i][2] * tw[k][2]);
                            if (val != 0) mass.emplace_back(at[i], at[k], val);
                        }
                    }
                const QPointF rel = A + (B - A) * gx[it] - ps.origin;
                const double uu = rel.x() * ps.across.x() + rel.y() * ps.across.y();
                const double vv = (b.x.z) / us;
                int tt = -1;
                double txi = 0, teta = 0;
                if (!loc.locate(QPointF(uu, vv), &tt, &txi, &teta)) continue;
                modes.fieldsAt(tt, txi, teta, F);
                for (int m = 0; m < M; ++m) {
                    // h in 3D, then ŝ × h.
                    const cd hm[3] = {F(3, m) * a3.x + F(5, m) * s3.x, F(3, m) * a3.y + F(5, m) * s3.y, F(4, m)};
                    cd sxh[3];
                    cross(hm, sxh);
                    for (int i = 0; i < per; ++i) {
                        if (setup.fixed[std::size_t(dofs[i])]) continue;
                        const cd val = w * (sxh[0] * b.v[i][0] + sxh[1] * b.v[i][1] + sxh[2] * b.v[i][2]);
                        if (val != cd(0)) cu[std::size_t(m)][dofs[i]] += val;
                    }
                    if (!v) continue;
                    const cd em[3] = {F(0, m) * a3.x + F(2, m) * s3.x, F(0, m) * a3.y + F(2, m) * s3.y, F(1, m)};
                    cd sxe[3];
                    cross(em, sxe);
                    for (int i = 0; i < per; ++i)
                        if (at[i] >= 0) g(at[i], m) += w * (sxe[0] * tw[i][0] + sxe[1] * tw[i][1] + sxe[2] * tw[i][2]);
                }
            }
    }
    u->assign(std::size_t(M), Column());
    for (int m = 0; m < M; ++m) {
        (*u)[std::size_t(m)].assign(cu[std::size_t(m)].begin(), cu[std::size_t(m)].end());
        std::sort((*u)[std::size_t(m)].begin(), (*u)[std::size_t(m)].end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    }
    if (!v) return;
    // W_m: e_m projected on the plane's functions; its residual on the
    // device's side, a column.
    Eigen::SparseMatrix<double> Mg(W, W);
    Mg.setFromTriplets(mass.begin(), mass.end());
    Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt(Mg);
    Eigen::MatrixXcd c(W, M);
    {
        const Eigen::MatrixXd re = ldlt.solve(Eigen::MatrixXd(g.real())), im = ldlt.solve(Eigen::MatrixXd(g.imag()));
        c.real() = re;
        c.imag() = im;
    }
    std::vector<std::unordered_map<int, cd>> cv(static_cast<std::size_t>(M));
    const PrismRule& rule = order == 1 ? prismRule(2, 2) : prismRule(4, 3);
    Eigen::MatrixXcd Ke;
    for (int e : ps.side) {
        elementMatrix(setup, e, k0, eps, rule, Ke);
        const int* dofs = space.dofs(e);
        for (int i = 0; i < per; ++i) {
            auto it = local.find(dofs[i]);
            if (it == local.end()) continue;
            for (int k = 0; k < per; ++k) {
                if (setup.fixed[std::size_t(dofs[k])]) continue;
                const cd a = k <= i ? Ke(i, k) : Ke(k, i);
                if (a == cd(0)) continue;
                for (int m = 0; m < M; ++m) cv[std::size_t(m)][dofs[k]] -= c(it->second, m) * a;
            }
        }
    }
    v->assign(std::size_t(M), Column());
    for (int m = 0; m < M; ++m) {
        (*v)[std::size_t(m)].assign(cv[std::size_t(m)].begin(), cv[std::size_t(m)].end());
        std::sort((*v)[std::size_t(m)].begin(), (*v)[std::size_t(m)].end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    }
}

void waveAmplitudes(const std::vector<Column>& u, const std::vector<Column>& v, const Eigen::VectorXcd& E, cd jomega, Eigen::VectorXcd* a,
                    Eigen::VectorXcd* b)
{
    const int M = int(u.size());
    a->resize(M);
    b->resize(M);
    for (int m = 0; m < M; ++m) {
        cd ue = 0, ve = 0;
        for (const auto& [dof, val] : u[std::size_t(m)]) ue += val * E(dof);
        for (const auto& [dof, val] : v[std::size_t(m)]) ve += val * E(dof);
        const cd P = -ue, Q = -ve / (jomega * Mu0);
        (*a)(m) = 0.5 * (P + Q);
        (*b)(m) = 0.5 * (P - Q);
    }
}

void scatteringOfAmplitudes(const Eigen::MatrixXcd& a, const Eigen::MatrixXcd& b, const std::vector<int>& index, const std::vector<int>& fed,
                            const std::vector<char>& carries, const std::vector<int>& rowPort, Wave3Result* r, Eigen::MatrixXcd* perFed)
{
    const int P = int(index.size()), F = int(fed.size());
    Eigen::MatrixXcd Aff(F, F);
    for (int i = 0; i < F; ++i)
        for (int j = 0; j < F; ++j) Aff(i, j) = a(index[std::size_t(fed[std::size_t(i)])], j);
    // (Each fed column's outgoing waves of a unit incident wave in its own
    // port mode and none in the other fed ones: B A⁻¹.)
    *perFed = Eigen::PartialPivLU<Eigen::MatrixXcd>(Aff).inverse();
    const Eigen::MatrixXcd Bunit = b * *perFed;
    r->S = Eigen::MatrixXcd::Zero(P, P);
    for (int j = 0; j < F; ++j)
        for (int i = 0; i < P; ++i) r->S(i, fed[std::size_t(j)]) = Bunit(index[std::size_t(i)], j);
    r->balance.assign(std::size_t(P), 0.0);
    r->back.assign(std::size_t(P), 0.0);
    for (int j = 0; j < F; ++j) {
        const int own = rowPort[std::size_t(index[std::size_t(fed[std::size_t(j)])])];
        double sum = 0, back = 0;
        for (int i = 0; i < int(carries.size()); ++i)
            if (carries[std::size_t(i)]) {
                sum += std::norm(Bunit(i, j));
                if (rowPort[std::size_t(i)] == own) back += std::norm(Bunit(i, j));
            }
        r->balance[std::size_t(fed[std::size_t(j)])] = sum;
        r->back[std::size_t(fed[std::size_t(j)])] = back;
    }
}

void atWavelength(Setup& su, const ParameterScope& parameters, double lambda)
{
    for (std::size_t d = 0; d < su.material.size() && d < su.eps.size(); ++d)
        if (su.material[d]) su.eps[d] = relativePermittivity(*su.material[d], lambda, parameters.scope);
    su.pmlIndex = 0;
    for (int d : su.pml)
        if (d >= 0 && d < int(su.eps.size())) {
            const double n = std::sqrt(std::max(1.0, su.eps[std::size_t(d)].real()));
            su.pmlIndex = su.pmlIndex > 0 ? std::min(su.pmlIndex, n) : n;
        }
    if (!(su.pmlIndex > 0)) su.pmlIndex = 1;
}

bool assembleElements(const Setup& su, const std::vector<int>& elements, const std::function<void(int, Eigen::MatrixXcd&)>& element, bool identity,
                      const std::function<bool()>& cancelled, Eigen::SparseMatrix<cd>* K)
{
    const EdgeSpace3& space = *su.space;
    const int per = space.perElement();
    const int N = su.N;
    const int E = elements.empty() ? space.elements() : int(elements.size());
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 32);
    std::vector<std::vector<Eigen::Triplet<cd>>> parts(static_cast<std::size_t>(threads));
    std::atomic<int> nextChunk{0};
    std::atomic<bool> stop{false};
    const int chunk = 256;
    const std::vector<char>& fixed = su.fixed;
    auto work = [&](int part) {
        Eigen::MatrixXcd Ke(per, per);
        auto& out = parts[std::size_t(part)];
        for (int c0 = nextChunk++ * chunk; c0 < E; c0 = nextChunk++ * chunk) {
            for (int i0 = c0; i0 < std::min(E, c0 + chunk); ++i0) {
                const int e = elements.empty() ? i0 : elements[std::size_t(i0)];
                element(e, Ke);
                const int* dofs = space.dofs(e);
                for (int i = 0; i < per; ++i) {
                    if (fixed[std::size_t(dofs[i])]) continue;
                    for (int k = 0; k < per; ++k) {
                        if (fixed[std::size_t(dofs[k])]) continue;
                        // (Kept though nought: the pattern the mesh's alone, not
                        // the wavelength's - an entry whose curl and mass cancel
                        // came out 0.0 at one wavelength and not the next, 31 of
                        // 31.8 million, and the LDLT's analysis, kept by its
                        // pattern for a sweep's next wavelength, was made again.)
                        out.emplace_back(dofs[i], dofs[k], k <= i ? Ke(i, k) : Ke(k, i));
                    }
                }
            }
            if (cancelled && cancelled()) {
                stop = true;
                return;
            }
        }
    };
    {
        std::vector<std::thread> pool;
        for (int t = 1; t < threads; ++t) pool.emplace_back(work, t);
        work(0);
        for (std::thread& t : pool) t.join();
    }
    if (stop) return false;
    std::size_t total = 0;
    for (const auto& p : parts) total += p.size();
    std::vector<Eigen::Triplet<cd>> all;
    all.reserve(total + (identity ? std::size_t(N) : 0));
    for (auto& p : parts) {
        all.insert(all.end(), p.begin(), p.end());
        std::vector<Eigen::Triplet<cd>>().swap(p);
    }
    if (identity)
        for (int i = 0; i < N; ++i)
            if (fixed[std::size_t(i)]) all.emplace_back(i, i, cd(1));
    K->resize(N, N);
    K->setFromTriplets(all.begin(), all.end());
    K->makeCompressed();
    return true;
}

bool portsAt(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, const Setup& su, const Wave3Settings& settings,
             double frequency, const std::vector<cd>& eps, std::vector<EmeModes> modes, PortsAt* out, QString* error)
{
    PortsAt& p = *out;
    p = PortsAt();
    p.frequency = frequency;
    const bool backed = !su.ports.empty() && su.ports.front().backed;
    const double k0 = 2 * M_PI * frequency / C0;
    const std::size_t ports = su.ports.size();
    p.modes = std::move(modes);
    p.taken.assign(ports, {});
    for (std::size_t pi = 0; pi < ports; ++pi) {
        const Wave3Port& wp = settings.ports[pi];
        if (p.modes[pi].count() < std::max(1, wp.absorbed))
            p.warnings << (backed ? tr("port %1 counts %2 modes, not the %3 asked: its cut's mode analysis found no more")
                                  : tr("port %1 absorbs %2 modes, not the %3 asked: its cut's mode analysis found no more"))
                              .arg(wp.name)
                              .arg(p.modes[pi].count())
                              .arg(std::max(1, wp.absorbed));
        for (const QString& l : wp.modes) {
            const int k = p.modes[pi].find(l);
            if (k < 0) {
                *error = tr("port %1 has no mode %2").arg(wp.name, l);
                return false;
            }
            p.taken[pi].push_back(k);
            Wave3Result::PortMode pm;
            pm.port = int(pi);
            pm.label = p.modes[pi].label(k);
            pm.neff = p.modes[pi].neff(k);
            pm.te = p.modes[pi].te[std::size_t(k)];
            p.portModes.push_back(pm);
        }
    }
    // Their columns on the ports' faces (and, a port with a PML behind it,
    // its monitor's).
    p.u.assign(ports, {});
    p.v.assign(ports, {});
    for (std::size_t pi = 0; pi < ports; ++pi) {
        p.firstColumn.push_back(p.count);
        p.count += p.modes[pi].count();
        portColumns(su, su.ports[pi], p.modes[pi], settings.order, k0, eps, &p.u[pi], backed ? &p.v[pi] : nullptr);
    }
    for (std::size_t pi = 0; pi < ports; ++pi)
        for (int k : p.taken[pi]) p.index.push_back(p.firstColumn[pi] + k);
    // What leaves by every port in every mode carrying power - propagating,
    // its loss a thousandth of its phase or less: its |S|² its power (W of
    // 1 W fed; near it where the guide is lossy) -, those taken or not.
    p.carries.assign(std::size_t(p.count), 0);
    p.rowPort.assign(std::size_t(p.count), 0);
    for (std::size_t pi = 0; pi < ports; ++pi)
        for (int k = 0; k < p.modes[pi].count(); ++k) {
            const cd b = p.modes[pi].beta[std::size_t(k)];
            p.carries[std::size_t(p.firstColumn[pi] + k)] = b.real() > 0 && std::abs(b.imag()) <= 1e-3 * b.real() ? 1 : 0;
            p.rowPort[std::size_t(p.firstColumn[pi] + k)] = int(pi);
        }
    if (!backed) {
        std::vector<EmeModes>().swap(p.modes);
        return true;
    }
    // Ports with a PML behind them: the fed, and each port mode's source -
    // its profile the mode's here, or at another frequency's (as a
    // time-domain solve's are, its band's middle).
    {
        int at = 0;
        for (std::size_t pi = 0; pi < ports; ++pi)
            for (std::size_t k = 0; k < p.taken[pi].size(); ++k, ++at)
                if (settings.ports[pi].excite) p.fed.push_back(at);
    }
    if (p.fed.empty()) {
        *error = tr("no port is fed");
        return false;
    }
    p.source.assign(p.index.size(), Column());
    int at = 0;
    for (std::size_t pi = 0; pi < ports; ++pi) {
        if (settings.sourceFrequency > 0 && settings.sourceFrequency != frequency) {
            QString why;
            const EmeModes there =
                portModes(model, parameters, topology, su, settings, int(pi), settings.sourceFrequency, std::max(1, settings.ports[pi].absorbed), &why);
            std::vector<Column> cu;
            portColumns(su, su.ports[pi], there, settings.order, k0, eps, &cu, nullptr);
            for (int k : p.taken[pi]) {
                const int m = there.find(p.modes[pi].label(k));
                if (m < 0) {
                    *error = tr("port %1 has no mode %2 at the sources' frequency").arg(settings.ports[pi].name, p.modes[pi].label(k));
                    return false;
                }
                p.source[std::size_t(at++)] = cu[std::size_t(m)];
            }
        } else
            for (int k : p.taken[pi]) p.source[std::size_t(at++)] = p.u[pi][std::size_t(k)];
    }
    std::vector<EmeModes>().swap(p.modes);
    return true;
}

Eigen::MatrixXcd rightHandSides(const Setup& su, const PortsAt& p, bool backed)
{
    if (backed) {
        Eigen::MatrixXcd B = Eigen::MatrixXcd::Zero(su.N, int(p.fed.size()));
        for (int j = 0; j < int(p.fed.size()); ++j)
            for (const auto& [dof, val] : p.source[std::size_t(p.fed[std::size_t(j)])]) B(dof, j) = val;
        return B;
    }
    Eigen::MatrixXcd B = Eigen::MatrixXcd::Zero(su.N, p.count);
    int c = 0;
    for (const auto& cols : p.u)
        for (const Column& col : cols) {
            for (const auto& [dof, val] : col) B(dof, c) = val;
            ++c;
        }
    return B;
}

void resultOfSolves(const Setup& su, const PortsAt& p, const Wave3Settings& settings, double frequency, bool backed, const Eigen::MatrixXcd& X,
                    Wave3Result* r)
{
    const double omega = 2 * M_PI * frequency;
    const int Mtot = p.count, P = int(p.index.size());
    const std::size_t ports = su.ports.size();
    if (backed) {
        // Each port's field split into what comes in and what goes out in
        // each of its modes (the device's side of its plane): S = B A⁻¹ over
        // the fed.
        const int F = int(p.fed.size());
        Eigen::MatrixXcd a(Mtot, F), b(Mtot, F);
        for (int j = 0; j < F; ++j)
            for (std::size_t pi = 0; pi < ports; ++pi) {
                Eigen::VectorXcd ap, bp;
                waveAmplitudes(p.u[pi], p.v[pi], X.col(j), J * omega, &ap, &bp);
                a.block(p.firstColumn[pi], j, ap.size(), 1) = ap;
                b.block(p.firstColumn[pi], j, bp.size(), 1) = bp;
            }
        Eigen::MatrixXcd perFed;
        scatteringOfAmplitudes(a, b, p.index, p.fed, p.carries, p.rowPort, r, &perFed);
        for (int j = 0; j < F; ++j) {
            if (settings.fieldsKept >= 0 && int(r->fields.size()) >= settings.fieldsKept) break;
            r->fields.push_back(X * perFed.col(j));
            r->fed.push_back(p.fed[std::size_t(j)]);
        }
        return;
    }
    // Absorbing ports: G = Uᵀ K⁻¹ U, S over every port mode (D⁻¹ + G)⁻¹
    // (G - D⁻¹), D = jωµ0.
    std::vector<const Column*> U;
    for (const auto& cols : p.u)
        for (const Column& col : cols) U.push_back(&col);
    Eigen::MatrixXcd G(Mtot, Mtot);
    for (int k = 0; k < Mtot; ++k)
        for (int c = 0; c < Mtot; ++c) {
            cd s = 0;
            for (const auto& [dof, val] : *U[std::size_t(c)]) s += val * X(dof, k);
            G(c, k) = s;
        }
    const cd Dinv = 1.0 / (J * omega * Mu0);
    const Eigen::MatrixXcd A = G + Dinv * Eigen::MatrixXcd::Identity(Mtot, Mtot);
    const Eigen::PartialPivLU<Eigen::MatrixXcd> Alu(A);
    const Eigen::MatrixXcd Sall = Alu.solve(G - Dinv * Eigen::MatrixXcd::Identity(Mtot, Mtot));
    r->S = Eigen::MatrixXcd::Zero(P, P);
    for (int i = 0; i < P; ++i)
        for (int j = 0; j < P; ++j) r->S(i, j) = Sall(p.index[std::size_t(i)], p.index[std::size_t(j)]);
    r->balance.assign(std::size_t(P), 0.0);
    r->back.assign(std::size_t(P), 0.0);
    for (int j = 0; j < P; ++j)
        for (int i = 0; i < Mtot; ++i)
            if (p.carries[std::size_t(i)]) {
                const double w = std::norm(Sall(i, p.index[std::size_t(j)]));
                r->balance[std::size_t(j)] += w;
                if (p.rowPort[std::size_t(i)] == p.rowPort[std::size_t(p.index[std::size_t(j)])]) r->back[std::size_t(j)] += w;
            }
    // Each fed port mode's field: K E = f - U c, f = s u_p (s = -2jωµ0), c =
    // (D⁻¹ + G)⁻¹ Uᵀ K⁻¹ f - so E = K⁻¹ (f - U c) = X (s e_p - c), of the
    // solves made.
    int at = 0;
    for (std::size_t pi = 0; pi < ports; ++pi)
        for (std::size_t k = 0; k < p.taken[pi].size(); ++k, ++at) {
            if (!settings.ports[pi].excite) continue;
            if (settings.fieldsKept >= 0 && int(r->fields.size()) >= settings.fieldsKept) continue;
            const int col = p.index[std::size_t(at)];
            const cd scale = -2.0 * J * omega * Mu0;
            Eigen::VectorXcd w = -Alu.solve(scale * G.col(col));
            w(col) += scale;
            r->fields.push_back(X * w);
            r->fed.push_back(at);
        }
}

} // namespace wave3

// --------------------------------------------------------------- the solve

Wave3Result solveWave3(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, std::shared_ptr<const Mesh3> mesh,
                       const Wave3Settings& settings, double frequency)
{
    Wave3Result r;
    r.frequency = frequency;
    QElapsedTimer timer;
    timer.start();
    if (!parameters) parameters = evaluateParameters(model);
    auto tell = [&](double f, const QString& what) {
        if (settings.progress) settings.progress(f, what);
    };
    auto cancelled = [&] { return settings.cancelled && settings.cancelled(); };
    const double lambda = C0 / frequency, k0 = 2 * M_PI / lambda, omega = 2 * M_PI * frequency;
    wave3::Setup su;
    {
        QString why;
        const bool ok = wave3::setUp(model, *parameters, topology, mesh, settings, lambda, &su, &why);
        r.log << su.log;
        r.warnings << su.warnings;
        if (!ok) {
            r.error = why;
            return r;
        }
    }
    const Mesh3& m3 = *mesh;
    auto space = su.space;
    r.space = space;
    const int N = su.N;
    r.unknowns = N;
    const bool backed = su.ports.front().backed;
    for (const wave3::Port& p : su.ports)
        if (p.backed != backed) {
            r.error = tr("some ports on the outside, some inside with a PML behind them - all one or the other");
            return r;
        }
    // The ports' modes: on a thread of their own while the matrix is made and
    // factorized - it needs none of them (some 11 s of a 956,000-unknown
    // solve's 59, a cut's mode analysis a core or so beside the
    // factorization's many) -, joined where the ports' columns want them.
    std::vector<EmeModes> modes(su.ports.size());
    std::vector<QString> modesWhy(su.ports.size());
    std::atomic<qint64> portsMs{0};
    std::thread modesThread([&] {
        QElapsedTimer t;
        t.start();
        for (std::size_t pi = 0; pi < su.ports.size(); ++pi)
            modes[pi] = wave3::portModes(model, parameters, topology, su, settings, int(pi), frequency, std::max(1, settings.ports[pi].absorbed),
                                         &modesWhy[pi]);
        portsMs = t.elapsed();
    });
    struct Joined {
        std::thread& t;
        ~Joined()
        {
            if (t.joinable()) t.join();
        }
    } joined{modesThread};
    tell(0.1, tr("the matrix, the ports' modes beside it"));
    // The matrix: ∫ µ⁻¹ ∇×W·∇×V - k0² ε W·V, element by element on the
    // machine's threads.
    const PrismRule& rule = settings.order == 1 ? prismRule(2, 2) : prismRule(4, 3);
    const int E = space->elements();
    Eigen::SparseMatrix<cd> K;
    if (!wave3::assembleElements(
            su, {}, [&](int e, Eigen::MatrixXcd& Ke) { wave3::elementMatrix(su, e, k0, su.eps, rule, Ke); }, true, cancelled, &K)) {
        r.error = tr("cancelled");
        return r;
    }
    const qint64 assembled = timer.elapsed();
    tell(0.3, tr("factorizing %1 unknowns").arg(N));
    // K factorized once.
    SparseComplexLdlt lu;
    lu.setMemoryLimit(settings.memoryLimit);
    lu.compute(K);
    if (lu.info() != Eigen::Success) {
        r.error = tr("the system could not be factorized (%1)").arg(QString::fromStdString(lu.lastErrorMessage()));
        return r;
    }
    const qint64 factorized = timer.elapsed();
    if (cancelled()) {
        r.error = tr("cancelled");
        return r;
    }
    modesThread.join();
    for (std::size_t pi = 0; pi < su.ports.size(); ++pi)
        if (!modesWhy[pi].isEmpty() || modes[pi].count() == 0) {
            r.error = tr("port %1: %2").arg(settings.ports[pi].name, modesWhy[pi].isEmpty() ? tr("no mode found") : modesWhy[pi]);
            return r;
        }
    wave3::PortsAt ports;
    {
        QString why;
        if (!wave3::portsAt(model, parameters, topology, su, settings, frequency, su.eps, std::move(modes), &ports, &why)) {
            r.error = why;
            return r;
        }
    }
    r.portModes = ports.portModes;
    r.warnings << ports.warnings;
    const int Mtot = ports.count;
    // The solves: ports with a PML behind them, each fed one's source;
    // absorbing ports, every port mode's column - a block of 16 at a time,
    // the factors read once a block, a Cancel heard between blocks.
    const Eigen::MatrixXcd B = wave3::rightHandSides(su, ports, backed);
    const int solves = int(B.cols());
    Eigen::MatrixXcd X(N, solves);
    for (int c0 = 0; c0 < solves; c0 += 16) {
        if (cancelled()) {
            r.error = tr("cancelled");
            return r;
        }
        const int nb = std::min(16, solves - c0);
        X.middleCols(c0, nb) = lu.solveMany(B.middleCols(c0, nb));
        tell(0.3 + 0.6 * (c0 + nb) / solves, tr("ports' modes %1 of %2").arg(c0 + nb).arg(solves));
    }
    wave3::resultOfSolves(su, ports, settings, frequency, backed, X, &r);
    r.log << tr("Full-wave solve at %1: %2 unknowns (order %3), %4 prisms, %5 port modes %13; %6 s - assembly %7 s, %8 %9 s%14, the "
                "ports' modes %12 s beside them, the ports' %10 solves %11 s")
                 .arg(formatQuantity(lambda, Dim::length()))
                 .arg(N)
                 .arg(settings.order)
                 .arg(E)
                 .arg(Mtot)
                 .arg(timer.elapsed() / 1000.0, 0, 'f', 2)
                 .arg(assembled / 1000.0, 0, 'f', 2)
                 .arg(lu.name())
                 .arg((factorized - assembled) / 1000.0, 0, 'f', 2)
                 .arg(solves)
                 .arg((timer.elapsed() - factorized) / 1000.0, 0, 'f', 2)
                 .arg(portsMs.load() / 1000.0, 0, 'f', 2)
                 .arg(backed ? tr("split at the ports (PMLs behind them)") : tr("absorbed"))
                 .arg(lu.reusedAnalysis() ? tr(" (its analysis kept from the last of this mesh)") : QString());
    if (lu.factorBytes() > 0) r.log << tr("Its factors and their workspace %1, as the analysis said").arg(bytesText(lu.factorBytes()));
    tell(1.0, tr("done"));
    return r;
}

bool readWave3Settings(const Model& model, const Node& physics, const Topology3& topology, const ParameterScope& parameters, Wave3Settings* out,
                       QString* error)
{
    QStringList problems;
    Wave3Settings& st = *out;
    st = Wave3Settings();
    st.order = physics.text(QStringLiteral("order")) == QLatin1String("1") ? 1 : 2;
    auto number = [&](const Node& n, const QString& key, double fallback, const QString& what) {
        const QString text = n.text(key).trimmed();
        if (text.isEmpty()) return fallback;
        const Expression e = Expression::compile(text, parameters.scope);
        const double v = e.isValid() && e.isConstant() ? e.constant() : NaN;
        if (!std::isfinite(v)) problems << tr("%1: %2 is a number, not %3").arg(n.name(), what, text);
        return v;
    };
    st.portResolution = number(physics, QStringLiteral("portresolution"), 30, tr("its ports' elements per wavelength"));
    if (!(st.portResolution >= 4)) problems << tr("%1: its ports' elements per wavelength four at least").arg(physics.name());
    st.portsThroughPmls = physics.flag(QStringLiteral("throughpml"));
    // (The frequency domain's sweep: fast, by a reduced basis, unless asked
    // to solve every wavelength.)
    if (physics.type == QLatin1String("waves3")) {
        st.fastSweep = physics.text(QStringLiteral("sweep")) != QLatin1String("exact");
        if (st.fastSweep) {
            st.sweepTolerance = number(physics, QStringLiteral("sweeptolerance"), 1e-5, tr("its sweep's tolerance"));
            if (!(st.sweepTolerance > 0 && st.sweepTolerance < 1)) problems << tr("%1: its sweep's tolerance a number between 0 and 1 (1e-5)").arg(physics.name());
        }
    }
    // (The time domain's: its steps, when it has settled.)
    if (physics.type == QLatin1String("waves3t")) {
        st.stepsPerPeriod = number(physics, QStringLiteral("stepsperperiod"), 6, tr("its steps a period"));
        if (!(st.stepsPerPeriod >= 4)) problems << tr("%1: four steps a period at least").arg(physics.name());
        st.decay = number(physics, QStringLiteral("decay"), 1e-5, tr("where it has settled"));
        if (!(st.decay > 0 && st.decay < 1)) problems << tr("%1: settled at a number between 0 and 1 (1e-5)").arg(physics.name());
        st.maxSteps = std::max(100, physics.integer(QStringLiteral("maxsteps")));
        const QString at = physics.text(QStringLiteral("fieldsat"));
        st.fieldWavelengths = at == QLatin1String("none") ? 0 : at == QLatin1String("middle") ? 1 : at == QLatin1String("all") ? -1 : 5;
    }
    const QString pmlType = physics.type + QStringLiteral("/pml"), portType = physics.type + QStringLiteral("/port");
    // Its PMLs: their domains, the strongest reflection asked of them.
    std::set<int> pmls;
    double reflection = 0;
    for (const Node& c : physics.children) {
        if (!c.enabled || c.type != pmlType) continue;
        QString why;
        const QVector<int> picked = resolveSelection3(topology, model, Level::Domain, c.selection(), &why);
        if (!why.isEmpty()) problems << tr("%1: %2").arg(c.name(), why);
        if (picked.isEmpty()) problems << tr("%1 has no domain").arg(c.name());
        for (int d : picked) pmls.insert(d);
        const double R = number(c, QStringLiteral("reflection"), 1e-6, tr("its reflection"));
        if (!(R > 0 && R < 1)) problems << tr("%1: its reflection is a number between 0 and 1 (1e-6: e^-13.8)").arg(c.name());
        else reflection = std::max(reflection, R);
    }
    st.pmlDomains.assign(pmls.begin(), pmls.end());
    if (reflection > 0) st.pmlReflection = reflection;
    // Its ports: their faces, modes, how many they absorb.
    QSet<QString> names;
    for (const Node& c : physics.children) {
        if (!c.enabled || c.type != portType) continue;
        Wave3Port p;
        p.name = c.text(QStringLiteral("name")).trimmed();
        if (p.name.isEmpty()) problems << tr("%1: a port without a name").arg(c.name());
        if (names.contains(p.name)) problems << tr("two ports named %1: each its own").arg(p.name);
        names.insert(p.name);
        QString why;
        for (int f : resolveSelection3(topology, model, Level::Boundary, c.selection(), &why)) p.faces.push_back(f);
        if (!why.isEmpty()) problems << tr("port %1: %2").arg(p.name, why);
        if (p.faces.empty()) problems << tr("port %1 is on no face: select the end of its waveguide").arg(p.name);
        // (Inside the geometry: a PML behind it - on one side of each face.)
        for (int f : p.faces) {
            if (f < 0 || f >= int(topology.faces.size()) || topology.faces[std::size_t(f)].exterior()) continue;
            const Topology3::Face& tf = topology.faces[std::size_t(f)];
            if (!pmls.count(tf.back) && !pmls.count(tf.front)) {
                problems << tr("port %1: a face inside the device - a port is on the geometry's outside, a waveguide's end, or inside it "
                               "with a PML behind it").arg(p.name);
                break;
            }
        }
        p.modes.clear();
        for (const QString& m : c.text(QStringLiteral("modes")).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString t = m.trimmed().toUpper();
            static const QRegularExpression re(QStringLiteral("^(TE|TM)\\d+$|^\\d+$"));
            if (!re.match(t).hasMatch()) problems << tr("port %1: a mode is TE0, TM1... or a number from 1, not %2").arg(p.name, m.trimmed());
            else p.modes << t;
        }
        if (p.modes.isEmpty()) problems << tr("port %1 takes no mode").arg(p.name);
        p.absorbed = std::clamp(c.integer(QStringLiteral("absorbed")), 1, 100);
        if (p.absorbed < int(p.modes.size())) p.absorbed = int(p.modes.size());
        p.excite = c.flag(QStringLiteral("excite"));
        st.ports.push_back(p);
    }
    if (st.ports.empty()) problems << tr("%1 has no Optical Port").arg(physics.name());
    if (!problems.isEmpty()) {
        *error = problems.join(QLatin1String("; "));
        return false;
    }
    return true;
}

std::vector<std::array<std::complex<double>, 3>> nodalField(const EdgeSpace3& space, const Eigen::VectorXcd& field, const Space3& nodes)
{
    std::vector<std::array<cd, 3>> out(std::size_t(nodes.size()), std::array<cd, 3>{0.0, 0.0, 0.0});
    std::vector<int> count(std::size_t(nodes.size()), 0);
    if (field.size() != space.size() || nodes.order() != 1) return out;
    // (A prism's corners: its plan triangle's at ζ 0 and 1, as Space3 numbers
    // them.)
    static const double corner[6][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 0, 1}, {0, 1, 1}};
    EdgeSpace3::Basis b;
    const int per = space.perElement();
    for (int e = 0; e < space.elements(); ++e) {
        const int* dofs = space.dofs(e);
        const int* nd = nodes.dofs(e);
        for (int k = 0; k < 6; ++k) {
            space.basis(e, corner[k][0], corner[k][1], corner[k][2], b);
            cd E[3] = {0.0, 0.0, 0.0};
            for (int i = 0; i < per; ++i) {
                const cd c = field(dofs[i]);
                if (c == cd(0)) continue;
                for (int a = 0; a < 3; ++a) E[a] += c * b.v[i][a];
            }
            auto& o = out[std::size_t(nd[k])];
            for (int a = 0; a < 3; ++a) o[std::size_t(a)] += E[a];
            ++count[std::size_t(nd[k])];
        }
    }
    for (std::size_t i = 0; i < out.size(); ++i)
        if (count[i] > 0)
            for (cd& v : out[i]) v /= double(count[i]);
    return out;
}

Estimate3 estimateWave3(std::shared_ptr<const Mesh3> mesh, int order)
{
    Estimate3 e;
    e.order = order;
    e.method = QStringLiteral("direct");
    e.directAlone = true;
    if (!mesh || mesh->prisms.empty()) return e;
    const EdgeSpace3 space(mesh, order);
    e.unknowns = space.size();
    e.elements = space.elements();
    e.perElement = space.perElement();
    // (Its nonzeros some 60 a row of order 2, 20 of order 1 - not counted.)
    e.nonzeros = qint64(e.unknowns) * (order == 2 ? 60 : 20);
    const double n = double(e.unknowns);
    e.directBytes = 2.0e4 * n;
    e.directSeconds = 2.8e-10 * std::pow(n, 1.9) + 1e-6 * n;
    e.iterativeBytes = e.directBytes;
    e.iterativeSeconds = e.directSeconds;
    return e;
}

} // namespace qucs_s::fem
