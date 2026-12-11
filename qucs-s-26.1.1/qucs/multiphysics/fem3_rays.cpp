/*
 * fem3_rays.cpp - geometrical optics in a 3D model: rays released from
 *                 points (cones), beams (discs) and faces, traced through
 *                 the layered geometry cell by cell - its floors met as
 *                 planes, its walls as the plan's own lines and arcs (a
 *                 cylinder a true one, not its mesh) -, straight where the
 *                 refractive index is uniform and bent by the ray equation
 *                 where it varies (RK4); each ray's polarization a coherency
 *                 matrix, split at each boundary by Fresnel's coefficients
 *                 in its plane of incidence (total internal reflection's
 *                 phases kept), reflected by mirrors, stopped by absorbers
 *                 and walls, counted by detectors; absorbed as it goes (n -
 *                 jκ), what is absorbed a power density on the mesh (gop.Q)
 *                 that heat may take
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_problem.h"
#include "fem3_results.h"
#include "fem3_wave.h"
#include "fem_geometry.h"
#include "fem_problem.h"
#include "fem_solver.h"

#include <QJsonArray>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>

namespace qucs_s::fem::detail3 {

namespace {

using cd = std::complex<double>;
const double NaN = std::numeric_limits<double>::quiet_NaN();
const double Inf = std::numeric_limits<double>::infinity();
/// A ray's plain crossings at most (its length bounds it too): what a ray
/// caught going nowhere - on an edge, by a step of nought - meets.
constexpr int MaxCrossings = 1000000;

double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double norm(const Vec3& a) { return std::sqrt(dot(a, a)); }
Vec3 times(const Vec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 unitOf(const Vec3& a)
{
    const double n = norm(a);
    return n > 0 ? times(a, 1 / n) : a;
}
/// A unit vector across \a d.
Vec3 across(const Vec3& d)
{
    const Vec3 t = std::abs(d.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
    return unitOf(cross(cross(d, t), d));
}

double dot2(QPointF a, QPointF b) { return a.x() * b.x() + a.y() * b.y(); }
double cross2(QPointF a, QPointF b) { return a.x() * b.y() - a.y() * b.x(); }
double norm2(QPointF a) { return std::hypot(a.x(), a.y()); }

/// A straight piece or an arc of a plan boundary (metres) - a wall's line.
struct Piece {
    bool arc = false;
    QPointF a, b;
    QPointF c, u, v;           // an arc: c + u cos t + v sin t
    double tlo = 0, thi = 0;
    int segment = -1;
};

struct WallHit {
    double s = Inf;
    QPointF normal;
    int segment = -1;
};

/// Where p + s d (s > eps; d the 3D direction's plan part, s its 3D
/// length) first meets \a piece.
void intersect(const Piece& piece, QPointF p, QPointF d, double eps, WallHit& best)
{
    if (!piece.arc) {
        const QPointF e = piece.b - piece.a;
        const double den = cross2(d, e);
        if (std::abs(den) < 1e-300) return;
        const QPointF w = piece.a - p;
        const double s = cross2(w, e) / den, t = cross2(w, d) / den;
        if (s > eps && s < best.s && t >= -1e-12 && t <= 1 + 1e-12) {
            best.s = s;
            best.normal = QPointF(-e.y(), e.x()) / norm2(e);
            best.segment = piece.segment;
        }
        return;
    }
    const double det = piece.u.x() * piece.v.y() - piece.v.x() * piece.u.y();
    if (std::abs(det) < 1e-300) return;
    auto inv = [&](QPointF w) {
        return QPointF((piece.v.y() * w.x() - piece.v.x() * w.y()) / det, (-piece.u.y() * w.x() + piece.u.x() * w.y()) / det);
    };
    const QPointF q = inv(p - piece.c), e = inv(d);
    const double A = dot2(e, e), B = 2 * dot2(q, e), Cc = dot2(q, q) - 1;
    const double disc = B * B - 4 * A * Cc;
    if (disc < 0 || A <= 0) return;
    const double root = std::sqrt(disc);
    for (double s : {(-B - root) / (2 * A), (-B + root) / (2 * A)}) {
        if (!(s > eps) || s >= best.s) continue;
        const QPointF w = q + e * s;
        double t = std::atan2(w.y(), w.x());
        while (t < piece.tlo - 1e-12) t += 2 * M_PI;
        while (t > piece.tlo + 2 * M_PI) t -= 2 * M_PI;
        if (t > piece.thi + 1e-12) continue;
        const QPointF n((piece.v.y() * w.x() - piece.u.y() * w.y()) / det, (-piece.v.x() * w.x() + piece.u.x() * w.y()) / det);
        best.s = s;
        best.normal = n / norm2(n);
        best.segment = piece.segment;
    }
}

/// A ray's polarization: its coherency matrix J = <E E†> (W) in the basis
/// (e1, d × e1) across its direction d - its power J's trace.
struct Polarization {
    Vec3 e1;
    cd J[2][2] = {{0, 0}, {0, 0}};
    double power() const { return J[0][0].real() + J[1][1].real(); }
    void scale(double f)
    {
        for (auto& row : J)
            for (cd& v : row) v *= f;
    }
};

struct Release {
    Vec3 p, d;             // m; unit
    double lambda = 0;     // m
    int wave = 0;          // its wavelength's index among the physics'
    double power = 0;      // W
    bool linear = false;   // else unpolarized
    Vec3 e;                // linear: E's direction across d
    int index = 0;         // from 1
};

struct Medium {
    bool defined = false;
    bool graded = false;     // n or κ varies in space (or with another field)
    bool absorbing = false;
    // By wavelength: a constant's values, or the expressions (lambda0 that
    // wavelength).
    std::vector<double> n, kappa;
    std::vector<Expression> nExpr, kappaExpr;
};

struct Rule {
    enum Kind { Interface, Mirror, Absorber };
    Kind kind = Interface;
    double reflectance = 1;
    bool coating = false;
    int detector = -1;
    bool detectorStops = false;
};

struct Detector {
    QString name;
    int count = 0;
    double power = 0, px = 0, py = 0, pz = 0, pxx = 0, pyy = 0, pzz = 0, opl = 0;
    double m[6] = {0, 0, 0, 0, 0, 0};   // Σ Re E E† in x, y, z: xx, yy, zz, xy, xz, yz (W)
};

/// The eigenvalues of the symmetric matrix \a m (xx, yy, zz, xy, xz, yz),
/// largest first - by Jacobi's rotations, each to rounding of the largest
/// (by the cubic's angle, a pair alike - a polarized ray's two noughts -
/// came out √ε apart, 3e-9 of its power).
std::array<double, 3> eigenvalues(const double m[6])
{
    double a[3][3] = {{m[0], m[3], m[4]}, {m[3], m[1], m[5]}, {m[4], m[5], m[2]}};
    for (int sweep = 0; sweep < 50; ++sweep) {
        const double off = a[0][1] * a[0][1] + a[0][2] * a[0][2] + a[1][2] * a[1][2];
        const double diag = a[0][0] * a[0][0] + a[1][1] * a[1][1] + a[2][2] * a[2][2];
        if (!(off > 1e-36 * diag)) break;
        for (const auto& [p, q] : {std::pair{0, 1}, std::pair{0, 2}, std::pair{1, 2}}) {
            const double apq = a[p][q];
            if (apq == 0) continue;
            const double theta = (a[q][q] - a[p][p]) / (2 * apq);
            const double t = std::abs(theta) > 1e150 ? 1 / (2 * theta)
                                                     : (theta < 0 ? -1.0 : 1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1));
            const double c = 1 / std::sqrt(t * t + 1), sn = t * c;
            a[p][p] -= t * apq;
            a[q][q] += t * apq;
            a[p][q] = a[q][p] = 0;
            const int r = 3 - p - q;
            const double arp = a[r][p], arq = a[r][q];
            a[r][p] = a[p][r] = c * arp - sn * arq;
            a[r][q] = a[q][r] = sn * arp + c * arq;
        }
    }
    std::array<double, 3> e{a[0][0], a[1][1], a[2][2]};
    std::sort(e.begin(), e.end(), std::greater<double>());
    return e;
}

struct Path {
    std::vector<std::array<double, 5>> points;   // x, y, z (m), power (W), optical path (m)
    double lambda = 0;
    int index = 0;
    int status = 0;
};

struct DetectorHit {
    int detector = -1;
    double x = 0, y = 0, z = 0, power = 0, opl = 0;
    double m[6] = {0, 0, 0, 0, 0, 0};   // its Re E E† in x, y, z
};

/// Where a ray leaves its cell.
struct Exit {
    double s = Inf;
    bool floor = false;      // through a level, else a wall
    bool up = false;         // a floor's: upward
    Vec3 normal;             // unit
    int segment = -1;        // a wall's plan segment
};

class RayProblem3 : public Problem3
{
public:
    RayProblem3(Solution3& solution, int field) : Problem3(solution, field) {}

    bool setup(QString* error) override;
    bool solve(const Options3& options, QString* error) override;
    void setGlobals() override;

private:
    struct Traced {
        std::vector<Path> paths;
        std::vector<DetectorHit> hits;
        double absorbedWalls = 0;
        int rays = 0;
    };
    void trace(const Release& r, Traced& out, std::vector<double>& deposit, PointEvaluator3& ev, const std::function<bool()>& stop) const;
    /// n and κ of \a domain at \a p (m) for \a wave; a point not in it
    /// nudged into it - with \a strict, only a point on its boundary
    /// (within rounding), others refused.
    bool indexAt(int domain, int wave, const Vec3& p, PointEvaluator3& ev, double* n, double* kappa, bool strict = false) const;
    void depositAlong(const Vec3& a, const Vec3& b, double p0, double alpha, std::vector<double>& deposit, PointEvaluator3& ev) const;
    /// Where p + s d first leaves cell (\a pd, \a k), s no more than \a most.
    Exit exitOf(const Vec3& p, const Vec3& d, int pd, int k, double most) const;
    int cellDomain(int pd, int k) const
    {
        const Topology3& t = a_s.topology();
        if (pd < 0 || k < 0 || k >= t.slabs()) return -1;
        return t.cellDomain[std::size_t(pd * t.slabs() + k)];
    }

    std::vector<Medium> a_media;               // by 3D domain
    std::vector<Piece> a_pieces;
    std::vector<std::vector<int>> a_planPieces;   // by plan domain
    std::vector<double> a_levels;              // m
    std::vector<Rule> a_rules;                 // by 3D face
    std::vector<Detector> a_detectors;
    std::vector<Release> a_releases;
    std::vector<double> a_waves;               // m
    int a_maxInteractions = 100;
    double a_threshold = 1e-4;
    bool a_reflections = true;
    int a_maxRays = 20000;
    double a_size = 1, a_maxLength = 1, a_h = 1;   // m
    double a_released = 0, a_absorbedMedia = 0, a_absorbedWalls = 0;
    int a_primaries = 0, a_traced = 0;
};

bool RayProblem3::setup(QString* error)
{
    if (!a_node) {
        *error = tr("there is no physics %1").arg(field().tag);
        return false;
    }
    Field3& f = field();
    const Model& model = a_s.model();
    const Topology3& topo = a_s.topology();
    const Scope& constants = a_s.parameters().scope;
    const double unit = topo.unitScale;
    QString why;
    const QVector<int> domains = resolveSelection3(topo, model, Level::Domain, a_node->selection(), &why);
    if (!why.isEmpty()) problem(tr("%1: %2").arg(a_node->name(), why));
    f.domains.assign(topo.domains.size(), 0);
    for (int d : domains)
        if (d >= 0 && d < int(f.domains.size())) f.domains[std::size_t(d)] = 1;
    if (domains.isEmpty()) problem(tr("%1 is on no domain").arg(a_node->name()));
    if (!topo.plan) {
        *error = tr("the geometry has no plan");
        return false;
    }
    a_maxInteractions = std::clamp(a_node->integer(QStringLiteral("maxinteractions")), 1, 100000);
    a_maxRays = std::clamp(a_node->integer(QStringLiteral("maxrays")), 1, 1000000);
    a_reflections = a_node->flag(QStringLiteral("reflections"));
    if (const std::optional<double> t = evaluateConstant(a_node->text(QStringLiteral("threshold")), constants, Dim()); t && *t >= 0) a_threshold = *t;
    const Box3& b = topo.bounds;
    a_size = std::max({b.x1 - b.x0, b.y1 - b.y0, b.z1 - b.z0, 1e-300}) * unit;
    a_maxLength = 1000 * a_size;
    {
        const Mesh3& mesh = a_s.mesh();
        const double volume = mesh.volume > 0 ? mesh.volume : (b.x1 - b.x0) * (b.y1 - b.y0) * (b.z1 - b.z0);
        a_h = std::max(1e-12, std::cbrt(std::max(volume, 1e-300) / std::max<std::size_t>(1, mesh.prisms.size())) * unit);
    }
    a_levels.resize(topo.levels.size());
    for (std::size_t i = 0; i < topo.levels.size(); ++i) a_levels[i] = topo.levels[i] * unit;

    std::vector<const Node*> mediumOf(topo.domains.size(), nullptr);
    std::vector<const Node*> releases, boundaryFeatures;
    for (const Node& feature : a_node->children) {
        if (!feature.enabled) continue;
        const NodeKind* k = feature.kind();
        if (!k) continue;
        if (feature.type == QLatin1String("rays/medium")) {
            for (int d : resolveSelection3(topo, model, Level::Domain, feature.selection(), &why))
                if (d >= 0 && d < int(mediumOf.size())) mediumOf[std::size_t(d)] = &feature;
        } else if (feature.type == QLatin1String("rays/point") || feature.type == QLatin1String("rays/beam")
                   || feature.type == QLatin1String("rays/boundary")) {
            releases.push_back(&feature);
        } else if (k->selection == Level::Boundary) {
            boundaryFeatures.push_back(&feature);
        }
    }

    // The wavelengths released: each its own index (a dispersive medium's
    // index at each).
    std::vector<std::vector<double>> releaseWaves(releases.size());
    for (std::size_t r = 0; r < releases.size(); ++r) {
        Dim dim;
        const std::optional<std::vector<double>> lambdas = valueList(releases[r]->text(QStringLiteral("lambda0")), constants, &dim, &why);
        if (!lambdas || lambdas->empty() || !(dim == Dim::length())) {
            problem(tr("%1: its wavelengths: %2").arg(releases[r]->name(), lambdas ? tr("give lengths: 550[nm], 450[nm]") : why));
            continue;
        }
        for (double l : *lambdas) {
            if (!(l > 0)) {
                problem(tr("%1: a wavelength must be more than 0").arg(releases[r]->name()));
                continue;
            }
            releaseWaves[r].push_back(l);
            if (std::find(a_waves.begin(), a_waves.end(), l) == a_waves.end()) a_waves.push_back(l);
        }
    }
    const int W = int(a_waves.size());

    // Media: a material's index at each wavelength (its dispersion), or the
    // feature's expressions - of x, y, z, another physics' field, lambda0 -
    // compiled for each wavelength.
    const std::vector<const Node*> material = materials();
    a_media.assign(topo.domains.size(), Medium());
    auto spatial = [&](const Expression& e) { return !e.variables().isEmpty(); };
    auto compileAt = [&](const QString& text, const Node& feature, const QString& key, double lambda) {
        Scope sc(&a_s.pointScope());
        sc.setConstant(QStringLiteral("lambda0"), lambda, Dim::length());
        const Expression e = Expression::compile(text, sc);
        if (!e.isValid()) {
            const PropertyDef* p = feature.kind() ? feature.kind()->property(key) : nullptr;
            problem(tr("%1 of %2: %3").arg(p ? p->label : key, feature.name(), e.error()));
            return e;
        }
        for (int slot : e.variables()) {
            const Solution3::VariableDef& d = a_s.definitions()[std::size_t(slot)];
            if (d.field >= 0) a_reads.insert(d.field);
        }
        return e;
    };
    for (int d : domains) {
        Medium& m = a_media[std::size_t(d)];
        const Node* mf = mediumOf[std::size_t(d)];
        const Node* mat = material[std::size_t(d)];
        const bool user = mf && mf->text(QStringLiteral("source")) == QLatin1String("user");
        const QString where = tr("domain %1 (%2)").arg(d + 1).arg(topo.objectNames.value(topo.domains[std::size_t(d)].owner));
        m.n.assign(std::size_t(W), NaN);
        m.kappa.assign(std::size_t(W), 0.0);
        if (user) {
            const QString nText = mf->text(QStringLiteral("n")), kText = mf->text(QStringLiteral("kappa"));
            if (nText.trimmed().isEmpty()) {
                problem(tr("%1: give its refractive index n").arg(where));
                continue;
            }
            m.nExpr.resize(std::size_t(W));
            m.kappaExpr.resize(std::size_t(W));
            bool ok = true;
            for (int w = 0; w < W; ++w) {
                m.nExpr[std::size_t(w)] = compileAt(nText, *mf, QStringLiteral("n"), a_waves[std::size_t(w)]);
                ok = ok && m.nExpr[std::size_t(w)].isValid();
                if (!kText.trimmed().isEmpty()) {
                    m.kappaExpr[std::size_t(w)] = compileAt(kText, *mf, QStringLiteral("kappa"), a_waves[std::size_t(w)]);
                    ok = ok && m.kappaExpr[std::size_t(w)].isValid();
                }
            }
            if (!ok) continue;
            for (int w = 0; w < W; ++w) {
                const Expression& ne = m.nExpr[std::size_t(w)];
                const Expression& ke = m.kappaExpr[std::size_t(w)];
                m.graded = m.graded || spatial(ne) || (ke.isValid() && spatial(ke));
                if (ne.isConstant()) m.n[std::size_t(w)] = ne.constant();
                if (ke.isValid() && ke.isConstant()) m.kappa[std::size_t(w)] = ke.constant();
                m.absorbing = m.absorbing || (ke.isValid() && !(ke.isConstant() && ke.constant() == 0));
                if (ne.isConstant() && !(ne.constant() > 0)) problem(tr("%1: its refractive index must be more than 0").arg(where));
            }
        } else if (mat) {
            for (int w = 0; w < W; ++w) {
                const cd nk = std::sqrt(relativePermittivity(*mat, a_waves[std::size_t(w)], constants));
                m.n[std::size_t(w)] = std::abs(nk.real());
                m.kappa[std::size_t(w)] = std::abs(nk.imag());
                m.absorbing = m.absorbing || m.kappa[std::size_t(w)] > 0;
            }
            if (W > 0 && qucs_s::fem::detail::Problem::materialProperty(*mat, QStringLiteral("n"), &constants).trimmed().isEmpty()
                && qucs_s::fem::detail::Problem::materialProperty(*mat, QStringLiteral("epsilonr"), &constants).trimmed().isEmpty()) {
                problem(tr("%1: its material has no refractive index n").arg(where));
                continue;
            }
        } else {
            problem(tr("%1: it has no material, nor a Medium Properties of its own index").arg(where));
            continue;
        }
        m.defined = true;
    }

    // The plan's boundaries: each segment's pieces, by plan domain - the
    // walls' lines.
    const Topology& plan = *topo.plan;
    a_pieces.clear();
    a_planPieces.assign(plan.domains.size(), {});
    for (int sIdx = 0; sIdx < int(plan.segments.size()); ++sIdx) {
        const Topology::Segment& seg = plan.segments[std::size_t(sIdx)];
        std::vector<Piece> made;
        const Curve* curve = seg.curve >= 0 && seg.curve < int(plan.curves.size()) ? &plan.curves[std::size_t(seg.curve)] : nullptr;
        if (curve && curve->kind == Curve::Arc) {
            Piece p;
            p.arc = true;
            p.c = curve->c * unit;
            p.u = curve->a * unit;
            p.v = curve->b * unit;
            p.tlo = std::min(seg.t0, seg.t1);
            p.thi = std::max(seg.t0, seg.t1);
            made.push_back(p);
        } else if (curve && curve->kind == Curve::Polyline) {
            const double lo = std::min(seg.t0, seg.t1), hi = std::max(seg.t0, seg.t1);
            std::vector<QPointF> pts{curve->at(lo) * unit};
            for (int k = int(std::floor(lo)) + 1; k < hi; ++k) pts.push_back(curve->at(k) * unit);
            pts.push_back(curve->at(hi) * unit);
            for (std::size_t k = 0; k + 1 < pts.size(); ++k) {
                Piece p;
                p.a = pts[k];
                p.b = pts[k + 1];
                made.push_back(p);
            }
        } else {
            Piece p;
            p.a = plan.vertices[std::size_t(seg.v0)] * unit;
            p.b = plan.vertices[std::size_t(seg.v1)] * unit;
            made.push_back(p);
        }
        for (Piece& p : made) {
            p.segment = sIdx;
            const int index = int(a_pieces.size());
            a_pieces.push_back(p);
            if (seg.left >= 0) a_planPieces[std::size_t(seg.left)].push_back(index);
            if (seg.right >= 0 && seg.right != seg.left) a_planPieces[std::size_t(seg.right)].push_back(index);
        }
    }

    // The faces' rules (the last feature on a face wins; a detector kept with
    // what else is there).
    a_rules.assign(topo.faces.size(), Rule());
    a_detectors.clear();
    for (const Node* bf : boundaryFeatures) {
        const QVector<int> picked = resolveSelection3(topo, model, Level::Boundary, bf->selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(bf->name(), why));
        const QString t = bf->type;
        if (t == QLatin1String("rays/detector")) {
            Detector det;
            det.name = bf->text(QStringLiteral("name"));
            for (const Detector& other : a_detectors)
                if (other.name == det.name) problem(tr("two detectors are named %1").arg(det.name));
            const int index = int(a_detectors.size());
            a_detectors.push_back(det);
            for (int fc : picked) {
                if (fc < 0 || fc >= int(a_rules.size())) continue;
                a_rules[std::size_t(fc)].detector = index;
                a_rules[std::size_t(fc)].detectorStops = bf->flag(QStringLiteral("stop"));
            }
            continue;
        }
        for (int fc : picked) {
            if (fc < 0 || fc >= int(a_rules.size())) continue;
            Rule& r = a_rules[std::size_t(fc)];
            if (t == QLatin1String("rays/mirror")) {
                r.kind = Rule::Mirror;
                const std::optional<double> R = evaluateConstant(bf->text(QStringLiteral("R")), constants, Dim(), &why);
                if (!R || *R < 0 || *R > 1) problem(tr("%1: its reflectance: %2").arg(bf->name(), R ? tr("from 0 to 1") : why));
                else r.reflectance = *R;
            } else if (t == QLatin1String("rays/absorber")) {
                r.kind = Rule::Absorber;
            } else if (t == QLatin1String("rays/coating")) {
                r.kind = Rule::Interface;
                r.coating = true;
            }
        }
    }

    // Releases.
    a_releases.clear();
    Expression::Options inUnit;
    inUnit.lengthUnit = unit;
    inUnit.numbersAreLengths = true;
    // A point "x, y, z" in the geometry's unit (m); a direction "x, y, z".
    auto triple = [&](const QString& text, bool lengths, const QString& where, const QString& what, bool* ok) {
        const QStringList parts = text.split(QLatin1Char(','));
        double c[3] = {0, 0, 0};
        *ok = parts.size() == 3;
        for (int j = 0; j < 3 && *ok; ++j) {
            const Expression e = lengths ? Expression::compile(parts[j].trimmed(), constants, inUnit) : Expression::compile(parts[j].trimmed(), constants);
            *ok = e.isValid() && e.isConstant() && std::isfinite(e.constant());
            if (*ok) c[j] = lengths ? e.constant() * unit : e.constant();
        }
        if (!*ok) problem(tr("%1: its %2 is x, y, z - three numbers or parameters split by commas%3").arg(where, what, lengths ? tr(", in the geometry's unit") : QString()));
        return Vec3{c[0], c[1], c[2]};
    };
    auto direction = [&](const Node& rf, const QString& where, bool* ok) {
        const Vec3 d = triple(rf.text(QStringLiteral("direction")), false, where, tr("direction"), ok);
        if (*ok && !(norm(d) > 0)) {
            problem(tr("%1: its direction is nought").arg(where));
            *ok = false;
        }
        return unitOf(d);
    };
    auto angle = [&](const QString& text, const QString& where) {
        const std::optional<double> a = evaluateConstant(text, constants, Dim(), &why);
        if (!a) {
            problem(tr("%1: its angle: %2").arg(where, why));
            return 0.0;
        }
        return text.contains(QLatin1String("[rad]")) ? *a : *a * M_PI / 180;
    };
    const double golden = M_PI * (3 - std::sqrt(5.0));
    int index = 0;
    for (std::size_t r = 0; r < releases.size(); ++r) {
        const Node* rf = releases[r];
        const QString where = rf->name();
        if (releaseWaves[r].empty()) continue;
        const int count = std::clamp(rf->integer(QStringLiteral("count")), 1, 100000);
        const std::optional<double> P0 = evaluateConstant(rf->text(QStringLiteral("P0")), constants, Dim::power(), &why);
        if (!P0 || *P0 < 0) {
            problem(tr("%1: its power: %2").arg(where, P0 ? tr("it must be 0 or more") : why));
            continue;
        }
        const QString pol = rf->text(QStringLiteral("polarization"));
        bool linear = false;
        Vec3 evec;
        if (pol == QLatin1String("linear")) {
            bool ok = false;
            evec = triple(rf->text(QStringLiteral("evector")), false, where, tr("electric field's direction"), &ok);
            if (!ok) continue;
            linear = true;
        } else if (pol == QLatin1String("s") || pol == QLatin1String("p")) {
            problem(tr("%1: s and p are a plane's polarizations - in 3D give unpolarized, or linear and its E").arg(where));
            continue;
        }
        std::vector<std::pair<Vec3, Vec3>> rays;   // point, direction
        std::vector<double> weights;
        bool ok = true;
        if (rf->type == QLatin1String("rays/point")) {
            // Evenly in solid angle over a cone (a golden spiral on its cap):
            // each ray the same power.
            const Vec3 p = triple(rf->text(QStringLiteral("origin")), true, where, tr("point"), &ok);
            const Vec3 axis = ok ? direction(*rf, where, &ok) : Vec3{1, 0, 0};
            if (!ok) continue;
            const double half = std::clamp(angle(rf->text(QStringLiteral("spread")), where), 0.0, M_PI);
            const Vec3 u = across(axis), v = cross(axis, u);
            for (int k = 0; k < count; ++k) {
                const double c = count == 1 ? 1.0 : 1 - (1 - std::cos(half)) * (k + 0.5) / count;
                const double sn = std::sqrt(std::max(0.0, 1 - c * c)), phi = golden * k;
                const Vec3 d = unitOf(axis * c + (u * std::cos(phi) + v * std::sin(phi)) * sn);
                rays.push_back({p, d});
                weights.push_back(1);
            }
        } else if (rf->type == QLatin1String("rays/beam")) {
            // Parallel rays over a disc across the direction (a golden
            // spiral: evenly by area), uniform or Gaussian.
            const Vec3 c = triple(rf->text(QStringLiteral("origin")), true, where, tr("centre"), &ok);
            const Vec3 axis = ok ? direction(*rf, where, &ok) : Vec3{1, 0, 0};
            if (!ok) continue;
            const std::optional<double> R = evaluateConstant(rf->text(QStringLiteral("radius")), constants, Dim::length(), &why);
            if (!R || *R < 0) {
                problem(tr("%1: its radius: %2").arg(where, R ? tr("it must be 0 or more") : why));
                continue;
            }
            const bool gaussian = rf->text(QStringLiteral("profile")) == QLatin1String("gaussian");
            double waist = 0;
            if (gaussian) {
                const std::optional<double> w = evaluateConstant(rf->text(QStringLiteral("waist")), constants, Dim::length(), &why);
                if (!w || !(*w > 0)) {
                    problem(tr("%1: its waist: %2").arg(where, w ? tr("it must be more than 0") : why));
                    continue;
                }
                waist = *w;
            }
            const Vec3 u = across(axis), v = cross(axis, u);
            for (int k = 0; k < count; ++k) {
                const double rr = count == 1 ? 0.0 : *R * std::sqrt((k + 0.5) / count), phi = golden * k;
                rays.push_back({c + (u * std::cos(phi) + v * std::sin(phi)) * rr, axis});
                weights.push_back(gaussian ? std::exp(-2 * rr * rr / (waist * waist)) : 1.0);
            }
        } else {
            // From faces, evenly by area, normal to them into the physics.
            const QVector<int> picked = resolveSelection3(topo, model, Level::Boundary, rf->selection(), &why);
            struct Tri {
                Vec3 a, b, c, inward;
                double area;
            };
            std::vector<Tri> tris;
            double total = 0;
            for (int fc : picked) {
                if (fc < 0 || fc >= int(topo.faces.size())) continue;
                const Topology3::Face& face = topo.faces[std::size_t(fc)];
                const bool frontIn = face.front >= 0 && f.domains[std::size_t(face.front)];
                for (const auto& t : topo.faceTriangles(fc)) {
                    Tri tr3{times(t[0], unit), times(t[1], unit), times(t[2], unit), {}, 0};
                    const Vec3 n = cross(tr3.b - tr3.a, tr3.c - tr3.a);
                    tr3.area = norm(n) / 2;
                    if (!(tr3.area > 0)) continue;
                    // (Counter-clockwise from its front: its normal the front's.)
                    tr3.inward = frontIn ? unitOf(n) : times(unitOf(n), -1);
                    tris.push_back(tr3);
                    total += tr3.area;
                }
            }
            if (!(total > 0)) {
                problem(tr("%1 is on no face").arg(where));
                continue;
            }
            std::size_t j = 0;
            double before = 0;
            for (int k = 0; k < count; ++k) {
                const double at = (k + 0.5) / count * total;
                while (j + 1 < tris.size() && before + tris[j].area < at) before += tris[j++].area;
                const Tri& t = tris[j];
                const double r1 = std::clamp((at - before) / t.area, 0.0, 1.0), r2 = std::fmod(k * 0.6180339887498949, 1.0);
                const double sq = std::sqrt(r1);
                const Vec3 p = t.a * (1 - sq) + t.b * (sq * (1 - r2)) + t.c * (sq * r2);
                rays.push_back({p + t.inward * (1e-9 * a_size), t.inward});
                weights.push_back(1);
            }
        }
        double sum = 0;
        for (double w : weights) sum += w;
        for (double lam : releaseWaves[r]) {
            const int wave = int(std::find(a_waves.begin(), a_waves.end(), lam) - a_waves.begin());
            for (std::size_t k = 0; k < rays.size(); ++k) {
                Release rl;
                rl.p = rays[k].first;
                rl.d = rays[k].second;
                rl.lambda = lam;
                rl.wave = wave;
                rl.power = sum > 0 ? *P0 * weights[k] / sum : 0;
                rl.linear = linear;
                if (linear) {
                    rl.e = evec - rl.d * dot(evec, rl.d);
                    if (!(norm(rl.e) > 1e-9 * norm(evec))) {
                        problem(tr("%1: its electric field lies along a ray - E is across the rays").arg(where));
                        ok = false;
                        break;
                    }
                    rl.e = unitOf(rl.e);
                }
                rl.index = ++index;
                a_releases.push_back(rl);
            }
            if (!ok) break;
        }
    }
    if (a_releases.empty() && !domains.isEmpty() && a_problems.isEmpty())
        problem(tr("%1 releases no rays: add a release (from a point, a beam or faces)").arg(a_node->name()));
    if (!a_problems.isEmpty()) {
        *error = a_problems.join(QLatin1Char('\n'));
        return false;
    }
    return true;
}

bool RayProblem3::indexAt(int domain, int wave, const Vec3& p, PointEvaluator3& ev, double* n, double* kappa, bool strict) const
{
    const Medium& m = a_media[std::size_t(domain)];
    if (!m.defined) return false;
    if (!m.graded && std::isfinite(m.n[std::size_t(wave)])) {
        *n = m.n[std::size_t(wave)];
        *kappa = m.kappa[std::size_t(wave)];
        return true;
    }
    // At the point, in a prism of that domain (on its boundary: nudged into
    // it).
    const Topology3& topo = a_s.topology();
    bool found = ev.at(p) && ev.domain() == domain;
    if (!found) {
        const Vec3 inside = times(topo.domains[std::size_t(domain)].inside, topo.unitScale);
        bool near = false;
        for (double frac : {1e-6, 1e-4, 1e-2}) {
            if (strict && frac > 1e-6) break;
            if (ev.at(p + (inside - p) * frac) && ev.domain() == domain) {
                found = true;
                near = frac < 1e-3;
                break;
            }
        }
        if (strict && !found) return false;
        if (!found && !(ev.at(inside) && ev.domain() == domain)) return false;
        // Read at p itself (its coordinates; the fields a hair in): not at
        // the point nudged in, n from elsewhere along the boundary.
        if (near) ev.at(ev.prism(), ev.xi(), ev.eta(), ev.zeta(), p);
    }
    *n = ev.eval(m.nExpr[std::size_t(wave)]);
    *kappa = m.kappaExpr[std::size_t(wave)].isValid() ? ev.eval(m.kappaExpr[std::size_t(wave)]) : 0.0;
    return std::isfinite(*n) && *n > 0;
}

void RayProblem3::depositAlong(const Vec3& a, const Vec3& b, double p0, double alpha, std::vector<double>& deposit, PointEvaluator3& ev) const
{
    if (!(alpha > 0) || !(p0 > 0)) return;
    const double L = norm(b - a);
    if (!(L > 0)) return;
    // Pieces about a quarter of the mesh's mean size each.
    const int pieces = std::clamp(int(std::ceil(L / (a_h / 4))), 1, 10000);
    for (int k = 0; k < pieces; ++k) {
        const double s0 = L * k / pieces, s1 = L * (k + 1) / pieces;
        const double lost = p0 * (std::exp(-alpha * s0) - std::exp(-alpha * s1));
        if (ev.at(a + (b - a) * ((s0 + s1) / 2 / L)) && ev.prism() >= 0) deposit[std::size_t(ev.prism())] += lost;
    }
}

Exit RayProblem3::exitOf(const Vec3& p, const Vec3& d, int pd, int k, double most) const
{
    Exit e;
    // Its floors: the level above, or below.
    if (d.z > 0) {
        const double s = (a_levels[std::size_t(k + 1)] - p.z) / d.z;
        if (s >= 0 && s < e.s) e = Exit{s, true, true, {0, 0, 1}, -1};
    } else if (d.z < 0) {
        const double s = (a_levels[std::size_t(k)] - p.z) / d.z;
        if (s >= 0 && s < e.s) e = Exit{s, true, false, {0, 0, -1}, -1};
    }
    // Its walls: the plan domain's lines and arcs met by the ray's plan part.
    const QPointF d2(d.x, d.y);
    const double across2 = norm2(d2);
    if (across2 > 1e-12) {
        WallHit hit;
        hit.s = std::min(e.s, most) * (1 + 1e-12);
        const double eps = 1e-9 * a_size / across2;
        for (int pi : a_planPieces[std::size_t(pd)]) intersect(a_pieces[std::size_t(pi)], QPointF(p.x, p.y), d2, eps, hit);
        if (hit.segment >= 0 && hit.s < e.s) e = Exit{hit.s, false, false, {hit.normal.x(), hit.normal.y(), 0}, hit.segment};
    }
    if (e.s > most) e = Exit();
    return e;
}

void RayProblem3::trace(const Release& release, Traced& out, std::vector<double>& deposit, PointEvaluator3& ev, const std::function<bool()>& stop) const
{
    const Topology3& topo = a_s.topology();
    const Topology& plan = *topo.plan;
    const Field3& f = a_s.fields()[std::size_t(a_fi)];
    const double unitScale = topo.unitScale;
    const int S = topo.slabs(), L = int(topo.levels.size());
    struct Ray {
        Vec3 p, d;
        Polarization pol;
        double opl = 0, length = 0;
        // (Its interactions - where it is reflected or split, at a mirror,
        // an index step, a coating - against the physics' most; its plain
        // crossings - a level or a wall with the same index each side, a
        // detector that lets it by - apart, against a bound of their own: a
        // ray up beside many layers not stopped short by them.)
        int pd = -1, k = -1, interactions = 0, crossings = 0;
    };
    std::vector<Ray> stack;
    Ray first;
    first.p = release.p;
    first.d = unitOf(release.d);
    if (release.linear) {
        first.pol.e1 = release.e;
        first.pol.J[0][0] = release.power;
    } else {
        first.pol.e1 = across(first.d);
        first.pol.J[0][0] = first.pol.J[1][1] = release.power / 2;
    }
    first.pd = plan.domainAt(QPointF(release.p.x / unitScale, release.p.y / unitScale));
    first.k = topo.slabAt(release.p.z / unitScale);
    stack.push_back(first);
    const double floorPower = a_threshold * release.power;
    const double lambda = release.lambda;
    const int wave = release.wave;
    while (!stack.empty()) {
        if (out.rays >= a_maxRays || stop()) break;
        Ray ray = stack.back();
        stack.pop_back();
        ++out.rays;
        Path path;
        path.lambda = lambda;
        path.index = release.index;
        auto mark = [&] { path.points.push_back({ray.p.x, ray.p.y, ray.p.z, ray.pol.power(), ray.opl}); };
        mark();
        int status = 0;
        while (true) {
            const double P = ray.pol.power();
            const int domain = cellDomain(ray.pd, ray.k);
            if (domain < 0 || !f.domains[std::size_t(domain)]) {
                status = 3;   // outside the physics
                break;
            }
            if (P <= floorPower || P <= 0) {
                status = 4;
                break;
            }
            if (ray.interactions >= a_maxInteractions || ray.crossings >= MaxCrossings || ray.length >= a_maxLength) {
                status = 0;
                break;
            }
            if (((ray.interactions + ray.crossings) & 63) == 63 && stop()) {
                status = 0;
                break;
            }
            const Medium& m = a_media[std::size_t(domain)];
            double n = 1, kappa = 0;
            if (!indexAt(domain, wave, ray.p, ev, &n, &kappa)) {
                status = 3;
                break;
            }
            Exit exit;
            double travelled = 0;
            if (!m.graded) {
                exit = exitOf(ray.p, ray.d, ray.pd, ray.k, Inf);
                if (!std::isfinite(exit.s)) {
                    status = 3;   // (a gap in the walls: lost)
                    break;
                }
                travelled = exit.s;
                const double alpha = 4 * M_PI * kappa / lambda;
                const Vec3 end = ray.p + ray.d * exit.s;
                if (alpha > 0) {
                    depositAlong(ray.p, end, P, alpha, deposit, ev);
                    ray.pol.scale(std::exp(-alpha * exit.s));
                }
                ray.opl += n * exit.s;
                ray.p = end;
            } else {
                // The ray equation, d(n dr/ds)/ds = ∇n, by RK4 in steps of a
                // third of the mesh's size, until it leaves its cell; its
                // optical path by the same weights (by the trapezoid it was
                // second-order, 1e-8 m off over 10 mm, moving with the
                // mesh's step).
                const double h = a_h / 3;
                auto at = [&](const Vec3& p, double* nn, Vec3* grad) {
                    double kk = 0;
                    if (!indexAt(domain, wave, p, ev, nn, &kk)) return false;
                    // ∇n by differences either side, one-sided where the
                    // other is not in the domain, to second order (a point
                    // beyond nudged back in, from elsewhere along the
                    // boundary, a ray crossing between two graded domains
                    // bent there; one-sided to first order, by n'' dl).
                    // (n at p itself: on the boundary read at p, in or on
                    // the domain; else - p not the domain's - first order
                    // from the two points beyond it.)
                    const double dl = 1e-3 * h;
                    double atP = 0;
                    int pIn = -1;   // whether p is in or on the domain, once asked
                    auto slope = [&](const Vec3& du) {
                        double up = 0, down = 0, far = 0;
                        const bool hasUp = indexAt(domain, wave, p + du, ev, &up, &kk, true);
                        const bool hasDown = indexAt(domain, wave, p - du, ev, &down, &kk, true);
                        if (hasUp && hasDown) return (up - down) / (2 * dl);
                        const double sign = hasUp ? 1 : -1;
                        const double near1 = hasUp ? up : down;
                        if (!(hasUp || hasDown) || !indexAt(domain, wave, p + du * (2 * sign), ev, &far, &kk, true)) return 0.0;
                        if (pIn < 0) pIn = indexAt(domain, wave, p, ev, &atP, &kk, true) ? 1 : 0;
                        if (pIn == 1) return sign * (-3 * atP + 4 * near1 - far) / (2 * dl);
                        return sign * (far - near1) / dl;
                    };
                    *grad = Vec3{slope(Vec3{dl, 0, 0}), slope(Vec3{0, dl, 0}), slope(Vec3{0, 0, dl})};
                    return true;
                };
                Vec3 r = ray.p, T = ray.d * n, dEnd = ray.d;
                bool crossed = false, lost = false;
                // One RK4 step of length hs from (r, T): its end, its T
                // there, and its optical path ∫ n ds by the same weights
                // (the path one more component of the system).
                struct Step {
                    Vec3 r, T;
                    double opl = 0;
                    bool ok = false;
                };
                auto rk4 = [&](const Vec3& r0, const Vec3& t0, double hs) {
                    Step out;
                    double n1 = 0, n2 = 0, n3 = 0, n4 = 0;
                    Vec3 g1, g2, g3, g4;
                    if (!at(r0, &n1, &g1)) return out;
                    const Vec3 k1r = times(t0, 1 / n1), k1t = g1;
                    if (!at(r0 + k1r * (hs / 2), &n2, &g2)) n2 = n1, g2 = g1;
                    const Vec3 k2r = times(t0 + k1t * (hs / 2), 1 / n2), k2t = g2;
                    if (!at(r0 + k2r * (hs / 2), &n3, &g3)) n3 = n1, g3 = g1;
                    const Vec3 k3r = times(t0 + k2t * (hs / 2), 1 / n3), k3t = g3;
                    if (!at(r0 + k3r * hs, &n4, &g4)) n4 = n1, g4 = g1;
                    const Vec3 k4r = times(t0 + k3t * hs, 1 / n4), k4t = g4;
                    out.r = r0 + (k1r + k2r * 2 + k3r * 2 + k4r) * (hs / 6);
                    out.T = t0 + (k1t + k2t * 2 + k3t * 2 + k4t) * (hs / 6);
                    out.opl = (n1 + 2 * n2 + 2 * n3 + n4) * (hs / 6);
                    out.ok = true;
                    return out;
                };
                // (The step: h, halved where a landing is not found, doubled
                // back after each step taken.)
                double hs = h;
                for (int step = 0; step < 1000000; ++step) {
                    if ((step & 4095) == 4095 && stop()) {
                        lost = true;
                        break;
                    }
                    const Step full = rk4(r, T, hs);
                    if (!full.ok) {
                        lost = true;
                        break;
                    }
                    const Vec3 chord = full.r - r;
                    const double clen = norm(chord);
                    double kHere = 0;
                    if (m.absorbing) {
                        double nn = 0;
                        indexAt(domain, wave, r, ev, &nn, &kHere);
                    }
                    const double alpha = 4 * M_PI * kHere / lambda;
                    const Exit e2 = clen > 0 ? exitOf(r, times(chord, 1 / clen), ray.pd, ray.k, clen) : Exit();
                    if (std::isfinite(e2.s)) {
                        // Its last step shortened to end on the face: the
                        // fraction whose chord meets the face at its end, by
                        // a few rounds from the full step's - the path, its
                        // length and its direction there the curve's, not
                        // the chord's (cut along the chord, its path there
                        // first-order, and the direction it leaves in the
                        // chord's, bent back at each face crossed).
                        double f = e2.s / clen;
                        Step part;
                        Exit ex = e2;
                        for (int round = 0; round < 6; ++round) {
                            const Step tryStep = rk4(r, T, f * hs);
                            if (!tryStep.ok) break;
                            const Vec3 c = tryStep.r - r;
                            const double cl = norm(c);
                            const Exit e3 = cl > 0 ? exitOf(r, times(c, 1 / cl), ray.pd, ray.k, 2 * cl) : Exit();
                            if (!std::isfinite(e3.s)) break;
                            part = tryStep;
                            ex = e3;
                            const double ratio = e3.s / cl;
                            f *= ratio;
                            if (std::abs(ratio - 1) < 1e-13) break;
                        }
                        Vec3 end, along;
                        double length = 0;
                        bool retry = false;
                        if (part.ok) {
                            const Step last = rk4(r, T, f * hs);
                            if (last.ok) part = last;
                            // (Found only where the step's own chord meets a
                            // face at its end: the rounds swinging between
                            // two - a corner's face the chord meets, a face
                            // beyond it its extension does - the last of them
                            // ended short of both, and the ray, put there, went
                            // on as through the one it never reached.)
                            const Vec3 c = part.r - r;
                            const double cl = norm(c);
                            const Exit ec = cl > 0 ? exitOf(r, times(c, 1 / cl), ray.pd, ray.k, (1 + 1e-6) * cl) : Exit();
                            if (std::isfinite(ec.s) && ec.s >= (1 - 1e-6) * cl)
                                ex = ec;
                            else
                                part = Step();
                        }
                        if (part.ok) {
                            const Vec3 c = part.r - r;
                            along = times(c, 1 / norm(c));
                            end = r + times(along, std::min(ex.s, norm(c)));
                            ray.opl += part.opl;
                            length = f * hs;
                            dEnd = unitOf(part.T);
                        } else if (hs > 1e-6 * h) {
                            // (Not found: its chord met a corner its curve
                            // passes - the chord on the curve's inner side, a
                            // corner in between - and the step is taken again
                            // at half its length, the chord nearer the curve
                            // by four, until it meets the corner no more or a
                            // face the curve does cross. Cut along the chord,
                            // the ray was put on a face it never reached.)
                            hs /= 2;
                            retry = true;
                        } else {
                            // (Still not found, the step a millionth of h:
                            // cut along the chord, as a step of a straight
                            // line.)
                            along = times(chord, 1 / clen);
                            end = r + times(along, e2.s);
                            ray.opl += full.opl * (e2.s / clen);
                            length = e2.s;
                            dEnd = along;
                            ex = e2;
                        }
                        if (!retry) {
                            const double seg = norm(end - r);
                            if (alpha > 0) {
                                depositAlong(r, end, ray.pol.power(), alpha, deposit, ev);
                                ray.pol.scale(std::exp(-alpha * seg));
                            }
                            travelled += length;
                            r = end;
                            exit = ex;
                            crossed = true;
                            break;
                        }
                        continue;
                    }
                    if (alpha > 0) {
                        depositAlong(r, full.r, ray.pol.power(), alpha, deposit, ev);
                        ray.pol.scale(std::exp(-alpha * clen));
                    }
                    ray.opl += full.opl;
                    travelled += hs;
                    r = full.r;
                    T = full.T;
                    hs = std::min(h, 2 * hs);
                    if (step % 16 == 0) path.points.push_back({r.x, r.y, r.z, ray.pol.power(), ray.opl});
                    if (ray.length + travelled >= a_maxLength || ray.pol.power() <= floorPower) break;
                }
                // (Its polarization carried along as the direction turns:
                // its basis turned with it, e1 kept across.)
                const Vec3 dNew = crossed ? dEnd : unitOf(T);
                ray.pol.e1 = unitOf(ray.pol.e1 - dNew * dot(ray.pol.e1, dNew));
                if (!(norm(ray.pol.e1) > 0.5)) ray.pol.e1 = across(dNew);
                ray.p = r;
                ray.d = dNew;
                if (lost) {
                    status = 3;
                    break;
                }
                if (!crossed) {
                    ray.length += travelled;
                    continue;
                }
            }
            ray.length += travelled;
            mark();
            ++ray.crossings;
            // Into the next cell: across a level, or a wall.
            int npd = ray.pd, nk = ray.k, face = -1;
            if (exit.floor) {
                nk = exit.up ? ray.k + 1 : ray.k - 1;
                const int level = exit.up ? ray.k + 1 : ray.k;
                face = topo.floorFace[std::size_t(ray.pd * L + level)];
            } else {
                const Topology::Segment& seg = plan.segments[std::size_t(exit.segment)];
                npd = seg.left == ray.pd ? seg.right : seg.left;
                if (seg.boundary >= 0) face = topo.wallFace[std::size_t(seg.boundary * S + ray.k)];
            }
            const int other = cellDomain(npd, nk);
            const Rule rule = face >= 0 ? a_rules[std::size_t(face)] : Rule();
            if (face < 0 && other == domain) {
                ray.pd = npd;
                ray.k = nk;
                continue;
            }
            Vec3 N = exit.normal;
            if (dot(N, ray.d) > 0) N = times(N, -1);   // against the ray
            if (rule.detector >= 0) {
                DetectorHit dh;
                dh.detector = rule.detector;
                dh.x = ray.p.x;
                dh.y = ray.p.y;
                dh.z = ray.p.z;
                dh.power = ray.pol.power();
                dh.opl = ray.opl;
                // (Its polarization in x, y, z: B Re J Bᵀ, B its basis' two
                // vectors - summed over the rays, a frame they share.)
                const Vec3 b1 = ray.pol.e1, b2 = cross(ray.d, ray.pol.e1);
                const double j11 = ray.pol.J[0][0].real(), j22 = ray.pol.J[1][1].real(), j12 = ray.pol.J[0][1].real();
                auto at = [&](double u1, double u2, double v1, double v2) { return u1 * v1 * j11 + u2 * v2 * j22 + (u1 * v2 + u2 * v1) * j12; };
                dh.m[0] = at(b1.x, b2.x, b1.x, b2.x);
                dh.m[1] = at(b1.y, b2.y, b1.y, b2.y);
                dh.m[2] = at(b1.z, b2.z, b1.z, b2.z);
                dh.m[3] = at(b1.x, b2.x, b1.y, b2.y);
                dh.m[4] = at(b1.x, b2.x, b1.z, b2.z);
                dh.m[5] = at(b1.y, b2.y, b1.z, b2.z);
                out.hits.push_back(dh);
                if (rule.detectorStops) {
                    status = 2;
                    break;
                }
            }
            if (rule.kind == Rule::Absorber) {
                out.absorbedWalls += ray.pol.power();
                status = 1;
                break;
            }
            // The plane of incidence: s across it, p = k × s for each ray.
            const double cosi = std::clamp(-dot(ray.d, N), 0.0, 1.0);
            Vec3 s = cross(ray.d, N);
            s = norm(s) > 1e-9 ? unitOf(s) : ray.pol.e1;
            const Vec3 reflected = unitOf(ray.d + N * (2 * cosi));
            // J in (s, p): E_s = c E1 + sn E2, E_p = -sn E1 + c E2.
            const Vec3 e2 = cross(ray.d, ray.pol.e1);
            const double c = dot(ray.pol.e1, s), sn = dot(e2, s);
            const double U[2][2] = {{c, sn}, {-sn, c}};
            cd Jsp[2][2];
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) {
                    cd v = 0;
                    for (int a = 0; a < 2; ++a)
                        for (int bb = 0; bb < 2; ++bb) v += U[i][a] * ray.pol.J[a][bb] * U[j][bb];
                    Jsp[i][j] = v;
                }
            auto through = [&](cd rs, cd rp, double factor) {
                Polarization out2;
                out2.e1 = s;
                const cd F[2] = {rs, rp};
                for (int i = 0; i < 2; ++i)
                    for (int j = 0; j < 2; ++j) out2.J[i][j] = F[i] * Jsp[i][j] * std::conj(F[j]) * factor;
                return out2;
            };
            if (rule.kind == Rule::Mirror) {
                // (A perfect conductor's: E's tangent reversed - rs -1, rp +1
                // with p = k × s on each side.)
                ++ray.interactions;
                const double r = std::sqrt(rule.reflectance);
                out.absorbedWalls += ray.pol.power() * (1 - rule.reflectance);
                ray.pol = through(-r, r, 1);
                ray.d = reflected;
                continue;
            }
            if (other < 0 || !f.domains[std::size_t(other)]) {
                // The outside: a wall that stops it.
                out.absorbedWalls += ray.pol.power();
                status = 1;
                break;
            }
            double n2 = 1, k2 = 0;
            if (!indexAt(other, wave, ray.p, ev, &n2, &k2)) {
                status = 3;
                break;
            }
            double n1 = n;
            if (m.graded) indexAt(domain, wave, ray.p, ev, &n1, &k2);
            if (std::abs(n2 - n1) < 1e-14 * n1 && !rule.coating) {
                ray.pd = npd;
                ray.k = nk;
                continue;
            }
            ++ray.interactions;
            const double eta = n1 / n2;
            const double sin2t = eta * eta * (1 - cosi * cosi);
            if (sin2t >= 1) {
                // Totally reflected: |rs| = |rp| = 1, their phases kept.
                const cd ct(0, -std::sqrt(sin2t - 1));
                const cd rs = (n1 * cosi - n2 * ct) / (n1 * cosi + n2 * ct), rp = (n2 * cosi - n1 * ct) / (n2 * cosi + n1 * ct);
                ray.pol = through(rs, rp, 1);
                ray.d = reflected;
                continue;
            }
            const double cost = std::sqrt(1 - sin2t);
            const Vec3 refracted = unitOf(ray.d * eta + N * (eta * cosi - cost));
            if (rule.coating) {
                // No reflection: its power all through.
                const double t = std::sqrt(n1 * cosi / (n2 * cost));
                ray.pol = through(t, t, n2 * cost / (n1 * cosi));
            } else {
                const double rs = (n1 * cosi - n2 * cost) / (n1 * cosi + n2 * cost), rp = (n2 * cosi - n1 * cost) / (n2 * cosi + n1 * cost);
                const double ts = 2 * n1 * cosi / (n1 * cosi + n2 * cost), tp = 2 * n1 * cosi / (n2 * cosi + n1 * cost);
                if (a_reflections) {
                    Ray back = ray;
                    back.pol = through(rs, rp, 1);
                    back.d = reflected;
                    if (back.pol.power() > floorPower) stack.push_back(back);
                }
                ray.pol = through(ts, tp, n2 * cost / (n1 * cosi));
            }
            ray.d = refracted;
            ray.pd = npd;
            ray.k = nk;
        }
        path.status = status;
        if (path.points.size() < 2 || norm(Vec3{path.points.back()[0], path.points.back()[1], path.points.back()[2]} - ray.p) > 0) mark();
        out.paths.push_back(std::move(path));
    }
}

bool RayProblem3::solve(const Options3& o, QString* error)
{
    Field3& f = field();
    const Mesh3& mesh = a_s.mesh();
    const int np = int(mesh.prisms.size());
    const int count = int(a_releases.size());
    std::vector<Traced> traced(static_cast<std::size_t>(count));
    const int threads = count < 8 ? 1 : std::clamp(int(std::thread::hardware_concurrency()), 1, 16);
    std::vector<std::vector<double>> deposits(std::size_t(threads), std::vector<double>(std::size_t(np), 0.0));
    std::mutex asking;
    std::atomic<bool> stopped{false};
    auto stop = [&]() -> bool {
        if (stopped.load(std::memory_order_relaxed)) return true;
        std::lock_guard<std::mutex> lock(asking);
        if (o.cancelled && o.cancelled()) stopped = true;
        return stopped.load();
    };
    auto work = [&](int thread, int begin, int end) {
        PointEvaluator3 ev(a_s);
        for (int k = begin; k < end; ++k) trace(a_releases[std::size_t(k)], traced[std::size_t(k)], deposits[std::size_t(thread)], ev, stop);
    };
    if (threads == 1) work(0, 0, count);
    else {
        std::vector<std::thread> pool;
        const int chunk = (count + threads - 1) / threads;
        for (int k = 0; k < threads; ++k) {
            const int b = k * chunk, e = std::min(count, b + chunk);
            if (b >= e) break;
            pool.emplace_back([&work, k, b, e] { work(k, b, e); });
        }
        for (std::thread& t : pool) t.join();
    }
    if (stopped) {
        *error = tr("cancelled");
        return false;
    }
    std::vector<double> deposit(std::size_t(np), 0.0);
    for (const std::vector<double>& d : deposits)
        for (int i = 0; i < np; ++i) deposit[std::size_t(i)] += d[std::size_t(i)];
    a_released = a_absorbedMedia = a_absorbedWalls = 0;
    a_traced = 0;
    for (Detector& d : a_detectors) d = Detector{d.name};
    for (int k = 0; k < count; ++k) {
        const Traced& t = traced[std::size_t(k)];
        a_released += a_releases[std::size_t(k)].power;
        a_absorbedWalls += t.absorbedWalls;
        a_traced += t.rays;
        for (const DetectorHit& h : t.hits) {
            Detector& d = a_detectors[std::size_t(h.detector)];
            ++d.count;
            d.power += h.power;
            d.px += h.power * h.x;
            d.py += h.power * h.y;
            d.pz += h.power * h.z;
            d.pxx += h.power * h.x * h.x;
            d.pyy += h.power * h.y * h.y;
            d.pzz += h.power * h.z * h.z;
            d.opl += h.power * h.opl;
            for (int j = 0; j < 6; ++j) d.m[j] += h.m[j];
        }
    }
    a_primaries = count;
    // The power absorbed by prism, as a density at the nodes: each node the
    // mean of its absorbing prisms', by volume - its integral kept.
    const Space3& sp = *f.space;
    const double u3 = mesh.unitScale * mesh.unitScale * mesh.unitScale;
    std::vector<double> mass(std::size_t(sp.size()), 0.0), q(std::size_t(sp.size()), 0.0);
    for (int p = 0; p < np; ++p) {
        const auto& pr = mesh.prisms[std::size_t(p)];
        const Vec3 a = mesh.nodes[std::size_t(pr[0])], b = mesh.nodes[std::size_t(pr[1])], c = mesh.nodes[std::size_t(pr[2])];
        const double area = std::abs((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y)) / 2;
        const double volume = area * std::abs(mesh.nodes[std::size_t(pr[3])].z - a.z) * u3;
        a_absorbedMedia += deposit[std::size_t(p)];
        const int d = mesh.domain[std::size_t(p)];
        if (!(volume > 0) || d < 0 || d >= int(a_media.size()) || !a_media[std::size_t(d)].absorbing) continue;
        const double density = deposit[std::size_t(p)] / volume;
        const int* dof = sp.dofs(p);
        for (int k = 0; k < 6; ++k) {
            mass[std::size_t(dof[k])] += volume / 6;
            q[std::size_t(dof[k])] += density * volume / 6;
        }
    }
    f.values.assign(std::size_t(sp.size()), 0.0);
    for (int i = 0; i < sp.size(); ++i)
        if (mass[std::size_t(i)] > 0) f.values[std::size_t(i)] = q[std::size_t(i)] / mass[std::size_t(i)];
    // The paths: [rays, then each: points, λ, release, status, then x, y,
    // z, P, opl a point].
    std::vector<double>& ex = f.extra;
    ex.clear();
    std::size_t total = 0;
    for (const Traced& t : traced) total += t.paths.size();
    ex.push_back(double(total));
    for (const Traced& t : traced)
        for (const Path& p : t.paths) {
            ex.push_back(double(p.points.size()));
            ex.push_back(p.lambda);
            ex.push_back(double(p.index));
            ex.push_back(double(p.status));
            for (const auto& pt : p.points) ex.insert(ex.end(), pt.begin(), pt.end());
        }
    f.solved = true;
    a_s.log << tr("%1: %2 rays released, %3 traced (reflections too)").arg(a_node->name()).arg(a_primaries).arg(a_traced);
    return true;
}

void RayProblem3::setGlobals()
{
    const QString p = field().tag + QLatin1Char('.');
    a_s.setGlobal(p + QStringLiteral("N"), a_primaries, Dim(), tr("rays released"));
    a_s.setGlobal(p + QStringLiteral("Ntraced"), a_traced, Dim(), tr("rays traced, the reflected ones too"));
    a_s.setGlobal(p + QStringLiteral("Pin"), a_released, Dim::power(), tr("power released"));
    a_s.setGlobal(p + QStringLiteral("Pabs"), a_absorbedMedia, Dim::power(), tr("power absorbed in the media"));
    a_s.setGlobal(p + QStringLiteral("Pwall"), a_absorbedWalls, Dim::power(), tr("power stopped by walls, absorbers and mirrors"));
    for (const Detector& d : a_detectors) {
        const QString s = QLatin1Char('_') + d.name;
        const double P = d.power;
        const double x = P > 0 ? d.px / P : NaN, y = P > 0 ? d.py / P : NaN, z = P > 0 ? d.pz / P : NaN;
        const double rms = P > 0 ? std::sqrt(std::max(0.0, d.pxx / P - x * x + d.pyy / P - y * y + d.pzz / P - z * z)) : NaN;
        a_s.setGlobal(p + QStringLiteral("N") + s, d.count, Dim(), tr("rays at detector %1").arg(d.name));
        a_s.setGlobal(p + QStringLiteral("P") + s, P, Dim::power(), tr("power at detector %1").arg(d.name));
        a_s.setGlobal(p + QStringLiteral("x") + s, x, Dim::length(), tr("centroid of the rays at %1, x").arg(d.name));
        a_s.setGlobal(p + QStringLiteral("y") + s, y, Dim::length(), tr("centroid of the rays at %1, y").arg(d.name));
        a_s.setGlobal(p + QStringLiteral("z") + s, z, Dim::length(), tr("centroid of the rays at %1, z").arg(d.name));
        a_s.setGlobal(p + QStringLiteral("rms") + s, rms, Dim::length(), tr("rms spot size at %1 (about the centroid, by power)").arg(d.name));
        a_s.setGlobal(p + QStringLiteral("opl") + s, P > 0 ? d.opl / P : NaN, Dim::length(), tr("mean optical path to %1").arg(d.name));
        // (Of the rays together: their E E†'s real part summed in x, y, z -
        // light nearly along one direction its two largest eigenvalues those
        // of Re J, apart by √(S1² + S2²).)
        const std::array<double, 3> e = eigenvalues(d.m);
        a_s.setGlobal(p + QStringLiteral("dop") + s, P > 0 ? std::clamp((e[0] - e[1]) / P, 0.0, 1.0) : NaN, Dim(),
                      tr("degree of linear polarization of the rays at %1 together").arg(d.name));
    }
}

} // namespace

std::unique_ptr<Problem3> makeRayProblem3(Solution3& solution, int field)
{
    return std::make_unique<RayProblem3>(solution, field);
}

} // namespace qucs_s::fem::detail3

namespace qucs_s::fem {

std::vector<RayPath3> rayPaths3(const Field3& field)
{
    std::vector<RayPath3> out;
    const std::vector<double>& ex = field.extra;
    if (field.type != QLatin1String("rays") || ex.empty()) return out;
    const int rays = int(ex[0]);
    std::size_t at = 1;
    for (int r = 0; r < rays && at + 4 <= ex.size(); ++r) {
        RayPath3 p;
        const int points = int(ex[at]);
        p.lambda = ex[at + 1];
        p.index = int(ex[at + 2]);
        p.status = int(ex[at + 3]);
        at += 4;
        for (int k = 0; k < points && at + 5 <= ex.size(); ++k, at += 5)
            p.points.push_back({ex[at], ex[at + 1], ex[at + 2], ex[at + 3], ex[at + 4]});
        out.push_back(std::move(p));
    }
    return out;
}

} // namespace qucs_s::fem
