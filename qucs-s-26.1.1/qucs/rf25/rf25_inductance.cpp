/*
 * rf25_inductance.cpp - the partial inductances of a layout, and the
 *                       inductance of the loop a current makes of them
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "rf25_inductance.h"
#include "rf25_dense.h"

#include "multiphysics/fem_sparse.h"
#include "rf25_fast.h"
#include "rf25_fullwave.h"
#include "rf25_layout.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QThread>

#include <Eigen/Dense>
#include <Eigen/Sparse>

#include <algorithm>
#include <tuple>
#include <chrono>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <optional>
#include <thread>
#include <vector>

namespace qucs_s::rf25 {

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::rf25", text);
}

constexpr double kMu0 = 4e-7 * M_PI;
/// Beyond this many runs and cells a dense solve is not set up (nor beyond
/// RF 2.5D > Settings…' dense limit, denseLimit(), where that is lower):
/// the loop is solved compressed instead, as the full-wave solve is past
/// its own - up to
/// kMostCompressedRuns, past which nothing is set up.
constexpr int kMostRuns = 3000;
constexpr int kMostCompressedRuns = 1000000;
/// The compressed loop solve: each low-rank block of L to a part in 1e6
/// of its own size, clusters of up to 32 runs, a pair of clusters low rank
/// where the smaller is no wider than 1.5 times their distance, the near
/// field - the preconditioner - the pairs within a side and a half of the
/// larger's longest side, as the full-wave solve's (rf25_fullwave.cpp);
/// GMRES to a residual of 1e-10, 100 vectors at a time, 3000 in all.
constexpr double kLoopTolerance = 1e-6;
constexpr int kLoopLeaf = 32;
constexpr double kLoopEta = 1.5;
constexpr double kLoopNear = 1.5;
constexpr double kLoopResidual = 1e-10;
constexpr int kLoopRestart = 100;
constexpr int kLoopMostIterations = 3000;
/// Tests: the dense limit, where set (0: kMostRuns and denseLimit()'s).
std::atomic<int> loopDenseLimitSet{0};
/// What a compressed loop's L takes a run, bytes, before it is filled: the
/// full-wave solve's measure of an unknown (rf25_fast.h); an octagonal spiral
/// of 122,000 runs held its in 23 kB a run.
constexpr double kLoopBytesPerRun = 20e3;
/// What a pair of the compressed loop's near field takes at the most, bytes:
/// itself, its two triplets of the preconditioner, and its two entries of
/// the sparse matrix made of them twice over - Eigen's setFromTriplets()
/// assembles a copy first (the factors weighed apart, from their analysis).
constexpr double kLoopBytesPerNearPair = 8 + 2 * 24 + 2 * 2 * 20;
/// Tests: what a compressed loop may take, bytes (0: half the machine's).
std::atomic<double> loopMemorySet{0};
/// Tests: how many GMRES iterations a compressed loop may take (0:
/// kLoopMostIterations).
std::atomic<int> loopMostIterationsSet{0};
/// Two runs further apart than this many of their widths have their
/// transverse distance taken between their middles; nearer than it, it is
/// averaged across both widths.
constexpr double kNearWidths = 6.0;
/// Bars at most this thick against the distance between two points across
/// their widths are averaged through their thicknesses at one point, their
/// heights' spread added in quadrature (partialInductance()).
constexpr double kThinBars = 0.5;

/// Four-point Gauss-Legendre on [-1/2, 1/2]: the nodes and the weights,
/// which sum to one.
constexpr double kGaussAt[4] = {-0.43056815579702629, -0.16999052179242813, 0.16999052179242813, 0.43056815579702629};
constexpr double kGaussWeight[4] = {0.17392742256872693, 0.32607257743127307, 0.32607257743127307, 0.17392742256872693};

/// s asinh(s/rho) - sqrt(s^2 + rho^2): the second antiderivative of
/// 1/sqrt(s^2 + rho^2), and an even function of s.
double antiderivative(double s, double rho)
{
    return s * std::asinh(s / rho) - std::sqrt(s * s + rho * rho);
}

/*!
 * The double line integral of 1/r over two parallel runs, m: one from 0
 * to \a la along the axis, the other from \a d to \a d + \a lb, their
 * axes \a rho apart.
 *
 * Four terms of the antiderivative, which is exact.
 */
double parallelPair(double la, double lb, double d, double rho)
{
    return antiderivative(d + lb, rho) - antiderivative(d + lb - la, rho) - antiderivative(d, rho) + antiderivative(d - la, rho);
}

struct Vector {
    double x = 0, y = 0, z = 0;
    double dot(const Vector& o) const { return x * o.x + y * o.y + z * o.z; }
    double norm() const { return std::sqrt(dot(*this)); }
    Vector operator-(const Vector& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vector operator+(const Vector& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vector operator*(double s) const { return {x * s, y * s, z * s}; }
};

Vector directionOf(const Filament& f)
{
    Vector d{f.to.x() - f.from.x(), f.to.y() - f.from.y(), f.z1 - f.z0};
    const double n = d.norm();
    return n > 0 ? d * (1.0 / n) : Vector{0, 0, 0};
}

Vector startOf(const Filament& f) { return {f.from.x(), f.from.y(), f.z0}; }

/*!
 * The direction a run's width lies along: perpendicular to the run and,
 * for a run in the plane, in the plane.
 *
 * A via is a run in z whose cross-section is two-dimensional; one
 * direction of it is taken, which is the same approximation the thin
 * metal of the rest of the solver makes and is small beside a via's own
 * short length.
 */
Vector widthOf(const Filament& f)
{
    const Vector d = directionOf(f);
    if (d.z == 0) return {-d.y, d.x, 0};
    // (A via leaning - from the middle of one cell to the middle of another
    //  - x less its part along it, or in the plane where it leans the more.)
    if (std::abs(d.z) > 0.5) {
        const Vector w = Vector{1, 0, 0} - d * d.x;
        return w * (1.0 / w.norm());
    }
    const double n = std::hypot(d.x, d.y);
    return {-d.y / n, d.x / n, 0};
}

/// A run's breadth across its direction: its rise standing upright, its
/// width lying in the plane.
double breadthOf(const Filament& f)
{
    return f.rise > 0 ? f.rise : f.width;
}

/// Two runs not both in the plane nearer parallel than this - the sine of
/// the angle between them -: measured along the first as though they were
/// (partialInductance()), a part in 1e6 or so from Neumann's.
constexpr double kSkewSine = 1e-3;

/// Whether \a a and \a b, the dot product of their directions \a along,
/// are taken along one axis, parallel: they are, or nearly (kSkewSine) where
/// one is not in the plane. Else they are at an angle, and their partial
/// inductance the cosine times alignedInductance().
bool alongOneAxis(const Filament& a, const Filament& b, double along)
{
    if (std::abs(std::abs(along) - 1) < 1e-12) return true;
    if (a.z0 == a.z1 && b.z0 == b.z1) return false;
    return 1 - along * along < kSkewSine * kSkewSine;
}

/// Gauss-Legendre's nodes and weights on [-1/2, 1/2], \a n of them (Newton
/// on Legendre's polynomial from Chebyshev's guesses), the weights summing
/// to one.
const std::vector<std::pair<double, double>>& gaussRule(int n)
{
    static const auto make = [](int m) {
        std::vector<std::pair<double, double>> rule;
        for (int i = 0; i < m; ++i) {
            double x = std::cos(M_PI * (i + 0.75) / (m + 0.5)), dp = 1;
            for (int it = 0; it < 100; ++it) {
                double p0 = 1, p1 = x;
                for (int k = 2; k <= m; ++k) {
                    const double p2 = ((2 * k - 1) * x * p1 - (k - 1) * p0) / k;
                    p0 = p1;
                    p1 = p2;
                }
                dp = m * (x * p1 - p0) / (x * x - 1);
                const double step = p1 / dp;
                x -= step;
                if (std::abs(step) < 1e-16) break;
            }
            rule.emplace_back(x / 2, 1 / ((1 - x * x) * dp * dp));
        }
        return rule;
    };
    static const std::vector<std::pair<double, double>> rule24 = make(24);
    Q_ASSERT(n == 24);
    Q_UNUSED(n);
    return rule24;
}

/// A segment of a cross-section: from (u0, v0) to (u1, v1), horizontal (v
/// alike) or vertical (u alike).
struct Segment {
    double u0, v0, u1, v1;
};

/// The mean of ln r from the point (\a u, \a v) over \a s, in closed form:
/// the integral of ln sqrt(x^2 + y^2) along x is x ln r - x + y atan(x/y).
double meanLogFrom(double u, double v, const Segment& s)
{
    const bool horizontal = std::abs(s.v1 - s.v0) <= std::abs(s.u1 - s.u0);
    const double a0 = horizontal ? s.u0 : s.v0, a1 = horizontal ? s.u1 : s.v1;
    const double length = std::abs(a1 - a0);
    const double y = horizontal ? v - s.v0 : u - s.u0;
    const double x0 = (horizontal ? u : v) - a0, x1 = (horizontal ? u : v) - a1;
    if (!(length > 0)) return 0.5 * std::log(x0 * x0 + y * y);
    const auto F = [y](double x) {
        const double r2 = x * x + y * y;
        double term = r2 > 0 ? 0.5 * x * std::log(r2) - x : 0;
        if (y != 0) term += y * std::atan(x / y);
        return term;
    };
    // (Along the segment from a0 to a1, x runs from x0 to x1 backwards: the
    //  integral is F(x0) - F(x1) over a1 - a0, signed - ln r is negative
    //  below a metre, and a mean of it taken whole turned it round.)
    return (F(x0) - F(x1)) / (a1 - a0);
}

/*!
 * The mean of ln r between two segments of a cross-section, m: the inner
 * integral in closed form, the outer by Gauss-Legendre in pieces split
 * where the inner segment's ends come nearest, so that two segments that
 * touch at a corner - a wall's strip and its face's - keep their
 * logarithm's singularity at a piece's end.
 */
double meanLogBetween(const Segment& a, const Segment& b)
{
    const bool horizontal = std::abs(a.v1 - a.v0) <= std::abs(a.u1 - a.u0);
    const double a0 = horizontal ? a.u0 : a.v0, a1 = horizontal ? a.u1 : a.v1;
    if (!(std::abs(a1 - a0) > 0)) return meanLogFrom(a.u0, a.v0, b);
    QList<double> cuts{std::min(a0, a1), std::max(a0, a1)};
    for (const double end : {horizontal ? b.u0 : b.v0, horizontal ? b.u1 : b.v1})
        if (end > cuts.first() && end < cuts.last()) cuts << end;
    std::sort(cuts.begin(), cuts.end());
    const auto& rule = gaussRule(24);
    double sum = 0;
    for (int k = 0; k + 1 < cuts.size(); ++k) {
        const double lo = cuts.at(k), hi = cuts.at(k + 1), span = hi - lo;
        if (!(span > 0)) continue;
        for (const auto& [at, weight] : rule) {
            const double t = lo + (at + 0.5) * span;
            sum += weight * span * (horizontal ? meanLogFrom(t, a.v0, b) : meanLogFrom(a.u0, t, b));
        }
    }
    return sum / (cuts.last() - cuts.first());
}

/*!
 * Hoer and Love's function of a difference (x, y, z) between two points of
 * two bars: twice integrated along each axis, it is 1/r - its sixth mixed
 * derivative, d^2/dx^2 d^2/dy^2 d^2/dz^2, is 1/sqrt(x^2 + y^2 + z^2) -,
 * so that the double volume integral of 1/r over two boxes is a sum of it
 * at the 64 differences of their faces (barPair()). C. M. Hoer and
 * C. H. Love, "Exact inductance equations for rectangular conductors with
 * applications to more complicated geometries", J. Res. NBS 69C(2), 1965.
 *
 * Its arctangents' terms each hold the cube of the coordinate in their
 * arctangent's denominator, which crosses nought where the arctangent
 * jumps by pi: a lower power there leaves deltas on the axes, and two
 * small boxes one over the other - their differences across both
 * straddling nought - came out at thousands of times their 1/r.
 */
double barFunction(double x, double y, double z)
{
    const double r = std::sqrt(x * x + y * y + z * z);
    double sum = (x * x * x * x + y * y * y * y + z * z * z * z - 3 * (x * x * y * y + y * y * z * z + z * z * x * x)) * r / 60;
    for (const auto& [a, b, c] : {std::array<double, 3>{x, y, z}, std::array<double, 3>{y, z, x}, std::array<double, 3>{z, x, y}}) {
        const double across = b * b + c * c;
        const double k = b * b * c * c / 4 - (b * b * b * b + c * c * c * c) / 24;
        // a ln(a + r), its argument taken as (b^2 + c^2)/(r - a) where a is
        // negative and a + r would cancel. (Where b and c are both nought
        // its factor k is too, and the term is.)
        if (k != 0 && across > 0) sum += k * a * (a >= 0 ? std::log(a + r) : std::log(across / (r - a)));
        if (c != 0) sum -= a * b * c * c * c / 6 * std::atan(a * b / (c * r));
    }
    return sum;
}

/*!
 * The double volume integral of 1/r over two bars both along x - \a a and
 * \a b, each {x0, x1, y0, y1, z0, z1} -, over the areas of their
 * cross-sections: what mu0/4pi times is their partial mutual inductance,
 * exactly (Hoer and Love's). \a terms is the sum of its 64 terms' sizes,
 * against which its rounding is measured: it is a difference of them, and
 * of a long thin pair's they are many orders larger.
 */
double barPair(const std::array<double, 6>& a, const std::array<double, 6>& b, double* terms)
{
    // In the pair's own scale, its largest extent one: the terms go as its
    // fifth power.
    double scale = 0;
    for (int k = 0; k < 6; ++k) scale = std::max({scale, std::abs(a[std::size_t(k)]), std::abs(b[std::size_t(k)])});
    if (!(scale > 0)) return 0;
    const auto differences = [&](int axis) {
        const double a0 = a[std::size_t(2 * axis)] / scale, a1 = a[std::size_t(2 * axis + 1)] / scale;
        const double b0 = b[std::size_t(2 * axis)] / scale, b1 = b[std::size_t(2 * axis + 1)] / scale;
        return std::array<std::pair<double, double>, 4>{{{b1 - a0, 1.0}, {b1 - a1, -1.0}, {b0 - a0, -1.0}, {b0 - a1, 1.0}}};
    };
    const auto dx = differences(0), dy = differences(1), dz = differences(2);
    double sum = 0, size = 0;
    for (const auto& [x, sx] : dx)
        for (const auto& [y, sy] : dy)
            for (const auto& [z, sz] : dz) {
                const double f = barFunction(x, y, z);
                sum += sx * sy * sz * f;
                size += std::abs(f);
            }
    const double areas = (a[3] - a[2]) * (a[5] - a[4]) * (b[3] - b[2]) * (b[5] - b[4]) / std::pow(scale, 4);
    if (terms != nullptr) *terms = size / areas * scale;
    return sum / areas * scale;
}

} // namespace

double Filament::length() const
{
    const double dx = to.x() - from.x(), dy = to.y() - from.y(), dz = z1 - z0;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void Filament::direction(double* x, double* y, double* z) const
{
    const Vector d = directionOf(*this);
    if (x != nullptr) *x = d.x;
    if (y != nullptr) *y = d.y;
    if (z != nullptr) *z = d.z;
}

void Filament::middle(double* x, double* y, double* z) const
{
    if (x != nullptr) *x = 0.5 * (from.x() + to.x());
    if (y != nullptr) *y = 0.5 * (from.y() + to.y());
    if (z != nullptr) *z = 0.5 * (z0 + z1);
}

double Filament::resistance() const
{
    const double area = width * thickness;
    if (!(sigma > 0) || !(area > 0)) return 0;
    return length() / (sigma * area);
}

double facesInside(double width, double thickness)
{
    if (!(width > 0) || !(thickness > 0)) return 1;
    const double w = width, t = thickness, r = w * w + t * t;
    // The two faces, each half the current: half each one's own, a strip's
    // ln w - 3/2, and half their mutual, two strips w wide t apart face to
    // face (the mean of ln r over both widths, in closed form).
    const double mutual = (w * (w * std::log(r) - 2 * w + 2 * t * std::atan(w / t))
                           - (r * std::log(r) / 2 - w * w / 2 - t * t * std::log(t))) / (w * w);
    const double faces = 0.5 * (std::log(w) - 1.5) + 0.5 * mutual;
    const double slab = 2 * M_PI * t / (12 * w);
    return std::clamp((faces - std::log(selfDistance(w, t))) / slab, 0.0, 1.0);
}

double selfDistance(double width, double thickness)
{
    if (!(width > 0)) return 0;
    if (!(thickness > 1e-9 * width)) return width * std::exp(-1.5);
    // (Grover's, of a rectangle w by t: ln g = ln sqrt(w^2 + t^2)
    //  - (w^2/12t^2) ln(1 + t^2/w^2) - (t^2/12w^2) ln(1 + w^2/t^2)
    //  + (2w/3t) atan(t/w) + (2t/3w) atan(w/t) - 25/12.)
    const double w = width, t = thickness, w2 = w * w, t2 = t * t;
    const double lng = 0.5 * std::log(w2 + t2) - w2 / (12 * t2) * std::log1p(t2 / w2) - t2 / (12 * w2) * std::log1p(w2 / t2)
                       + 2 * w / (3 * t) * std::atan(t / w) + 2 * t / (3 * w) * std::atan(w / t) - 25.0 / 12;
    return std::exp(lng);
}

namespace {

/*!
 * What a run standing for a share of a round wire (Filament::wireRadius)
 * adds to its own partial inductance, H, for the wire's own: its internal
 * inductance, mu0/8pi along it - the wire's current even through it, as the
 * loop's is solved for -, over its share of the wire; and a leg the square's
 * mean distance, 0.447 of its side, the full wave's (viaRunsOf()), where a
 * via's own is a strip's (partialInductance()).
 *
 * Its share: a run's width of the strip e^1.5 a wide, whose mean distance is
 * a, the wire's outside field's; a leg's section of the square a/0.44705 a
 * side, whose mean distance is a too. Several of them side by side carry the
 * wire's mu0/8pi between them, as resistances in parallel do. Without it a
 * wire's runs were bars of the strip's width by its layer's thickness, their
 * mean distance 1.32 a, and its legs strips, 0.5 a: a 25 µm wire's L read 5
 * to 13 % over the wire's over a 150 µm span, its legs most of it, and 9.5 %
 * under over 1.5 mm, its runs most of it.
 */
double roundWireOwn(const Filament& f)
{
    const double a = f.wireRadius, length = f.length();
    if (!(a > 0) || !(f.width > 0) || !(length > 0)) return 0;
    const double inside = kMu0 / (8 * M_PI) * length;
    if (f.z0 == f.z1) return inside * std::exp(1.5) * a / f.width;
    const double side = a / 0.44705, w = f.width;
    const double square = kMu0 / (4 * M_PI) * (parallelPair(length, length, 0, selfDistance(w, w)) - parallelPair(length, length, 0, w * std::exp(-1.5)));
    return square + inside * side * side / (w * w);
}

} // namespace

double partialInductance(const Filament& a, const Filament& b)
{
    const double la = a.length(), lb = b.length();
    if (!(la > 0) || !(lb > 0)) return 0;
    const Vector da = directionOf(a), db = directionOf(b);
    const double along = da.dot(db);
    // Orthogonal runs put no flux through one another, which is what
    // makes an axis-aligned layout cheap: only x with x and y with y.
    if (std::abs(along) < 1e-9) return 0;
    // Two runs in the plane neither parallel nor at right angles: Neumann's
    // cosine between them times their aligned partial inductance, as the
    // full-wave solve and the compressed loop have it. Measured both along
    // the first and without the cosine, as this was, a pair at 60 degrees was
    // 2.11 times Neumann's double integral, and the dense loop of a strip at
    // 45 degrees came out 30 to 50 % over the same strip along x - the
    // compressed one, past the dense limit, the same as it to 0.1 % (on
    // octagonal spirals).
    // A run not in the plane - a via from the middle of the cell it leaves
    // to the middle of the one it reaches - and another not parallel to it:
    // the same, the aligned one Neumann's double integral in closed form
    // (skewIntegral()).
    if (!alongOneAxis(a, b, along)) return along * alignedInductance(a, b);
    const double sign = along > 0 ? 1.0 : -1.0;

    // Both runs measured along a's own direction: a spans [0, la], and b
    // spans [d, d + lb] whichever way round it is drawn.
    const Vector origin = startOf(a);
    const Vector bFrom = startOf(b) - origin;
    const Vector bTo = (startOf(b) + db * lb) - origin;
    const double sFrom = bFrom.dot(da), sTo = bTo.dot(da);
    const double d = std::min(sFrom, sTo);

    // What is left of the offset once the along-the-axis part is taken
    // out: the distance between the two axes.
    const Vector offset = bFrom - da * sFrom;
    const double apart = offset.norm();

    const bool same = &a == &b;
    const double widest = std::max(breadthOf(a), breadthOf(b));
    // (Bars: their current through their thickness too - Filament::bar.)
    const double tallest = std::max(a.bar, b.bar);
    // Two bars, each its own or near the other: exactly, the double volume
    // integral over both (barPair()). A bar's own by its geometric mean
    // distance, and a near pair by four points across each width and four
    // up each thickness, are of runs long against their cross-sections: a
    // two-turn coil's corner cells, 0.42 µm runs 0.41 wide of 3 µm metal,
    // had their own a quarter under it and each the other's 9 % over - a
    // mutual larger than either's own, which no current can have -, and of
    // runs 0.05 wide of 3 µm metal a neighbour's was 11 % over however long
    // they were. The coil's L had 1,389 negative eigenvalues among its 5,810
    // runs at 8 cells across, and at 10 the compressed solve's GMRES,
    // preconditioned by its near field, stood at a residual of 0.93 for its
    // 3,000 iterations (the review's P71).
    // Where its terms are so much larger than it that their rounding is past
    // a part in 1e4 - a bar some thousand times longer than it is wide and
    // thick, of which the other ways are good -, as before.
    if (a.bar > 0 && b.bar > 0 && a.width > 0 && b.width > 0 && !(a.rise > 0) && !(b.rise > 0)
        && apart <= kNearWidths * std::max(widest, tallest)) {
        const double u = offset.dot(widthOf(a));
        const std::array<double, 6> boxA{0, la, -a.width / 2, a.width / 2, 0, a.bar};
        const std::array<double, 6> boxB{d, d + lb, u - b.width / 2, u + b.width / 2, offset.z, offset.z + b.bar};
        double terms = 0;
        const double exact = barPair(boxA, boxB, &terms);
        if (terms <= 1e11 * std::abs(exact)) return sign * kMu0 / (4 * M_PI) * exact;
    }
    // The same run, or two runs on the same axis - consecutive pieces of
    // one strip - have no distance between their axes, so the distance
    // that stands in for it is the cross-section's own geometric mean.
    // It is what makes a strip cut into pieces add back up to the whole.
    if (same || apart <= 1e-9 * std::max(widest, la)) {
        const double rho = selfDistance(widest, tallest);
        if (!(rho > 0)) return 0;
        return sign * kMu0 / (4 * M_PI) * parallelPair(la, lb, d, rho);
    }
    // Far enough apart that the widths do not matter: between the axes.
    if (apart > kNearWidths * std::max(widest, tallest) || !(breadthOf(a) > 0) || !(breadthOf(b) > 0))
        return sign * kMu0 / (4 * M_PI) * parallelPair(la, lb, d, apart);
    // Near, and one of them standing upright - a wall's strip beside its
    // face's, or another wall's -: the double integral averaged over both
    // cross-sections, its logarithm apart. Of the four antiderivatives each
    // goes as -|s| ln rho as rho goes to nought, so the pair is a smooth
    // part less K ln rho, K = |d + lb| - |d + lb - la| - |d| + |d - la|
    // (twice the overlap): the smooth part averaged at four points across
    // each, the logarithm's mean between the two segments exactly. The
    // averaged distance below is not good enough for two strips that meet at
    // a corner, and a geometric mean distance alone is not for runs as short
    // as their cross-sections are wide (0.3 % at ten times).
    if (a.rise > 0 || b.rise > 0) {
        const Vector across = widthOf(a);
        const auto segmentOf = [&across](const Filament& f, const Vector& centre) {
            const double u = centre.dot(across), v = centre.z;
            if (f.rise > 0) return Segment{u, v - f.rise / 2, u, v + f.rise / 2};
            return Segment{u - f.width / 2, v, u + f.width / 2, v};
        };
        const Segment sa = segmentOf(a, Vector{0, 0, 0}), sb = segmentOf(b, offset);
        const double K = std::abs(d + lb) - std::abs(d + lb - la) - std::abs(d) + std::abs(d - la);
        double smooth = 0;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) {
                const double pu = sa.u0 + (kGaussAt[i] + 0.5) * (sa.u1 - sa.u0), pv = sa.v0 + (kGaussAt[i] + 0.5) * (sa.v1 - sa.v0);
                const double qu = sb.u0 + (kGaussAt[j] + 0.5) * (sb.u1 - sb.u0), qv = sb.v0 + (kGaussAt[j] + 0.5) * (sb.v1 - sb.v0);
                const double rho = std::max(std::hypot(pu - qu, pv - qv), 1e-12 * widest);
                smooth += kGaussWeight[i] * kGaussWeight[j] * (parallelPair(la, lb, d, rho) + K * std::log(rho));
            }
        return sign * kMu0 / (4 * M_PI) * (smooth - K * meanLogBetween(sa, sb));
    }

    // Near, and bars: over both cross-sections, their widths and their
    // thicknesses - each bar up from its run's height. Across the widths
    // alone, a wire cut into cells taller than they are wide had each cell's
    // neighbours as strips side by side, a tenth of their height apart.
    //
    // Through the thicknesses, at each pair of points across the widths:
    // where the bars are thin against the distance between those points,
    // the one height apart of their middles with the spread of their
    // heights' difference added in quadrature (its variance, (ta^2 +
    // tb^2)/12) - the mean of ln rho to second order, within 5e-4 of it
    // where the thicknesses are half the distance; four points each way
    // only where they are not. Four each way everywhere was 256 kernels a
    // near pair where strips take 16, and test_rf25_inductance's spirals,
    // their metal thin against their width, eight times as slow (the review
    // of 54357932).
    if (tallest > 0) {
        const Vector wa = widthOf(a), wb = widthOf(b);
        const double middle = 0.5 * (b.bar - a.bar), spread = (a.bar * a.bar + b.bar * b.bar) / 12;
        const double least = 1e-12 * std::max(widest, tallest);
        double sum = 0;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) {
                const Vector across = offset + wa * (kGaussAt[i] * a.width) - wb * (kGaussAt[j] * b.width);
                const double inPlane = std::hypot(across.x, across.y), between = std::hypot(inPlane, across.z + middle);
                double here = 0;
                if (tallest <= kThinBars * between) {
                    here = parallelPair(la, lb, d, std::max(std::sqrt(between * between + spread), least));
                } else {
                    for (int k = 0; k < 4; ++k)
                        for (int m = 0; m < 4; ++m) {
                            const double dz = across.z + (kGaussAt[m] + 0.5) * b.bar - (kGaussAt[k] + 0.5) * a.bar;
                            const double rho = std::max(std::hypot(inPlane, dz), least);
                            here += kGaussWeight[k] * kGaussWeight[m] * parallelPair(la, lb, d, rho);
                        }
                }
                sum += kGaussWeight[i] * kGaussWeight[j] * here;
            }
        return sign * kMu0 / (4 * M_PI) * sum;
    }
    // Near: the distance averaged across both widths, which is where a
    // neighbour's own breadth is most of the answer.
    const Vector wa = widthOf(a), wb = widthOf(b);
    double sum = 0;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            const Vector here = offset + wa * (kGaussAt[i] * a.width) - wb * (kGaussAt[j] * b.width);
            // (Perpendicular to the axis already, both widths being so.)
            const double rho = std::max(here.norm(), 1e-12 * widest);
            sum += kGaussWeight[i] * kGaussWeight[j] * parallelPair(la, lb, d, rho);
        }
    return sign * kMu0 / (4 * M_PI) * sum;
}

namespace {

/// s asinh((t - s c)/sqrt(s^2 sin^2 + d^2)) + t asinh((s - t c)/sqrt(t^2
/// sin^2 + d^2)) - (d/sin) atan((s t sin^2 + d^2 c)/(d sin r)): the second
/// antiderivative of 1/r between a point s along one line and a point t
/// along another, each from the foot of their common perpendicular, \a d
/// its length, \a c and \a sine the cosine and the sine of the angle
/// between them - its mixed derivative d^2/ds dt is 1/r, r^2 = s^2 + t^2
/// - 2 s t c + d^2 (Grover, "Inductance Calculations", of two straight
/// filaments in any positions).
double skewAntiderivative(double s, double t, double c, double sine, double d)
{
    const double r = std::sqrt(std::max(0.0, s * s + t * t - 2 * s * t * c + d * d));
    double sum = 0;
    // (Each term nought with its factor: s asinh(x/|s|) goes as s ln|s|.)
    if (s != 0) sum += s * std::asinh((t - s * c) / std::sqrt(s * s * sine * sine + d * d));
    if (t != 0) sum += t * std::asinh((s - t * c) / std::sqrt(t * t * sine * sine + d * d));
    if (d > 0) sum -= d / sine * std::atan((s * t * sine * sine + d * d * c) / (d * sine * r));
    return sum;
}

/// The double line integral of 1/r along two straight filaments not
/// parallel, m: from \a p a length \a la along the unit vector \a u, and
/// from \a q \a lb along \a v. Positive: ds dt, not dl.dl'.
double skewPair(const Vector& p, const Vector& u, double la, const Vector& q, const Vector& v, double lb)
{
    const double c = u.dot(v);
    const Vector n{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const double sine = n.norm();
    const Vector w = q - p;
    const double d = std::abs(w.dot(n)) / sine;
    // The feet of the common perpendicular, sigma along the first and tau
    // along the second: (w - sigma u + tau v) at right angles to both.
    const double wu = w.dot(u), wv = w.dot(v), s2 = sine * sine;
    const double sigma = (wu - c * wv) / s2, tau = (c * wu - wv) / s2;
    const double s0 = -sigma, s1 = la - sigma, t0 = -tau, t1 = lb - tau;
    return skewAntiderivative(s1, t1, c, sine, d) - skewAntiderivative(s0, t1, c, sine, d) - skewAntiderivative(s1, t0, c, sine, d)
           + skewAntiderivative(s0, t0, c, sine, d);
}

/// The points of a run's cross-section and their weights, which sum to
/// one, as offsets from its start: four across its width - or one, at its
/// middle, where it has none - and \a up up its thickness, its bar's from
/// its height or its rise's about it (four, or one half way up).
std::vector<std::pair<Vector, double>> sectionOf(const Filament& f, int up)
{
    const Vector w = widthOf(f);
    const auto rule = [](bool four) {
        std::vector<std::pair<double, double>> r;
        if (!four) return std::vector<std::pair<double, double>>{{0.0, 1.0}};
        for (int i = 0; i < 4; ++i) r.emplace_back(kGaussAt[i], kGaussWeight[i]);
        return r;
    };
    const double breadth = f.rise > 0 ? 0.0 : f.width, height = f.rise > 0 ? f.rise : f.bar;
    const double base = f.rise > 0 ? 0.0 : 0.5 * f.bar;
    std::vector<std::pair<Vector, double>> out;
    for (const auto& [x, wx] : rule(breadth > 0))
        for (const auto& [z, wz] : rule(height > 0 && up > 1))
            out.push_back({w * (x * breadth) + Vector{0, 0, base + z * height}, wx * wz});
    return out;
}

/// The least distance between two segments, from \a p along \a u for
/// \a la and from \a q along \a v for \a lb, m.
double segmentsApart(const Vector& p, const Vector& u, double la, const Vector& q, const Vector& v, double lb)
{
    const Vector w = p - q;
    const double b = u.dot(v), d = u.dot(w), e = v.dot(w), den = 1 - b * b;
    double s = den > 1e-12 ? std::clamp((b * e - d) / den, 0.0, la) : 0.0;
    const double t = std::clamp(e + s * b, 0.0, lb);
    s = std::clamp(t * b - d, 0.0, la);
    return (w + u * s - v * t).norm();
}

/*!
 * The double line integral of 1/r along runs \a a and \a b, not parallel,
 * over their cross-sections, m (skewPair()): between their middles - a
 * bar's half way up - where they are further apart than kNearWidths of their
 * breadths and thicknesses; nearer, four points across each width and,
 * where a bar is thick against how far apart they are (kThinBars), four up
 * each thickness.
 */
double skewIntegral(const Filament& a, const Filament& b)
{
    const Vector da = directionOf(a), db = directionOf(b);
    const double la = a.length(), lb = b.length();
    const Vector pa = startOf(a), pb = startOf(b);
    const auto middle = [](const Filament& f) { return Vector{0, 0, f.rise > 0 ? 0.0 : 0.5 * f.bar}; };
    const Vector ma = pa + middle(a), mb = pb + middle(b);
    const double apart = segmentsApart(ma, da, la, mb, db, lb), tallest = std::max(a.bar, b.bar);
    if (apart > kNearWidths * std::max({breadthOf(a), breadthOf(b), tallest})) return skewPair(ma, da, la, mb, db, lb);
    const int up = tallest > kThinBars * apart ? 4 : 1;
    double sum = 0;
    for (const auto& [oa, wa] : sectionOf(a, up))
        for (const auto& [ob, wb] : sectionOf(b, up)) sum += wa * wb * skewPair(pa + oa, da, la, pb + ob, db, lb);
    return sum;
}

} // namespace

double alignedInductance(const Filament& a, const Filament& b)
{
    const Vector da = directionOf(a), db = directionOf(b);
    const double along = da.dot(db);
    if (alongOneAxis(a, b, along)) return std::abs(partialInductance(a, b));
    // A run not in the plane, and another at an angle to it: Neumann's
    // double integral itself, in closed form.
    if (!(a.z0 == a.z1 && b.z0 == b.z1)) return kMu0 / (4 * M_PI) * skewIntegral(a, b);
    // The direction halfway between the two, the second made to point as
    // the first does; each run turned onto it about its own middle.
    const double flip = along < 0 ? -1.0 : 1.0;
    double hx = da.x + flip * db.x, hy = da.y + flip * db.y;
    const double norm = std::hypot(hx, hy);
    if (!(norm > 0)) return 0;
    hx /= norm;
    hy /= norm;
    const auto turned = [hx, hy](const Filament& f) {
        Filament g = f;
        const QPointF middle = 0.5 * (f.from + f.to);
        const double half = 0.5 * std::hypot(f.to.x() - f.from.x(), f.to.y() - f.from.y());
        g.from = middle - QPointF(hx, hy) * half;
        g.to = middle + QPointF(hx, hy) * half;
        return g;
    };
    return std::abs(partialInductance(turned(a), turned(b)));
}

QList<QList<double>> partialInductances(const QList<Filament>& runs)
{
    // Each row's upper part on a thread of its own, taken in turn, and the
    // lower part mirrored after: every entry as one thread made it, the
    // same to the last bit. (Some 2,000 runs are four million entries.)
    const int n = int(runs.size());
    std::vector<double> l(std::size_t(n) * std::size_t(n), 0.0);
    std::atomic_int next{0};
    const auto work = [&] {
        for (int i = next.fetch_add(1); i < n; i = next.fetch_add(1))
            for (int j = i; j < n; ++j) l[std::size_t(i) * std::size_t(n) + std::size_t(j)] = partialInductance(runs.at(i), runs.at(j));
    };
    const int threads = std::max(1, std::min(QThread::idealThreadCount(), n / 32));
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
    QList<QList<double>> out;
    out.reserve(n);
    for (int i = 0; i < n; ++i) {
        QList<double> row(n);
        for (int j = 0; j < n; ++j)
            row[j] = j >= i ? l[std::size_t(i) * std::size_t(n) + std::size_t(j)] : l[std::size_t(j) * std::size_t(n) + std::size_t(i)];
        out << row;
    }
    return out;
}

double loopInductance(const QList<Filament>& loop)
{
    double sum = 0;
    for (int i = 0; i < loop.size(); ++i)
        for (int j = 0; j < loop.size(); ++j) sum += partialInductance(loop.at(i), loop.at(j));
    return sum;
}

namespace {

/// A key two cells sharing an edge agree on, whichever way round they
/// have it: the midpoint, rounded to a nanometre of the layout's units.
QString edgeKey(const QPointF& a, const QPointF& b)
{
    const QPointF middle = (a + b) / 2;
    return QStringLiteral("%1,%2").arg(std::llround(middle.x() * 1e3)).arg(std::llround(middle.y() * 1e3));
}

/// How far \a where is from the nearest side of \a outline.
double distanceToOutline(const QPolygonF& outline, QPointF where)
{
    double closest = std::numeric_limits<double>::infinity();
    for (int i = 0, n = int(outline.size()); i < n; ++i) {
        const QPointF a = outline.at(i), d = outline.at((i + 1) % n) - a;
        const double len2 = d.x() * d.x() + d.y() * d.y();
        const double t = len2 > 0 ? std::clamp(((where - a).x() * d.x() + (where - a).y() * d.y()) / len2, 0.0, 1.0) : 0.0;
        const QPointF off = where - (a + d * t);
        closest = std::min(closest, std::hypot(off.x(), off.y()));
    }
    return closest;
}

/// How high metal \a metal sits in \a stack, m; -1 where it is no metal
/// of it. (The same walk the charge extraction makes.)
double heightOf(const Stack& stack, const QString& metal)
{
    double z = 0;
    for (const Layer& l : stack.layers) {
        if (l.name == metal || l.tag == metal) return l.isConductor() ? z : -1;
        if (l.kind == Layer::Dielectric || l.kind == Layer::Substrate) z += l.thickness;
    }
    return -1;
}

} // namespace

QList<Filament> runsOf(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, double micrometre,
                       QList<QPair<int, int>>* ends, bool vias, int* clashes, int* offMetal)
{
    if (offMetal != nullptr) *offMetal = 0;
    Q_UNUSED(conductors);
    QList<Filament> runs;
    if (ends != nullptr) ends->clear();

    // The pairs of cells that share an edge: where current flows from one
    // to the other, which is what the mesh has been counting all along.
    QHash<QString, QList<int>> shared;
    for (int c = 0; c < mesh.cells.size(); ++c) {
        const MeshCell& cell = mesh.cells.at(c);
        for (int i = 0, n = int(cell.outline.size()); i < n; ++i)
            shared[cell.layer + QLatin1Char('|') + edgeKey(cell.outline.at(i), cell.outline.at((i + 1) % n))].append(c);
    }
    QMap<QString, double> height;
    for (const QString& layer : mesh.byLayer().keys()) height.insert(layer, heightOf(stack, layer));

    // In the order of the cells they join: a hash's order is its own and
    // changes from one run of the program to the next (Qt seeds it at
    // random), and the runs' order is what a compressed solve's clusters
    // are cut from - the same model solved twice was some 1e-7 apart.
    QList<QPair<QPair<int, int>, QString>> edges;
    if (clashes != nullptr) *clashes = 0;
    for (auto it = shared.constBegin(); it != shared.constEnd(); ++it) {
        const bool clash = it.value().size() > 2 || (it.value().size() == 2 && it.value().at(0) == it.value().at(1));
        if (clash && clashes != nullptr) ++*clashes;
        if (it.value().size() == 2 && !clash) edges << qMakePair(qMakePair(it.value().at(0), it.value().at(1)), it.key());
    }
    std::sort(edges.begin(), edges.end());
    for (qsizetype e = 0; e < edges.size();) {
        const QPair<QPair<int, int>, QString>& joined = edges.at(e);
        const int a = joined.first.first, b = joined.first.second;
        // (Every edge the two share: a strip's cells side by side, bent at a
        //  corner of its centreline, share a side of several - one run, as
        //  wide as all of them, not one for each.)
        QSet<QString> theirs;
        for (; e < edges.size() && edges.at(e).first == joined.first; ++e) theirs.insert(edges.at(e).second.section(QLatin1Char('|'), 1));
        const MeshCell& ca = mesh.cells.at(a);
        const MeshCell& cb = mesh.cells.at(b);
        const double z = height.value(ca.layer, -1);
        if (!(z >= 0)) continue;
        // (Not between two cells of a via: a via's current runs from one
        // metal to the other, below. Its cells joined in the plane were an
        // island of their own, joined to nothing - a loop through a via of
        // more than one cell "in pieces that nothing joins".)
        if (const Layer* l = stack.named(ca.layer); l != nullptr && l->kind == Layer::Via) continue;
        // Its width is the edge the two cells share; its length is from
        // one centre to the other.
        double edge = 0;
        for (int i = 0, n = int(ca.outline.size()); i < n; ++i) {
            const QPointF p = ca.outline.at(i), q = ca.outline.at((i + 1) % n);
            if (theirs.contains(edgeKey(p, q))) edge += std::hypot(q.x() - p.x(), q.y() - p.y());
        }
        if (!(edge > 0)) continue;
        const Layer* metal = stack.named(ca.layer);
        Filament f;
        f.from = ca.centre * micrometre;
        f.to = cb.centre * micrometre;
        f.z0 = f.z1 = z;
        f.width = edge * micrometre;
        f.thickness = metal != nullptr ? metal->thickness : 0.0;
        f.sigma = metal != nullptr ? metal->sigma : 0.0;
        // (A bond wire's run: its own inductance the wire's (roundWireOwn()).
        //  Its resistance its layer's scaled sigma's, the wire's at direct
        //  current by its share of the strip.)
        if (metal != nullptr && metal->roundWire && metal->wireRadius > 0) f.wireRadius = metal->wireRadius;
        if (metal != nullptr) {
            f.roughness = metal->roughness;
            if (metal->huray) {
                f.nodule = metal->nodule;
                f.surfaceRatio = metal->surfaceRatio;
            }
        }
        if (!(f.length() > 0)) continue;
        runs << f;
        if (ends != nullptr) ends->append({a, b});
    }

    // A via joins a cell of one metal to a cell of another: a run from the
    // middle of the one to the middle of the other - in z where the two are
    // one over the other -, its cells that land on the same two one run, as
    // the full wave makes its vias (viaRunsOf()).
    //
    // Each of a via's cells a run straight up from its own middle, as they
    // were, the current went in and out of the two metals' cells somewhere
    // other than where their runs start, and a loop through two of them - up
    // one, along a metal, down the other - was not the loop the runs drew:
    // the least-energy current ran amperes round the via farms, the vias'
    // cells and the metals' each a grid of its own beside the other. Two
    // metal strips joined by via farms, 1 A in, had 9 to 20 A in their vias
    // and an L up to 14 % under the same path drawn on one metal, up and
    // down as the mesh was made finer; a spiral whose turns via farms join
    // across read 4.59, 4.44, 4.24 and 4.45 nH at 6 to 12 cells across.
    // (The bins made at the first via cell: none without vias - the full
    //  wave's call, which asks for none.)
    std::optional<CellBins> binned;
    struct ViaGroup {
        int tail = -1, head = -1;
        double metal = 0, z0 = 0, z1 = 0, sigma = 0, wireRadius = 0;
    };
    QList<ViaGroup> groups;
    QHash<QString, int> grouped;
    for (int v = 0; vias && v < mesh.cells.size(); ++v) {
        const MeshCell& cell = mesh.cells.at(v);
        const Layer* via = stack.named(cell.layer);
        if (via == nullptr || via->kind != Layer::Via) continue;
        const double za = heightOf(stack, via->from), zb = heightOf(stack, via->to);
        if (!(za >= 0) || !(zb >= 0) || za == zb) continue;
        if (!binned) binned.emplace(mesh);
        const CellBins& bins = *binned;
        // The cell of each metal under it, as the full wave lands a via
        // (viaRunsOf()): the one holding its centre, else the nearest whose
        // box, grown by half the via cell's diagonal, does; none where it is
        // over no cell of that metal. (Taken however far, a via drawn 30 µm
        // off both strips joined them, and the loop through it read 0.84 Ohm
        // with nothing said.)
        // (Of the metal's cells in the bins the grown box touches, as there:
        //  each via cell's walk of the whole mesh was most of a large via
        //  farm's solve in the full wave - the review of 4ce22e87.)
        const QRectF own = cell.outline.boundingRect();
        const double grow = std::hypot(own.width(), own.height()) / 2;
        const auto under = [&mesh, &bins, &cell, grow](const QString& layer) {
            int best = -1, holding = -1;
            double closest = 0;
            for (const int c : bins.near(layer, cell.centre, grow)) {
                const MeshCell& m = mesh.cells.at(c);
                if (!m.outline.boundingRect().adjusted(-grow, -grow, grow, grow).contains(cell.centre)) continue;
                if (m.outline.containsPoint(cell.centre, Qt::OddEvenFill)) {
                    if (holding < 0 || c < holding) holding = c;
                    continue;
                }
                const QPointF d = m.centre - cell.centre;
                const double far = d.x() * d.x() + d.y() * d.y();
                if (best < 0 || far < closest) {
                    best = c;
                    closest = far;
                }
            }
            return holding >= 0 ? holding : best;
        };
        const int a = under(via->from), b = under(via->to);
        if (a < 0 || b < 0) {
            if (offMetal != nullptr) ++*offMetal;
            continue;
        }
        const int tail = za < zb ? a : b, head = za < zb ? b : a;
        const QString key = QStringLiteral("%1|%2|%3").arg(cell.layer).arg(tail).arg(head);
        if (const auto it = grouped.constFind(key); it != grouped.constEnd()) {
            groups[it.value()].metal += cell.area * cell.share;
            continue;
        }
        if (!(cell.area > 0) || !(cell.share > 0)) continue;
        grouped.insert(key, int(groups.size()));
        ViaGroup g;
        g.tail = tail;
        g.head = head;
        g.metal = cell.area * cell.share;
        g.z0 = std::min(za, zb);
        g.z1 = std::max(za, zb);
        g.sigma = via->sigma;
        // (A bond wire's leg: the wire's resistance by its share of the
        //  square a/0.44705 a side, sigma pi a^2 over the square's area. Its
        //  layer's scaled sigma is the bar's that has the wire's resistance
        //  with the skin thin, 4/pi of it at direct current: a 25 µm wire's
        //  loop read 18 % over the wire's R over a 150 µm span.)
        if (via->roundWire && via->wireRadius > 0 && via->wireSigma > 0) {
            g.wireRadius = via->wireRadius;
            g.sigma = via->wireSigma * M_PI * 0.44705 * 0.44705;
        }
        groups << g;
    }
    for (const ViaGroup& g : std::as_const(groups)) {
        Filament f;
        f.from = mesh.cells.at(g.tail).centre * micrometre;
        f.to = mesh.cells.at(g.head).centre * micrometre;
        f.z0 = g.z0;
        f.z1 = g.z1;
        // A via's cross-section is what it covers - a merged farm's metal,
        // its share of its footprint (Conductor::share); one side of it
        // stands for its breadth.
        f.width = std::sqrt(g.metal) * micrometre;
        f.thickness = f.width;
        // (Its resistance its height's: where it leans, the way across is in
        //  the metals, whose own runs have it.)
        f.sigma = g.sigma * f.length() / (g.z1 - g.z0);
        f.wireRadius = g.wireRadius;
        if (!(f.length() > 0) || !(f.width > 0)) continue;
        runs << f;
        if (ends != nullptr) ends->append({g.tail, g.head});
    }
    return runs;
}

bool faceEdge(const QList<Conductor>& conductors, QPointF where, const QString& layer, QPointF facing, QLineF* edge,
              QPointF* outward, QString* onLayer)
{
    const double facingNorm = std::hypot(facing.x(), facing.y());
    double closest = 0;
    bool found = false;
    for (const Conductor& c : conductors) {
        if (!layer.isEmpty() && c.layer != layer) continue;
        for (int i = 0, n = int(c.outline.size()); i < n; ++i) {
            const QPointF a = c.outline.at(i), b = c.outline.at((i + 1) % n);
            const QPointF d = b - a;
            const double len2 = d.x() * d.x() + d.y() * d.y();
            if (!(len2 > 0)) continue;
            // Its outward normal: of the edge's two, the one whose side of
            // the middle is not inside the shape.
            const double len = std::sqrt(len2);
            QPointF normal(d.y() / len, -d.x() / len);
            const QPointF middle = (a + b) / 2;
            if (c.outline.containsPoint(middle + normal * (1e-3 * len), Qt::OddEvenFill)) {
                // (Metal on both its sides - a keyhole's slit, the cut of no
                //  width that joins a hole to its outline -: no face. A port
                //  on it drove "the face" along the slit.)
                if (c.outline.containsPoint(middle - normal * (1e-3 * len), Qt::OddEvenFill)) continue;
                normal = -normal;
            }
            if (facingNorm > 0 && (normal.x() * facing.x() + normal.y() * facing.y()) / facingNorm < M_SQRT1_2) continue;
            double t = ((where.x() - a.x()) * d.x() + (where.y() - a.y()) * d.y()) / len2;
            t = std::clamp(t, 0.0, 1.0);
            const QPointF on = a + d * t;
            const double far = std::hypot(where.x() - on.x(), where.y() - on.y());
            if (!found || far < closest) {
                closest = far;
                found = true;
                if (edge != nullptr) *edge = QLineF(a, b);
                if (outward != nullptr) *outward = normal;
                if (onLayer != nullptr) *onLayer = c.layer;
            }
        }
    }
    return found;
}

std::array<QLineF, 2> besideEdges(const QList<Conductor>& conductors, const QLineF& face, QPointF outward, const QString& layer,
                                  const QList<bool>* returns)
{
    std::array<QLineF, 2> out;
    const double len = face.length();
    if (!(len > 0)) return out;
    const QPointF unit = (face.p2() - face.p1()) / len, normal(-unit.y(), unit.x());
    const double tol = 1e-6 * std::max(1.0, len);
    // Every edge of the layer on the face's line, facing out the same way:
    // a conductor on the same side of it. As (from the face's end out, to
    // its far end) on either side.
    QList<std::pair<double, double>> sides[2];
    for (int k = 0; k < conductors.size(); ++k) {
        const Conductor& c = conductors.at(k);
        if (!layer.isEmpty() && c.layer != layer) continue;
        if (returns != nullptr && !returns->value(k, false)) continue;
        for (int i = 0, n = int(c.outline.size()); i < n; ++i) {
            const QPointF a = c.outline.at(i) - face.p1(), b = c.outline.at((i + 1) % n) - face.p1();
            if (std::abs(a.x() * normal.x() + a.y() * normal.y()) > tol || std::abs(b.x() * normal.x() + b.y() * normal.y()) > tol)
                continue;
            const QPointF d = b - a;
            const double el = std::hypot(d.x(), d.y());
            if (!(el > 0)) continue;
            QPointF out(d.y() / el, -d.x() / el);
            const QPointF middle = (c.outline.at(i) + c.outline.at((i + 1) % n)) / 2;
            if (c.outline.containsPoint(middle + out * (1e-3 * el), Qt::OddEvenFill)) out = -out;
            if (out.x() * outward.x() + out.y() * outward.y() < 0.9) continue;
            const double t0 = std::min(a.x() * unit.x() + a.y() * unit.y(), b.x() * unit.x() + b.y() * unit.y());
            const double t1 = std::max(a.x() * unit.x() + a.y() * unit.y(), b.x() * unit.x() + b.y() * unit.y());
            if (t1 <= tol) sides[0] << std::make_pair(-t1, -t0);
            else if (t0 >= len - tol) sides[1] << std::make_pair(t0 - len, t1 - len);
        }
    }
    // Of each side, the nearest stretch, through the edges that meet it.
    for (int k = 0; k < 2; ++k) {
        QList<std::pair<double, double>>& side = sides[k];
        if (side.isEmpty()) continue;
        std::sort(side.begin(), side.end());
        const double near = side.first().first;
        double reach = side.first().second;
        for (int i = 1; i < side.size() && side.at(i).first <= reach + tol; ++i) reach = std::max(reach, side.at(i).second);
        out[std::size_t(k)] = k == 0 ? QLineF(face.p1() - unit * near, face.p1() - unit * reach)
                                     : QLineF(face.p2() + unit * near, face.p2() + unit * reach);
    }
    return out;
}

QLineF wholeSideOf(const QList<Conductor>& conductors, const QLineF& edge, const QString& layer)
{
    const QPointF d = edge.p2() - edge.p1();
    const double len = std::hypot(d.x(), d.y());
    if (!(len > 0)) return edge;
    const auto onLine = [&](QPointF from, QPointF to) {
        const QPointF e = to - from;
        const double l = std::hypot(e.x(), e.y());
        return l > 0 && std::abs(e.x() * d.y() - e.y() * d.x()) <= 1e-9 * l * len && e.x() * d.x() + e.y() * d.y() > 0;
    };
    for (const Conductor& c : conductors) {
        if (c.layer != layer) continue;
        const int n = int(c.outline.size());
        for (int i = 0; i < n; ++i) {
            if (c.outline.at(i) != edge.p1() || c.outline.at((i + 1) % n) != edge.p2()) continue;
            // On through every edge of the outline that goes on along the
            // line from where the side has reached, either way - the edges
            // beside it, and past a keyhole's slit: a hole's slit joining
            // the outline at a side splits that side in two edges, out along
            // the slit and back between them. Taken as the edges beside it
            // alone, a port on the left side of a plane with a round opening
            // drove half that side, the slit at y = -0.3 µm, and the plane's
            // R read 1.24 squares for 1.02.
            QPointF from = edge.p1(), to = edge.p2();
            for (bool grew = true; grew;) {
                grew = false;
                for (int k = 0; k < n; ++k) {
                    const QPointF p0 = c.outline.at(k), p1 = c.outline.at((k + 1) % n);
                    if (p0 == to && onLine(p0, p1)) {
                        to = p1;
                        grew = true;
                    }
                    if (p1 == from && onLine(p0, p1)) {
                        from = p0;
                        grew = true;
                    }
                }
            }
            return QLineF(from, to);
        }
    }
    return edge;
}

namespace {

/// Whether \a where is on \a edge: within a thousandth of its length,
/// taken as a micrometre at least, of it - a port the app places at an
/// edge's middle, written to nine digits, is.
bool onEdge(const QLineF& edge, QPointF where)
{
    const QPointF d = edge.p2() - edge.p1();
    const double len2 = d.x() * d.x() + d.y() * d.y();
    const double u = len2 > 0 ? std::clamp(QPointF::dotProduct(where - edge.p1(), d) / len2, 0.0, 1.0) : 0.0;
    const QPointF nearest = edge.p1() + d * u;
    return std::hypot(where.x() - nearest.x(), where.y() - nearest.y()) <= 1e-3 * std::max(1.0, std::sqrt(len2));
}

} // namespace

QString portPlaceSaid(PortPlace place, const QString& layer)
{
    const QString on = layer.isEmpty() ? tr("a shape") : tr("a shape on %1").arg(layer);
    switch (place) {
    case PortPlace::OnEdge:
        return {};
    case PortPlace::OnCorner:
        return tr("it is on a corner of %1, where two edges meet - give it the facing of the edge it is to drive").arg(on);
    case PortPlace::FacingOtherWay:
        return tr("it is on an edge of %1 that does not face the way it says").arg(on);
    case PortPlace::Inside:
        return tr("it is inside %1, on none of its edges").arg(on);
    case PortPlace::Outside:
        break;
    }
    return layer.isEmpty() ? tr("it is on no shape") : tr("it is on no shape on %1").arg(layer);
}

PortPlace portPlace(const QList<Conductor>& conductors, QPointF where, const QString& layer, QPointF facing)
{
    QLineF edge;
    if (facing == QPointF(0, 0)) {
        // The ways the edges it is on face, outward, of those whose outside
        // is no other shape of the layer, and their ends: a corner is two of
        // them facing apart that meet where the point is - within the
        // shorter's thousandth of the vertex they share. (Two edges it is
        // merely on: a port at the middle of a line's end, w/2 from each
        // long side's end, was on those sides by their thousandth once the
        // line was 500 times as long as wide, and taken for a corner - a
        // 6000 by 10 µm line refused, the review of ff1233ad.)
        QList<QPointF> ways;
        QList<QLineF> sides;
        for (const Conductor& c : conductors) {
            if (!layer.isEmpty() && c.layer != layer) continue;
            for (int i = 0, n = int(c.outline.size()); i < n; ++i) {
                const QLineF side(c.outline.at(i), c.outline.at((i + 1) % n));
                const double len = side.length();
                if (!(len > 0) || !onEdge(side, where)) continue;
                const QPointF d = side.p2() - side.p1();
                QPointF normal(d.y() / len, -d.x() / len);
                if (c.outline.containsPoint(side.center() + normal * (1e-3 * len), Qt::OddEvenFill)) normal = -normal;
                const QPointF beyond = side.center() + normal * (1e-3 * len);
                // (Its own shape beyond it too: a keyhole's slit, no edge.)
                bool covered = c.outline.containsPoint(beyond, Qt::OddEvenFill);
                for (const Conductor& other : conductors)
                    if (&other != &c && (layer.isEmpty() || other.layer == layer) && other.outline.containsPoint(beyond, Qt::OddEvenFill)) {
                        covered = true;
                        break;
                    }
                if (!covered) {
                    ways << normal;
                    sides << side;
                }
            }
        }
        const auto atVertex = [where](const QLineF& a, const QLineF& b) {
            const double tol = 1e-3 * std::max(1.0, std::min(a.length(), b.length()));
            for (const QPointF& p : {a.p1(), a.p2()})
                for (const QPointF& q : {b.p1(), b.p2()})
                    if (QLineF(p, q).length() <= tol && QLineF(p, where).length() <= tol) return true;
            return false;
        };
        for (int i = 0; i < ways.size(); ++i)
            for (int j = i + 1; j < ways.size(); ++j)
                if (QPointF::dotProduct(ways.at(i), ways.at(j)) < M_SQRT1_2 && atVertex(sides.at(i), sides.at(j)))
                    return PortPlace::OnCorner;
    }
    if (faceEdge(conductors, where, layer, facing, &edge) && onEdge(edge, where)) return PortPlace::OnEdge;
    if (facing != QPointF(0, 0) && faceEdge(conductors, where, layer, QPointF(), &edge) && onEdge(edge, where))
        return PortPlace::FacingOtherWay;
    for (const Conductor& c : conductors)
        if ((layer.isEmpty() || c.layer == layer) && c.outline.containsPoint(where, Qt::OddEvenFill)) return PortPlace::Inside;
    return PortPlace::Outside;
}

QPointF ontoNearestEdge(const QList<Conductor>& conductors, QPointF where, const QString& layer, double reach, double* moved)
{
    if (moved != nullptr) *moved = 0;
    if (!(reach > 0) || portPlace(conductors, where, layer) != PortPlace::Outside) return where;
    QPointF best = where;
    double closest = std::numeric_limits<double>::infinity();
    for (const Conductor& c : conductors) {
        if (!layer.isEmpty() && c.layer != layer) continue;
        for (int i = 0, n = int(c.outline.size()); i < n; ++i) {
            const QPointF a = c.outline.at(i), d = c.outline.at((i + 1) % n) - a;
            const double len2 = d.x() * d.x() + d.y() * d.y();
            if (!(len2 > 0)) continue;
            const double u = std::clamp(QPointF::dotProduct(where - a, d) / len2, 0.0, 1.0);
            const QPointF p = a + d * u;
            const double far = std::hypot(where.x() - p.x(), where.y() - p.y());
            if (far < closest) {
                closest = far;
                best = p;
            }
        }
    }
    if (!(closest <= reach)) return where;
    if (moved != nullptr) *moved = closest;
    return best;
}

QLineF portFace(const QList<Conductor>& conductors, QPointF where, const QString& layer, QPointF facing, QString* onLayer)
{
    QLineF edge;
    QString on;
    faceEdge(conductors, where, layer, facing, &edge, nullptr, &on);
    // (On it, not merely nearest: portPlace().)
    if (!on.isEmpty() && !onEdge(edge, where)) on.clear();
    if (onLayer != nullptr) *onLayer = on;
    return on.isEmpty() ? QLineF() : wholeSideOf(conductors, edge, on);
}

QList<int> faceCells(const Mesh& mesh, const QList<Conductor>& conductors, const QList<int>& reached, QPointF where,
                     QPointF* onLine, QPointF* alongLine, const QString& layer, QPointF facing)
{
    /*
     * A port drives the whole face of the conductor it is on, not the one
     * cell nearest it. Which face is not a guess: the point lies on an
     * edge of a processed shape, and the cells that have a side on that
     * same edge are the face.
     *
     * It matters more than it sounds. Fed at a point, a current must
     * spread out from it, and that spreading resistance is real but is
     * not the bar's - a bar two cells wide came out a sixth too
     * resistive, and the answer moved as the mesh was refined, which is
     * the one thing a solver must not do.
     */
    QList<int> cells;
    if (onLine != nullptr) *onLine = where;
    if (alongLine != nullptr) *alongLine = QPointF(0, 0);
    // (The cell holding it, the lowest where it is on a side or a corner of
    //  several, as a via lands on its metals (runsOf()); else the one whose
    //  middle is nearest. Taken by the middles alone, a loop's end at a pad's
    //  middle - a corner of four cells - went in at one of them and a bond
    //  wire's leg drawn there came down on another, and the sheet between
    //  them was in its R: 2.7 to 4 % over the full wave's.)
    const auto nearest = [&mesh, &reached, where, &layer] {
        int best = -1, holding = -1;
        double closest = 0;
        for (const int c : reached) {
            if (!layer.isEmpty() && mesh.cells.at(c).layer != layer) continue;
            if ((holding < 0 || c < holding) && mesh.cells.at(c).outline.containsPoint(where, Qt::OddEvenFill)) holding = c;
            const QPointF d = mesh.cells.at(c).centre - where;
            const double far = d.x() * d.x() + d.y() * d.y();
            if (best < 0 || far < closest) {
                best = c;
                closest = far;
            }
        }
        return holding >= 0 ? holding : best;
    };
    // The outline edge the point is on, over every shape - of the layer
    // asked for, and facing the way asked for.
    QString onLayer;
    const QLineF edge = portFace(conductors, where, layer, facing, &onLayer);
    const QPointF p = edge.p1(), q = edge.p2();
    if (onLayer.isEmpty()) {
        // No edge of that layer facing that way: the cell nearest it.
        const int one = nearest();
        if (one >= 0) cells << one;
        return cells;
    }
    const QPointF along = q - p;
    const double len = std::hypot(along.x(), along.y());
    if (!(len > 0)) return cells;
    const QPointF unit = along / len;
    const QPointF normal(-unit.y(), unit.x());
    if (onLine != nullptr) *onLine = p;
    if (alongLine != nullptr) *alongLine = unit;
    // A cell is on that face where one of its own sides lies along the
    // same line and within the edge's own extent - within the grid the cuts
    // round to: a slanted face's cells' corners up to 0.7 nm off its line,
    // where this took them within 1e-6 of its length, none of a 100 µm
    // face's 19 at 30 degrees, and a port or a loop's end drove the one
    // cell nearest - S21's phase 11 % off at 10 GHz on a 2 mm line, a
    // loop's R 11 to 15 % high.
    const double tol = std::max(1e-6 * std::max(1.0, len), kBooleanGrid);
    for (const int c : reached) {
        const MeshCell& cell = mesh.cells.at(c);
        if (cell.layer != onLayer) continue;
        for (int i = 0, n = int(cell.outline.size()); i < n; ++i) {
            const QPointF a = cell.outline.at(i), b = cell.outline.at((i + 1) % n);
            const double offA = (a.x() - p.x()) * normal.x() + (a.y() - p.y()) * normal.y();
            const double offB = (b.x() - p.x()) * normal.x() + (b.y() - p.y()) * normal.y();
            if (std::abs(offA) > tol || std::abs(offB) > tol) continue;
            const double tA = (a.x() - p.x()) * unit.x() + (a.y() - p.y()) * unit.y();
            const double tB = (b.x() - p.x()) * unit.x() + (b.y() - p.y()) * unit.y();
            // (Along it by more than tol: a side that only reaches one of
            //  its ends is no part of it. Taken where it touched an end, a
            //  cell of another conductor meeting the edge's end at a point
            //  was driven - two squares meeting at a corner solved as a loop
            //  through the second alone -, and on an inner edge of an L the
            //  cells past its corner: their two stubs and the run between
            //  them a loop of no area, the dense LU singular at 10 across,
            //  and R 15 % low at 20.)
            if (std::max(tA, tB) <= tol || std::min(tA, tB) >= len - tol) continue;
            cells << c;
            break;
        }
    }
    // A point that is on no face of anything - inside a shape, or off the
    // layout - drives the one cell nearest it.
    if (cells.isEmpty()) {
        const int one = nearest();
        if (one >= 0) cells << one;
    }
    return cells;
}

namespace {

/*!
 * The runs' partial inductances held compressed: as the full-wave solve
 * holds its L (rf25_fullwave.cpp's Compression), three kernels, of the runs
 * with a part along x, along y, and the vias, each between the runs'
 * cosines' parts -
 *
 *     L_ab = (x_a x_b + y_a y_b + z_a z_b) K_ab
 *
 * K alignedInductance() (loopKernel()): in the plane, of the vias straight
 * up their own partial inductance between them, and of a via that leans -
 * the middle of the cell it leaves not under the middle of the one it
 * reaches - in all three, Neumann's double integral. Neither is nought
 * between a pair of its runs as L is between two at right angles, which a cross approximation would take for
 * a block done when it was half done. Two runs parallel or at right angles
 * - an axis-aligned mesh's every pair - have the dense solve's L to the
 * digit; two oblique ones Neumann's cosine times their aligned integral,
 * where the dense solve measures both along the first.
 *
 * Made in place, and never copied: the matrices point at the trees.
 */
struct LoopL {
    QList<int> xRun, yRun, zRun;
    QList<double> dx, dy, dz;
    ClusterTree xTree, yTree, zTree;
    HMatrix kx, ky, kz;
    QList<QPair<int, int>> near;   ///< the runs' near pairs not at right angles

    double cosine(int a, int b) const { return dx.at(a) * dx.at(b) + dy.at(a) * dy.at(b) + dz.at(a) * dz.at(b); }
    /// y = L x.
    void apply(const VectorC& x, VectorC& y) const
    {
        y = VectorC::Zero(x.size());
        const auto part = [&x, &y](const HMatrix& k, const QList<int>& runs, const QList<double>& d) {
            if (runs.isEmpty()) return;
            VectorC in(runs.size()), out = VectorC::Zero(runs.size());
            for (int i = 0; i < runs.size(); ++i) in(i) = d.at(runs.at(i)) * x(runs.at(i));
            k.multiply(in, out);
            for (int i = 0; i < runs.size(); ++i) y(runs.at(i)) += d.at(runs.at(i)) * out(i);
        };
        part(kx, xRun, dx);
        part(ky, yRun, dy);
        part(kz, zRun, dz);
    }
};

/// The kernel of \a a and \a b, as LoopL holds it: alignedInductance(),
/// of two vias straight up their own partial inductance, and of a via that
/// leans and another run Neumann's double integral - the one kernel, whichever
/// of the three parts it is held in.
double loopKernel(const Filament& a, const Filament& b)
{
    return alignedInductance(a, b) + (&a == &b ? roundWireOwn(a) : 0.0);
}

/// \a runs' L held compressed into \a l, filled; false (and why) where it
/// cannot be, or \a stop was set on the way - or where its near field, made
/// first, has more pairs than \a nearBytes holds at kLoopBytesPerNearPair
/// (0: any), \a nearOver then set.
bool compressedL(LoopL& l, const QList<Filament>& runs, int threads, const std::atomic_bool* stop, QString* why,
                 double nearBytes = 0, bool* nearOver = nullptr)
{
    QList<Box> boxes, xs, ys, zs;
    for (int a = 0; a < runs.size(); ++a) {
        const Filament& f = runs.at(a);
        double x = 0, y = 0, z = 0;
        f.direction(&x, &y, &z);
        l.dx << x;
        l.dy << y;
        l.dz << z;
        Box box;
        if (f.z0 != f.z1) {
            // A via: what it covers, from one metal to the other.
            const QPointF c = f.from;
            box = Box::of(c.x() - f.width / 2, c.y() - f.width / 2, f.z0, c.x() + f.width / 2, c.y() + f.width / 2, f.z1);
        } else {
            // A run covers the halves of its two cells it joins: from one
            // centre to the other, as wide as the edge between them.
            // A bar's its thickness up too (Filament::bar): what is near it
            // and what is far is judged by its cross-section, which a wire
            // cut into cells taller than they are wide is mostly - judged
            // by their widths alone, its runs' clusters were "far" a fifth
            // of a bar's height apart, and GMRES stood still.
            const double nx = -y * f.width / 2, ny = x * f.width / 2, top = f.z0 + f.bar;
            box = Box::of(f.from.x() - nx, f.from.y() - ny, f.z0, f.from.x() + nx, f.from.y() + ny, top)
                      .united(Box::of(f.to.x() - nx, f.to.y() - ny, f.z0, f.to.x() + nx, f.to.y() + ny, top));
        }
        boxes << box;
        if (std::abs(x) > 1e-9) {
            l.xRun << a;
            xs << box;
        }
        if (std::abs(y) > 1e-9) {
            l.yRun << a;
            ys << box;
        }
        if (std::abs(z) > 1e-9) {
            l.zRun << a;
            zs << box;
        }
    }
    // The near field first, its size weighed before it is kept or L is
    // filled: on a mesh of nanometre slivers beside 15 µm runs it was 259
    // million pairs, and the triplets and matrix made of them took the
    // machine past 60 GB.
    bool over = false;
    // (A bar's near field its cross-section's, not its width's: nearPairs()
    //  measures in the plane, so its box grown there by its thickness. Taken
    //  by their widths, a wire's cells taller than they are wide - their own
    //  geometric mean distance nearly their neighbours' - left the near
    //  field's LU too little of L to precondition with, and GMRES stood at a
    //  residual of 0.8. Grown by its thickness, not half of it: a narrow
    //  spiral's, 3.2 µm traces of 0.9 µm metal, whose gaps' cells are a
    //  fifteenth to a quarter of that wide, took GMRES 1,898 iterations and
    //  44 s at half, 290 and 12 s at the whole, 128 and 10 s at twice - and
    //  twice cost the square loop 10 s more of its near field's LU; the
    //  review of 54357932.)
    QList<Box> reach = boxes;
    for (int a = 0; a < runs.size(); ++a) {
        const double grow = runs.at(a).bar;
        if (!(grow > 0)) continue;
        for (int k = 0; k < 2; ++k) {
            reach[a].lo[k] -= grow;
            reach[a].hi[k] += grow;
        }
    }
    const QList<QPair<int, int>> near =
        nearPairs(reach, nullptr, kLoopNear, nearBytes > 0 ? qint64(nearBytes / kLoopBytesPerNearPair) : 0, &over);
    if (over) {
        if (nearOver != nullptr) *nearOver = true;
        return false;
    }
    l.xTree = ClusterTree(xs, kLoopLeaf);
    l.yTree = ClusterTree(ys, kLoopLeaf);
    l.zTree = ClusterTree(zs, kLoopLeaf);
    l.kx = HMatrix(&l.xTree, &l.xTree, true, kLoopEta);
    l.ky = HMatrix(&l.yTree, &l.yTree, true, kLoopEta);
    l.kz = HMatrix(&l.zTree, &l.zTree, true, kLoopEta);
    const auto entry = [&runs](const QList<int>& which) {
        const QList<int>* w = &which;
        return [&runs, w](int a, int b) { return Complex(loopKernel(runs.at(w->at(a)), runs.at(w->at(b))), 0); };
    };
    const bool filled = l.kx.fill(entry(l.xRun), kLoopTolerance, threads, stop) && l.ky.fill(entry(l.yRun), kLoopTolerance, threads, stop)
                        && l.kz.fill(entry(l.zRun), kLoopTolerance, threads, stop);
    if (!filled) {
        if (why != nullptr) *why = tr("The inductance was stopped.");
        return false;
    }
    for (const QPair<int, int>& pair : near)
        if (std::abs(l.cosine(pair.first, pair.second)) >= 1e-9) l.near << pair;
    return true;
}

} // namespace

void setLoopDenseLimit(int runsAndCells)
{
    loopDenseLimitSet = std::max(0, runsAndCells);
}

void setLoopMemory(double bytes)
{
    loopMemorySet = std::max(0.0, bytes);
}

void setLoopMostIterations(int iterations)
{
    loopMostIterationsSet = std::max(0, iterations);
}

namespace {
/// Tests: called on the near field's factorization's thread before it
/// factorizes (setLoopFactorizing()).
std::function<void()> loopFactorizing;
}

void setLoopFactorizing(const std::function<void()>& hook)
{
    loopFactorizing = hook;
}

int loopDenseLimit()
{
    const int set = loopDenseLimitSet.load();
    return set > 0 ? set : std::min(kMostRuns, denseLimit());
}

Inductance inductanceOf(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, QPointF from, QPointF to,
                        double micrometre, double frequency, const std::atomic_bool* stop, const QString& fromLayer,
                        const QString& toLayer, LoopProgress* progress)
{
    Inductance out;
    if (mesh.cells.isEmpty()) {
        out.problems << tr("There are no cells to find an inductance on: mesh the layout first.");
        return out;
    }
    QList<QPair<int, int>> ends;
    int clashes = 0;
    int offMetal = 0;
    out.runs = runsOf(mesh, conductors, stack, micrometre, &ends, true, &clashes, &offMetal);
    if (offMetal > 0)
        out.lines << tr("%1 via cell(s) drawn off the pads of their two metals join nothing.").arg(offMetal);
    // (Cells too thin to tell their edges apart: a run lost at each, and the
    //  path broken where a column of them crossed it - a spiral's loop
    //  "solved" at 0.015 Ohm of its 8.7.)
    const QString clashSaid = clashes > 0 ? tr(" %1 edge(s) between cells under a nanometre across could not be told "
                                               "apart, and no current crosses them: the mesh is at fault - a finer or a "
                                               "coarser largest cell may mesh it cleanly.")
                                                .arg(clashes)
                                          : QString();
    out.branches = int(out.runs.size());
    if (out.runs.isEmpty()) {
        out.problems << tr("No two cells of the mesh share an edge, so there is nowhere for a current to flow. Mesh the "
                           "layout more finely.");
        return out;
    }

    // The cells the runs join, numbered as they are met.
    QMap<int, int> nodeOf;
    for (const QPair<int, int>& e : std::as_const(ends)) {
        if (!nodeOf.contains(e.first)) nodeOf.insert(e.first, nodeOf.size());
        if (!nodeOf.contains(e.second)) nodeOf.insert(e.second, nodeOf.size());
    }
    out.nodes = int(nodeOf.size());
    // Past the dense limit, compressed;
    // past what that sets up, refused.
    if (out.branches + out.nodes > kMostCompressedRuns) {
        out.problems << tr("%1 runs of current over %2 cells is more than this build will set up even compressed "
                           "(%3 in all). Mesh the layout more coarsely: fewer cells across a conductor (the Mesh "
                           "node's, ten by default), or a larger largest cell.")
                            .arg(out.branches).arg(out.nodes).arg(kMostCompressedRuns);
        return out;
    }

    // Where the current goes in and comes out: the faces of the conductor
    // the two points lie on, of the cells a run reaches.
    const QList<int> reached = nodeOf.keys();
    // (The cells a via lands on: an end beside one goes in where it does.)
    QSet<int> landed;
    for (int k = 0; k < out.runs.size() && k < ends.size(); ++k)
        if (out.runs.at(k).z0 != out.runs.at(k).z1) {
            landed.insert(ends.at(k).first);
            landed.insert(ends.at(k).second);
        }
    const auto faceAt = [&](QPointF where, QPointF* onLine, QPointF* alongLine, const QString& layer, bool* toLanding) {
        *toLanding = false;
        QList<int> face = faceCells(mesh, conductors, reached, where, onLine, alongLine, layer);
        // Inside a shape, on none of its edges, and on a side or a corner of
        // several cells to within the layout's grid: of those, the one a via
        // lands on. A bond wire's leg lands by its centre, on the grid, and
        // the loop's end at the same joint, off it by under a nanometre, was
        // taken in the cell holding it - across the corner from the leg's,
        // and the pad's sheet between them in the loop's R: a 50 µm wire
        // turned 10 degrees 7.5 % over the full wave's, turned 30 2.4 %.
        // (In the cell a via lands on already - a pad's middle on a corner
        //  of four cells, the lowest of them the landing -: in at it, and
        //  said so too.)
        if (face.size() == 1 && alongLine != nullptr && *alongLine == QPointF(0, 0) && landed.contains(face.first())) *toLanding = true;
        if (face.size() == 1 && alongLine != nullptr && *alongLine == QPointF(0, 0) && !landed.contains(face.first())) {
            const QString& on = mesh.cells.at(face.first()).layer;
            const double hair = 2 * kBooleanGrid;
            int best = -1;
            for (const int c : reached) {
                const MeshCell& cell = mesh.cells.at(c);
                if (!landed.contains(c) || cell.layer != on || (best >= 0 && c > best)
                    || !cell.outline.boundingRect().adjusted(-hair, -hair, hair, hair).contains(where))
                    continue;
                if (cell.outline.containsPoint(where, Qt::OddEvenFill) || distanceToOutline(cell.outline, where) <= hair) best = c;
            }
            if (best >= 0) {
                face = {best};
                *toLanding = true;
            }
        }
        return face;
    };
    QPointF sourceOn, sourceAlong, sinkOn, sinkAlong;
    bool sourceLanded = false, sinkLanded = false;
    const QList<int> sourceFace = faceAt(from, &sourceOn, &sourceAlong, fromLayer, &sourceLanded);
    const QList<int> sinkFace = faceAt(to, &sinkOn, &sinkAlong, toLayer, &sinkLanded);
    // Each end on an edge, or inside a shape and said (portPlace()): taken
    // however far it was, an end off the layout went in at the nearest face.
    for (const auto& [end, at, layer, landing] :
         {std::make_tuple(tr("The loop's start"), from, fromLayer, sourceLanded), std::make_tuple(tr("Its end"), to, toLayer, sinkLanded)}) {
        const PortPlace place = portPlace(conductors, at, layer);
        if (place == PortPlace::Outside) {
            out.problems << tr("%1, at %2, %3 µm, is on no conductor: put it on the edge the current goes in or out at.")
                                .arg(end).arg(at.x(), 0, 'g', 6).arg(at.y(), 0, 'g', 6);
            return out;
        }
        // (In or beside a via's landing, in at that cell, not the one
        //  nearest: said as such.)
        if (place == PortPlace::Inside && landing)
            out.lines << tr("%1, at %2, %3 µm, is inside a conductor, on none of its edges, in or beside the cell a via lands "
                            "on: the current goes in at that cell.")
                             .arg(end).arg(at.x(), 0, 'g', 6).arg(at.y(), 0, 'g', 6);
        else if (place == PortPlace::Inside)
            out.lines << tr("%1, at %2, %3 µm, is inside a conductor, on none of its edges: the current goes in at the one "
                            "cell nearest.")
                             .arg(end).arg(at.x(), 0, 'g', 6).arg(at.y(), 0, 'g', 6);
        // (On a corner, of two edges, which one a loop's end, given no way to
        //  face, takes: said.)
        if (place == PortPlace::OnCorner) {
            QLineF taken;
            faceEdge(conductors, at, layer, QPointF(), &taken);
            const QString w = tr("%1, at %2, %3 µm, is on a corner, where two edges meet: the current goes in along the edge from "
                                 "%4, %5 to %6, %7 µm. Move it along the edge it is to go in at to be sure of it.")
                                  .arg(end).arg(at.x(), 0, 'g', 6).arg(at.y(), 0, 'g', 6)
                                  .arg(taken.p1().x(), 0, 'g', 6).arg(taken.p1().y(), 0, 'g', 6)
                                  .arg(taken.p2().x(), 0, 'g', 6).arg(taken.p2().y(), 0, 'g', 6);
            out.lines << w;
        }
    }
    const int source = sourceFace.isEmpty() ? -1 : sourceFace.first();
    const int sink = sinkFace.isEmpty() ? -1 : sinkFace.first();
    // (Kept for the stubs below: how wide the cell is where the current
    //  comes into it.)
    const auto acrossOf = [&mesh](int cell, QPointF along, QPointF on, QPointF unit) {
        const QPolygonF& outline = mesh.cells.at(cell).outline;
        const QRectF box = outline.boundingRect();
        const double u = std::hypot(unit.x(), unit.y());
        if (u > 0) {
            // How much of the face the cell holds: the length of the face's
            // line inside its outline, the line moved just inside it, past
            // the processing's grid its corners lie on. So the stubs of a
            // face come to its breadth, whatever the cells' shape. (The
            // box's side across the way in, then the outline's, were that
            // only for a cell square to the face: a slanted strip's cells, a
            // 30-degree feed's 2 µm across, were taken 5.7 µm, a strip at 30
            // degrees 0.66 % short and a ring fed so 1.3 % - the review's
            // P63 -; the outline's, at a slanted face of cells square to the
            // axes and clipped by it, made the stubs of a face 20 µm across
            // 26.6 to 32.5 µm, a circle fed at 45 degrees 4.2 % under it fed
            // square.)
            const QPointF t = unit / u, normal(-t.y(), t.x());
            const QPointF centre = mesh.cells.at(cell).centre;
            const double side = (centre - on).x() * normal.x() + (centre - on).y() * normal.y() >= 0 ? 1.0 : -1.0;
            double depth = 0;
            for (const QPointF& p : outline) depth = std::max(depth, side * ((p - on).x() * normal.x() + (p - on).y() * normal.y()));
            const QPointF base = on + normal * (side * std::min(4 * kBooleanGrid, 0.5 * depth));
            QList<double> at;
            for (int k = 0, n = int(outline.size()); k < n; ++k) {
                const QPointF a = outline.at(k), b = outline.at((k + 1) % n);
                const double da = (a - base).x() * normal.x() + (a - base).y() * normal.y();
                const double db = (b - base).x() * normal.x() + (b - base).y() * normal.y();
                if ((da > 0) == (db > 0)) continue;
                const QPointF crossing = a + (b - a) * (da / (da - db));
                at << (crossing - base).x() * t.x() + (crossing - base).y() * t.y();
            }
            std::sort(at.begin(), at.end());
            double inside = 0;
            for (int k = 0; k + 1 < at.size(); k += 2) inside += at.at(k + 1) - at.at(k);
            return inside;
        }
        // (No face to go by: the outline's extent across the way in.)
        const double n = std::hypot(along.x(), along.y());
        if (!(n > 0)) return std::min(box.width(), box.height());
        const QPointF normal(-along.y() / n, along.x() / n);
        double lo = std::numeric_limits<double>::max(), hi = std::numeric_limits<double>::lowest();
        for (const QPointF& p : outline) {
            const double t = p.x() * normal.x() + p.y() * normal.y();
            lo = std::min(lo, t);
            hi = std::max(hi, t);
        }
        return hi > lo ? hi - lo : std::min(box.width(), box.height());
    };
    if (source < 0 || sink < 0) {
        out.problems << tr("Neither end of the loop landed on a cell that a current can reach.");
        return out;
    }
    // The two faces must be different ones: a current that goes in and
    // comes out at the same place makes no loop.
    //
    // Different, not disjoint. Two faces that meet at a corner share the
    // cell in that corner - a current going in at the left face and out
    // at the bottom one turns through a right angle, which is a loop like
    // any other - so it is the faces that are compared, not their cells.
    {
        QList<int> a = sourceFace, b = sinkFace;
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        if (a == b) {
            out.problems << tr("Both ends of the loop are on the same face of the layout, at the cell at %1, %2 µm: "
                               "put them apart, or mesh the layout more finely.")
                                .arg(mesh.cells.at(a.first()).centre.x(), 0, 'g', 4)
                                .arg(mesh.cells.at(a.first()).centre.y(), 0, 'g', 4);
            return out;
        }
    }

    // The two stubs: from where the current goes in to the first cell's
    // centre, and from the last cell's centre to where it comes out.
    // Without them the solve is of a path a half cell short at each end,
    // which on a bar of ten cells is a tenth of its resistance.
    const auto stub = [&](int cell, QPointF outside, QPointF on, QPointF unit, bool inwards) {
        const QPointF centre = mesh.cells.at(cell).centre;
        // Where this cell's own centre meets the face: a face of several
        // cells is then driven across its breadth, each cell fed straight
        // in, rather than every cell fed from one place on it.
        QPointF at = outside;
        if (unit != QPointF(0, 0)) {
            const double t = (centre.x() - on.x()) * unit.x() + (centre.y() - on.y()) * unit.y();
            at = on + unit * t;
        }
        const QPointF along = centre - at;
        Filament f;
        f.from = (inwards ? at : centre) * micrometre;
        f.to = (inwards ? centre : at) * micrometre;
        f.z0 = f.z1 = heightOf(stack, mesh.cells.at(cell).layer);
        f.width = acrossOf(cell, along, on, unit) * micrometre;
        const Layer* m = stack.named(mesh.cells.at(cell).layer);
        f.thickness = m != nullptr ? m->thickness : 0.0;
        f.sigma = m != nullptr ? m->sigma : 0.0;
        // (On a bond wire, the wire's own inductance as its runs': without
        //  it a wire's stubs half a 100 µm cell long read its L 1.4 % low.)
        if (m != nullptr && m->roundWire && m->wireRadius > 0) f.wireRadius = m->wireRadius;
        return f;
    };
    // (Numbered past every cell of the mesh: they are keys among the cells'
    //  own numbers in nodeOf. As out.nodes and the next - the cells a run
    //  reaches - they were the numbers of real cells wherever a cell was
    //  joined to nothing, and the current went in at a cell turns away: a
    //  short, a spiral of 8.7 Ohm at 0.015 where cells too thin to join had
    //  been left out.)
    const int portIn = int(mesh.cells.size()), portOut = int(mesh.cells.size()) + 1;
    int stubs = 0;
    for (const int cell : sourceFace) {
        const Filament a = stub(cell, from, sourceOn, sourceAlong, true);
        if (!(a.length() > 0) || !(a.width > 0)) continue;
        out.runs << a;
        ends.append({portIn, cell});
        ++stubs;
    }
    for (const int cell : sinkFace) {
        const Filament b = stub(cell, to, sinkOn, sinkAlong, false);
        if (!(b.length() > 0) || !(b.width > 0)) continue;
        out.runs << b;
        ends.append({cell, portOut});
        ++stubs;
    }
    out.branches = int(out.runs.size());
    // The ports are nodes of their own where they have a stub; where they
    // have none the current goes straight in at the cell.
    QMap<int, int> portNode;
    for (const QPair<int, int>& e : std::as_const(ends)) {
        for (const int which : {e.first, e.second})
            if ((which == portIn || which == portOut) && !nodeOf.contains(which)) nodeOf.insert(which, nodeOf.size());
    }
    Q_UNUSED(portNode);
    out.nodes = int(nodeOf.size());
    const int inAt = nodeOf.contains(portIn) ? portIn : source;
    const int outAt = nodeOf.contains(portOut) ? portOut : sink;
    out.lines << tr("The current goes in across %1 cell(s) of one face and out across %2 of another, by %3 stub(s), so "
                    "that the path is the whole of it and the face is driven across its breadth.")
                     .arg(sourceFace.size()).arg(sinkFace.size()).arg(stubs);

    // The cells the current can reach from where it goes in: where it comes
    // out is among them, or there is no loop to solve - and those joined to
    // neither end are left out, a piece of the layout on its own. Solved
    // with them, the nodal matrix was singular and its answer anything: a
    // spiral cut in two by a column of cells too thin to join came out at
    // 0.015 Ohm and nothing of a nanohenry, and nothing said so.
    {
        QList<QList<int>> next(out.nodes);
        for (int b = 0; b < out.branches; ++b) {
            const int a = nodeOf.value(ends.at(b).first), c = nodeOf.value(ends.at(b).second);
            next[a] << c;
            next[c] << a;
        }
        QList<bool> joined(out.nodes, false);
        QList<int> todo{nodeOf.value(inAt)};
        joined[todo.first()] = true;
        while (!todo.isEmpty()) {
            const int at = todo.takeLast();
            for (const int to : std::as_const(next.at(at)))
                if (!joined.at(to)) {
                    joined[to] = true;
                    todo << to;
                }
        }
        if (!joined.at(nodeOf.value(outAt))) {
            out.problems << tr("The runs of current do not make a path from one end of the loop to the other: the layout "
                               "is in pieces that nothing joins.%1%2")
                                .arg(clashSaid)
                                .arg(offMetal > 0 ? tr(" %1 via cell(s) are drawn off the pads of their two metals, and join "
                                                       "nothing.")
                                                        .arg(offMetal)
                                                  : QString());
            return out;
        }
        const int alone = int(std::count(joined.begin(), joined.end(), false));
        if (alone > 0) {
            QList<Filament> runs;
            QList<QPair<int, int>> kept;
            for (int b = 0; b < out.branches; ++b)
                if (joined.at(nodeOf.value(ends.at(b).first))) {
                    runs << out.runs.at(b);
                    kept << ends.at(b);
                }
            out.runs = runs;
            ends = kept;
            QMap<int, int> renumbered;
            for (const QPair<int, int>& e : std::as_const(ends))
                for (const int which : {e.first, e.second})
                    if (!renumbered.contains(which)) renumbered.insert(which, renumbered.size());
            nodeOf = renumbered;
            out.branches = int(out.runs.size());
            out.nodes = int(nodeOf.size());
            out.lines << tr("%1 cell(s) joined to neither end of the loop are left out of it.").arg(alone);
        }
    }
    if (clashes > 0) out.lines << clashSaid.trimmed();

    // (Each run in the plane of a metal thick against its narrowest conductor
    // a bar, its metal's thickness through: its current even across its
    // cross-section, as at the low frequency this is solved for -
    // Filament::bar. Its metal "Solved as" its two faces or a sheet is the
    // full wave's, whose field of the thickness its faces and surface
    // impedance hold.
    //
    // A metal thinner than that, a strip, as before: within a per cent or so
    // of the bar on its own conductors, and its finest cells - a spiral's
    // are a tenth of its thickness wide at its corners - made bars beside
    // bars so alike that the near field's LU no longer preconditioned, and
    // GMRES took 2,034 iterations where it had taken 22: test_rf25_inductance
    // eight times as slow, its spirals' metal 0.9 µm on traces 10 and 15 µm
    // wide - the review of 54357932.
    //
    // Its narrowest conductor of those the loop's current runs on: the
    // conductors holding a cell of it, found here, once the cells joined to
    // neither end are left out. Of every conductor of the layer, a
    // triangle 5 µm tall drawn anywhere on it, joined to nothing, made each
    // of a strip's runs a bar, and the strip's loop read 1.3 % low.)
    {
        QHash<QString, QList<int>> ofLayer;
        for (int c = 0; c < conductors.size(); ++c) ofLayer[conductors.at(c).layer] << c;
        QHash<int, int> conductorOf;
        const auto holding = [&](int cell) {
            if (const auto it = conductorOf.constFind(cell); it != conductorOf.constEnd()) return it.value();
            int found = -1;
            const MeshCell& at = mesh.cells.at(cell);
            for (const int c : ofLayer.value(at.layer))
                if (conductors.at(c).outline.boundingRect().contains(at.centre)
                    && conductors.at(c).outline.containsPoint(at.centre, Qt::OddEvenFill)) {
                    found = c;
                    break;
                }
            conductorOf.insert(cell, found);
            return found;
        };
        QSet<int> carrying;
        QSet<QString> seen;
        for (const QPair<int, int>& e : std::as_const(ends))
            for (const int cell : {e.first, e.second}) {
                if (cell < 0 || cell >= mesh.cells.size()) continue;
                seen.insert(mesh.cells.at(cell).layer);
                if (const int c = holding(cell); c >= 0) carrying.insert(c);
            }
        QHash<QString, double> narrowest;
        for (int c = 0; c < conductors.size(); ++c) {
            const Conductor& conductor = conductors.at(c);
            // (A layer of the loop none of whose conductors held a cell's
            //  middle - no cell's middle inside its outline - by all of them,
            //  as before.)
            bool any = false;
            for (const int k : ofLayer.value(conductor.layer)) any = any || carrying.contains(k);
            if (any && !carrying.contains(c)) continue;
            if (!seen.contains(conductor.layer)) continue;
            const double width = conductorWidthOf(conductor.outline) * micrometre;
            if (width > 0 && (!narrowest.contains(conductor.layer) || width < narrowest.value(conductor.layer)))
                narrowest.insert(conductor.layer, width);
        }
        QSet<double> thick;
        for (auto it = narrowest.constBegin(); it != narrowest.constEnd(); ++it)
            if (const Layer* metal = stack.named(it.key()); metal != nullptr && metal->thickness >= kThickForInductance * it.value())
                thick.insert(heightOf(stack, it.key()));
        // (Not the stubs to the ports: strips, as they were made.)
        for (int b = 0; b < out.runs.size(); ++b) {
            Filament& f = out.runs[b];
            const bool stub = ends.at(b).first == portIn || ends.at(b).second == portOut;
            // (Nor a bond wire's runs: the strip e^1.5 a wide, its mean
            //  distance the wire's radius, as the full wave has it -
            //  roundWireOwn().)
            if (!stub && f.z0 == f.z1 && !(f.rise > 0) && f.thickness > 0 && !(f.wireRadius > 0) && thick.contains(f.z0)) f.bar = f.thickness;
        }
    }

    const int nb = out.branches, nn = out.nodes;
    // Of every current that obeys Kirchhoff's law and carries the
    // terminal current, the one that flows is the one of least magnetic
    // energy. Minimising 1/2 I'LI subject to AI = s is a saddle-point
    // system in the currents and the nodes' potentials:
    //
    //     [ L   A' ] [ I ]   [ 0 ]
    //     [ A   0  ] [ u ] = [ s ]
    //
    // One node's row is dropped, since the injections sum to nothing and
    // the potentials are only fixed up to a constant.
    const int drop = nodeOf.value(outAt);
    const int rows = nb + nn - 1;
    const auto row = [drop, nb](int node) { return node < drop ? nb + node : nb + node - 1; };
    const int in = nodeOf.value(inAt);
    if (in == drop) {
        out.problems << tr("The current would go in and out at the same node.");
        return out;
    }
    // How far the current goes along the runs from where it goes in to
    // every cell, at the least: no path of runs is shorter than the straight
    // line between its ends, so one from end to end shorter than the ends
    // are apart is a mesh or a loop made wrong - a short once went in by a
    // stub that landed turns away, 0.6 µm along
    // runs from where it came out, 241 µm away. (And what R at direct
    // current is checked against below.)
    std::vector<double> far(std::size_t(nn), std::numeric_limits<double>::infinity());
    {
        QList<QList<std::pair<int, double>>> next(nn);
        for (int b = 0; b < nb; ++b) {
            const int a = nodeOf.value(ends.at(b).first), c = nodeOf.value(ends.at(b).second);
            // (A via's run goes from the middle of one cell to the middle of
            //  the other, which may be a cell apart in the plane: its length
            //  is that way. Counted as its height alone, a strip on M1 over a
            //  strip on M2, a via where they overlap and their cells 10 µm
            //  long, went from end to end in 391 µm of 400, and the loop was
            //  refused as made wrong.)
            const double length = out.runs.at(b).length();
            next[a].append({c, length});
            next[c].append({a, length});
        }
        using Step = std::pair<double, int>;
        std::priority_queue<Step, std::vector<Step>, std::greater<Step>> queue;
        far[std::size_t(in)] = 0;
        queue.push({0.0, in});
        while (!queue.empty()) {
            const auto [d, at] = queue.top();
            queue.pop();
            if (d > far[std::size_t(at)]) continue;
            for (const auto& [to, len] : next.at(at))
                if (d + len < far[std::size_t(to)]) {
                    far[std::size_t(to)] = d + len;
                    queue.push({d + len, to});
                }
        }
        // The ends: where the stubs start and finish, else the two cells.
        QList<QPointF> starts, finishes;
        for (int b = 0; b < nb; ++b) {
            if (ends.at(b).first == portIn) starts << out.runs.at(b).from;
            if (ends.at(b).second == portOut) finishes << out.runs.at(b).to;
        }
        if (starts.isEmpty()) starts << mesh.cells.at(source).centre * micrometre;
        if (finishes.isEmpty()) finishes << mesh.cells.at(sink).centre * micrometre;
        double apart = std::numeric_limits<double>::infinity();
        for (const QPointF& a : std::as_const(starts))
            for (const QPointF& b : std::as_const(finishes)) apart = std::min(apart, std::hypot(a.x() - b.x(), a.y() - b.y()));
        const double along = far[std::size_t(drop)];
        if (std::isfinite(apart) && along < (1 - 1e-9) * apart) {
            out.problems << tr("The runs of current go from one end of the loop to the other in %1 µm, where the ends are "
                               "%2 µm apart: the loop is made wrong, and is not solved.%3")
                                .arg(along * 1e6, 0, 'g', 4)
                                .arg(apart * 1e6, 0, 'g', 4)
                                .arg(clashSaid);
            return out;
        }
    }

    // A, sparse: each run's two cells.
    std::vector<Eigen::Triplet<double>> incidence;
    for (int b = 0; b < nb; ++b) {
        const int a = nodeOf.value(ends.at(b).first), c = nodeOf.value(ends.at(b).second);
        if (a != drop) incidence.emplace_back(row(a) - nb, b, 1.0);
        if (c != drop) incidence.emplace_back(row(c) - nb, b, -1.0);
    }
    const bool dense = nb + nn <= loopDenseLimit();
    if (progress != nullptr) {
        progress->runs = nb;
        progress->cells = nn;
        progress->compressed = !dense;
    }
    // L applied to a current: of the dense matrix, or the compressed one.
    QList<QList<double>> lp;
    std::unique_ptr<LoopL> compressed;
    std::function<void(const Eigen::VectorXd&, Eigen::VectorXd&)> applyL;
    Eigen::VectorXd answer;
    // Dense: L whole, the system by LU - false (and said) where it is
    // singular.
    const auto solveDense = [&]() -> bool {
        lp = partialInductances(out.runs);
        for (int i = 0; i < nb; ++i) lp[i][i] += roundWireOwn(out.runs.at(i));
        // L in its own scale, as the compressed solve has it below: its
        // entries are picohenries and A's ones, and the LU's test of
        // whether it is invertible - against its largest pivot - took L's
        // for nothing on a fine mesh, a strip at 45 degrees three cells
        // across "in pieces that nothing joins". The currents are the same;
        // the potentials come out over the scale, and are not used.
        double scale = 0;
        for (int i = 0; i < nb; ++i) scale += lp.at(i).at(i);
        scale = scale > 0 ? scale / nb : 1.0;
        Eigen::MatrixXd m = Eigen::MatrixXd::Zero(rows, rows);
        Eigen::VectorXd rhs = Eigen::VectorXd::Zero(rows);
        for (int i = 0; i < nb; ++i)
            for (int j = 0; j < nb; ++j) m(i, j) = lp.at(i).at(j) / scale;
        for (const Eigen::Triplet<double>& t : incidence) {
            m(nb + t.row(), t.col()) += t.value();
            m(t.col(), nb + t.row()) += t.value();
        }
        rhs(row(in)) = 1.0;   // one amp in, and out at the node that was dropped
        // (An LU with partial pivoting, by the library in effect - Accelerate's
        //  or OpenBLAS's on all the threads -, singular where its condition
        //  is: Eigen's full-pivoting LU, unblocked and on one thread, took
        //  4.5 s of a hexagon's 4.8 at 3,000 rows, where the compressed
        //  solve gave the same R and L to six digits in 0.12.)
        const DenseFactors<double> lu(std::move(m));
        answer = lu.solve(rhs);
        if (!(lu.rcond() > 1e-14) || !answer.allFinite()) {
            out.problems << tr("The runs of current do not make a path from one end of the loop to the other: the layout is "
                               "in pieces that nothing joins.");
            return false;
        }
        applyL = [&lp, nb](const Eigen::VectorXd& x, Eigen::VectorXd& y) {
            y = Eigen::VectorXd::Zero(nb);
            for (int i = 0; i < nb; ++i)
                for (int j = 0; j < nb; ++j) y(i) += lp.at(i).at(j) * x(j);
        };
        return true;
    };
    if (dense) {
        if (!solveDense()) return out;
    } else {
        // Compressed: L as H-matrices, the system by GMRES preconditioned
        // by the near field's LU - the near pairs' L with the whole of A.
        QElapsedTimer clock;
        clock.start();
        // What the solve may take: half the machine's memory, as a full-wave
        // solve held compressed may (rf25_fullwave.cpp). L first, at some
        // 20 kB a run as the full wave's is (rf25_fast.h); then the near
        // field's factors, as their analysis says, before they are made.
        // Past it, said and refused: an octagonal spiral of 172,000 runs went
        // on into its near field's LU, 25 GB in 30 s and climbing, until the
        // system ended Qucs-S without a word.
        const double memory = physicalMemory();
        const double set = loopMemorySet.load();
        const double budget = set > 0 ? set : memory > 0 ? 0.5 * memory : 4e9;
        if (const double guess = kLoopBytesPerRun * nb; guess > budget) {
            out.problems << tr("%1 runs of current, held compressed, would take some %2 GB for their L alone, more than the "
                               "%3 GB a solve may take here. Mesh the layout more coarsely: fewer cells across a conductor, "
                               "or a larger largest cell.")
                                .arg(nb).arg(guess / 1e9, 0, 'g', 3).arg(budget / 1e9, 0, 'g', 3);
            return out;
        }
        compressed = std::make_unique<LoopL>();
        QString why;
        const int threads = std::max(1, QThread::idealThreadCount());
        bool nearOver = false;
        const double vectors = 16.0 * double(kLoopRestart + 4) * rows;
        const double forNear = budget - kLoopBytesPerRun * nb - vectors;
        if (!compressedL(*compressed, out.runs, threads, stop, &why, std::max(1.0, forNear), &nearOver)) {
            if (nearOver)
                out.problems << tr("The compressed solve of %1 runs of current would take more than the %2 GB a solve may take "
                                   "here: its near field, which the solve is preconditioned with, has more pairs of runs than "
                                   "the %3 GB left beside L holds - small cells beside large ones make it so. Mesh the layout "
                                   "more evenly or more coarsely: fewer cells across a conductor, or a larger largest cell.")
                                    .arg(nb)
                                    .arg(budget / 1e9, 0, 'g', 3)
                                    .arg(std::max(0.0, forNear) / 1e9, 0, 'g', 3);
            else
                out.problems << why;
            return out;
        }
        const LoopL& l = *compressed;
        // L in its own scale, the runs' own partial inductances' mean: L's
        // rows are picohenries, A's ones, and GMRES's residual - of the
        // whole - would hold the first to nothing (unscaled, the near field
        // alone met 1e-10 on a U of three strips, its L 2 % out).
        double scale = 0;
        for (int a = 0; a < nb; ++a) scale += loopKernel(out.runs.at(a), out.runs.at(a));
        scale = scale > 0 ? scale / nb : 1.0;
        // (The near pairs' kernels on every thread, in blocks taken in turn,
        //  each entry as one thread made it: on one thread they were some
        //  two-fifths of the measured spirals' solves (test_rf25_benchmarks),
        //  the machine's other cores idle.)
        const qsizetype pairs = l.near.size();
        std::vector<double> kernel(std::size_t(pairs), 0.0);
        {
            constexpr qsizetype block = 2048;
            std::atomic<qsizetype> next{0};
            onThreads(int(std::clamp<qsizetype>(pairs / block, 1, threads)), [&](int) {
                for (qsizetype from = next.fetch_add(block); from < pairs; from = next.fetch_add(block)) {
                    if (stop != nullptr && stop->load()) return;
                    for (qsizetype k = from; k < std::min(pairs, from + block); ++k) {
                        const QPair<int, int>& p = l.near.at(k);
                        kernel[std::size_t(k)] = loopKernel(out.runs.at(p.first), out.runs.at(p.second));
                    }
                }
            });
        }
        if (stop != nullptr && stop->load()) {
            out.problems << tr("The inductance was stopped.");
            return out;
        }
        std::vector<Eigen::Triplet<Complex>> near;
        near.reserve(std::size_t(2 * pairs) + 2 * incidence.size());
        for (qsizetype k = 0; k < pairs; ++k) {
            const QPair<int, int>& p = l.near.at(k);
            const double v = l.cosine(p.first, p.second) * kernel[std::size_t(k)] / scale;
            near.emplace_back(p.first, p.second, v);
            if (p.first != p.second) near.emplace_back(p.second, p.first, v);
        }
        for (const Eigen::Triplet<double>& t : incidence) {
            near.emplace_back(nb + t.row(), t.col(), t.value());
            near.emplace_back(t.col(), nb + t.row(), t.value());
        }
        std::vector<double>().swap(kernel);
        Eigen::SparseMatrix<Complex> pre(rows, rows);
        pre.setFromTriplets(near.begin(), near.end());
        pre.makeCompressed();
        // (Its triplets let go before the factors are made, not held beside
        //  them to the end of the solve.)
        std::vector<Eigen::Triplet<Complex>>().swap(near);
        // (Symmetric - L's near pairs both ways round, A and its transpose -,
        //  so an L D L^T: Accelerate's, in some fifth of an LU's memory, its
        //  size known from its analysis before it is factorized.)
        const double held = l.kx.bytes() + l.ky.bytes() + l.kz.bytes();
        const double matrix = 20.0 * double(pre.nonZeros()) + 8.0 * double(l.near.size());
        const double left = budget - held - vectors - matrix;
        // Factorized on a thread of its own, watched: Accelerate's
        // factorization has no stop of its own, and a solve asked to stop
        // in it went on, "still at work after 60 s", until Qucs-S was quit.
        // Asked to stop, the solve lets
        // it finish in the background - it holds what it works on - and
        // ends at once.
        auto factors = std::make_shared<fem::SparseComplexLdlt>();
        auto nearField = std::make_shared<const Eigen::SparseMatrix<Complex>>(std::move(pre));
        fem::SparseComplexLdlt& lu = *factors;
        lu.setMemoryLimit(std::max(1.0, left));
        if (left > 0) {
            const auto finished = std::make_shared<std::atomic_bool>(false);
            std::thread factorizing([factors, nearField, finished, hook = loopFactorizing] {
                if (hook) hook();
                factors->compute(*nearField);
                finished->store(true);
            });
            while (!finished->load()) {
                if (stop != nullptr && stop->load()) {
                    factorizing.detach();
                    out.problems << tr("The inductance was stopped. (The factorization of its near field, which cannot be "
                                       "interrupted, finishes in the background and is let go.)");
                    return out;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            factorizing.join();
        }
        if (left <= 0 || (lu.info() != Eigen::Success && lu.factorBytes() > left)) {
            out.problems << tr("The compressed solve of %1 runs of current would take more than the %2 GB a solve may take "
                               "here: L held in %3 GB, and the factors of its near field, which the solve is preconditioned "
                               "with, %4. Mesh the layout more coarsely: fewer cells across a conductor, or a larger largest "
                               "cell.")
                                .arg(nb)
                                .arg(budget / 1e9, 0, 'g', 3)
                                .arg(held / 1e9, 0, 'g', 3)
                                .arg(left <= 0 ? tr("on top") : tr("%1 GB").arg(lu.factorBytes() / 1e9, 0, 'g', 3));
            return out;
        }
        if (lu.info() != Eigen::Success) {
            out.problems << tr("The runs of current do not make a path from one end of the loop to the other: the layout is "
                               "in pieces that nothing joins (the near field's factors, which the compressed solve is "
                               "preconditioned with, failed: %1).")
                                .arg(QString::fromStdString(lu.lastErrorMessage()));
            return out;
        }
        Eigen::SparseMatrix<double> a(nn - 1, nb);
        a.setFromTriplets(incidence.begin(), incidence.end());
        const Eigen::SparseMatrix<double> at = a.transpose();
        const Operator system = [&l, &a, &at, nb, rows, scale](const VectorC& x, VectorC& y) {
            VectorC li;
            l.apply(x.head(nb), li);
            li /= scale;
            y.resize(rows);
            const Eigen::VectorXd re = x.tail(rows - nb).real(), im = x.tail(rows - nb).imag();
            y.head(nb) = li + (at * re).cast<Complex>() + Complex(0, 1) * (at * im).cast<Complex>();
            const Eigen::VectorXd ire = x.head(nb).real(), iim = x.head(nb).imag();
            y.tail(rows - nb) = (a * ire).cast<Complex>() + Complex(0, 1) * (a * iim).cast<Complex>();
        };
        const Operator precondition = [&lu](const VectorC& x, VectorC& y) { y = lu.solve(x); };
        VectorC rhs = VectorC::Zero(rows), x = VectorC::Zero(rows);
        rhs(row(in)) = 1.0;
        // (Stopped at its rounding: the node potentials along a long line
        //  grow with its cells, and their rounding in A^T phi is the floor of
        //  the residual - a line 3 mm long on 1 µm cells, its potentials up
        //  to 1.5e4, met 1.35e-10 in 28 iterations and restarted at one
        //  product a time to the 3,000 allowed, 157 s for the answer it had
        //  at the 28th; a meander's 138,746 cells 885 s - the review's P66.)
        const int most = loopMostIterationsSet.load() > 0 ? loopMostIterationsSet.load() : kLoopMostIterations;
        const Gmres solved = gmres(system, precondition, rhs, x, kLoopResidual, std::min(kLoopRestart, most), most, stop,
                                   [progress](int iterations, double residual) {
                                       if (progress == nullptr) return;
                                       progress->iterations = iterations;
                                       progress->residual = residual;
                                   },
                                   true);
        if (solved.stopped) {
            out.problems << tr("The inductance was stopped.");
            return out;
        }
        // Not converged: solved dense where L's rows and the system - which
        // its LU factorizes in place - fit in what a solve may take, once
        // the compressed L, its near field and its factors are let go - a
        // two-turn coil's 8,395 runs and 4,372 cells some 1.9 GB -, else
        // said, and how to go on. ("Mesh the layout more coarsely, so that it
        // is solved dense", as it said, was no way out past the dense limit's
        // 3,000 runs and cells, and the coil at 12 cells across had converged
        // where 10 had not - the review's P71. Weighed against what was left
        // beside the compressed solve's own, and said against the whole, a U
        // was refused with a budget of 0.0723 GB as "some 0.0657 GB solved
        // dense, more than the 0.0723 GB a solve may take here".)
        if (!(solved.residual < 1e-4) || !x.allFinite()) {
            const QString stalled = tr("GMRES did not converge: it left a residual of %1 after %2 iterations")
                                        .arg(solved.residual, 0, 'g', 2)
                                        .arg(solved.iterations);
            compressed.reset();
            factors.reset();
            nearField.reset();
            const double denseBytes = 8.0 * (double(nb) * nb + double(rows) * rows);
            if (denseBytes > budget) {
                out.problems << tr("The compressed solve of the loop did not converge, and its %1 runs and cells would take "
                                   "some %2 GB solved dense, more than the %3 GB a solve may take here: %4. A mesh of a "
                                   "few cells more or fewer across a conductor may converge.")
                                    .arg(nb + nn)
                                    .arg(denseBytes / 1e9, 0, 'g', 3)
                                    .arg(budget / 1e9, 0, 'g', 3)
                                    .arg(stalled);
                return out;
            }
            if (!solveDense()) return out;
            out.lines << tr("Past the dense limit (%1 runs and cells), solved compressed first: %2, so the loop was solved "
                            "dense, in %3 GB, %4 s in all.")
                             .arg(loopDenseLimit())
                             .arg(stalled)
                             .arg(denseBytes / 1e9, 0, 'g', 3)
                             .arg(clock.elapsed() / 1000.0, 0, 'f', 1);
        } else {
            answer = x.real();
            applyL = [&l](const Eigen::VectorXd& v, Eigen::VectorXd& y) {
                VectorC r;
                l.apply(v.cast<Complex>(), r);
                y = r.real();
            };
            const double whole = 8.0 * double(rows) * rows;
            out.compressed = true;
            out.iterations = solved.iterations;
            out.residual = solved.residual;
            out.lines << tr("Past the dense limit (%1 runs and cells), solved compressed: L held in %2 MB where the dense "
                            "system would take %3 MB, GMRES %4 iteration(s) to a residual of %5%6, in %7 s.")
                             .arg(loopDenseLimit())
                             .arg(held / 1048576.0, 0, 'f', 1)
                             .arg(whole / 1048576.0, 0, 'f', 0)
                             .arg(solved.iterations)
                             .arg(solved.residual, 0, 'g', 2)
                             .arg(solved.converged    ? QString()
                                  : solved.atRounding ? tr(" (as low as its rounding goes: its node potentials are some %1 times its "
                                                           "residual's scale)")
                                                            .arg(x.tail(rows - nb).cwiseAbs().maxCoeff(), 0, 'g', 2)
                                                      : tr(" (short of the 1e-10 asked)"))
                             .arg(clock.elapsed() / 1000.0, 0, 'f', 1);
        }
    }

    // The energy the current carries is the inductance.
    Eigen::VectorXd current = answer.head(nb), li;
    applyL(current, li);
    const double energy = current.dot(li);
    double loss = 0;
    out.current.clear();
    for (int i = 0; i < nb; ++i) {
        out.current << current(i);
        loss += out.runs.at(i).resistance() * current(i) * current(i);
    }
    if (!(energy > 0) || !std::isfinite(energy)) {
        out.problems << tr("The loop's inductance came out as %1 H, which is none.").arg(energy, 0, 'g', 3);
        return out;
    }
    out.l = energy;        // (one amp, so the energy is the inductance)

    // At direct current the resistance divides the current, not the
    // inductance: the network's nodal solve, G u = s with G = A R^-1 A',
    // and the current R^-1 A' u. Its loss is the resistance at direct
    // current and its energy the inductance there. (The least-energy
    // current's loss, given as that until a phase B check, counted its crowding as resistance: 29 % high on a bar ten
    // cells across.) Where a run says no resistance there is no such
    // current, and the least-energy one's loss is all there is. (Sparse:
    // a compressed loop's nodes are past what a dense G holds.)
    bool resistive = nb > 0;
    for (const Filament& f : std::as_const(out.runs))
        if (!(f.resistance() > 0)) resistive = false;
    out.lDc = energy;
    out.rDc = loss;
    if (resistive) {
        const int m = nn - 1;
        const auto at = [drop](int node) { return node < drop ? node : node - 1; };
        std::vector<Eigen::Triplet<double>> terms;
        for (int b = 0; b < nb; ++b) {
            const double y = 1.0 / out.runs.at(b).resistance();
            const int a = nodeOf.value(ends.at(b).first), c = nodeOf.value(ends.at(b).second);
            if (a != drop) terms.emplace_back(at(a), at(a), y);
            if (c != drop) terms.emplace_back(at(c), at(c), y);
            if (a != drop && c != drop) {
                terms.emplace_back(at(a), at(c), -y);
                terms.emplace_back(at(c), at(a), -y);
            }
        }
        Eigen::SparseMatrix<double> g(m, m);
        g.setFromTriplets(terms.begin(), terms.end());
        Eigen::VectorXd s = Eigen::VectorXd::Zero(m);
        s(at(in)) = 1.0;
        const Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>> ldlt(g);
        const Eigen::VectorXd u = ldlt.solve(s);
        // (Its residual too: a stub of no length - a 45-degree face's
        //  triangular cell held at its box's middle, on the face - put a
        //  conductance without bound in G, and the factorization said it
        //  had succeeded with a residual of 0.76, R at direct current a
        //  third of what it is.)
        const bool solvedDc = ldlt.info() == Eigen::Success && u.allFinite() && (g * u - s).norm() <= 1e-8 * s.norm();
        if (ldlt.info() == Eigen::Success && u.allFinite() && !solvedDc) {
            out.problems << tr("The loop's nodal solve at direct current did not hold: its residual is %1 of its current. "
                               "The mesh is at fault - a finer or a coarser largest cell may mesh it cleanly.")
                                .arg((g * u - s).norm() / s.norm(), 0, 'g', 2);
            return out;
        }
        if (solvedDc) {
            Eigen::VectorXd dc(nb);
            for (int b = 0; b < nb; ++b) {
                const int a = nodeOf.value(ends.at(b).first), c = nodeOf.value(ends.at(b).second);
                const double ua = a == drop ? 0.0 : u(at(a)), uc = c == drop ? 0.0 : u(at(c));
                dc(b) = (ua - uc) / out.runs.at(b).resistance();
            }
            double dcLoss = 0;
            for (int i = 0; i < nb; ++i) dcLoss += out.runs.at(i).resistance() * dc(i) * dc(i);
            Eigen::VectorXd ldc;
            applyL(dc, ldc);
            const double dcEnergy = dc.dot(ldc);
            if (dcLoss > 0 && dcEnergy > 0) {
                out.rDc = dcLoss;
                out.lDc = dcEnergy;
            }
        }
        // What no current through these runs can lose less than: of the
        // potentials that are 0 where it goes in and 1 where it comes out,
        // the one that rises with the distance along the runs, d / D, clipped
        // - no run rises by more than its length over D -, holds 1/R at most
        // its G's energy (Dirichlet's principle). A nodal solve under it is
        // wrong, whatever made it so: R at direct current checked against
        // the metal's resistance along its length, made exact.
        if (const double whole = far[std::size_t(drop)]; out.rDc > 0 && whole > 0 && std::isfinite(whole)) {
            double bound = 0;
            for (int b = 0; b < nb; ++b) {
                const int a = nodeOf.value(ends.at(b).first), c = nodeOf.value(ends.at(b).second);
                const double rise = std::min(1.0, far[std::size_t(a)] / whole) - std::min(1.0, far[std::size_t(c)] / whole);
                bound += rise * rise / out.runs.at(b).resistance();
            }
            const double least = bound > 0 ? 1.0 / bound : 0.0;
            out.rDcLeast = least;
            if (out.rDc < (1 - 1e-6) * least) {
                out.problems << tr("The loop's resistance at direct current came out as %1 Ohm, under the %2 Ohm that any "
                                   "current through its runs loses at least: the solve is wrong, and its L with it.%3")
                                    .arg(out.rDc, 0, 'g', 4)
                                    .arg(least, 0, 'g', 4)
                                    .arg(clashSaid);
                return out;
            }
        }
    }
    out.frequency = frequency;
    if (frequency > 0 && out.rDc > 0) out.q = 2 * M_PI * frequency * energy / out.rDc;

    double longest = 0;
    for (const Filament& f : std::as_const(out.runs)) longest = std::max(longest, f.length());
    out.lines << tr("%1 run(s) of current over %2 cell(s); the longest is %3 µm.")
                     .arg(nb).arg(nn).arg(longest * 1e6, 0, 'g', 3);
    for (const Layer& l : stack.layers)
        if (l.kind == Layer::Cover && l.variant == QLatin1String("perfect"))
            out.lines << tr("The stack has a metal lid%1, and the loop's partial inductances are of free space: its L is that of "
                            "the loop with no lid over it, as with no ground under it. The full wave has the lid.")
                             .arg(l.walls ? tr(" and side walls") : QString());
    if (stack.magnetic())
        out.lines << tr("A layer of the stack is magnetic, and the loop's partial inductances are of free space, mu0's: "
                        "its L is that of the loop with no magnetic material near it. The full wave has the material.");
    out.lines << tr("In at the cell at %1, %2 µm and out at %3, %4 µm.")
                     .arg(mesh.cells.at(source).centre.x(), 0, 'g', 4)
                     .arg(mesh.cells.at(source).centre.y(), 0, 'g', 4)
                     .arg(mesh.cells.at(sink).centre.x(), 0, 'g', 4)
                     .arg(mesh.cells.at(sink).centre.y(), 0, 'g', 4);
    out.lines << tr("The loop is %1 nH where its inductance outweighs its resistance, %2 nH and %3 Ohm at direct "
                    "current.")
                     .arg(out.l * 1e9, 0, 'g', 4).arg(out.lDc * 1e9, 0, 'g', 4).arg(out.rDc, 0, 'g', 4);
    if (out.q > 0) out.lines << tr("Q is %1 at %2 GHz, of that inductance over the resistance at direct current.")
                                    .arg(out.q, 0, 'g', 3).arg(frequency / 1e9, 0, 'g', 3);
    return out;
}

} // namespace qucs_s::rf25
