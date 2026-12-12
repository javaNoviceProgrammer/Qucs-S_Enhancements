/*
 * fem3_var.cpp - light through a layered 3D device in 2.5D by the
 *                variational effective-index method (fem3_var.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_var.h"

#include "fem3_fe.h"
#include "fem3_mesh.h"
#include "fem3_wave.h"
#include "fem_geometry.h"
#include "fem_mesh.h"
#include "fem_problem.h"
#include "fem_results.h"
#include "fem_solver.h"

#include <Eigen/Sparse>

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace qucs_s::fem {

namespace {

using cd = std::complex<double>;
constexpr double C0 = 299792458.0;
const double NaN = std::numeric_limits<double>::quiet_NaN();

QString tr(const char* text)
{
    return QCoreApplication::translate("Wave25", text);
}

QString num(double v)
{
    return QString::number(v, 'g', 17);
}

QString shownIndex(cd n)
{
    if (std::abs(n.imag()) <= 1e-9 * std::abs(n)) return QString::number(n.real(), 'f', 4);
    return QStringLiteral("%1 %2 %3j").arg(n.real(), 0, 'f', 4).arg(n.imag() < 0 ? QLatin1Char('-') : QLatin1Char('+')).arg(std::abs(n.imag()), 0, 'g', 3);
}

/// \a text a length in the geometry's unit (\a unitScale metres; a plain
/// number in it); NaN and why in \a why.
double lengthIn(const QString& text, double unitScale, const Scope& scope, QString* why)
{
    Expression::Options o;
    o.lengthUnit = unitScale;
    o.numbersAreLengths = true;
    const Expression e = Expression::compile(text, scope, o);
    if (!e.isValid() || !e.isConstant()) {
        *why = e.isValid() ? tr("not a constant") : e.error();
        return NaN;
    }
    return e.constant();
}

/// Each 3D domain's material node: the last enabled material whose
/// selection has it (null: none).
std::vector<const Node*> materialsOf(const Model& model, const Topology3& topology)
{
    std::vector<const Node*> out(topology.domains.size(), nullptr);
    for (const Node& m : model.materials().children) {
        if (!m.enabled || m.type != QLatin1String("material")) continue;
        QString why;
        for (int d : resolveSelection3(topology, model, Level::Domain, m.selection(), &why))
            if (d >= 0 && d < int(out.size())) out[std::size_t(d)] = &m;
    }
    return out;
}

// Lagrange's shape functions on [0, 1] (order 1: its ends; 2: its ends and
// middle) and their derivatives.
void shapes(int order, double t, double phi[3], double dphi[3])
{
    if (order == 1) {
        phi[0] = 1 - t, phi[1] = t;
        dphi[0] = -1, dphi[1] = 1;
        return;
    }
    phi[0] = 2 * (t - 0.5) * (t - 1), phi[1] = -4 * t * (t - 1), phi[2] = 2 * t * (t - 0.5);
    dphi[0] = 4 * t - 3, dphi[1] = 4 - 8 * t, dphi[2] = 4 * t - 1;
}

const double gaussT[3] = {0.5 - 0.5 * 0.7745966692414834, 0.5, 0.5 + 0.5 * 0.7745966692414834};
const double gaussW[3] = {5.0 / 18, 8.0 / 18, 5.0 / 18};

/// The plan boundaries of 3D faces (walls'); the floors among them counted.
std::vector<int> planBoundaries(const Topology3& topology, const std::vector<int>& faces, int* floors)
{
    std::set<int> out;
    for (int f : faces) {
        if (f < 0 || f >= int(topology.faces.size())) continue;
        const Topology3::Face& tf = topology.faces[std::size_t(f)];
        if (tf.floor) {
            if (floors) ++*floors;
            continue;
        }
        for (const auto& [b, k] : tf.atoms) out.insert(b);
    }
    return std::vector<int>(out.begin(), out.end());
}

} // namespace

// ------------------------------------------------------------- slab mode

cd SlabMode::at(double zz) const
{
    if (z.size() < 2 || zz < z.front() || zz > z.back()) return 0.0;
    const int per = order;   // (nodes an element, but its first)
    const int elements = (int(z.size()) - 1) / per;
    // The element: its ends are nodes 0, per, 2 per...
    int lo = 0, hi = elements - 1;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (z[std::size_t((mid + 1) * per)] < zz) lo = mid + 1;
        else hi = mid;
    }
    const double z0 = z[std::size_t(lo * per)], z1 = z[std::size_t((lo + 1) * per)];
    const double t = z1 > z0 ? std::clamp((zz - z0) / (z1 - z0), 0.0, 1.0) : 0.0;
    double phi[3], dphi[3];
    shapes(order, t, phi, dphi);
    cd v = 0;
    for (int i = 0; i <= per; ++i) v += phi[i] * X[std::size_t(lo * per + i)];
    return v;
}

cd SlabMode::derivative(double zz) const
{
    if (z.size() < 2 || zz < z.front() || zz > z.back()) return 0.0;
    const int per = order;
    const int elements = (int(z.size()) - 1) / per;
    int lo = 0, hi = elements - 1;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (z[std::size_t((mid + 1) * per)] < zz) lo = mid + 1;
        else hi = mid;
    }
    const double z0 = z[std::size_t(lo * per)], z1 = z[std::size_t((lo + 1) * per)];
    if (!(z1 > z0)) return 0.0;
    const double t = std::clamp((zz - z0) / (z1 - z0), 0.0, 1.0);
    double phi[3], dphi[3];
    shapes(order, t, phi, dphi);
    cd v = 0;
    for (int i = 0; i <= per; ++i) v += dphi[i] / (z1 - z0) * X[std::size_t(lo * per + i)];
    return v;
}

SlabMode solveSlabMode(const std::vector<double>& levels, const SlabColumn& column, double k0, bool tm, int order, double h, QString* error)
{
    SlabMode m;
    m.k0 = k0;
    m.order = order = order == 1 ? 1 : 2;
    const int S = int(levels.size()) - 1;
    if (S < 1 || int(column.eps.size()) != S || int(column.solid.size()) != S) {
        *error = tr("a column of no slab");
        return m;
    }
    double most = 0;
    int first = -1, last = -1;
    for (int k = 0; k < S; ++k)
        if (column.solid[std::size_t(k)]) {
            most = std::max(most, column.eps[std::size_t(k)].real());
            if (first < 0) first = k;
            last = k;
        }
    if (first < 0) {
        *error = tr("a column of no solid");
        return m;
    }
    if (!(most > 0)) {
        *error = tr("a column whose permittivity is nowhere above nought");
        return m;
    }
    // Its elements: each slab's, no longer than h, two at least.
    std::vector<int> slabOf;
    std::vector<double> ends{levels.front()};
    for (int k = 0; k < S; ++k) {
        const double t = levels[std::size_t(k + 1)] - levels[std::size_t(k)];
        const int n = std::max(2, int(std::ceil(t / h - 1e-9)));
        for (int i = 1; i <= n; ++i) {
            ends.push_back(levels[std::size_t(k)] + t * i / n);
            slabOf.push_back(k);
        }
    }
    const int E = int(slabOf.size()), N = E * order + 1;
    m.z.resize(static_cast<std::size_t>(N));
    for (int e = 0; e < E; ++e)
        for (int i = 0; i <= order; ++i)
            m.z[std::size_t(e * order + i)] = ends[std::size_t(e)] + (ends[std::size_t(e + 1)] - ends[std::size_t(e)]) * i / order;
    // Free: not at the column's ends, nor on a slab of no solid.
    std::vector<int> dof(std::size_t(N), 0);
    for (int e = 0; e < E; ++e)
        if (!column.solid[std::size_t(slabOf[std::size_t(e)])])
            for (int i = 0; i <= order; ++i) dof[std::size_t(e * order + i)] = -1;
    dof.front() = dof.back() = -1;
    int free = 0;
    for (int& d : dof)
        if (d == 0) d = free++;
        else d = -1;
    if (free < 2) {
        *error = tr("a column too thin for its mode");
        return m;
    }
    // A X = β² M X: slab-TE -X'' - k0² ε X = -β² X; slab-TM -(X'/ε)' - k0² X
    // = -β² X/ε - each weakly, its sign such that β² is A's largest
    // eigenvalue against M.
    std::vector<Eigen::Triplet<cd>> ta, tm_;
    for (int e = 0; e < E; ++e) {
        const int k = slabOf[std::size_t(e)];
        if (!column.solid[std::size_t(k)]) continue;
        const cd eps = column.eps[std::size_t(k)];
        const cd a = tm ? 1.0 / eps : cd(1.0), b = tm ? cd(1.0) : eps, c = tm ? 1.0 / eps : cd(1.0);
        const double L = ends[std::size_t(e + 1)] - ends[std::size_t(e)];
        for (int q = 0; q < 3; ++q) {
            double phi[3], dphi[3];
            shapes(order, gaussT[q], phi, dphi);
            const double w = gaussW[q] * L;
            for (int i = 0; i <= order; ++i) {
                const int di = dof[std::size_t(e * order + i)];
                if (di < 0) continue;
                for (int j = 0; j <= order; ++j) {
                    const int dj = dof[std::size_t(e * order + j)];
                    if (dj < 0) continue;
                    ta.emplace_back(di, dj, w * (-a * dphi[i] * dphi[j] / (L * L) + k0 * k0 * b * phi[i] * phi[j]));
                    tm_.emplace_back(di, dj, w * c * phi[i] * phi[j]);
                }
            }
        }
    }
    Eigen::SparseMatrix<cd> A(free, free), M(free, free);
    A.setFromTriplets(ta.begin(), ta.end());
    M.setFromTriplets(tm_.begin(), tm_.end());
    // The largest by inverse iteration about a shift above every one (β²
    // below k0² ε's largest): the nearest the shift is the fundamental.
    const double sigma = k0 * k0 * most * (1 + 1e-4);
    Eigen::SparseMatrix<cd> K = A - sigma * M;
    Eigen::SparseLU<Eigen::SparseMatrix<cd>> lu;
    lu.compute(K);
    if (lu.info() != Eigen::Success) {
        *error = tr("its slab's mode: the shifted system could not be factorized");
        return m;
    }
    Eigen::VectorXcd x(free);
    for (int n = 0; n < N; ++n) {
        const int d = dof[std::size_t(n)];
        if (d < 0) continue;
        const int e = std::min(E - 1, n / order);
        x(d) = std::max(0.0, column.eps[std::size_t(slabOf[std::size_t(e)])].real()) + 1e-3;
    }
    // (Until X itself is still, not β² alone: β² settles as X's error
    // squared, and the reduction's ∫ (ε - ε_r) X² is X's own - N² would be
    // some 1e-7 off, noise from one wavelength to the next.)
    cd lambda = 0;
    for (int it = 0; it < 2000; ++it) {
        Eigen::VectorXcd y = lu.solve(M * x);
        const double size = y.norm();
        if (!(size > 0) || !std::isfinite(size)) break;
        y /= size;
        // (Its phase as the last one's, to compare them.)
        const cd overlap = x.dot(y);
        if (std::abs(overlap) > 0) y *= std::abs(overlap) / overlap;
        const double moved = (y - x / x.norm()).norm();
        x = y;
        const cd num = x.transpose() * (A * x), den = x.transpose() * (M * x);
        lambda = num / den;
        m.iterations = it + 1;
        if (it >= 3 && moved <= 1e-13) break;
    }
    if (!std::isfinite(std::abs(lambda)) || m.iterations == 0) {
        *error = tr("its slab's mode was not found");
        return m;
    }
    m.beta2 = lambda;
    m.X.assign(std::size_t(N), 0.0);
    for (int n = 0; n < N; ++n)
        if (dof[std::size_t(n)] >= 0) m.X[std::size_t(n)] = x(dof[std::size_t(n)]);
    // Its largest real, positive; ∫ X² dz = 1.
    int at = 0;
    for (int n = 0; n < N; ++n)
        if (std::abs(m.X[std::size_t(n)]) > std::abs(m.X[std::size_t(at)])) at = n;
    const cd phase = std::abs(m.X[std::size_t(at)]) / m.X[std::size_t(at)];
    for (cd& v : m.X) v *= phase;
    m.I0.assign(std::size_t(S), 0.0);
    m.I1.assign(std::size_t(S), 0.0);
    for (int e = 0; e < E; ++e) {
        const double L = ends[std::size_t(e + 1)] - ends[std::size_t(e)];
        for (int q = 0; q < 3; ++q) {
            double phi[3], dphi[3];
            shapes(order, gaussT[q], phi, dphi);
            cd v = 0, dv = 0;
            for (int i = 0; i <= order; ++i) {
                v += phi[i] * m.X[std::size_t(e * order + i)];
                dv += dphi[i] / L * m.X[std::size_t(e * order + i)];
            }
            m.I0[std::size_t(slabOf[std::size_t(e)])] += gaussW[q] * L * v * v;
            m.I1[std::size_t(slabOf[std::size_t(e)])] += gaussW[q] * L * dv * dv;
        }
    }
    cd total = 0;
    for (const cd& v : m.I0) total += v;
    const cd scale = 1.0 / std::sqrt(total);
    for (cd& v : m.X) v *= scale;
    for (cd& v : m.I0) v *= scale * scale;
    for (cd& v : m.I1) v *= scale * scale;
    // Guided: β² above k0² ε of its first and last solid slabs.
    m.guided = m.beta2.real() > k0 * k0 * column.eps[std::size_t(first)].real() && m.beta2.real() > k0 * k0 * column.eps[std::size_t(last)].real();
    double largest = 0;
    for (const cd& v : m.X) largest = std::max(largest, std::abs(v));
    if (largest > 0 && N > 2) m.edge = std::max(std::abs(m.X[1]), std::abs(m.X[std::size_t(N - 2)])) / largest;
    return m;
}

// --------------------------------------------------------------- settings

bool readWave25Settings(const Model& model, const Node& physics, const Topology3& topology, const ParameterScope& parameters,
                        Wave25Settings* out, QString* error)
{
    QStringList problems;
    Wave25Settings& st = *out;
    st = Wave25Settings();
    st.tm = physics.text(QStringLiteral("polarization")) == QLatin1String("tm");
    st.plain = physics.text(QStringLiteral("method")) == QLatin1String("plain");
    st.bulkCladding = physics.text(QStringLiteral("cladding")) != QLatin1String("variational");
    st.force = physics.flag(QStringLiteral("force"));
    st.order = physics.text(QStringLiteral("order")) == QLatin1String("1") ? 1 : 2;
    auto number = [&](const Node& n, const QString& key, double fallback, const QString& what) {
        const QString text = n.text(key).trimmed();
        if (text.isEmpty()) return fallback;
        const Expression e = Expression::compile(text, parameters.scope);
        const double v = e.isValid() && e.isConstant() ? e.constant() : NaN;
        if (!std::isfinite(v)) problems << tr("%1: %2 is a number, not %3").arg(n.name(), what, text);
        return v;
    };
    auto length = [&](const Node& n, const QString& key, const QString& what) {
        const QString text = n.text(key).trimmed();
        if (text.isEmpty()) return NaN;
        QString why;
        const double v = lengthIn(text, topology.unitScale, parameters.scope, &why);
        if (!why.isEmpty()) problems << tr("%1: %2: %3").arg(n.name(), what, why);
        return v;
    };
    st.resolution = number(physics, QStringLiteral("resolution"), 10, tr("its elements per wavelength"));
    if (!(st.resolution >= 4)) problems << tr("%1: its elements per wavelength four at least").arg(physics.name());
    const double dz = length(physics, QStringLiteral("zmesh"), tr("its slab's elements"));
    if (std::isfinite(dz)) {
        if (!(dz > 0)) problems << tr("%1: its slab's elements more than nought long").arg(physics.name());
        else st.zStep = dz * topology.unitScale;
    }
    st.autoReference = physics.text(QStringLiteral("reference")) != QLatin1String("point");
    if (!st.autoReference) {
        const double x = length(physics, QStringLiteral("refx"), tr("its reference column's x")), y = length(physics, QStringLiteral("refy"), tr("its reference column's y"));
        if (!std::isfinite(x) || !std::isfinite(y)) problems << tr("%1: give its reference column's point (x, y)").arg(physics.name());
        st.reference = QPointF(x, y);
    }
    const QString p = physics.type + QLatin1Char('/');
    std::set<int> pmls;
    double reflection = 0;
    std::set<int> pec, pmc;
    QSet<QString> names;
    for (const Node& c : physics.children) {
        if (!c.enabled) continue;
        QString why;
        if (c.type == p + QStringLiteral("pml")) {
            const QVector<int> picked = resolveSelection3(topology, model, Level::Domain, c.selection(), &why);
            if (!why.isEmpty()) problems << tr("%1: %2").arg(c.name(), why);
            if (picked.isEmpty()) problems << tr("%1 has no domain").arg(c.name());
            for (int d : picked) pmls.insert(d);
            const double R = number(c, QStringLiteral("reflection"), 1e-6, tr("its reflection"));
            if (!(R > 0 && R < 1)) problems << tr("%1: its reflection is a number between 0 and 1 (1e-6: e^-13.8)").arg(c.name());
            else reflection = std::max(reflection, R);
        } else if (c.type == p + QStringLiteral("pec") || c.type == p + QStringLiteral("pmc")) {
            std::vector<int> faces;
            for (int f : resolveSelection3(topology, model, Level::Boundary, c.selection(), &why)) faces.push_back(f);
            if (!why.isEmpty()) problems << tr("%1: %2").arg(c.name(), why);
            int floors = 0;
            for (int b : planBoundaries(topology, faces, &floors)) (c.type == p + QStringLiteral("pec") ? pec : pmc).insert(b);
            if (floors > 0 && faces.size() == std::size_t(floors)) problems << tr("%1 is on floors alone: a 2.5D wall is on walls (vertical faces)").arg(c.name());
        } else if (c.type == p + QStringLiteral("port")) {
            Wave25Port port;
            port.name = c.text(QStringLiteral("name")).trimmed();
            if (port.name.isEmpty()) problems << tr("%1: a port without a name").arg(c.name());
            if (names.contains(port.name)) problems << tr("two ports named %1: each its own").arg(port.name);
            names.insert(port.name);
            for (int f : resolveSelection3(topology, model, Level::Boundary, c.selection(), &why)) port.faces.push_back(f);
            if (!why.isEmpty()) problems << tr("port %1: %2").arg(port.name, why);
            port.excite = c.flag(QStringLiteral("excite"));
            st.ports.push_back(port);
        }
    }
    // Each port's plan boundaries: its faces between two PMLs left out, as a
    // full wave's are - the PMLs' own modes along them otherwise taken for
    // the waveguide's (a port across a PML's corners, β/k0 above any slab's).
    for (Wave25Port& port : st.ports) {
        std::vector<int> kept;
        for (int f : port.faces) {
            if (f >= 0 && f < int(topology.faces.size())) {
                const Topology3::Face& tf = topology.faces[std::size_t(f)];
                if (!tf.exterior() && pmls.count(tf.back) && pmls.count(tf.front)) {
                    ++port.betweenPmls;
                    continue;
                }
            }
            kept.push_back(f);
        }
        int floors = 0;
        port.boundaries = planBoundaries(topology, kept, &floors);
        if (floors > 0) problems << tr("port %1: on a floor - a 2.5D port is the end of a waveguide, its faces walls (vertical)").arg(port.name);
        if (port.boundaries.empty() && floors == 0)
            problems << (port.betweenPmls > 0 ? tr("port %1 is on PMLs alone: select the end of its waveguide").arg(port.name)
                                              : tr("port %1 is on no face: select the end of its waveguide").arg(port.name));
    }
    st.pmlDomains.assign(pmls.begin(), pmls.end());
    if (reflection > 0) st.pmlReflection = reflection;
    st.pecBoundaries.assign(pec.begin(), pec.end());
    st.pmcBoundaries.assign(pmc.begin(), pmc.end());
    if (st.ports.empty()) problems << tr("%1 has no Optical Port").arg(physics.name());
    if (!problems.isEmpty()) {
        *error = problems.join(QLatin1String("; "));
        return false;
    }
    return true;
}

// -------------------------------------------------------------- reduction

bool reducePlan(const Model& model, const ParameterScope& parameters, const Topology3& topology, const Wave25Settings& settings,
                double frequency, PlanReduction* out, QString* error)
{
    PlanReduction& r = *out;
    r = PlanReduction();
    if (!topology.plan) {
        *error = tr("the geometry has no plan");
        return false;
    }
    const Topology& plan = *topology.plan;
    const int P = int(plan.domains.size()), S = topology.slabs();
    if (P == 0 || S == 0) {
        *error = tr("the geometry has no plan domain or no slab");
        return false;
    }
    const double lambda = C0 / frequency, k0 = 2 * M_PI / lambda;
    std::vector<double> levels(topology.levels.size());
    for (std::size_t i = 0; i < levels.size(); ++i) levels[i] = topology.levels[i] * topology.unitScale;
    // Each 3D domain's permittivity at this wavelength.
    const std::vector<const Node*> materials = materialsOf(model, topology);
    std::map<const Node*, cd> epsOf;
    for (std::size_t d = 0; d < materials.size(); ++d) {
        const Node* mat = materials[d];
        if (!mat) continue;
        if (!epsOf.count(mat)) epsOf[mat] = relativePermittivity(*mat, lambda, parameters.scope);
    }
    // The columns' classes: alike in their slabs' materials.
    std::map<std::vector<const Node*>, int> classOf;
    std::vector<SlabColumn> columns;
    std::vector<std::vector<const Node*>> stacks;
    r.columnClass.assign(std::size_t(P), -1);
    for (int d = 0; d < P; ++d) {
        std::vector<const Node*> stack(std::size_t(S), nullptr);
        for (int k = 0; k < S; ++k) {
            const int dom = topology.cellDomain[std::size_t(d * S + k)];
            if (dom < 0) continue;
            const Node* mat = dom < int(materials.size()) ? materials[std::size_t(dom)] : nullptr;
            if (!mat) {
                *error = tr("domain %1 has no material: give it one (its refractive index)").arg(dom + 1);
                return false;
            }
            stack[std::size_t(k)] = mat;
        }
        auto it = classOf.find(stack);
        if (it == classOf.end()) {
            it = classOf.emplace(stack, int(columns.size())).first;
            SlabColumn c;
            c.eps.assign(std::size_t(S), 1.0);
            c.solid.assign(std::size_t(S), 0);
            for (int k = 0; k < S; ++k)
                if (stack[std::size_t(k)]) {
                    c.eps[std::size_t(k)] = epsOf[stack[std::size_t(k)]];
                    c.solid[std::size_t(k)] = 1;
                }
            columns.push_back(c);
            stacks.push_back(stack);
        }
        r.columnClass[std::size_t(d)] = it->second;
    }
    r.classes = int(columns.size());
    r.classArea.assign(std::size_t(r.classes), 0.0);
    for (int d = 0; d < P; ++d) r.classArea[std::size_t(r.columnClass[std::size_t(d)])] += plan.domains[std::size_t(d)].area;
    // The slab's elements: λ0/(40 n) in the largest index, or as asked.
    double nMost = 1;
    for (const auto& [mat, eps] : epsOf) nMost = std::max(nMost, std::sqrt(std::max(0.0, eps.real())));
    const double h = settings.zStep > 0 ? settings.zStep : lambda / (40 * nMost);
    // Each class's own slab mode.
    std::vector<SlabMode> own(std::size_t(r.classes));
    std::vector<QString> ownWhy(std::size_t(r.classes));
    r.classOwn.assign(std::size_t(r.classes), 0.0);
    for (int c = 0; c < r.classes; ++c) {
        own[std::size_t(c)] = solveSlabMode(levels, columns[std::size_t(c)], k0, settings.tm, 2, h, &ownWhy[std::size_t(c)]);
        if (ownWhy[std::size_t(c)].isEmpty() && own[std::size_t(c)].guided) r.classOwn[std::size_t(c)] = own[std::size_t(c)].neff();
    }
    auto domainsOfClass = [&](int c) {
        QStringList ds;
        for (int d = 0; d < P; ++d)
            if (r.columnClass[std::size_t(d)] == c) ds << QString::number(d + 1);
        return ds;
    };
    // The reference column: the point asked for's, or the fed port's most
    // guiding (its core).
    if (!settings.autoReference) {
        const int d = plan.domainAt(settings.reference);
        if (d < 0) {
            *error = tr("the reference column's point (%1, %2) is in no plan domain").arg(settings.reference.x()).arg(settings.reference.y());
            return false;
        }
        r.referenceDomain = d;
        r.referenceClass = r.columnClass[std::size_t(d)];
    } else {
        const Wave25Port* fed = nullptr;
        for (const Wave25Port& p : settings.ports)
            if (p.excite) {
                fed = &p;
                break;
            }
        if (!fed && !settings.ports.empty()) fed = &settings.ports.front();
        double best = -1;
        if (fed)
            for (int b : fed->boundaries) {
                if (b < 0 || b >= int(plan.boundaries.size())) continue;
                for (int d : {plan.boundaries[std::size_t(b)].up, plan.boundaries[std::size_t(b)].down}) {
                    if (d < 0) continue;
                    const int c = r.columnClass[std::size_t(d)];
                    if (r.classOwn[std::size_t(c)] == cd(0)) continue;
                    if (r.classOwn[std::size_t(c)].real() > best) {
                        best = r.classOwn[std::size_t(c)].real();
                        r.referenceClass = c;
                        r.referenceDomain = d;
                    }
                }
            }
        if (r.referenceClass < 0) {
            *error = tr("no column at port %1 guides a slab mode at %2: choose the reference column (a point in the plan)")
                         .arg(fed ? fed->name : QString(), formatQuantity(lambda, Dim::length()));
            return false;
        }
    }
    const SlabColumn& rc = columns[std::size_t(r.referenceClass)];
    // The weights: the reference column's mode without its losses - real,
    // so that each column's N² takes its own losses alone, to first order
    // (∫ Im ε X² dz: none gains); its complex mode's would give a lossless
    // column an imaginary part of either sign, from its shape's.
    bool lossy = false;
    for (int k = 0; k < S; ++k) lossy = lossy || (rc.solid[std::size_t(k)] && rc.eps[std::size_t(k)].imag() != 0);
    SlabMode lossless;
    QString losslessWhy;
    if (lossy) {
        SlabColumn real = rc;
        for (cd& e : real.eps) e = e.real();
        lossless = solveSlabMode(levels, real, k0, settings.tm, 2, h, &losslessWhy);
    }
    const SlabMode& ref = lossy ? lossless : own[std::size_t(r.referenceClass)];
    const QString& refWhy = lossy ? losslessWhy : ownWhy[std::size_t(r.referenceClass)];
    if (!refWhy.isEmpty()) {
        *error = tr("the reference column (plan domain %1): %2").arg(r.referenceDomain + 1).arg(refWhy);
        return false;
    }
    if (!ref.guided) {
        *error = tr("the reference column (plan domain %1) guides no slab mode at %2: choose another")
                     .arg(r.referenceDomain + 1)
                     .arg(formatQuantity(lambda, Dim::length()));
        return false;
    }
    r.reference = ref;
    r.nRef = ref.neff();
    // Each class's ε and µ in the plan.
    std::vector<cd> classEps(std::size_t(r.classes)), classMu(std::size_t(r.classes), 1.0);
    // (A class taken as its bulk: its variational N², said beside it.)
    std::vector<cd> variational(std::size_t(r.classes), NaN);
    r.classIndex.assign(std::size_t(r.classes), 0.0);
    // Whether a column that guides no slab mode of its own guides one as the
    // reduction weighs it - a slab of no solid where the reference has one
    // taken as the reference's there: a core with nothing over it (a top
    // cover drawn over part of the device) guides as the reference does,
    // the light there the guide's; an oxide with nothing over it, none.
    auto guidesAsWeighed = [&](int c) {
        SlabColumn filled = columns[std::size_t(c)];
        bool any = false;
        for (int k = 0; k < S; ++k)
            if (!filled.solid[std::size_t(k)] && rc.solid[std::size_t(k)]) {
                filled.solid[std::size_t(k)] = 1;
                filled.eps[std::size_t(k)] = rc.eps[std::size_t(k)];
                any = true;
            }
        if (!any) return false;
        QString why;
        const SlabMode m = solveSlabMode(levels, filled, k0, settings.tm, 2, h, &why);
        return why.isEmpty() && m.guided;
    };
    for (int c = 0; c < r.classes; ++c) {
        const SlabColumn& col = columns[std::size_t(c)];
        // (Its cladding's: guiding no slab mode, as weighed.)
        const bool cladding = !settings.plain && r.classOwn[std::size_t(c)] == cd(0) && !guidesAsWeighed(c);
        if (settings.plain) {
            if (r.classOwn[std::size_t(c)] == cd(0)) {
                *error = tr("plan domains %1 guide no slab mode of their own at %2: the plain method has no index for them - take the variational one")
                             .arg(domainsOfClass(c).join(QLatin1String(", ")), formatQuantity(lambda, Dim::length()));
                return false;
            }
            classEps[std::size_t(c)] = own[std::size_t(c)].beta2 / (k0 * k0);
        } else {
            // (A slab of no solid in this column where the reference has
            // one: taken as the reference's, nothing to add - said where its
            // mode is.)
            cd sumE = 0, sumOwn = 0, A = 0, B = 0, C = 0;
            double voidShare = 0;
            for (int k = 0; k < S; ++k) {
                const cd I0 = ref.I0[std::size_t(k)], I1 = ref.I1[std::size_t(k)];
                const bool solid = col.solid[std::size_t(k)];
                const cd eps = solid ? col.eps[std::size_t(k)] : rc.eps[std::size_t(k)];
                if (!solid && rc.solid[std::size_t(k)]) voidShare += std::abs(I0);
                C += I0;
                if (!rc.solid[std::size_t(k)]) continue;   // (X nought there)
                sumE += (eps - rc.eps[std::size_t(k)].real()) * I0;
                sumOwn += eps * I0;
                A += I0 / eps;
                B += I1 / eps;
            }
            if (voidShare > 1e-3 * std::abs(C))
                r.warnings << tr("plan domains %1 have no solid where %2 of the reference mode's power is: taken as the reference column there")
                                  .arg(domainsOfClass(c).join(QLatin1String(", ")))
                                  .arg(QStringLiteral("%1 %").arg(100 * voidShare / std::abs(C), 0, 'g', 2));
            if (settings.tm) {
                classEps[std::size_t(c)] = C / A;
                classMu[std::size_t(c)] = 1.0 - B / (k0 * k0 * C);
            } else
                classEps[std::size_t(c)] = ref.beta2 / (k0 * k0) + sumE / C;
            // A column guiding no slab mode of its own, nor as weighed - the
            // light there the cladding's, not a guide's -, its cladding
            // bulk: its own ε weighed by the reference's mode, the
            // variational form without its X'² term (slab-TM: µ 1; ε ∫ X² /
            // ∫ X²/ε, as above). Variational, a silicon wire's
            // oxide takes n_r² less (ε_Si - ε_ox) Γ, near nought (0.036 at
            // 1500 nm, below it past some 1570 nm): its plan nearly ε = 0,
            // the field reaching its PMLs evanescent, which they give back
            // power from - a junction's spectrum resonating, its ports
            // carrying out more power than is fed.
            if (settings.bulkCladding && cladding) {
                variational[std::size_t(c)] = classEps[std::size_t(c)] * classMu[std::size_t(c)];
                if (settings.tm) classMu[std::size_t(c)] = 1.0;
                else classEps[std::size_t(c)] = sumOwn / C;
            }
        }
        // (Below nought is allowed, forced: a high-contrast stack's cladding
        // weighed by its core's mode - silicon's - takes N² near or below
        // nought, a region where the plan's field dies as in a metal. At
        // nought itself the plan's problem has no 1/ε.)
        if (std::abs(classEps[std::size_t(c)]) < 1e-9 || std::abs(classMu[std::size_t(c)]) < 1e-9) {
            *error = tr("plan domains %1: the variational %2 is nought at %3 - the plan's problem undefined there: take a wavelength a "
                        "little to one side")
                         .arg(domainsOfClass(c).join(QLatin1String(", ")))
                         .arg(std::abs(classEps[std::size_t(c)]) < 1e-9 ? tr("permittivity") : tr("permeability"))
                         .arg(formatQuantity(lambda, Dim::length()));
            return false;
        }
        // Near it - under 1 % of n_r², a plan contrast past 100 to 1 -
        // refused unless forced: the plan's medium there nearly ε = 0.
        const cd n2 = classEps[std::size_t(c)] * classMu[std::size_t(c)];
        if (!settings.force && std::abs(n2) < 0.01 * std::abs(ref.beta2) / (k0 * k0)) {
            const bool bulkWould = !settings.bulkCladding && cladding;
            *error = tr("plan domains %1: the plan's N² %2 at %3, near nought (under 1 % of the reference's n_r² %4) - the plan's medium there "
                        "nearly ε = 0, resonating where the device does not, its PMLs giving out power: %5, or force it")
                         .arg(domainsOfClass(c).join(QLatin1String(", ")), shownIndex(n2), formatQuantity(lambda, Dim::length()),
                              shownIndex(ref.beta2 / (k0 * k0)),
                              bulkWould ? tr("take its cladding bulk (they guide no slab mode of their own)") : tr("take another reference column"));
            return false;
        }
        r.classIndex[std::size_t(c)] = std::sqrt(n2);
    }
    r.epsilon.resize(static_cast<std::size_t>(P));
    r.mu.resize(static_cast<std::size_t>(P));
    for (int d = 0; d < P; ++d) {
        r.epsilon[std::size_t(d)] = classEps[std::size_t(r.columnClass[std::size_t(d)])];
        r.mu[std::size_t(d)] = classMu[std::size_t(r.columnClass[std::size_t(d)])];
    }
    // What it said: the reference, each class.
    double planArea = 0;
    for (double a : r.classArea) planArea += a;
    r.log << tr("%1 at %2, the %3 method: the reference column plan domain %4 (%5), its slab mode n_r %6 - %7 elements along z, |X| %8 of its "
                "largest at the column's ends")
                 .arg(settings.tm ? tr("Slab-TM") : tr("Slab-TE"), formatQuantity(lambda, Dim::length()),
                      settings.plain ? tr("plain") : tr("variational"))
                 .arg(r.referenceDomain + 1)
                 .arg(settings.autoReference ? tr("the fed port's core") : tr("the point asked"))
                 .arg(shownIndex(r.nRef))
                 .arg((int(ref.z.size()) - 1) / ref.order)
                 .arg(ref.edge, 0, 'g', 2);
    if (lossy && !settings.plain)
        r.log << tr("Its stack lossy: each column weighed by the reference's mode without its losses, n_r %1 - a column's loss its own, to "
                    "first order")
                     .arg(shownIndex(ref.neff()));
    for (int c = 0; c < r.classes; ++c) {
        const QString ownText = r.classOwn[std::size_t(c)] == cd(0) ? tr("none") : shownIndex(r.classOwn[std::size_t(c)]);
        const cd n2 = classEps[std::size_t(c)] * classMu[std::size_t(c)];
        const cd var = variational[std::size_t(c)];
        const QString how = std::isfinite(var.real())
                                ? tr(" (its bulk: its own ε weighed by the reference's mode; variational %1)").arg(shownIndex(var))
                                : n2.real() < 0 ? tr(" (below nought: the plan's field dies there, as in a metal)") : QString();
        r.log << tr("Column class %1 (plan domains %2, %3 % of the plan): N² %4%5, its own slab index %6")
                     .arg(c + 1)
                     .arg(domainsOfClass(c).join(QLatin1String(", ")))
                     .arg(planArea > 0 ? 100 * r.classArea[std::size_t(c)] / planArea : 0.0, 0, 'f', 1)
                     .arg(shownIndex(n2), how, ownText);
        if (!settings.plain && r.classOwn[std::size_t(c)] != cd(0) && std::abs(r.classOwn[std::size_t(c)] - r.classIndex[std::size_t(c)]) > 0.3)
            r.warnings << tr("plan domains %1: N %2 against their own slab index %3 - the variational form doing most of the work here, "
                             "where a 3D check matters most")
                              .arg(domainsOfClass(c).join(QLatin1String(", ")), shownIndex(r.classIndex[std::size_t(c)]), ownText);
    }
    if (ref.edge > 1e-3)
        r.warnings << tr("the reference slab mode is %1 of its largest at the column's ends (metal there): the stack's top or bottom "
                         "cladding too thin for it")
                          .arg(ref.edge, 0, 'g', 2);
    // Several guiding layers in a column - silicon nitride over silicon, a
    // vertical slot -, each guiding a slab mode alone: one reference mode
    // cannot carry light that moves from one to another. A guiding layer: a
    // run of slabs above the column's lowest index that guides a slab mode
    // with the other runs lowered to it.
    for (int c = 0; c < r.classes; ++c) {
        const SlabColumn& col = columns[std::size_t(c)];
        int first = -1, last = -1;
        for (int k = 0; k < S; ++k)
            if (col.solid[std::size_t(k)]) {
                if (first < 0) first = k;
                last = k;
            }
        if (first < 0) continue;
        double low = std::numeric_limits<double>::infinity();
        for (int k = first; k <= last; ++k)
            if (col.solid[std::size_t(k)]) low = std::min(low, col.eps[std::size_t(k)].real());
        auto above = [&](int k) { return col.solid[std::size_t(k)] && col.eps[std::size_t(k)].real() > low * (1 + 1e-9); };
        std::vector<std::pair<int, int>> runs;
        for (int k = first; k <= last; ++k) {
            if (!above(k)) continue;
            int e = k;
            while (e + 1 <= last && above(e + 1)) ++e;
            runs.push_back({k, e});
            k = e;
        }
        if (runs.size() < 2) continue;
        QStringList guiding;
        for (const auto& [k0r, k1r] : runs) {
            // (This run alone: the others lowered to the column's lowest.)
            SlabColumn alone = col;
            for (int k = first; k <= last; ++k)
                if (above(k) && (k < k0r || k > k1r)) alone.eps[std::size_t(k)] = low;
            QString why;
            const SlabMode m = solveSlabMode(levels, alone, k0, settings.tm, 2, h, &why);
            if (why.isEmpty() && m.guided)
                guiding << tr("%1 to %2").arg(formatQuantity(levels[std::size_t(k0r)], Dim::length()), formatQuantity(levels[std::size_t(k1r) + 1], Dim::length()));
        }
        if (guiding.size() >= 2)
            r.warnings << tr("plan domains %1: %2 layers that each guide light alone (z %3) - one reference mode cannot carry light that moves "
                             "from one to another; an eigenmode expansion or the full wave where it does")
                              .arg(domainsOfClass(c).join(QLatin1String(", ")))
                              .arg(guiding.size())
                              .arg(guiding.join(QLatin1String("; ")));
    }
    return true;
}

// ------------------------------------------------------------------ solve

namespace {

/// The plan's 2D model of \a reduction at \a frequency: a frequency-domain
/// wave solve of each class's ε (and µ), the ports, PMLs and walls of \a
/// settings; meshed at \a lambdaMesh by \a meshEps (each plan domain's
/// ε µ there).
std::optional<Model> planModel(const Model& model, const Topology3& topology, const Wave25Settings& settings, const PlanReduction& reduction,
                               double frequency, const std::vector<cd>& meshIndex, double lambdaMesh, const std::vector<char>& pmlPlan,
                               QString* error)
{
    const Topology& plan = *topology.plan;
    const int P = int(plan.domains.size());
    QJsonArray features;
    std::map<int, QJsonArray> ofClass;
    for (int d = 0; d < P; ++d) ofClass[reduction.columnClass[std::size_t(d)]].append(d + 1);
    for (const auto& [c, numbers] : ofClass) {
        const int d0 = numbers.first().toInt() - 1;
        const cd eps = reduction.epsilon[std::size_t(d0)], mu = reduction.mu[std::size_t(d0)];
        QJsonObject w{{QStringLiteral("type"), QStringLiteral("wave")},
                      {QStringLiteral("source"), QStringLiteral("user")},
                      {QStringLiteral("constitutive"), QStringLiteral("epsilonr")},
                      {QStringLiteral("epsilonr"), num(eps.real())},
                      {QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), numbers}}}};
        // (ε (1 - j tan δ): a loss's.)
        if (eps.imag() != 0) w.insert(QStringLiteral("tand"), num(-eps.imag() / eps.real()));
        if (mu != cd(1.0)) w.insert(QStringLiteral("mur"), num(mu.real()));
        // (µ (1 - j tan δm): slab-TM's of a lossy stack.)
        if (mu.imag() != 0) w.insert(QStringLiteral("tandm"), num(-mu.imag() / mu.real()));
        features.append(w);
    }
    auto numbersOf = [](const std::vector<int>& v) {
        QJsonArray a;
        for (int i : v) a.append(i + 1);
        return a;
    };
    if (!settings.pecBoundaries.empty())
        features.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("pec")},
                                    {QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), numbersOf(settings.pecBoundaries)}}}});
    if (!settings.pmcBoundaries.empty())
        features.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("pmc")},
                                    {QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), numbersOf(settings.pmcBoundaries)}}}});
    {
        std::vector<int> pml;
        for (int d = 0; d < P; ++d)
            if (pmlPlan[std::size_t(d)]) pml.push_back(d);
        if (!pml.empty())
            features.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("pml")},
                                        {QStringLiteral("reflection"), num(settings.pmlReflection)},
                                        {QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), numbersOf(pml)}}}});
    }
    // (Its ports named by their number: S21 as the full wave's.)
    for (std::size_t i = 0; i < settings.ports.size(); ++i)
        features.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("port")},
                                    {QStringLiteral("name"), QString::number(i + 1)},
                                    {QStringLiteral("excite"), settings.ports[i].excite},
                                    {QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), numbersOf(settings.ports[i].boundaries)}}}});
    // Its mesh: each plan domain λ0/(resolution n) at the mesh's wavelength,
    // n its index there (one at least).
    QJsonArray sizes;
    double hAll = 0;
    for (int d = 0; d < P; ++d) {
        const double n = std::max(1.0, meshIndex[std::size_t(d)].real());
        const double h = lambdaMesh / topology.unitScale / (settings.resolution * n);
        hAll = std::max(hAll, h);
        sizes.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("size")},
                                 {QStringLiteral("level"), QStringLiteral("domain")},
                                 {QStringLiteral("selection"), QJsonObject{{QStringLiteral("numbers"), QJsonArray{d + 1}}}},
                                 {QStringLiteral("hmax"), num(h)}});
    }
    const QString unit = model.component().text(QStringLiteral("unit"));
    QJsonObject physics{{QStringLiteral("type"), QStringLiteral("waves")},
                        {QStringLiteral("tag"), QStringLiteral("ewfd")},
                        {QStringLiteral("polarization"), settings.tm ? QStringLiteral("ez") : QStringLiteral("hz")},
                        {QStringLiteral("order"), QString::number(settings.order)},
                        {QStringLiteral("features"), features}};
    QJsonObject component{{QStringLiteral("unit"), unit.isEmpty() ? QStringLiteral("um") : unit},
                          {QStringLiteral("geometry"), QJsonArray()},
                          {QStringLiteral("physics"), QJsonArray{physics}},
                          {QStringLiteral("mesh"), QJsonObject{{QStringLiteral("size"), QStringLiteral("normal")},
                                                               {QStringLiteral("custom"), true},
                                                               {QStringLiteral("hmax"), num(hAll)},
                                                               {QStringLiteral("features"), sizes}}}};
    QJsonObject step{{QStringLiteral("type"), QStringLiteral("frequency")}, {QStringLiteral("frequencies"), QStringLiteral("%1[Hz]").arg(num(frequency))}};
    QJsonObject json{{QStringLiteral("format"), QStringLiteral("qucs-s multiphysics 1")},
                     {QStringLiteral("components"), QJsonArray{component}},
                     {QStringLiteral("studies"), QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("study")}, {QStringLiteral("steps"), QJsonArray{step}}}}}};
    QString why;
    std::optional<Model> m2 = Model::fromJson(QJsonDocument(json).toJson(QJsonDocument::Compact), &why);
    if (!m2) *error = tr("the plan's model: %1").arg(why);
    return m2;
}

/// The cut a full wave's port on \a faces makes, as its solve makes it:
/// its walls' window across the line they lie on, seen from the device -
/// the side away from the outside, or from a PML behind it (\a pml); faces
/// on a PML left out unless \a throughPmls, those between PMLs always.
std::optional<CrossSection> fullWaveCut(const Topology3& topology, const std::vector<int>& faces, const std::set<int>& pml, bool throughPmls,
                                        QString* why)
{
    const Topology& plan = *topology.plan;
    std::vector<int> kept;
    for (int f : faces) {
        if (f < 0 || f >= int(topology.faces.size())) continue;
        const Topology3::Face& tf = topology.faces[std::size_t(f)];
        if (tf.floor) continue;
        const bool backPml = pml.count(tf.back) != 0, frontPml = pml.count(tf.front) != 0;
        if (tf.exterior() ? (!throughPmls && (backPml || frontPml)) : (backPml == frontPml)) continue;
        if (!tf.planar) {
            *why = tr("its faces are not flat");
            return std::nullopt;
        }
        kept.push_back(f);
    }
    if (kept.empty()) {
        *why = tr("no face of it off the PMLs");
        return std::nullopt;
    }
    // Into the device: the face's normal points from its back into its front.
    const Topology3::Face& f0 = topology.faces[std::size_t(kept.front())];
    const bool frontIsDevice = f0.front >= 0 && !pml.count(f0.front);
    QPointF s(f0.normal.x, f0.normal.y);
    const double sl = std::hypot(s.x(), s.y());
    if (!(sl > 0)) {
        *why = tr("its faces are not walls");
        return std::nullopt;
    }
    s /= frontIsDevice ? sl : -sl;
    const QPointF across(-s.y(), s.x());
    QPointF origin;
    bool first = true;
    double u0 = 1e300, u1 = -1e300, z0 = 1e300, z1 = -1e300;
    for (int f : kept) {
        const Topology3::Face& tf = topology.faces[std::size_t(f)];
        z0 = std::min(z0, tf.bounds.z0);
        z1 = std::max(z1, tf.bounds.z1);
        for (const auto& [b, k] : tf.atoms) {
            if (b < 0 || b >= int(plan.boundaries.size())) continue;
            for (const QPointF& p : plan.boundaries[std::size_t(b)].polyline(plan)) {
                if (first) origin = p, first = false;
                const QPointF d = p - origin;
                const double u = d.x() * across.x() + d.y() * across.y();
                u0 = std::min(u0, u);
                u1 = std::max(u1, u);
            }
        }
    }
    const double inward = 1e-6 * std::max(u1 - u0, z1 - z0);
    QString cutWhy;
    CrossSection cut = cutAcross(topology, origin + s * inward, across, u0, u1, z0, z1, &cutWhy);
    if (!cutWhy.isEmpty()) {
        *why = cutWhy;
        return std::nullopt;
    }
    return cut;
}

} // namespace

std::vector<std::pair<int, double>> powerGainedAt(const std::vector<EmeResult>& results, double tolerance)
{
    std::vector<std::pair<int, double>> out;
    for (int w = 0; w < int(results.size()); ++w) {
        const EmeResult& e = results[std::size_t(w)];
        // (A wavelength counted once, by its largest fed column.)
        double most = 0;
        for (int j = 0; j < int(e.S.cols()); ++j) {
            double carried = 0;
            for (int i = 0; i < int(e.S.rows()); ++i) carried += std::norm(e.S(i, j));
            if (std::isfinite(carried)) most = std::max(most, carried);  // (NaN, infinity: no balance to say)
        }
        if (most > 1 + tolerance) out.push_back({w, most});
    }
    return out;
}

QString powerGained(const std::vector<EmeResult>& results, double tolerance)
{
    const std::vector<std::pair<int, double>> over = powerGainedAt(results, tolerance);
    if (over.empty()) return {};
    auto lambdaOf = [&](int w) {
        const double f = results[std::size_t(w)].frequency;
        return formatQuantity(f > 0 ? C0 / f : 0, Dim::length());
    };
    // Each said, in the order solved; the most apart.
    std::size_t worst = 0;
    QStringList each;
    for (std::size_t k = 0; k < over.size(); ++k) {
        if (over[k].second > over[worst].second) worst = k;
        each << tr("%1 %2").arg(lambdaOf(over[k].first)).arg(over[k].second, 0, 'f', 3);
    }
    return tr("at %1 of the %2 wavelengths the ports carry out more power than is fed (most: %3 times, at %4; each: %5) - no field of the "
              "device, whose materials have no gain")
        .arg(over.size())
        .arg(results.size())
        .arg(over[worst].second, 0, 'f', 3)
        .arg(lambdaOf(over[worst].first), each.join(QLatin1String(", ")));
}

Wave25Run solveWave25(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, const Wave25Settings& settings,
                      const std::vector<double>& frequencies, const Space3* nodes)
{
    Wave25Run run;
    if (frequencies.empty()) {
        run.error = tr("no wavelength to solve");
        return run;
    }
    if (!topology.plan) {
        run.error = tr("the geometry has no plan");
        return run;
    }
    if (!parameters) parameters = evaluateParameters(model);
    const Topology& plan = *topology.plan;
    const int P = int(plan.domains.size()), S = topology.slabs();
    // The plan's PMLs: the plan domains whose every cell is a PML's; one
    // above or below alone (a floor's) no region of the plan, said.
    std::vector<char> pmlPlan(std::size_t(P), 0);
    {
        const std::set<int> pmls(settings.pmlDomains.begin(), settings.pmlDomains.end());
        bool floorsOnly = false;
        for (int d = 0; d < P; ++d) {
            int cells = 0, inPml = 0;
            for (int k = 0; k < S; ++k) {
                const int dom = topology.cellDomain[std::size_t(d * S + k)];
                if (dom < 0) continue;
                ++cells;
                if (pmls.count(dom)) ++inPml;
            }
            if (cells > 0 && inPml == cells) pmlPlan[std::size_t(d)] = 1;
            else if (inPml > 0) floorsOnly = true;
        }
        if (floorsOnly)
            run.log << tr("A PML above or below the device (not through its whole height) is no region of the plan: its cells taken as their "
                          "material");
    }
    // The mesh's wavelength: the shortest, or as asked - its reduction's
    // indices size the plan's elements.
    const double fMesh = settings.meshWavelength > 0 ? C0 / settings.meshWavelength : *std::max_element(frequencies.begin(), frequencies.end());
    PlanReduction meshReduction;
    QString why;
    if (!reducePlan(model, *parameters, topology, settings, fMesh, &meshReduction, &why)) {
        run.error = why;
        return run;
    }
    std::vector<cd> meshIndex(static_cast<std::size_t>(P));
    for (int d = 0; d < P; ++d) meshIndex[std::size_t(d)] = std::sqrt(meshReduction.epsilon[std::size_t(d)] * meshReduction.mu[std::size_t(d)]);
    std::shared_ptr<const Mesh> planMesh;
    {
        std::optional<Model> m2 = planModel(model, topology, settings, meshReduction, fMesh, meshIndex, C0 / fMesh, pmlPlan, &why);
        if (!m2) {
            run.error = why;
            return run;
        }
        static std::mutex building;
        std::lock_guard<std::mutex> lock(building);
        MeshBuild mb = buildMesh(*m2, *parameters, topology.plan);
        if (!mb.mesh) {
            run.error = tr("the plan's mesh: %1").arg(mb.error);
            return run;
        }
        planMesh = mb.mesh;
    }
    run.log << tr("The plan meshed at %1: %2 triangles, order %3")
                   .arg(formatQuantity(C0 / fMesh, Dim::length()))
                   .arg(planMesh->triangles.size())
                   .arg(settings.order);
    // Each wavelength reduced and solved, side by side.
    const int W = int(frequencies.size());
    run.results.assign(std::size_t(W), EmeResult());
    run.reductions.assign(std::size_t(W), PlanReduction());
    std::vector<std::shared_ptr<Solution>> solutions(static_cast<std::size_t>(W));
    std::vector<QString> errors(static_cast<std::size_t>(W));
    std::atomic<int> next{0}, done{0};
    std::atomic<bool> stop{false};
    std::mutex telling;
    const int cores = std::max(1, int(std::thread::hardware_concurrency()));
    const int atOnce = std::clamp(settings.threads > 0 ? settings.threads : std::max(1, cores / 4), 1, W);
    auto work = [&] {
        for (int w = next++; w < W && !stop; w = next++) {
            if (settings.cancelled && settings.cancelled()) {
                stop = true;
                break;
            }
            const double f = frequencies[std::size_t(w)];
            QString err;
            PlanReduction red;
            if (!reducePlan(model, *parameters, topology, settings, f, &red, &err)) {
                errors[std::size_t(w)] = err;
                stop = true;
                break;
            }
            std::optional<Model> m2 = planModel(model, topology, settings, red, f, meshIndex, C0 / fMesh, pmlPlan, &err);
            if (!m2) {
                errors[std::size_t(w)] = err;
                stop = true;
                break;
            }
            Progress progress;
            if (settings.cancelled) progress = [c = settings.cancelled](double, const QString&) { return !c(); };
            const StudyRun sr = runStudy(*m2, parameters, topology.plan, planMesh, QString(), progress);
            if (!sr.ok()) {
                errors[std::size_t(w)] = sr.error.isEmpty() ? tr("the plan's solve gave nothing") : sr.error;
                stop = true;
                break;
            }
            solutions[std::size_t(w)] = sr.solutions.back();
            run.reductions[std::size_t(w)] = std::move(red);
            ++done;
            std::lock_guard<std::mutex> lock(telling);
            if (settings.progress) settings.progress(double(done) / W, tr("%1 of %2 wavelengths").arg(int(done)).arg(W));
        }
    };
    {
        std::vector<std::thread> pool;
        for (int t = 1; t < atOnce; ++t) pool.emplace_back(work);
        work();
        for (std::thread& t : pool) t.join();
    }
    for (int w = 0; w < W; ++w)
        if (!errors[std::size_t(w)].isEmpty()) {
            // (Its wavelength once: a refusal at the plan's solve names it.)
            const QString at = formatQuantity(C0 / frequencies[std::size_t(w)], Dim::length());
            const QString& e = errors[std::size_t(w)];
            run.error = e.contains(QStringLiteral(" at %1: ").arg(at)) ? e : tr("at %1: %2").arg(at, e);
            return run;
        }
    if (stop || done < W) {
        run.error = tr("cancelled");
        return run;
    }
    // Each one's S between the ports' first modes; the first's log.
    const int N = int(settings.ports.size());
    for (int w = 0; w < W; ++w) {
        Solution& s = *solutions[std::size_t(w)];
        s.select(0);
        const double f = frequencies[std::size_t(w)], k0 = 2 * M_PI * f / C0;
        EmeResult& r = run.results[std::size_t(w)];
        r.frequency = f;
        r.S = Eigen::MatrixXcd::Zero(N, N);
        for (int i = 0; i < N; ++i) {
            EmeResult::PortMode pm;
            pm.port = i;
            pm.label = settings.tm ? QStringLiteral("TM0") : QStringLiteral("TE0");
            const std::optional<double> beta = s.global(QStringLiteral("ewfd.beta_%1").arg(i + 1));
            pm.neff = beta ? cd(*beta / k0, 0) : cd(NaN, 0);
            pm.te = settings.tm ? 0.0 : 1.0;
            r.portModes.push_back(pm);
        }
        for (int j = 0; j < N; ++j) {
            if (!settings.ports[std::size_t(j)].excite) continue;
            for (int i = 0; i < N; ++i) {
                const QString a = QString::number(i + 1), b = QString::number(j + 1);
                const QString base = a.size() == 1 && b.size() == 1 ? QStringLiteral("ewfd.S") + a + b : QStringLiteral("ewfd.S_") + a + QLatin1Char('_') + b;
                const std::optional<double> re = s.global(base), im = s.global(base + QStringLiteral("_im"));
                r.S(i, j) = cd(re ? *re : NaN, im ? *im : NaN);
            }
        }
        // What each port's mode carries out of 1 W fed, as an eigenmode
        // expansion's: the summary says it of each fed one, and without it
        // read past an empty list - the app crashed as the solve finished.
        // (An unfed column's nought.)
        r.balance.assign(std::size_t(N), 0.0);
        for (int j = 0; j < N; ++j) r.balance[std::size_t(j)] = r.S.col(j).squaredNorm();
        const PlanReduction& red = run.reductions[std::size_t(w)];
        if (w == 0) {
            r.log = run.log + red.log;
            r.log << tr("The plan's solve: %1 unknowns").arg(s.fields().empty() ? 0 : s.fields().front().space->size());
        }
        r.warnings = red.warnings;
        for (int i = 0; i < N; ++i) {
            if (w != 0) continue;
            if (settings.ports[std::size_t(i)].betweenPmls > 0)
                r.log << tr("Port %1: %2 of its faces between PMLs left out").arg(settings.ports[std::size_t(i)].name).arg(settings.ports[std::size_t(i)].betweenPmls);
            if (std::isfinite(r.portModes[std::size_t(i)].neff.real()))
                r.log << tr("Port %1's first mode in the plan: β/k0 %2").arg(settings.ports[std::size_t(i)].name).arg(r.portModes[std::size_t(i)].neff.real(), 0, 'f', 5);
        }
        if (w == 0 && !s.fields().empty()) run.unknowns = s.fields().front().space->size();
    }
    // A class whose plan N² comes near nought - below 1 % of the reference's
    // n_r², a plan contrast past 100 to 1 - or crosses it: the plan's
    // cladding nearly ε = 0, where its field resonates as the device does
    // not (a 500 by 220 nm silicon wire in oxide: the oxide's N² 0.038 at
    // 1500 nm, nought near 1567 nm). Said once, over the band.
    if (W > 0 && !run.reductions.empty() && !run.results.empty()) {
        QStringList& said = run.results.front().warnings;
        const PlanReduction& r0 = run.reductions.front();
        for (int c = 0; c < r0.classes; ++c) {
            int d0 = -1;
            QStringList domains;
            for (int d = 0; d < P; ++d)
                if (r0.columnClass[std::size_t(d)] == c && !pmlPlan[std::size_t(d)]) {
                    if (d0 < 0) d0 = d;
                    domains << QString::number(d + 1);
                }
            if (d0 < 0) continue;
            double lo = std::numeric_limits<double>::infinity(), hi = -lo, lambdaLo = 0, lambdaHi = 0, crossing = NaN, crossA = 0, crossB = 0;
            int near = 0;
            for (int w = 0; w < W; ++w) {
                const PlanReduction& r = run.reductions[std::size_t(w)];
                if (std::size_t(d0) >= r.epsilon.size()) continue;
                const double n2 = r.epsilon[std::size_t(d0)].real(), ref = std::norm(r.nRef);
                if (!(std::abs(n2) < 0.01 * ref)) continue;
                const double lambda = C0 / frequencies[std::size_t(w)];
                if (near == 0 || lambda < lambdaLo) lambdaLo = lambda;
                if (near == 0 || lambda > lambdaHi) lambdaHi = lambda;
                lo = std::min(lo, n2);
                hi = std::max(hi, n2);
                ++near;
            }
            // (Its crossing: between two wavelengths of either sign, by the
            // line through them where they are near - within 1 % -, else
            // said between them.)
            std::vector<std::pair<double, double>> curve;
            for (int w = 0; w < W; ++w)
                if (std::size_t(d0) < run.reductions[std::size_t(w)].epsilon.size())
                    curve.push_back({C0 / frequencies[std::size_t(w)], run.reductions[std::size_t(w)].epsilon[std::size_t(d0)].real()});
            std::sort(curve.begin(), curve.end());
            for (std::size_t k = 1; k < curve.size() && !std::isfinite(crossing); ++k)
                if ((curve[k - 1].second < 0) != (curve[k].second < 0)) {
                    crossA = curve[k - 1].first;
                    crossB = curve[k].first;
                    crossing = crossA + (crossB - crossA) * curve[k - 1].second / (curve[k - 1].second - curve[k].second);
                }
            if (near == 0 && !std::isfinite(crossing)) continue;
            const auto len = [](double l) { return formatQuantity(l, Dim::length()); };
            QString what;
            if (near > 0)
                what = near == 1 ? tr("near nought (%1 at %2)").arg(QString::number(lo, 'g', 3), len(lambdaLo))
                                 : tr("near nought (%1 to %2 over %3 to %4)").arg(QString::number(lo, 'g', 3), QString::number(hi, 'g', 3), len(lambdaLo), len(lambdaHi));
            if (std::isfinite(crossing)) {
                const QString where = crossB - crossA <= 0.01 * crossing ? tr("near %1").arg(len(crossing))
                                                                         : tr("between %1 and %2").arg(len(crossA), len(crossB));
                what += near > 0 ? tr(", crossing it %1").arg(where) : tr("crossing nought %1").arg(where);
            }
            said << tr("plan domains %1: the plan's permittivity N² %2 - the plan's medium there nearly ε = 0, the spectrum resonating where "
                       "the device does not; the reduction does not hold (a full wave, or an eigenmode expansion, where it does not)")
                        .arg(domains.join(QLatin1String(", ")), what);
        }
        // (Power: the ports carrying out more than is fed.)
        if (const QString gained = powerGained(run.results); !gained.isEmpty()) said << gained;
        // (The plan's own solve's warnings - a PML shallow behind a port -,
        // at its longest wavelength, where they are most: said as the
        // plan's.)
        int longest = 0;
        for (int w = 1; w < W; ++w)
            if (frequencies[std::size_t(w)] < frequencies[std::size_t(longest)]) longest = w;
        for (const QString& l : solutions[std::size_t(longest)]->log) {
            if (!l.startsWith(QLatin1String("Warning: "))) continue;
            const QString text = l.mid(9), what = text.section(QStringLiteral(": "), 1);
            said << tr("the plan's solve: %1").arg(what.isEmpty() ? text : what);
        }
    }
    // A full wave's port on a 2.5D port's plane (an Electromagnetic Waves,
    // Frequency or Time Domain's): its first mode's neff at the first
    // wavelength beside the plan's β/k0 - how near the reduction is for that
    // guide.
    for (const Node* p : model.physics()) {
        if (!p->enabled || (p->type != QLatin1String("waves3") && p->type != QLatin1String("waves3t"))) continue;
        Wave3Settings ws;
        QString wwhy;
        if (!readWave3Settings(model, *p, topology, *parameters, &ws, &wwhy)) continue;
        const std::set<int> pml(ws.pmlDomains.begin(), ws.pmlDomains.end());
        for (const Wave3Port& wp : ws.ports) {
            const std::vector<int> theirs = planBoundaries(topology, wp.faces, nullptr);
            for (int i = 0; i < N; ++i) {
                const std::vector<int>& mine = settings.ports[std::size_t(i)].boundaries;
                if (std::none_of(theirs.begin(), theirs.end(), [&](int b) { return std::binary_search(mine.begin(), mine.end(), b); })) continue;
                const double plan = run.results.front().portModes[std::size_t(i)].neff.real();
                QString cwhy;
                const std::optional<CrossSection> cut = fullWaveCut(topology, wp.faces, pml, ws.portsThroughPmls, &cwhy);
                EmeModes modes;
                if (cut) {
                    EmeSettings es;
                    es.modes = 6;
                    es.resolution = ws.portResolution;
                    es.order = ws.order;
                    es.sides = es.floors = QStringLiteral("pec");
                    if (ws.portsThroughPmls) es.pmlDomains = ws.pmlDomains;
                    es.metalDomains = ws.metalDomains;
                    es.permittivity = ws.permittivity;
                    es.across = std::max(1, ws.portAcross);
                    es.pmlReflection = ws.pmlReflection;
                    modes = solveSectionModes(model, parameters, topology, *cut, frequencies.front(), es, &cwhy);
                }
                int m = -1;
                for (int k = 0; cwhy.isEmpty() && k < modes.count() && m < 0; ++k)
                    if (k < int(modes.te.size()) && (settings.tm ? modes.te[std::size_t(k)] < 0.5 : modes.te[std::size_t(k)] >= 0.5)) m = k;
                QStringList& log = run.results.front().log;
                if (m < 0) {
                    log << tr("Port %1: the full wave's port %2 (%3) on its plane - its first %4 mode not found%5")
                               .arg(settings.ports[std::size_t(i)].name, wp.name, p->name(), settings.tm ? QStringLiteral("TM") : QStringLiteral("TE"),
                                    cwhy.isEmpty() ? QString() : QStringLiteral(": ") + cwhy);
                    continue;
                }
                const double full = modes.neff(m).real();
                log << tr("Port %1: the full wave's port %2 (%3) on its plane - its %4 neff %5, the plan's β/k0 %6: %7 apart")
                           .arg(settings.ports[std::size_t(i)].name, wp.name, p->name(), modes.label(m))
                           .arg(full, 0, 'f', 5)
                           .arg(plan, 0, 'f', 5)
                           .arg(plan - full, 0, 'f', 5);
            }
        }
    }
    // Where its plan's field is seen: the reference mode at its largest.
    if (!run.reductions.empty()) {
        const SlabMode& X = run.reductions.front().reference;
        double most = -1;
        for (std::size_t i = 0; i < X.z.size() && i < X.X.size(); ++i)
            if (std::abs(X.X[i]) > most) {
                most = std::abs(X.X[i]);
                run.planeHeight = X.z[i];
            }
    }
    // The first fed port's field on the 3D mesh's nodes, of 1 W fed (X real,
    // ∫ X² dz 1: the plan's of 1 W a metre of z, in the reference column):
    // slab-TE E = X(z) (Ex, Ey, 0) of the plan's; slab-TM - X the field H
    // along the layers, H = X (Hx, Hy, 0) - E = ∇×H/(jωε0 ε): (X' ∂x Ez,
    // X' ∂y Ez)/(k0² µ2 ε) along the layers and X ε2 Ez/ε across them, ε the
    // device's own (its D across the layers whole, its E jumping as ε does)
    // and ε2, µ2 the plan's. Each prism's corners in its own material and
    // plan domain, a node the mean of its prisms' (as a full wave's nodal
    // field).
    if (nodes && nodes->order() == 1) {
        const Mesh3& mesh3 = nodes->mesh();
        const Locator locate(*planMesh);
        const int E3 = nodes->elements(), M = nodes->size();
        // Each prism's corners: located in the plan a hair inside the prism
        // (its plan domain's, not a neighbour's), its height for X' too.
        struct Corner {
            int t = -1;
            double xi = 0, eta = 0, z = 0, zIn = 0;
        };
        std::vector<Corner> corners(std::size_t(E3) * 6);
        for (int e = 0; e < E3; ++e) {
            const int* nd = nodes->dofs(e);
            Vec3 c{0, 0, 0};
            for (int k = 0; k < 6; ++k) {
                const Vec3 p = nodes->point(nd[k]);
                c.x += p.x / 6, c.y += p.y / 6, c.z += p.z / 6;
            }
            for (int k = 0; k < 6; ++k) {
                const Vec3 p = nodes->point(nd[k]);
                const double inward = 1e-4;
                Corner& o = corners[std::size_t(e) * 6 + std::size_t(k)];
                o.z = p.z;
                o.zIn = p.z + inward * (c.z - p.z);
                const QPointF q((p.x + inward * (c.x - p.x)) / topology.unitScale, (p.y + inward * (c.y - p.y)) / topology.unitScale);
                if (!locate.locate(q, &o.t, &o.xi, &o.eta)) o.t = -1;
            }
        }
        const std::vector<const Node*> materials = materialsOf(model, topology);
        for (int w = 0; w < W; ++w) {
            Solution& s = *solutions[std::size_t(w)];
            s.select(0);
            const PlanReduction& red = run.reductions[std::size_t(w)];
            const SlabMode& X = red.reference;
            const double lambda = C0 / frequencies[std::size_t(w)], k0 = 2 * M_PI / lambda;
            std::vector<cd> epsOf(topology.domains.size(), 1.0);
            for (std::size_t d = 0; d < materials.size() && d < epsOf.size(); ++d)
                if (materials[d]) epsOf[d] = relativePermittivity(*materials[d], lambda, parameters->scope);
            std::vector<std::array<cd, 3>> E(std::size_t(M), std::array<cd, 3>{0.0, 0.0, 0.0});
            std::vector<int> count(std::size_t(M), 0);
            if (!s.fields().empty()) {
                PointEvaluator ev(s);
                for (int e = 0; e < E3; ++e) {
                    const int* nd = nodes->dofs(e);
                    const int dom = e < int(mesh3.domain.size()) ? mesh3.domain[std::size_t(e)] : -1;
                    const cd eps = dom >= 0 && dom < int(epsOf.size()) ? epsOf[std::size_t(dom)] : cd(1.0);
                    for (int k = 0; k < 6; ++k) {
                        const Corner& o = corners[std::size_t(e) * 6 + std::size_t(k)];
                        if (o.t < 0) continue;
                        ev.moveTo(o.t, o.xi, o.eta);
                        const detail::WaveFields wf = detail::waveFieldsAt(ev, 0);
                        if (!wf.defined) continue;
                        const cd x = X.at(o.z);
                        std::array<cd, 3> v{0.0, 0.0, 0.0};
                        if (settings.tm) {
                            const int pd = planMesh->domain[std::size_t(o.t)];
                            const cd eps2 = red.epsilon[std::size_t(pd)], mu2 = red.mu[std::size_t(pd)];
                            const cd dx = X.derivative(o.zIn);
                            v[0] = dx * wf.ux / (k0 * k0 * mu2 * eps);
                            v[1] = dx * wf.uy / (k0 * k0 * mu2 * eps);
                            v[2] = x * eps2 * wf.u / eps;
                        } else {
                            v[0] = x * wf.E[0];
                            v[1] = x * wf.E[1];
                        }
                        auto& out = E[std::size_t(nd[k])];
                        for (int c = 0; c < 3; ++c) out[std::size_t(c)] += v[std::size_t(c)];
                        ++count[std::size_t(nd[k])];
                    }
                }
            }
            for (int i = 0; i < M; ++i)
                if (count[std::size_t(i)] > 1)
                    for (cd& v : E[std::size_t(i)]) v /= double(count[std::size_t(i)]);
            run.fields.push_back(std::move(E));
        }
    }
    return run;
}

// ------------------------------------------------------------------- twin

QString addWave25Twin(Model& model, const QString& fullWave, QStringList* said, QString* error)
{
    const Node* found = model.find(fullWave);
    if (!found || (found->type != QLatin1String("waves3") && found->type != QLatin1String("waves3t"))) {
        *error = tr("%1 is not an Electromagnetic Waves, Frequency or Time Domain: a 2.5D twin is made beside one").arg(fullWave);
        return {};
    }
    const Node source = *found;
    Node twin = model.make(QStringLiteral("waves25"));
    if (source.props.contains(QStringLiteral("selection"))) twin.props.insert(QStringLiteral("selection"), source.props.value(QStringLiteral("selection")));
    QString why;
    const Node* added = model.add(model.component().tag, twin, -1, &why);
    if (!added) {
        *error = why;
        return {};
    }
    const QString tag = added->tag;
    const QString prefix = source.type + QLatin1Char('/');
    int ports = 0, pmls = 0;
    for (const Node& c : source.children) {
        const bool port = c.type == prefix + QStringLiteral("port"), pml = c.type == prefix + QStringLiteral("pml");
        if (!port && !pml) continue;
        Node n = model.make(port ? QStringLiteral("waves25/port") : QStringLiteral("waves25/pml"));
        n.enabled = c.enabled;
        n.props.insert(QStringLiteral("selection"), c.props.value(QStringLiteral("selection")));
        if (port) {
            n.props.insert(QStringLiteral("name"), c.text(QStringLiteral("name")));
            n.props.insert(QStringLiteral("excite"), c.flag(QStringLiteral("excite")));
        } else if (c.props.contains(QStringLiteral("reflection"))) {
            n.props.insert(QStringLiteral("reflection"), c.props.value(QStringLiteral("reflection")));
        }
        if (!model.add(tag, n, -1, &why)) {
            *error = tr("%1 of %2: %3").arg(c.name(), source.name(), why);
            return {};
        }
        ++(port ? ports : pmls);
    }
    if (said)
        *said << tr("%1 (%2) beside %3: %4 ports, %5 PMLs, their selections the full wave's")
                     .arg(model.find(tag)->name(), tag, source.name())
                     .arg(ports)
                     .arg(pmls);
    // Its studies: each one with a Wavelength Domain step for the full wave
    // - naming it, or naming none (every enabled light physics) - copied,
    // solving the twin instead; the full wave disabled too (the twin made to
    // be solved in its place), so each twin of it has its study, the first
    // as the second.
    //
    // (The light a step naming none solved before the twin: every enabled
    // eigenmode expansion, full wave and 2.5D but the twin. Such a step
    // named them all from now on - in every study, copied or not -, the twin
    // added to none of them; the disabled ones named too, the solve passing
    // them by, so that one enabled later is solved as before - and the step
    // of a disabled full wave alone never left naming none.)
    QStringList light;
    for (const Node* p : model.physics())
        if (p->tag != tag
            && (p->type == QLatin1String("eme") || p->type == QLatin1String("waves3") || p->type == QLatin1String("waves3t")
                || p->type == QLatin1String("waves25")))
            light << p->tag;
    auto write = [](Node& step, const QStringList& chosen) {
        // (Written as it was: a text, or a list; a text where it was none.)
        if (step.value(QStringLiteral("physics")).isArray()) step.props.insert(QStringLiteral("physics"), QJsonArray::fromStringList(chosen));
        else step.props.insert(QStringLiteral("physics"), chosen.join(QLatin1String(", ")));
    };
    // (Each copy's label its own: a second twin's "... - 2.5D (2)".)
    QStringList labels;
    for (const Node& st : model.root.children)
        if (st.type == QLatin1String("study")) labels << st.name();
    std::vector<Node> copies;
    int pinned = 0;
    for (Node& st : model.root.children) {
        if (st.type != QLatin1String("study")) continue;
        bool solves = false;
        for (const Node& step : st.children) {
            if (step.type != QLatin1String("wavelength")) continue;
            const QStringList chosen = step.list(QStringLiteral("physics"));
            if (chosen.contains(fullWave) || chosen.isEmpty()) solves = true;
        }
        for (Node& step : st.children)
            if (step.type == QLatin1String("wavelength") && step.list(QStringLiteral("physics")).isEmpty()) {
                write(step, light);
                ++pinned;
            }
        if (!solves) continue;
        Node copy = st;
        std::function<void(Node&)> clearTags = [&](Node& n) {
            n.tag.clear();
            for (Node& c : n.children) clearTags(c);
        };
        clearTags(copy);
        QString label = tr("%1 - 2.5D").arg(st.name());
        for (int k = 2; labels.contains(label); ++k) label = tr("%1 - 2.5D (%2)").arg(st.name()).arg(k);
        labels << label;
        copy.label = label;
        for (Node& step : copy.children) {
            if (step.type != QLatin1String("wavelength")) continue;
            QStringList chosen = step.list(QStringLiteral("physics"));
            for (QString& c : chosen)
                if (c == fullWave) c = tag;
            write(step, chosen);
        }
        copies.push_back(std::move(copy));
    }
    if (said && pinned > 0)
        *said << (pinned == 1 ? tr("a Wavelength Domain step naming no physics now names the light physics it solved (%1, disabled ones "
                                   "too): the twin not added to it")
                                    .arg(light.join(QLatin1String(", ")))
                              : tr("%1 Wavelength Domain steps naming no physics now name the light physics they solved (%2, disabled "
                                   "ones too): the twin added to none of them")
                                    .arg(pinned)
                                    .arg(light.join(QLatin1String(", "))));
    for (Node& c : copies) {
        const QString label = c.label;
        const Node* study = model.add(model.root.tag, c, -1, &why);
        if (!study) {
            *error = tr("study %1: %2").arg(label, why);
            return {};
        }
        if (said) *said << tr("%1 (%2): its Wavelength Domain solving %3").arg(label, study->tag, tag);
    }
    return tag;
}

// --------------------------------------------------------------- estimate

double shortestWavelength(const Model& model, const Scope& scope, const Node* study, int* atOnce)
{
    double shortest = 0;
    int most = 1;
    const int cores = std::max(1, int(std::thread::hardware_concurrency()));
    for (const Node& c : model.root.children) {
        // (The study by its tag too: a copy of the model's is the same.)
        if (c.type != QLatin1String("study") || (study && &c != study && (study->tag.isEmpty() || c.tag != study->tag))) continue;
        for (const Node& st : c.children) {
            if (!st.enabled || st.type != QLatin1String("wavelength")) continue;
            Dim dim;
            const std::optional<std::vector<double>> v = valueList(st.text(QStringLiteral("wavelengths")), scope, &dim);
            if (!v) continue;
            // (As the step reads them: a length a wavelength, else - a plain
            // number too - a frequency in Hz.)
            for (double x : *v) {
                const double l = dim == Dim::length() ? x : (x > 0 ? C0 / x : 0);
                if (l > 0 && (shortest == 0 || l < shortest)) shortest = l;
            }
            // (Its wavelengths side by side, as solveWave25() takes them.)
            const int asked = st.integer(QStringLiteral("parallel"));
            most = std::max(most, std::clamp(asked > 0 ? asked : std::max(1, cores / 4), 1, std::max(1, int(v->size()))));
        }
    }
    if (atOnce) *atOnce = most;
    return shortest;
}

Estimate3 estimateWave25(const Model& model, const ParameterScope& parameters, const Topology3& topology, const Node& physics, double lambda, int atOnce)
{
    Estimate3 e;
    e.order = physics.text(QStringLiteral("order")) == QLatin1String("1") ? 1 : 2;
    e.method = QStringLiteral("direct");
    e.directAlone = true;
    e.plan = true;
    e.atOnce = std::max(1, atOnce);
    e.perElement = e.order == 1 ? 3 : 6;
    if (!topology.plan || !(lambda > 0)) return e;
    double resolution = 10;
    {
        const Expression x = Expression::compile(physics.text(QStringLiteral("resolution")), parameters.scope);
        if (x.isValid() && x.isConstant() && x.constant() >= 4) resolution = x.constant();
    }
    const Topology& plan = *topology.plan;
    const int P = int(plan.domains.size()), S = topology.slabs();
    const std::vector<const Node*> materials = materialsOf(model, topology);
    std::map<const Node*, double> nOf;
    double triangles = 0;
    for (int d = 0; d < P; ++d) {
        double n = 1;
        for (int k = 0; k < S; ++k) {
            const int dom = topology.cellDomain[std::size_t(d * S + k)];
            const Node* mat = dom >= 0 && dom < int(materials.size()) ? materials[std::size_t(dom)] : nullptr;
            if (!mat) continue;
            if (!nOf.count(mat)) nOf[mat] = std::sqrt(std::max(0.0, relativePermittivity(*mat, lambda, parameters.scope).real()));
            n = std::max(n, nOf[mat]);
        }
        const double h = lambda / topology.unitScale / (resolution * n);
        // (An equilateral triangle h on a side: √3/4 h².)
        triangles += plan.domains[std::size_t(d)].area / (0.433 * h * h);
    }
    e.elements = qint64(triangles);
    // (Order 2: its nodes and edges, some 2 a triangle; order 1 a half.)
    e.unknowns = qint64(triangles * (e.order == 2 ? 2.0 : 0.5));
    e.nonzeros = e.unknowns * (e.order == 2 ? 19 : 7);
    const double n = double(e.unknowns);
    // A 2D complex LU's: its fill some n log n.
    // (Each wavelength solved at once its own factorization.)
    e.directBytes = e.atOnce * (16.0 * 30 * n * std::max(1.0, std::log2(std::max(2.0, n)) / 4) + 2e3 * n);
    e.directSeconds = 3e-8 * std::pow(n, 1.2) + 2e-6 * n;
    e.iterativeBytes = e.directBytes;
    e.iterativeSeconds = e.directSeconds;
    return e;
}

} // namespace qucs_s::fem
