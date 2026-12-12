/*
 * rf25_green.cpp - the static Green's function of a layered stack
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "rf25_green.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <functional>
#include <cstring>
#include <limits>
#include <vector>

namespace qucs_s::rf25 {

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::rf25", text);
}

/// Ten-point Gauss-Legendre on [-1, 1]: its nodes and weights.
const double kGaussX[10] = {-0.9739065285171717, -0.8650633666889845, -0.6794095682990244, -0.4333953941292472,
                            -0.1488743389816312, 0.1488743389816312,  0.4333953941292472,  0.6794095682990244,
                            0.8650633666889845,  0.9739065285171717};
const double kGaussW[10] = {0.0666713443086881, 0.1494513491505806, 0.2190863625159820, 0.2692667193099963,
                            0.2955242247147529, 0.2955242247147529, 0.2692667193099963, 0.2190863625159820,
                            0.1494513491505806, 0.0666713443086881};

/// Integral of \a f over [a, b] by that rule.
template <typename F>
double gauss(const F& f, double a, double b)
{
    const double mid = (a + b) / 2, half = (b - a) / 2;
    double sum = 0;
    for (int i = 0; i < 10; ++i) sum += kGaussW[i] * f(mid + half * kGaussX[i]);
    return sum * half;
}

/// The n'th positive zero of J0, n from 1: the first five tabulated and
/// McMahon's expansion beyond, which is good to 1e-10 there. The
/// partition only has to lie near the zeros for the series it makes to
/// alternate, so this is more than enough.
double besselZero(int n)
{
    static const double first[5] = {2.404825557695773, 5.520078110286311, 8.653727912911013, 11.79153443901428,
                                    14.93091770848779};
    if (n >= 1 && n <= 5) return first[n - 1];
    const double b = (n - 0.25) * M_PI, b8 = 8 * b;
    return b + 1.0 / b8 * (1 - 124.0 / (3 * b8 * b8) * (1 - 120.0 * 1.0 / (b8 * b8)));
}

/// A function of k that is a sum of a_i exp(-k z_i), with z >= 0: what
/// every reflection of a stratified medium is, once the rational function
/// of exp(-2 k h) it is written as has been expanded. The terms are kept
/// in a list, in order of length, and the operations are the few the
/// recursion needs.
using Series = QList<QPair<double, double>>;   // (coefficient, path length)

/*!
 * How weak a term may be before it is pruned, measured as what it is
 * worth beside one at the stack's finest length (Budget::worth).
 *
 * What is pruned is not lost: its charge goes into the lump (Budget). But
 * the lump is one image for all of it, at their mean distance, and pruned
 * at 1e-13 the thin-film lithium niobate stack of 3 November lumped enough
 * a few millimetres down its substrate to leave the potential three parts
 * in a million out at a centimetre; at 1e-16 it is a part in a billion.
 * Once a series could run to every path through the stack, which is what
 * made a floor costly - five slabs at 1e-13 ran to eighteen thousand images
 * and half a minute - but crowded lengths now share bins (Gathered), and a
 * lower floor costs a few more of them.
 */
constexpr double kTermFloor = 1e-16;
constexpr int kMostTerms = 20000;      ///< and no more than this many are kept

/*!
 * Bins of path length: 2^kBinBits of them to a factor of two, read off a
 * length's double - its exponent and the top six bits of its mantissa -
 * so that a bin is a part in 64 to 128 of its length wide, every series
 * has the same bins, and no logarithm is taken.
 *
 * The paths in one bin are told apart while it holds no more than
 * kKeptPerBin lengths; past that the bin is crowded, and each of its terms
 * goes to the four nodes about it (the bins' lower edges) by the cubic
 * through them. That keeps a series finite whatever the stack. A thin film
 * of high permittivity between two of low reflects three quarters at each
 * face; its paths and its substrate's are every sum of their lengths;
 * enumerated one by one they filled every series to its cap, the products
 * of two such ran to four hundred million pairs and six gigabytes, and the
 * solve never ended (that lithium niobate stack: Si 500 µm, SiO2 4.7 µm,
 * LN 0.3 µm of εr 28, SiO2 0.5 µm).
 *
 * The nodes take a term by weights that are linear in it, and that is not
 * a detail: the series of such a stack converge only because paths of the
 * same length but opposite sign cancel. The film's cavity's series sums to
 * 2.5 in absolute value and its powers fall; gathered with each sign apart,
 * at its own centre, it summed to 10 and its powers grew to 1e306. A cubic
 * is good to the fourth power of the bin's width, (1/64)^4 against the
 * term's own potential at any distance, which held that stack to its
 * integral within a few parts in a hundred million.
 */
constexpr int kBinBits = 6;
constexpr int kKeptPerBin = 2;

/*!
 * The most pairs of terms an expansion's products may form before it is
 * given up as not settling. That lithium niobate stack forms seven million
 * now, and a mirror of forty films of 0.1 and 0.2 µm, εr 28 and 3.9, on
 * 500 µm of silicon - a stack meant to be hard - two hundred and sixty
 * million in a second and a half; five billion is a minute or so, and a
 * stack past it is said to be one, not solved for ever.
 */
constexpr double kMostPairs = 5e9;

/// The bin of a length above nought: its double's top bits, which order as
/// the length does.
qint64 binOf(double z)
{
    quint64 bits = 0;
    std::memcpy(&bits, &z, sizeof bits);
    return qint64(bits >> (52 - kBinBits));
}

/// The lower edge of bin \a j, which is a node: the length binOf() reads
/// \a j from, its lower bits nought.
double nodeOf(qint64 j)
{
    const quint64 bits = quint64(j) << (52 - kBinBits);
    double z = 0;
    std::memcpy(&z, &bits, sizeof z);
    return z;
}

/*!
 * What a term is worth, and what was dropped.
 *
 * Enumerating every path through a stack is combinatorial, and nearly all
 * of the long ones are worth nothing, because an image at a distance z is
 * worth at most a/z. So a term is judged by that, against the finest length
 * of the stack, and not by its coefficient alone: an image a hundred slabs
 * away must be a hundred times stronger to be kept.
 *
 * What is pruned is not thrown away. Its charge and its first moment are
 * kept and put back at the end as one image at their own mean distance,
 * which is right in both limits - near the charge those paths were
 * negligible anyway, and far from it only the total charge is felt - and
 * between them is wrong by no more than the pruned terms themselves.
 *
 * And what the expansion may cost: the pairs its products form, counted,
 * and stopped past a bound or when the solve is stopped.
 */
struct Budget {
    double zRef = 1;        ///< the length a path is judged against, m
    double zExact = 0;      ///< lengths at or below this are merged only where equal, m
    double lumpA = 0;       ///< the coarsened terms' charge
    double lumpAz = 0;      ///< and their first moment
    double coarsened = 0;   ///< their worth, which the lump stands for
    double missing = 0;     ///< the worth of what nothing stands for
    double gathered = 0;    ///< the worth of what went to a crowded bin's nodes
    double pairs = 0;       ///< the pairs the products have formed
    double mostPairs = 0;   ///< and the most they may (0: as many as they take)
    const std::atomic_bool* stop = nullptr;
    bool over = false;      ///< past mostPairs, or stopped: every product after is nothing

    /// What a term at \a z with coefficient \a a is worth, relative to
    /// one at the reference length.
    double worth(double a, double z) const { return std::abs(a) * zRef / std::max(z, zRef); }
    /// A term too weak to keep on its own: its charge goes into the lump,
    /// which is put back at the end, so nothing of it is lost but where
    /// along the path it sat.
    void coarsen(double a, double z)
    {
        lumpA += a;
        lumpAz += a * z;
        coarsened += worth(a, z);
    }
    /// A term nothing stands for: the bounces ran out before the series
    /// did, so this much of the reflection is simply not there.
    void lose(double a, double z) { missing += worth(a, z); }
    /// Whether a product of \a count pairs may be formed: not once the
    /// bound is passed or the solve stopped, and then nothing after it.
    bool spend(double count)
    {
        pairs += count;
        if ((mostPairs > 0 && pairs > mostPairs) || (stop != nullptr && stop->load())) over = true;
        return !over;
    }
};

/*!
 * Terms gathered into a series: equal lengths added together, and a
 * crowded bin's terms handed to its nodes (kBinBits). Each term is added
 * where it falls, so that a product of two series of a thousand terms each
 * never holds its million pairs - it holds its bins.
 */
class Gathered
{
public:
    explicit Gathered(Budget* lost) : a_lost(lost) {}

    /// Room for lengths from \a shortest to \a longest.
    void span(double shortest, double longest)
    {
        const double exact = a_lost != nullptr ? a_lost->zExact : 0.0;
        if (!(longest > exact)) return;
        a_first = binOf(std::max(shortest, std::nextafter(exact, 1.0))) - 1;
        const size_t count = size_t(binOf(longest) + 2 - a_first + 1);
        a_bins.assign(count, Bin{});
        a_nodes.assign(count, 0.0);
    }

    void add(double a, double z)
    {
        if (a_lost != nullptr && a_lost->worth(a, z) < kTermFloor) {
            a_lost->coarsen(a, z);
            return;
        }
        if (a_lost == nullptr && std::abs(a) < kTermFloor) return;
        if (a_bins.empty() || z <= (a_lost != nullptr ? a_lost->zExact : 0.0)) {
            a_exact << QPair<double, double>{a, z};
            return;
        }
        const qint64 j = binOf(z);
        Bin& bin = a_bins[size_t(j - a_first)];
        if (!bin.crowded) {
            for (int i = 0; i < bin.used; ++i)
                if (std::abs(z - bin.z[i]) <= 1e-15 * (1 + z)) {
                    bin.a[i] += a;
                    return;
                }
            if (bin.used < kKeptPerBin) {
                bin.z[bin.used] = z;
                bin.a[bin.used] = a;
                ++bin.used;
                return;
            }
            bin.crowded = true;
            for (int i = 0; i < bin.used; ++i) toNodes(j, bin.a[i], bin.z[i]);
            bin.used = 0;
        }
        toNodes(j, a, z);
    }

    /// The series: in order of length, equal lengths added, terms below the
    /// floor pruned and no more than kMostTerms of them kept.
    Series taken()
    {
        Series all = a_exact;
        for (size_t i = 0; i < a_bins.size(); ++i) {
            for (int k = 0; k < a_bins[i].used; ++k) all << QPair<double, double>{a_bins[i].a[k], a_bins[i].z[k]};
            if (a_nodes[i] != 0) all << QPair<double, double>{a_nodes[i], nodeOf(a_first + qint64(i))};
        }
        std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        Series out;
        for (const auto& t : std::as_const(all)) {
            if (!out.isEmpty() && std::abs(t.second - out.last().second) <= 1e-15 * (1 + std::abs(t.second)))
                out.last().first += t.first;
            else
                out << t;
        }
        Series kept;
        for (const auto& t : std::as_const(out)) {
            if (a_lost != nullptr && a_lost->worth(t.first, t.second) < kTermFloor) a_lost->coarsen(t.first, t.second);
            else if (std::abs(t.first) >= kTermFloor) kept << t;
        }
        if (kept.size() > kMostTerms) {
            Budget* lost = a_lost;
            std::sort(kept.begin(), kept.end(), [lost](const auto& a, const auto& b) {
                return (lost != nullptr ? lost->worth(a.first, a.second) : std::abs(a.first))
                       > (lost != nullptr ? lost->worth(b.first, b.second) : std::abs(b.first));
            });
            for (int i = kMostTerms; i < kept.size(); ++i)
                if (lost != nullptr) lost->coarsen(kept.at(i).first, kept.at(i).second);
            kept.erase(kept.begin() + kMostTerms, kept.end());
            std::sort(kept.begin(), kept.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        }
        return kept;
    }

private:
    /// A term of bin \a j to the nodes about it, j-1 to j+2, by Lagrange's
    /// cubic through them: its charge and its first three moments kept.
    void toNodes(qint64 j, double a, double z)
    {
        double at[4];
        for (int m = 0; m < 4; ++m) at[m] = nodeOf(j - 1 + m);
        for (int m = 0; m < 4; ++m) {
            double w = 1;
            for (int n = 0; n < 4; ++n)
                if (n != m) w *= (z - at[n]) / (at[m] - at[n]);
            a_nodes[size_t(j - 1 + m - a_first)] += a * w;
        }
        if (a_lost != nullptr) a_lost->gathered += a_lost->worth(a, z);
    }

    struct Bin {
        double z[kKeptPerBin] = {}, a[kKeptPerBin] = {};
        int used = 0;
        bool crowded = false;
    };
    Budget* a_lost;
    Series a_exact;
    std::vector<Bin> a_bins;
    std::vector<double> a_nodes;
    qint64 a_first = 0;
};

///  s with the terms below the floor dropped, equal lengths added together
/// and crowded bins gathered; what was dropped is added to  lost.
Series tidied(Series s, Budget* lost)
{
    Gathered g(lost);
    if (!s.isEmpty()) {
        double shortest = s.first().second, longest = shortest;
        for (const auto& t : std::as_const(s)) {
            shortest = std::min(shortest, t.second);
            longest = std::max(longest, t.second);
        }
        g.span(shortest, longest);
    }
    for (const auto& t : std::as_const(s)) g.add(t.first, t.second);
    return g.taken();
}

Series times(const Series& a, const Series& b, Budget* lost)
{
    if (a.isEmpty() || b.isEmpty()) return {};
    if (lost != nullptr && !lost->spend(double(a.size()) * double(b.size()))) return {};
    double aShort = a.first().second, aLong = aShort, bShort = b.first().second, bLong = bShort;
    for (const auto& t : a) {
        aShort = std::min(aShort, t.second);
        aLong = std::max(aLong, t.second);
    }
    for (const auto& t : b) {
        bShort = std::min(bShort, t.second);
        bLong = std::max(bLong, t.second);
    }
    Gathered g(lost);
    g.span(aShort + bShort, aLong + bLong);
    for (const auto& x : a)
        for (const auto& y : b) g.add(x.first * y.first, x.second + y.second);
    return g.taken();
}

/// 1/(1 -  x), where every term of  x decays: the geometric series, to
/// the term that no longer matters - as (1 + x)(1 + x^2)(1 + x^4)..., so
/// that a series that falls off slowly is as many products as its bounces
/// have binary digits, not as many as its bounces.
Series overOneMinus(const Series& x, Budget* lost)
{
    Series out{{1.0, 0.0}}, power = x;
    // (2^40 bounces: a cavity whose faces keep all but a part in ten
    // thousand of each ran out of two thousand bounces when they were added
    // one at a time, and is done long before.)
    constexpr int kMostSquarings = 40;
    for (int n = 0; n < kMostSquarings; ++n) {
        if (power.isEmpty()) return out;
        double biggest = 0;
        for (const auto& t : std::as_const(power)) biggest = std::max(biggest, std::abs(t.first));
        Series factor{{1.0, 0.0}};
        factor += power;
        out = times(out, factor, lost);
        if (biggest < kTermFloor) return out;
        power = times(power, power, lost);
    }
    // The bounces ran out before the terms did: a stack that reflects
    // nearly everything, where the expansion is not the whole function.
    // What the next term would have been is counted as lost, which is the
    // order of all the rest of them, so that the caller can see it.
    if (lost != nullptr)
        for (const auto& t : std::as_const(power)) lost->lose(t.first, t.second);
    return out;
}

Series scaled(const Series& a, double by)
{
    Series out;
    out.reserve(a.size());
    for (const auto& t : a) out << QPair<double, double>{t.first * by, t.second};
    return out;
}

///  a with every path lengthened by  z: multiplying by exp(-k z).
Series shifted(const Series& a, double z)
{
    Series out;
    out.reserve(a.size());
    for (const auto& t : a) out << QPair<double, double>{t.first, t.second + z};
    return out;
}

/// The slab of \a layers whose faces together reflect the most - the
/// likeliest reason its images are slow to settle - said with its
/// thickness and what each face reflects: a thin film of high permittivity
/// between two of low, as a rule.
QString hardestOf(const Layers& layers)
{
    int worst = -1;
    double most = -1, worstDown = 0, worstUp = 0;
    for (int i = 0; i < layers.slabs.size(); ++i) {
        const double e = layers.slabs.at(i).epsr;
        const double below = i > 0 ? layers.slabs.at(i - 1).epsr : layers.epsrBelow;
        const double above = i + 1 < layers.slabs.size() ? layers.slabs.at(i + 1).epsr : layers.epsrAbove;
        const double down = i == 0 && layers.groundBelow ? 1.0 : std::abs((e - below) / (e + below));
        const double up = i + 1 == layers.slabs.size() && layers.groundAbove ? 1.0 : std::abs((e - above) / (e + above));
        // (Of two that reflect alike, the thinner: its bounces are the
        //  shorter, and so the more of them before they fade.)
        const bool thinner = worst >= 0 && layers.slabs.at(i).z1 - layers.slabs.at(i).z0
                                               < layers.slabs.at(worst).z1 - layers.slabs.at(worst).z0;
        if (down * up > most * (1 + 1e-9) || (std::abs(down * up - most) <= 1e-9 * most && thinner)) {
            most = down * up;
            worst = i;
            worstDown = down;
            worstUp = up;
        }
    }
    if (worst < 0) return QString();
    const Layers::Slab& s = layers.slabs.at(worst);
    const QString name = s.name.isEmpty() ? tr("slab %1 from the bottom").arg(worst + 1) : s.name;
    return tr("its layer %1, %2 µm of εr %3, reflects %4 at its lower face and %5 at its upper, the most of any.")
        .arg(name)
        .arg((s.z1 - s.z0) * 1e6, 0, 'g', 3)
        .arg(s.epsr, 0, 'g', 3)
        .arg(worstDown, 0, 'g', 3)
        .arg(worstUp, 0, 'g', 3);
}

} // namespace

double besselJ0(double x)
{
    // Its power series below 8, where it converges fast and without
    // cancellation, and the amplitude-and-phase form above - the standard
    // split (Abramowitz and Stegun 9.4), to about 1e-8 relative.
    const double ax = std::abs(x);
    if (ax < 8.0) {
        const double y = x * x;
        const double p = 57568490574.0
                         + y * (-13362590354.0 + y * (651619640.7 + y * (-11214424.18 + y * (77392.33017 + y * (-184.9052456)))));
        const double q = 57568490411.0 + y * (1029532985.0 + y * (9494680.718 + y * (59272.64853 + y * (267.8532712 + y))));
        return p / q;
    }
    const double z = 8.0 / ax, y = z * z;
    const double xx = ax - 0.785398164;
    const double p0 = 1.0 + y * (-0.1098628627e-2 + y * (0.2734510407e-4 + y * (-0.2073370639e-5 + y * 0.2093887211e-6)));
    const double q0 = -0.1562499995e-1 + y * (0.1430488765e-3 + y * (-0.6911147651e-5 + y * (0.7621095161e-6 + y * (-0.934935152e-7))));
    return std::sqrt(0.636619772 / ax) * (std::cos(xx) * p0 - z * std::sin(xx) * q0);
}

// ------------------------------------------------------------ The stack

int Layers::slabAt(double z) const
{
    for (int i = 0; i < slabs.size(); ++i)
        if (z >= slabs.at(i).z0 && z <= slabs.at(i).z1) return i;
    return -1;
}

std::complex<double> Layers::Slab::permittivityAt(double frequency) const
{
    return dispersive ? djordjevicSarkar(epsr, tand, dispersionAt, frequency) : std::complex<double>(epsr, -epsr * tand);
}

std::complex<double> Layers::Slab::permittivityZAt(double frequency) const
{
    const std::complex<double> plane = permittivityAt(frequency);
    if (!(epsz > 0)) return plane;
    // Its real part by its susceptibility, eps_z - 1, the same share of the
    // plane's as Stack::atFrequency() takes for the quasi-static solve, and
    // the plane's loss tangent: eps_z itself scaled with eps took one given at
    // 1.01 on 4 to 0.96 at 40 GHz, under 1, and the two solvers 0.3 % apart
    // (the review of 27cc932c). Not dispersive, it is eps_z (1 - j tan d), as
    // it was.
    if (!(epsr > 1) || !(plane.real() > 0)) return plane * (epsz / epsr);
    const double real = 1 + (epsz - 1) * (plane.real() - 1) / (epsr - 1);
    return plane * (real / plane.real());
}

QString permittivityOfNoneSaid(const QString& name, int which, double value)
{
    // (Along x is eps_r as given where eps_y is given too: the model keeps
    //  the two and takes their mean as eps_r.)
    const QString v = QString::number(value);
    const QString what = which == 1   ? tr("%1 along x").arg(v)
                         : which == 2 ? tr("%1 along y").arg(v)
                         : which == 3 ? tr("%1 along z").arg(v)
                         : which == 4 ? tr("%1 beyond its shapes").arg(v)
                                      : v;
    return tr("%1 has a relative permittivity above 1e12 (%2): no dielectric's - a layer that conducts is given its conductivity.")
        .arg(name, what);
}

QStringList valueProblemsOf(const Stack& stack)
{
    QStringList out;
    for (const Layer& l : stack.layers) {
        // (A metre at the most: no layout's layer is thicker, and one of 1e308
        //  m put every height above it past what a height is kept to - a
        //  picometre's count, made infinite -, and the dielectric
        //  correction's Green's functions, built for each pair of heights,
        //  were looked up by another key than they were built by: the
        //  program ended.)
        if ((l.kind == Layer::Dielectric || l.kind == Layer::Substrate || l.kind == Layer::Metal || l.kind == Layer::Cover) && l.thickness > 1)
            out << tr("%1 is %2 m thick: more than a metre, no layer of a layout's.").arg(l.name).arg(l.thickness);
        // (Below nought, no layer at all: a metal of -1e308 m was said to
        //  have no thickness, and solved as a sheet.)
        if ((l.kind == Layer::Dielectric || l.kind == Layer::Substrate || l.kind == Layer::Metal) && l.thickness < 0)
            out << tr("%1 is %2 m thick: below nought.").arg(l.name).arg(l.thickness);
        if (l.kind == Layer::Dielectric || l.kind == Layer::Substrate) {
            if (l.epsr < 1) out << tr("%1 has a relative permittivity below 1 (%2).").arg(l.name).arg(l.epsr);
            // (Past 1e12, no material's: the wavelength in it a hair, the
            //  mesh's cells cut to it past any count - eps_r 1e300 held the
            //  mesher to 20 GB before anything said it.)
            int which = 0;
            double value = 0;
            if (permittivityOfNone(l, &which, &value)) out << permittivityOfNoneSaid(l.name, which, value);
            if (l.tand < 0) out << tr("%1 has a loss tangent below zero.").arg(l.name);
            if (l.sigma < 0) out << tr("%1 has a conductivity below zero.").arg(l.name);
            if (!(l.mur > 0)) out << tr("%1 has a relative permeability of no more than nought (%2).").arg(l.name).arg(l.mur);
            if (l.mtand < 0) out << tr("%1 has a magnetic loss tangent below zero.").arg(l.name);
            if (l.epsz != 0 && l.epsz < 1) out << tr("%1 has a relative permittivity along z below 1 (%2).").arg(l.name).arg(l.epsz);
            if ((l.epsx != 0 && l.epsx < 1) || (l.epsy != 0 && l.epsy < 1))
                out << tr("%1 has a relative permittivity along x or y below 1.").arg(l.name);
            if (!l.dispersion.isEmpty()) {
                // (Outside Djordjevic-Sarkar's poles, or with a loss so high
                //  that its permittivity at a high frequency is under 1 - 0.3
                //  at 1 GHz of eps_r 4 gives eps -0.33 at 300 GHz and a loss
                //  tangent of -3, gain -, it fits no material: at 0 Hz it was
                //  taken as not dispersive, at 1e13 Hz fitted as given.)
                if (!(l.dispersionAt >= 1e3 && l.dispersionAt <= 1e12))
                    out << tr("%1's dispersion is given at %2 Hz, outside Djordjevic-Sarkar's poles from 1 kHz to 1 THz.")
                               .arg(l.name)
                               .arg(l.dispersionAt, 0, 'g', 4);
                else if (const double high = djordjevicSarkar(l.epsr, std::max(0.0, l.tand), l.dispersionAt, 1e30).real(); high < 1)
                    out << tr("%1's loss tangent of %2 is too high for Djordjevic-Sarkar's model at %3 GHz: its "
                              "permittivity at a high frequency would come out at %4, under 1.")
                               .arg(l.name)
                               .arg(l.tand, 0, 'g', 3)
                               .arg(l.dispersionAt / 1e9, 0, 'g', 4)
                               .arg(high, 0, 'g', 3);
            }
        } else if (l.kind == Layer::Metal) {
            // (A roughness below nought was taken as smooth, a Huray nodule
            //  of no radius as Hammerstad's rule, a surface ratio below
            //  nought as smooth.)
            if (l.roughness < 0) out << tr("%1 has a roughness below zero.").arg(l.name);
            if (l.huray && !(l.nodule > 0)) out << tr("%1's nodules have no radius.").arg(l.name);
            if (l.huray && l.surfaceRatio < 0) out << tr("%1's surface ratio is below nought.").arg(l.name);
            // (Below nought it was solved as a perfect conductor, as nought
            //  is - which nought is meant to be, and this is not.)
            if (l.sigma < 0) out << tr("%1 has a conductivity below zero.").arg(l.name);
        } else if (l.kind == Layer::Via) {
            if (l.sigma < 0) out << tr("The via %1 has a conductivity below zero.").arg(l.name);
        } else if (l.kind == Layer::Ground) {
            // (Its value in sigma, a conductivity of metal or the ohms a
            //  square of a surface impedance: below nought every solver took
            //  it as a perfect plane - a microstrip's R over -5.8e7 S/m the
            //  perfect plane's 34.93 Ohm/m, over +5.8e7 45.83. A perfect or
            //  open plane carries none.)
            if (l.variant == QLatin1String("metal") && l.sigma < 0) out << tr("%1 has a conductivity below zero.").arg(l.name);
            if (l.variant == QLatin1String("impedance") && l.sigma < 0)
                out << tr("%1 has a surface impedance below zero.").arg(l.name);
        }
    }
    // A metal on the ground plane, or under a metal lid, with no dielectric
    // of any thickness between: shorted to it, a charge there is its own
    // image's and holds no potential. A substrate of no thickness under a
    // bond-wired M1 - the wire's air above it a dielectric to solve in -
    // solved the capacitance to -5.7e18 fF and said nothing. (The metals
    // take no room in z: layersOf().)
    bool ground = false, lid = false;
    double z = 0, gap = 0;
    QList<std::pair<QString, double>> metals;
    for (const Layer& l : stack.layers) {
        if (l.kind == Layer::Ground && l.variant != QLatin1String("open")) ground = true;
        if (l.kind == Layer::Cover && l.variant == QLatin1String("perfect")) {
            lid = true;
            gap = l.thickness;
        }
        if ((l.kind == Layer::Substrate || l.kind == Layer::Dielectric) && l.thickness > 0) z += l.thickness;
        if (l.kind == Layer::Metal) metals << std::make_pair(l.name, z);
    }
    for (const auto& [name, at] : std::as_const(metals)) {
        if (ground && !(at > 0))
            out << tr("%1 lies on the ground with no dielectric between: shorted to it, it holds no charge. Give the layers "
                      "under it a thickness.")
                       .arg(name);
        else if (lid && !(gap > 0) && !(at < z))
            out << tr("%1 lies under the metal lid with no dielectric between: shorted to it, it holds no charge. Give the "
                      "lid a height above it.")
                       .arg(name);
    }
    return out;
}

Layers layersOf(const Stack& stack)
{
    Layers out;
    // What the reader says cannot be, refused, not taken as something else:
    // a loss tangent below nought was taken as nought, a permeability of
    // nought or less as 1, an eps_z under 1 as none - so that a substrate
    // shown in red was solved as another one (the reviews of 1213eeef and
    // 3f31f0c4). A thickness of nothing, or a metal's conductivity of
    // nothing, is the sheet or the perfect conductor each solver takes and
    // says, so not refused.
    out.problems = valueProblemsOf(stack);
    // The metals take no room: a conductor is a surface charge at a
    // height, which is the planar approximation this solver is built on
    // (a metal's thickness is for its resistance, not for its charge).
    // Each dielectric keeps its own thickness, so the stack is shorter
    // than the one the panel draws by the metals' thickness, and every
    // distance between a metal and a dielectric boundary is the one the
    // model gave.
    double z = 0;
    for (const Layer& l : stack.layers) {
        switch (l.kind) {
        case Layer::Ground:
            // A ground is a plane under everything, wherever the tree has
            // it - the stack puts it at nought - so where it comes in the
            // list says nothing. It was read by its place: one listed
            // after a slab was refused as "above the stack", and the one
            // order accepted was the one the stack's own checks refused,
            // so no model with a ground was both whole and solvable.
            //
            // Open is no plane at all, and was solved as a perfect one.
            if (l.variant != QLatin1String("open")) out.groundBelow = true;
            break;
        case Layer::Cover:
            // An open cover is the air above, which is what is solved. A
            // metal lid closes the stack at its height above the top: its
            // gap of air a slab of its own, and the lid a short there - a
            // perfect plane, as the ground's.
            if (l.variant == QLatin1String("perfect")) {
                if (l.thickness > 0) {
                    Layers::Slab gap;
                    gap.z0 = z;
                    gap.z1 = z + l.thickness;
                    gap.name = l.name;
                    out.slabs << gap;
                    z = gap.z1;
                }
                out.groundAbove = true;
                out.walls = l.walls;
                out.box = l.box;
            }
            break;
        case Layer::Metal:
        case Layer::Via:
            break;   // no room of its own
        case Layer::Substrate:
        case Layer::Dielectric:
            if (l.thickness > 0) {
                Layers::Slab s;
                s.z0 = z;
                s.z1 = z + l.thickness;
                s.epsr = l.epsr > 0 ? l.epsr : 1;
                // (Read by the retarded Green's functions alone: a static
                // charge sees the real permittivity.)
                s.tand = std::max(0.0, l.tand);
                s.sigma = std::max(0.0, l.sigma);   // (a dielectric's too)
                s.name = l.name;
                s.dispersive = !l.dispersion.isEmpty();
                s.dispersionAt = l.dispersionAt;
                s.mur = l.mur > 0 ? l.mur : 1;
                s.mtand = std::max(0.0, l.mtand);
                s.epsz = l.epsz >= 1 ? l.epsz : 0;
                out.slabs << s;
                z = s.z1;
            }
            break;
        }
    }
    if (out.slabs.isEmpty()) out.problems << tr("The stack has no dielectric to solve in.");
    if (out.walls && !out.groundBelow)
        out.problems << tr("Side walls want a ground plane: a box is closed, its walls from the ground up to the lid.");
    return out;
}

double staticDecay(const Layers& layers)
{
    if (!layers.groundBelow || !layers.groundAbove || layers.slabs.isEmpty()) return 0;
    // Shot from the ground, Z nought and eps_z Z' one, to the lid: Z there
    // as kappa grows, its first nought bisected.
    const auto atLid = [&layers](double kappa) {
        double z = 0, flux = 1;   // Z, eps_z Z'
        for (const Layers::Slab& s : layers.slabs) {
            const double ez = s.epsz > 0 ? s.epsz : s.epsr, q = kappa * std::sqrt(s.epsr / ez), h = s.z1 - s.z0;
            const double slope = flux / ez;
            const double c = std::cos(q * h), sn = std::sin(q * h);
            const double nz = q > 0 ? z * c + slope * sn / q : z + slope * h;
            const double nslope = q > 0 ? -z * q * sn + slope * c : slope;
            z = nz;
            flux = ez * nslope;
        }
        return z;
    };
    const double height = layers.height(), step = 0.002 * M_PI / height;
    double lo = step * 0.01, zlo = atLid(lo);
    for (double hi = step; hi < 40 * M_PI / height; hi += step) {
        const double zhi = atLid(hi);
        if ((zhi > 0) != (zlo > 0)) {
            for (int i = 0; i < 100; ++i) {
                const double mid = 0.5 * (lo + hi), zm = atLid(mid);
                if ((zm > 0) == (zlo > 0)) {
                    lo = mid;
                    zlo = zm;
                } else {
                    hi = mid;
                }
            }
            return 0.5 * (lo + hi);
        }
        lo = hi;
        zlo = zhi;
    }
    return M_PI / height;
}

QList<BoxImage> boxImagesOf(const QRectF& box, const QRectF& rect, const QPointF& at, double reach, double signX, double signY)
{
    QList<BoxImage> out;
    const double a = box.width(), b = box.height();
    if (!(a > 0) || !(b > 0) || !(reach > 0)) return out;
    // Along one axis: the source's interval shifted by 2 a p, and mirrored
    // about the box's low wall then shifted, each with its sign - kept where
    // it can come within reach.
    struct Copy {
        double lo, hi, sign;
        bool mirrored;
        int period;
    };
    const auto along = [reach](double lo, double hi, double from, double size, double sign, double here) {
        QList<Copy> copies;
        const int most = int(std::ceil((reach + (hi - lo) + size) / (2 * size))) + 1;
        for (int p = -most; p <= most; ++p)
            for (const bool mirrored : {false, true}) {
                const double l = mirrored ? 2 * from - hi : lo, h = mirrored ? 2 * from - lo : hi;
                const Copy c{l + 2 * size * p, h + 2 * size * p, mirrored ? sign : 1.0, mirrored, p};
                if (std::abs(0.5 * (c.lo + c.hi) - here) <= reach + 0.5 * (hi - lo)) copies << c;
            }
        return copies;
    };
    const QList<Copy> xs = along(rect.left(), rect.right(), box.left(), a, signX, at.x());
    const QList<Copy> ys = along(rect.top(), rect.bottom(), box.top(), b, signY, at.y());
    for (const Copy& x : xs)
        for (const Copy& y : ys) {
            const QRectF r(QPointF(x.lo, y.lo), QPointF(x.hi, y.hi));
            if (x.period == 0 && y.period == 0 && !x.mirrored && !y.mirrored) continue;   // (itself)
            if (std::hypot(r.center().x() - at.x(), r.center().y() - at.y()) > reach + 0.5 * std::hypot(r.width(), r.height())) continue;
            out << BoxImage{x.sign * y.sign, r, x.mirrored, y.mirrored};
        }
    return out;
}

// ------------------------------------------------- The Green's function

Green::Green(const Layers& layers, double z) : Green(layers, z, z) {}

Green::Green(const Layers& layers, double zField, double zSource, int side) : Green(layers, zField, zSource)
{
    a_side = side < 0 ? -1 : 1;
}

double Green::interfaceAt(int i) const
{
    // (A metal lid over the top slab: a short, as the ground below.)
    if (i + 1 == a_layers.slabs.size() && a_layers.groundAbove) return -1.0;
    const double here = a_layers.slabs.at(i).epsr;
    const double above = i + 1 < a_layers.slabs.size() ? a_layers.slabs.at(i + 1).epsr : a_layers.epsrAbove;
    return (here - above) / (here + above);
}

double Green::thicknessAt(int i) const
{
    return a_layers.slabs.at(i).z1 - a_layers.slabs.at(i).z0;
}

double Green::upwardAt(int i, double k) const
{
    double r = interfaceAt(a_layers.slabs.size() - 1);
    for (int j = int(a_layers.slabs.size()) - 2; j >= i; --j) {
        const double e = std::exp(-2 * k * thicknessAt(j + 1));
        r = (interfaceAt(j) + r * e) / (1 + interfaceAt(j) * r * e);
    }
    return r;
}

double Green::downwardAt(int i, double k) const
{
    // Looking down from slab j's bottom interface: the reflection of that
    // interface is the one above it, taken the other way round.
    const auto below = [this](int j) {
        const double here = a_layers.slabs.at(j).epsr;
        const double under = j > 0 ? a_layers.slabs.at(j - 1).epsr : a_layers.epsrBelow;
        return (here - under) / (here + under);
    };
    double r = a_ground ? -1.0 : below(0);
    for (int j = 1; j <= i; ++j) {
        const double e = std::exp(-2 * k * thicknessAt(j - 1));
        r = (below(j) + r * e) / (1 + below(j) * r * e);
    }
    return r;
}

namespace {
/// \a layers with each uniaxial slab made the isotropic one it is to a static
/// charge: of sqrt(eps_t eps_z), its depth times sqrt(eps_t/eps_z) - Laplace's
/// equation in a uniaxial medium, its heights stretched so, is the isotropic
/// one, and the normal flux across a face is continuous in both. A height
/// \a z mapped into it by \a heightIn. The same layers where none is.
Layers isotropicOf(const Layers& layers, std::function<double(double)>* heightIn)
{
    bool any = false;
    for (const Layers::Slab& s : layers.slabs) any = any || s.uniaxial();
    if (!any) return layers;
    Layers out = layers;
    QList<double> from, to, stretch;
    double z = layers.slabs.isEmpty() ? 0 : layers.slabs.first().z0;
    for (Layers::Slab& s : out.slabs) {
        const double k = s.uniaxial() ? std::sqrt(s.epsr / s.epsz) : 1.0;
        from << s.z0;
        to << z;
        stretch << k;
        if (s.uniaxial()) s.epsr = std::sqrt(s.epsr * s.epsz);
        s.epsz = 0;
        const double depth = (s.z1 - s.z0) * k;
        s.z0 = z;
        s.z1 = z + depth;
        z = s.z1;
    }
    *heightIn = [layers, from, to, stretch](double h) {
        // (A height above the top slab: its stretch to the slab's top, and
        //  the rest as it is - the review of f72ac35b.)
        for (int i = int(layers.slabs.size()) - 1; i >= 0; --i)
            if (h >= layers.slabs.at(i).z0) {
                const double inside = std::min(h, layers.slabs.at(i).z1) - from.at(i);
                return to.at(i) + stretch.at(i) * inside + (h - from.at(i) - inside);
            }
        return h;
    };
    return out;
}
} // namespace

Green::Green(const Layers& given, double zField, double zSource)
{
    // (A uniaxial slab: the isotropic one it is to a static charge, the
    //  heights mapped into it.)
    std::function<double(double)> heightIn = [](double h) { return h; };
    const Layers layers = isotropicOf(given, &heightIn);
    a_layers = layers;
    zField = heightIn(zField);
    zSource = heightIn(zSource);
    a_z = zField;
    a_zSource = zSource;
    if (!layers.ok()) {
        a_problems = layers.problems.isEmpty() ? QStringList{tr("The stack cannot be read as layers.")} : layers.problems;
        return;
    }
    a_src = layers.slabAt(zSource);
    a_fld = layers.slabAt(zField);
    if (a_src < 0) {
        a_problems << tr("A charge at %1 µm is outside the stack (it is %2 µm high).")
                          .arg(zSource * 1e6, 0, 'g', 4).arg(layers.height() * 1e6, 0, 'g', 4);
        return;
    }
    if (a_fld < 0) {
        a_problems << tr("A point at %1 µm is outside the stack (it is %2 µm high).")
                          .arg(zField * 1e6, 0, 'g', 4).arg(layers.height() * 1e6, 0, 'g', 4);
        return;
    }
    if (layers.groundAbove && (zSource >= layers.height() || zField >= layers.height())) {
        a_problems << tr("A metal on the lid itself is shorted to it, and has no potential of its own.");
        return;
    }
    a_epsr = layers.slabs.at(a_src).epsr;
    a_ground = layers.groundBelow;
    // The stack's finest length, which is what a path is judged against.
    a_zRef = std::numeric_limits<double>::max();
    for (int i = 0; i < layers.slabs.size(); ++i)
        a_zRef = std::min(a_zRef, layers.slabs.at(i).z1 - layers.slabs.at(i).z0);
    if (!(a_zRef > 0) || a_zRef == std::numeric_limits<double>::max()) a_zRef = 1e-9;

}

void Green::build() const
{
    if (a_built || !ok()) return;
    a_built = true;
    const Layers& layers = a_layers;
    // ---- the images, by the same recursion written symbolically.
    //
    // Judged against the finest length of the stack: an image far away is
    // worth little however strong it is, and enumerating every one of the
    // long paths is what makes a deep stack combinatorial.
    Budget budget;
    budget.zRef = a_zRef;
    budget.zExact = 1e-6 * a_zRef;   // (the images on an interface itself, at nought)
    budget.stop = a_stop;
    budget.mostPairs = a_mostPairs > 0 ? a_mostPairs : kMostPairs;
    //
    // A series here is a sum of a exp(-k z): the coefficient of an image
    // and the length of the path it travelled. Every exponent below is
    // negative, so no path is of negative length and nothing grows.
    // (Built once each: the chain below asks for the same slab's
    // reflections several times over, and each one is the whole nested
    // expansion above or below it.)
    QHash<int, Series> upCache, downCache;
    const auto up = [this, &budget, &upCache](int i) {
        if (upCache.contains(i)) return upCache.value(i);
        Series r{{interfaceAt(int(a_layers.slabs.size()) - 1), 0.0}};
        for (int j = int(a_layers.slabs.size()) - 2; j >= i; --j) {
            const Series e = shifted(r, 2 * thicknessAt(j + 1));
            r = times(Series{{interfaceAt(j), 0.0}} + e, overOneMinus(scaled(e, -interfaceAt(j)), &budget),
                      &budget);
        }
        upCache.insert(i, r);
        return r;
    };
    const auto belowOf = [this](int j) {
        const double here = a_layers.slabs.at(j).epsr;
        const double under = j > 0 ? a_layers.slabs.at(j - 1).epsr : a_layers.epsrBelow;
        return (here - under) / (here + under);
    };
    const auto down = [this, &belowOf, &budget, &downCache](int i) {
        if (downCache.contains(i)) return downCache.value(i);
        Series r{{a_ground ? -1.0 : belowOf(0), 0.0}};
        for (int j = 1; j <= i; ++j) {
            const Series e = shifted(r, 2 * thicknessAt(j - 1));
            r = times(Series{{belowOf(j), 0.0}} + e, overOneMinus(scaled(e, -belowOf(j)), &budget), &budget);
        }
        downCache.insert(i, r);
        return r;
    };

    Series series;
    if (a_fld == a_src) {
        const double h = thicknessAt(a_src);
        const double u = a_z - a_layers.slabs.at(a_src).z0, us = a_zSource - a_layers.slabs.at(a_src).z0;
        const Series ru = up(a_src), rd = down(a_src);
        const Series both = shifted(times(ru, rd, &budget), 2 * h);
        // One bounce down, one up, and the two round trips - whose paths
        // are 2h minus and plus the gap between the heights, both of them
        // longer than the slab itself.
        // (The normal field's: each path signed by how its length moves
        // with the point's height u.)
        const auto sign = [this](double s) { return a_side != 0 ? s : 1.0; };
        Series numerator = scaled(shifted(rd, u + us), sign(1)) + scaled(shifted(ru, 2 * h - u - us), sign(-1))
                           + scaled(shifted(times(ru, rd, &budget), 2 * h - (u - us)), sign(-1))
                           + scaled(shifted(times(ru, rd, &budget), 2 * h + (u - us)), sign(1));
        series = times(tidied(std::move(numerator), &budget), overOneMinus(both, &budget), &budget);
        // Two metals with one dielectric between them are both in that
        // slab, at its two faces: the same slab, but not the same height.
        // The way straight from one to the other is then a term like any
        // other, since there is no 1/rho to take out of it.
        if (a_z != a_zSource) series << QPair<double, double>{sign(u > us ? 1.0 : -1.0), std::abs(a_z - a_zSource)};
        // The normal field at the charge's own height: the charge itself,
        // on the side asked for.
        else if (a_side != 0) series << QPair<double, double>{double(a_side), 0.0};
    } else {
        // Across two slabs. The wave that leaves the source's slab on the
        // side the point is, then through each interface between them,
        // then what it does inside the point's own slab. Taken upward;
        // where the point is below the charge it is the same thing upside
        // down, which is what the mirrored indices do.
        const bool upward = a_fld > a_src;
        const int lo = upward ? a_src : a_fld, hi = upward ? a_fld : a_src;
        // Measured from the source's slab in the direction of travel.
        const int from = upward ? a_src : a_fld;   // the slab the wave starts in
        Q_UNUSED(lo);
        Q_UNUSED(hi);
        const double hs = thicknessAt(a_src);
        const double us = a_zSource - a_layers.slabs.at(a_src).z0;
        // How far the charge is from the face it leaves by, and how far
        // the point is from the face the wave arrives at.
        const double leaveAt = upward ? hs - us : us;
        const double arriveAt = upward ? a_z - a_layers.slabs.at(a_fld).z0
                                       : a_layers.slabs.at(a_fld).z1 - a_z;
        const Series ruS = upward ? up(a_src) : down(a_src);
        const Series rdS = upward ? down(a_src) : up(a_src);
        // Leaving the source's slab: the direct way out, and the way that
        // went the other way first and came back.
        Series amp = times(Series{{1.0, leaveAt}} + shifted(rdS, 2 * hs - leaveAt),
                           overOneMinus(shifted(times(ruS, rdS, &budget), 2 * hs), &budget), &budget);
        // Through each interface on the way, and across each slab between
        // them. The cavity of a slab it only passes through is of that
        // slab's two faces alone: the reflection back the way it came is
        // the one interface it just crossed, not everything beyond it,
        // which those paths are already counted in.
        const int step = upward ? 1 : -1;
        for (int j = a_src; j != a_fld; j += step) {
            const int face = upward ? j : j - 1;        // the interface between j and the next
            const double t = upward ? 1 + interfaceAt(face) : 1 - interfaceAt(face);
            amp = scaled(amp, t);
            const int next = j + step;
            if (next != a_fld) {
                const double hj = thicknessAt(next);
                const Series ahead = upward ? up(next) : down(next);
                const double back = upward ? -interfaceAt(face) : interfaceAt(face);
                amp = times(shifted(amp, hj), overOneMinus(shifted(scaled(ahead, back), 2 * hj), &budget),
                            &budget);
            }
        }
        // And inside the point's own slab: straight to it, and round off
        // the far face.
        const double hf = thicknessAt(a_fld);
        const int lastFace = upward ? a_fld - 1 : a_fld;
        const Series ahead = upward ? up(a_fld) : down(a_fld);
        const double back = upward ? -interfaceAt(lastFace) : interfaceAt(lastFace);
        // (The normal field's: arriving, the path grows with the point's
        // height going up and shrinks going down; round the far face, the
        // other way.)
        const double sIn = a_side != 0 ? (upward ? 1.0 : -1.0) : 1.0, sBack = a_side != 0 ? -sIn : 1.0;
        const Series inside = times(Series{{sIn, arriveAt}} + scaled(shifted(ahead, 2 * hf - arriveAt), sBack),
                                    overOneMinus(shifted(scaled(ahead, back), 2 * hf), &budget), &budget);
        series = times(amp, inside, &budget);
        Q_UNUSED(from);
    }
    series = tidied(std::move(series), &budget);
    a_pairs = budget.pairs;
    a_gathered = budget.gathered;
    if (budget.over) {
        // Stopped, or past what the expansion may cost: no images, and
        // why, rather than a part of them passed off as the whole.
        if (a_stop != nullptr && a_stop->load())
            a_unbuilt << tr("Stopped while building the stack's Green's function.");
        else
            a_unbuilt << tr("The stack's images did not settle in %1 million products of their terms: %2 The bound "
                            "is on the stack's Green's function, which the mesh does not change - fewer layers, or "
                            "that one's permittivity nearer its neighbours', settle sooner.")
                             .arg(budget.mostPairs / 1e6, 0, 'g', 6).arg(hardestOf(layers));
        return;
    }
    // Every image a number: a stack of many thin films of very different
    // permittivities - twenty of 28 and 3.9 alternating over silicon - grew
    // coefficients past what a double holds, paths of one length summed
    // with alternating signs, and the potential came out NaN, a
    // capacitance of NaN said to be solved.
    for (const auto& t : std::as_const(series))
        if (!std::isfinite(t.first) || !std::isfinite(t.second)) {
            a_unbuilt << tr("The stack's images grew past what a number holds: %1 Fewer thin layers, or their "
                            "permittivities nearer each other's, keep them finite.")
                             .arg(hardestOf(layers));
            return;
        }
    // What was pruned, put back as one image at the mean distance of the
    // paths it stands for: near the charge those paths were worth nothing,
    // far from it only their charge is felt, and this is right in both.
    if (std::abs(budget.lumpA) > kTermFloor) {
        const double z = std::abs(budget.lumpAz / budget.lumpA);
        series << QPair<double, double>{budget.lumpA, std::max(z, budget.zRef)};
    }
    // What is missing is what nothing stands for - the bounces that ran
    // out - and not what was coarsened into the lump, whose charge is
    // still there and only its place along the path approximate.
    a_truncated = budget.missing;
    a_coarsened = budget.coarsened;
    // Strongest first, by what each is worth near the charge: that is the
    // order strongestTerms() hands out, and the order a reader wants.
    std::sort(series.begin(), series.end(), [&budget](const auto& a, const auto& b) {
        return budget.worth(a.first, a.second) > budget.worth(b.first, b.second);
    });
    a_images.reserve(series.size());
    for (const auto& t : std::as_const(series)) a_images << Image{t.first, t.second};

    // The table over distance, filled from the images. Building it costs
    // one pass over them; reading it costs nothing, which is what a method
    // of moments needs when a stack of three slabs runs to six thousand
    // images and every pair of cells would otherwise sum all of them.
    double small = std::numeric_limits<double>::max(), large = 0;
    const auto note = [&](double d) {
        if (d > 0) {
            small = std::min(small, d);
            large = std::max(large, d);
        }
    };
    for (int i = 0; i < layers.slabs.size(); ++i) note(thicknessAt(i));
    note(std::abs(a_z - a_zSource));
    note(a_layers.slabs.at(a_src).z1 - a_zSource);
    note(a_zSource - a_layers.slabs.at(a_src).z0);
    if (large <= 0) {
        small = large = std::max(1e-9, a_zRef);
    }
    const double from = small * 1e-4, to = large * 1e4;
    if (a_side != 0) {
        a_fieldScale = large;
        for (const Image& i : std::as_const(a_images))
            if (i.z > 0 && std::abs(i.a) > 1e-12) a_fieldScale = std::min(a_fieldScale, i.z);
    }
    // A hundred and twenty a decade: the product curves most where the
    // nearest image sits, and sixty left a few parts in a hundred
    // thousand there. Filling costs one pass over the images, which is
    // nothing beside what reading the table saves.
    const int count = boundedCount(std::ceil(std::log10(to / from) * 120), 320, 3200);
    a_rho.reserve(count);
    a_table.reserve(count);
    for (int i = 0; i < count; ++i) {
        const double rho = from * std::pow(to / from, double(i) / (count - 1));
        a_rho << rho;
        // (The normal field's: (rho^2 + z0^2)^(3/2) times it, z0 its
        // nearest image's distance - bounded near and far, where rho cubed
        // times it ran from nothing to its first moment over the decades
        // below z0, and its cubic was 3e-6 out there under an oxide, not
        // 4e-7.)
        a_table << (a_side != 0 ? std::pow(rho * rho + a_fieldScale * a_fieldScale, 1.5) * normalFieldExact(rho) : rho * reflected(rho));
    }
}

double Green::reflectedByTable(double rho) const
{
    if (!ok() || rho <= 0) return 0;
    build();
    if (a_table.isEmpty() || rho < a_rho.first() || rho > a_rho.last()) return reflected(rho);
    // A cubic through the four samples around it (Catmull-Rom), of rho
    // times the value rather than the value: that product tends to a
    // constant at either end and is smooth between, where the value
    // itself curves like 1/sqrt(rho^2 + z^2).
    const double t = std::log(rho / a_rho.first()) / std::log(a_rho.last() / a_rho.first());
    const double x = t * (a_table.size() - 1);
    const int i = boundedCount(x, 0, int(a_table.size()) - 2);
    const double f = x - i;
    const double p0 = a_table.at(std::max(0, i - 1)), p1 = a_table.at(i), p2 = a_table.at(i + 1),
                 p3 = a_table.at(std::min(int(a_table.size()) - 1, i + 2));
    const double product =
        p1 + 0.5 * f * ((p2 - p0) + f * ((2 * p0 - 5 * p1 + 4 * p2 - p3) + f * (3 * (p1 - p2) + p3 - p0)));
    return product / rho;
}

QList<Green::Image> Green::strongestTerms(int most, double within) const
{
    QList<Image> all = allTerms();
    if (all.size() <= most) return all;
    QList<Image> out(all.begin(), all.begin() + most);
    if (within > 0)
        for (qsizetype i = most; i < all.size(); ++i)
            if (std::abs(all.at(i).z) < within) out << all.at(i);
    return out;
}

double Green::beyondStrongest(double rho, int most, double within) const
{
    if (!ok()) return 0;
    build();
    // (allTerms() puts the charge itself first at one height, so the
    // images beyond the n'th of allTerms() are the images beyond the
    // (n-1)'th of a_images.)
    const int from = sameHeight() && most > 0 && a_side == 0 ? most - 1 : most;
    // At the charge's own place too - a cell's own potential: the images
    // left out there are as far as they are. It was nought, so that a
    // lid's endless images lost a share of each cell's own potential that
    // hung on which of them were the strongest - a part in a hundred
    // thousand of a layer's permittivity moved a stripline's C by 0.4 %,
    // its G read from that some ten times what it is.
    // An image where the charge is, too weak to be among the
    // strongest, is the charge's own spread over its cell - a part in a
    // thousand of it at most - and is left out near it, where its 1/rho
    // stands for nothing a cell holds.
    const double near = 1e-3 * a_zRef;
    double sum = 0;
    for (int i = std::max(0, from); i < a_images.size(); ++i) {
        const Image& t = a_images.at(i);
        if (rho <= near && std::abs(t.z) <= 1e-9 * a_zRef) continue;
        if (std::abs(t.z) < within) continue;   // (strongestTerms() has it)
        sum += t.a / std::sqrt(rho * rho + t.z * t.z);
    }
    return sum / (4 * M_PI * epsilon());
}

double Green::spectralReflection(double k) const
{
    if (!ok()) return 0;
    if (k <= 0) k = 1e-12 / std::max(1e-12, a_layers.height());
    const double hs = thicknessAt(a_src);
    const double us = a_zSource - a_layers.slabs.at(a_src).z0;
    if (a_fld == a_src) {
        const double u = a_z - a_layers.slabs.at(a_src).z0;
        const double ru = upwardAt(a_src, k), rd = downwardAt(a_src, k);
        const double den = 1 - ru * rd * std::exp(-2 * k * hs);
        if (std::abs(den) < 1e-14) return 0;
        const double direct = a_z != a_zSource ? std::exp(-k * std::abs(u - us)) : 0.0;
        return direct
               + (rd * std::exp(-k * (u + us)) + ru * std::exp(-k * (2 * hs - u - us))
                  + ru * rd * (std::exp(-k * (2 * hs - (u - us))) + std::exp(-k * (2 * hs + (u - us)))))
                     / den;
    }
    const bool upward = a_fld > a_src;
    const double leaveAt = upward ? hs - us : us;
    const double arriveAt = upward ? a_z - a_layers.slabs.at(a_fld).z0 : a_layers.slabs.at(a_fld).z1 - a_z;
    const double ruS = upward ? upwardAt(a_src, k) : downwardAt(a_src, k);
    const double rdS = upward ? downwardAt(a_src, k) : upwardAt(a_src, k);
    double amp = (std::exp(-k * leaveAt) + rdS * std::exp(-k * (2 * hs - leaveAt)))
                 / (1 - ruS * rdS * std::exp(-2 * k * hs));
    const int step = upward ? 1 : -1;
    for (int j = a_src; j != a_fld; j += step) {
        const int face = upward ? j : j - 1;
        amp *= upward ? 1 + interfaceAt(face) : 1 - interfaceAt(face);
        const int next = j + step;
        if (next != a_fld) {
            const double hj = thicknessAt(next);
            const double ahead = upward ? upwardAt(next, k) : downwardAt(next, k);
            const double back = upward ? -interfaceAt(face) : interfaceAt(face);
            amp *= std::exp(-k * hj) / (1 - ahead * back * std::exp(-2 * k * hj));
        }
    }
    const double hf = thicknessAt(a_fld);
    const int lastFace = upward ? a_fld - 1 : a_fld;
    const double ahead = upward ? upwardAt(a_fld, k) : downwardAt(a_fld, k);
    const double back = upward ? -interfaceAt(lastFace) : interfaceAt(lastFace);
    return amp * (std::exp(-k * arriveAt) + ahead * std::exp(-k * (2 * hf - arriveAt)))
           / (1 - ahead * back * std::exp(-2 * k * hf));
}

QList<Green::Image> Green::allTerms() const
{
    build();
    QList<Image> out;
    if (sameHeight() && a_side == 0) out << Image{1.0, 0.0};
    out += a_images;
    return out;
}

double Green::freeSpace(double rho) const
{
    // Across two heights the direct path crosses interfaces to get there,
    // so it is one of the images and there is no free-space term of its
    // own to take out.
    return sameHeight() && rho > 0 ? 1.0 / (4 * M_PI * epsilon() * rho) : 0.0;
}

double Green::reflected(double rho) const
{
    if (!ok() || rho <= 0) return 0;
    build();
    double sum = 0;
    for (const Image& i : a_images) sum += i.a / std::sqrt(rho * rho + i.z * i.z);
    return sum / (4 * M_PI * epsilon());
}

double Green::reflectedByIntegral(double rho) const
{
    if (!ok() || rho <= 0) return 0;
    // What the reflections tend to as k grows: a charge lying on an
    // interface sees its image at no distance at all, and that part of the
    // integral is the closed form 1/rho rather than something to
    // integrate. What is left of the reflections decays. Across two
    // heights there is no such part at all, since every path there has a
    // slab to cross.
    const double toTop = a_layers.slabs.at(a_src).z1 - a_zSource, toBottom = a_zSource - a_layers.slabs.at(a_src).z0;
    const double rUp = interfaceAt(a_src);
    const double rDown = a_ground && a_src == 0
                             ? -1.0
                             : (a_layers.slabs.at(a_src).epsr - (a_src > 0 ? a_layers.slabs.at(a_src - 1).epsr : a_layers.epsrBelow))
                                   / (a_layers.slabs.at(a_src).epsr + (a_src > 0 ? a_layers.slabs.at(a_src - 1).epsr : a_layers.epsrBelow));
    const double tail = sameHeight() ? ((toBottom <= 0 ? rDown : 0.0) + (toTop <= 0 ? rUp : 0.0)) : 0.0;
    const auto f = [this, tail](double k) { return spectralReflection(k) - tail; };

    // The scales the integrand decays on: the smallest sets how far in k
    // it reaches, the largest how finely it must be sampled there.
    double small = std::numeric_limits<double>::max(), large = 0;
    const auto note = [&](double d) {
        if (d > 0) {
            small = std::min(small, d);
            large = std::max(large, d);
        }
    };
    note(toTop);
    note(toBottom);
    note(std::abs(a_z - a_zSource));
    for (int i = 0; i < a_layers.slabs.size(); ++i) note(thicknessAt(i));
    if (large <= 0) return tail / (4 * M_PI * epsilon() * rho);
    const double kMax = 40.0 / small;

    double integral = 0;
    // Panels while J0 turns a manageable number of times over the range,
    // which is the accurate way: graded in k, so that an integrand made of
    // exponentials of very different scales is followed, and no panel
    // wider than half a turn of J0, so that the oscillation is resolved.
    // (Where it turns hundreds of times the panels would be thousands, and
    // the branch below does it by the series instead.)
    if (rho * kMax < 2000) {
        const double k0 = 1e-4 / large;
        const double widest = M_PI / rho;   // half a turn of J0
        const auto integrand = [&](double k) { return f(k) * besselJ0(k * rho); };
        const auto over = [&](double a, double b) {
            const int splits = std::max(1, int(std::ceil((b - a) / widest)));
            double sum = 0;
            for (int i = 0; i < splits; ++i)
                sum += gauss(integrand, a + (b - a) * i / splits, a + (b - a) * (i + 1) / splits);
            return sum;
        };
        integral = over(0, k0);
        const int perDecade = 14;
        const int panels = std::max(1, int(std::ceil(std::log10(kMax / k0) * perDecade)));
        const double step = std::pow(kMax / k0, 1.0 / panels);
        double a = k0;
        for (int i = 0; i < panels; ++i) {
            const double b = a * step;
            integral += over(a, b);
            a = b;
        }
        return integral / (4 * M_PI * epsilon()) + (tail != 0 ? tail / (4 * M_PI * epsilon() * rho) : 0.0);
    }
    // Far out, J0 turns many times over the range the integrand lives on:
    // the integral is taken between J0's zeros, which makes an alternating
    // series, and the series is accelerated by averaging its partial sums
    // (Euler's transformation). That is what keeps the cost to a few dozen
    // intervals where panels would be thousands - but it is an accelerator
    // only: when the intervals reach the end of the range, the plain sum
    // is the whole integral and is the answer, and averaging it with
    // earlier partial sums would only spoil it.
    const auto averaged = [](const QList<double>& partial) {
        QList<double> level = partial;
        for (int pass = 0; pass < 2 && level.size() > 2; ++pass) {
            QList<double> next;
            next.reserve(level.size() - 1);
            for (int i = 0; i + 1 < level.size(); ++i) next << (level.at(i) + level.at(i + 1)) / 2;
            level = next;
        }
        return level.isEmpty() ? 0.0 : level.last();
    };
    // Each interval cut where the panels of the branch above are graded:
    // the first spans all of k below 2.4/rho, where a thick slab's
    // reflections change on the scale of its own thickness, and one panel
    // there was 4 % out a hundred micrometres from a charge on silicon
    // under thin films (3 November).
    const double graded = std::pow(10.0, 1.0 / 14);
    const auto integrand = [&](double k) { return f(k) * besselJ0(k * rho); };
    double edge = 1e-4 / large;
    const auto over = [&](double from, double to) {
        double sum = 0;
        for (; edge < to; edge *= graded)
            if (edge > from) {
                sum += gauss(integrand, from, edge);
                from = edge;
            }
        return sum + gauss(integrand, from, to);
    };
    QList<double> partial;
    double sum = 0, a = 0, estimate = 0;
    bool covered = false;
    for (int n = 1; n <= 4000; ++n) {
        const double b = besselZero(n) / rho;
        sum += over(a, std::min(b, kMax));
        partial << sum;
        a = b;
        if (b >= kMax) {
            covered = true;   // the whole range: sum is the integral
            break;
        }
        if (partial.size() >= 8) {
            const double now = averaged(partial);
            if (std::abs(now - estimate) <= 1e-13 * std::abs(now)) break;   // settled
            estimate = now;
        }
    }
    // The intervals run out short of the range - four thousand of them a
    // centimetre from the charge reach k of a million, where a thin film's
    // reflections are still a tenth - and then the plain sum is an
    // alternating series cut off mid-swing, half its last term out (a part
    // in a thousand there); the averaged sum is what it tends to.
    integral = covered || partial.size() < 8 ? sum : averaged(partial);
    return integral / (4 * M_PI * epsilon()) + (tail != 0 ? tail / (4 * M_PI * epsilon() * rho) : 0.0);
}

double Green::normalFieldExact(double rho) const
{
    if (!ok()) return 0;
    build();
    double sum = 0;
    for (const Image& i : a_images) {
        const double r2 = rho * rho + i.z * i.z;
        if (r2 > 0) sum += i.a * i.z / (r2 * std::sqrt(r2));
    }
    return sum / (4 * M_PI * epsilon());
}

double Green::normalField(double rho) const
{
    if (!ok() || rho <= 0) return 0;
    build();
    if (a_table.isEmpty() || rho < a_rho.first() || rho > a_rho.last()) return normalFieldExact(rho);
    const double t = std::log(rho / a_rho.first()) / std::log(a_rho.last() / a_rho.first());
    const double x = t * (a_table.size() - 1);
    const int i = boundedCount(x, 0, int(a_table.size()) - 2);
    const double f = x - i;
    const double p0 = a_table.at(std::max(0, i - 1)), p1 = a_table.at(i), p2 = a_table.at(i + 1),
                 p3 = a_table.at(std::min(int(a_table.size()) - 1, i + 2));
    const double product =
        p1 + 0.5 * f * ((p2 - p0) + f * ((2 * p0 - 5 * p1 + 4 * p2 - p3) + f * (3 * (p1 - p2) + p3 - p0)));
    return product / std::pow(rho * rho + a_fieldScale * a_fieldScale, 1.5);
}

double Green::normalFieldBeyond(double rho, int most) const
{
    if (!ok()) return 0;
    build();
    double sum = 0;
    for (int k = most; k < a_images.size(); ++k) {
        const Image& i = a_images.at(k);
        const double r2 = rho * rho + i.z * i.z;
        if (r2 > 0) sum += i.a * i.z / (r2 * std::sqrt(r2));
    }
    return sum / (4 * M_PI * epsilon());
}

double Green::potential(double rho) const
{
    if (!ok() || rho <= 0) return 0;
    return freeSpace(rho) + reflectedByTable(rho);
}

} // namespace qucs_s::rf25
