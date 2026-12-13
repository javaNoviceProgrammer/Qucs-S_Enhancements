/*
 * rf25_deembed.cpp - an edge port's own discontinuity taken out of a
 *                    full-wave solve, and its reference plane moved along
 *                    its line
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "rf25_deembed.h"

#include <QCoreApplication>

#include <Eigen/Dense>

#include <algorithm>
#include <cmath>
#include <functional>

namespace qucs_s::rf25 {

QString figuresText(double x, int figures)
{
    // (Judged as rounded to them: 999.6 to three figures is "1e+03".)
    return std::abs(x) >= std::pow(10.0, figures) - 0.5 ? QString::number(x, 'f', 0) : QString::number(x, 'g', figures);
}

QString micronsText(double um)
{
    // (Four figures are whole from a millimetre up, and figuresText() says
    //  them whole past 9999.5.)
    return figuresText(um, 4);
}

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::rf25", text);
}

/// Np/m: about how far the line's attenuation read from \a cal's strips at
/// its \a k-th frequency may be off - their residual there over the line
/// between the two it is read from (the shorter strip's between its ends'
/// first vias, of the strips taken there). A residual is a part of the
/// line's chain matrix, and so of e^(gamma l) over that line.
double alphaWithinOf(const Calibration& cal, int k)
{
    const double ends = cal.strip - cal.length;   // the layout's units: both ends' first vias in
    const double strip = k < cal.stripAt.size() ? cal.stripAt.at(k) : cal.strip;
    const double between = (strip - ends) * cal.unit;
    return between > 0 && k < cal.residual.size() ? cal.residual.at(k) / between : 0.0;
}

/// \a names as one says them: "P1", "P1 and P2", "P1, P2 and P3".
QString namesText(const QStringList& names)
{
    if (names.size() < 2) return names.value(0);
    return tr("%1 and %2").arg(names.mid(0, names.size() - 1).join(QStringLiteral(", ")), names.last());
}

/// The de-embedded ports of \a w whose feeds run straight shorter than
/// their own fields reach, grouped where \a key and how short each is read
/// alike - the ports of a symmetric line said once, not twice -, in the
/// order of each group's first.
QList<QList<int>> shortFeedsOf(const FullWave& w, const std::function<QString(int)>& key = {})
{
    QList<QList<int>> groups;
    QStringList keys;
    for (int p = 0; p < std::min(w.portNames.size(), w.deembedding.size()); ++p) {
        const PortDeembedding& d = w.deembedding.at(p);
        if (!d.done || !d.calibrated || !(d.reach > 0) || d.feedLength < 0 || d.feedLength >= d.reach) continue;
        const QString k = (key ? key(p) : QString()) + QLatin1Char('|') + micronsText(d.feedLength) + QLatin1Char('|')
                          + micronsText(d.reach);
        const int at = int(keys.indexOf(k));
        if (at >= 0) {
            groups[at] << p;
        } else {
            keys << k;
            groups << QList<int>{p};
        }
    }
    return groups;
}

constexpr double kMu0 = 4e-7 * M_PI;
constexpr double kC0 = 299792458.0;   ///< m/s
/// k0 h at the top frequency past which a microstrip feed's strips shorter
/// than a quarter of a free-space wavelength are said (calibrateOnce()).
constexpr double kRadiatingEnds = 0.03;

using Chain = std::array<Complex, 4>;   // [A, B, C, D]
using MatrixC = Eigen::Matrix<Complex, Eigen::Dynamic, Eigen::Dynamic>;

Chain times(const Chain& x, const Chain& y)
{
    return {x[0] * y[0] + x[1] * y[2], x[0] * y[1] + x[1] * y[3], x[2] * y[0] + x[3] * y[2], x[2] * y[1] + x[3] * y[3]};
}

Chain inverse(const Chain& x)
{
    const Complex d = x[0] * x[3] - x[1] * x[2];
    return {x[3] / d, -x[1] / d, -x[2] / d, x[0] / d};
}

/// A reciprocal two-port the other way round, its ports swapped.
Chain reversed(const Chain& x)
{
    return {x[3], x[1], x[2], x[0]};
}

/// A line \a d (m) long of propagation constant \a gamma and impedance \a z.
Chain lineOf(Complex gamma, Complex z, double d)
{
    const Complex c = std::cosh(gamma * d), s = std::sinh(gamma * d);
    return {c, z * s, s / z, c};
}

/// A two-port's chain matrix from its Z matrix.
Chain chainOf(const QList<QList<Complex>>& z)
{
    const Complex z11 = z[0][0], z12 = z[0][1], z21 = z[1][0], z22 = z[1][1];
    return {z11 / z21, (z11 * z22 - z12 * z21) / z21, 1.0 / z21, z22 / z21};
}

/// The same from its S, each port's waves into its own of \a r (Ohm, real):
/// a thru at 0 Hz, whose Z is infinite.
Chain chainOfScattering(const QList<QList<Complex>>& s, const QList<double>& r)
{
    const Complex s11 = s[0][0], s12 = s[0][1], s21 = s[1][0], s22 = s[1][1];
    const double r1 = r.value(0, 50.0), r2 = r.value(1, 50.0), den = 2 * std::sqrt(r1 * r2);
    return {r1 * ((1.0 + s11) * (1.0 - s22) + s12 * s21) / (den * s21),
            r1 * r2 * ((1.0 + s11) * (1.0 + s22) - s12 * s21) / (den * s21),
            ((1.0 - s11) * (1.0 - s22) - s12 * s21) / (den * s21),
            r2 * ((1.0 - s11) * (1.0 + s22) + s12 * s21) / (den * s21)};
}

/// Whether every term of \a m is finite.
bool finite(const QList<QList<Complex>>& m)
{
    return std::all_of(m.cbegin(), m.cend(), [](const QList<Complex>& row) {
        return std::all_of(row.cbegin(), row.cend(), [](const Complex& v) { return std::isfinite(std::abs(v)); });
    });
}

MatrixC matrixOf(const QList<QList<Complex>>& rows)
{
    const int n = int(rows.size());
    MatrixC m(n, n);
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) m(i, j) = rows.at(i).at(j);
    return m;
}

QList<QList<Complex>> rowsOf(const MatrixC& m)
{
    QList<QList<Complex>> out;
    for (int i = 0; i < m.rows(); ++i) {
        QList<Complex> row;
        for (int j = 0; j < m.cols(); ++j) row << m(i, j);
        out << row;
    }
    return out;
}

/// How far a line's chain matrix \a a is from \b, the line \a z's: the
/// largest term of the difference over the largest of b, B taken in z and C
/// in 1/z - each a cosh or a sinh, none in ohms beside the others.
double apart(const Chain& a, const Chain& b, Complex z)
{
    const Chain na = {a[0], a[1] / z, a[2] * z, a[3]}, nb = {b[0], b[1] / z, b[2] * z, b[3]};
    double d = 0, m = 0;
    for (int i = 0; i < 4; ++i) {
        d = std::max(d, std::abs(na[i] - nb[i]));
        m = std::max(m, std::abs(nb[i]));
    }
    return m > 0 ? d / m : d;
}

constexpr double kPhi = 1.6180339887498949;

/// Strips of a feed solved at one length, and what they say at each
/// frequency.
struct Strips {
    double between = 0;            ///< the shorter strip's line between its ends' first vias, the layout's units
    /// Hz: from where the stack carries a second surface wave, into which a
    /// lossless feed's line may leak - its loss taken as the strips read it
    /// from there, not nought; nought where there is none in the sweep.
    double leakFrom = 0;
    double third = 0;              ///< the third's, which checks the other two
    double strip = 0;              ///< how long the shorter strip is, whole
    bool loses = false;            ///< anything of the feed can lose: else its line is lossless below leakFrom
    QList<double> at;              ///< Hz, as solved: those asked, and one below them to follow the phase up from
    double anchor = 0;
    bool anchored = false;
    QList<Chain> error;            ///< the port's own discontinuity at each of them
    QList<Complex> gamma, impedance;
    QList<double> series;          ///< Ohm/m, at 0 Hz: Calibration::series
    QList<double> residual;
    QList<double> halfWaves, gains;   ///< Hz
    QString problem;
    QStringList warnings;          ///< its strips' solves' (GMRES short of its residual, near its limit)
    QStringList endsStatic;        ///< its strips' solves' of a layer that ends: Calibration::endsStatic
    bool tooLarge = false;
    int facing = 0;                ///< the sides its meshes graded where they face a gap (Mesh::facing)
    int indexOf(double f) const { return int(std::lower_bound(at.begin(), at.end(), f) - at.begin()); }
};

/*!
 * Strips of \a feed, the shorter's line \a base less its ends' first vias
 * (a whole number of the rows' periods), the longer's twice it and the
 * third's phi times it, solved at \a frequencies and read at each: E from
 * the shorter and the longer, the line from the shorter - its impedance
 * from the third where that is the further from a whole number of half
 * waves - and how far the third and the shorter are from it. \a cut: where
 * a strip is more than a dense solve takes, said so and nothing solved.
 */
Strips solveStrips(const Stack& stack, const MeshSettings& how, double top, const Feed& feed, const QList<double>& frequencies,
                   double micrometre, const FullWaveControl* control, double base, double epsMax, bool cut)
{
    Strips out;
    const QString& metal = feed.metal;
    const double width = feed.width, offset = feed.offset();
    // Whether anything of the feed can lose: its metal (a perfect one has no
    // conductivity or no thickness), a dielectric (a loss tangent or a
    // conductivity), a ground that is no perfect plane.
    bool loses = false;
    for (const Layer& l : stack.layers) {
        if (l.kind == Layer::Metal && l.name == metal) loses = loses || (l.sigma > 0 && l.thickness > 0);
        if ((l.kind == Layer::Dielectric || l.kind == Layer::Substrate) && (l.tand > 0 || l.sigma > 0)) loses = true;
        if (l.kind == Layer::Ground && l.variant != QLatin1String("perfect") && l.variant != QLatin1String("open") && !l.variant.isEmpty())
            loses = true;
    }
    double between = base - 2 * offset;
    int periods = 0;
    if (feed.pitch > 0) {
        periods = std::max(1, int(std::ceil(between / feed.pitch - 1e-9)));
        between = feed.pitch * periods;
    } else if (!(between > 0)) {
        between = base;
    }
    out.between = between;
    out.strip = 2 * offset + between;
    out.loses = loses;
    // The third: where the shorter is a whole number of half waves, the
    // longer is too, and the third is not - but with rows of vias it is a
    // whole number of their periods, never the shorter's or the longer's.
    if (feed.pitch > 0) {
        int m = int(std::lround(kPhi * periods));
        if (m == periods || m == 2 * periods) m = 3 * periods;
        out.third = feed.pitch * m;
    } else {
        out.third = kPhi * between;
    }
    const double c0 = 1.0 / std::sqrt(kMu0 * kEps0);
    // A frequency low enough that the shorter strip is a few degrees long,
    // where its phase has no turn to miss: the others are followed up from
    // it.
    out.anchor = 0.05 * c0 / (out.strip * micrometre * std::sqrt(epsMax));
    out.at = frequencies;
    std::sort(out.at.begin(), out.at.end());
    out.at.erase(std::unique(out.at.begin(), out.at.end()), out.at.end());
    // (Above 0 Hz: there the line has no phase - its metal's resistance
    //  alone - and nothing is followed up from it.)
    const auto above = std::upper_bound(out.at.begin(), out.at.end(), 0.0);
    out.anchored = above != out.at.end() && out.anchor < *above;
    if (out.anchored) out.at.insert(above, out.anchor);

    // The strips, a port at each end facing out, meshed as the structure
    // was so that the cells at a port are the cells at its own: a coplanar
    // feed's grounds beside the signal as at the port, and their vias as far
    // in from each end as the feed's first, a period apart. The longest
    // first, which is the one too large if any is.
    static_assert(kStripsPerLength == 3, "the strips here are the shorter, the longer and the third");
    const double lines[kStripsPerLength] = {between, 2 * between, out.third};
    QList<Chain> chains[kStripsPerLength];
    for (const int i : {1, 2, 0}) {
        const double l = 2 * offset + lines[i];
        QList<Conductor> parts;
        const auto rect = [&parts](const QString& layer, double x0, double y0, double x1, double y1) {
            Conductor c;
            c.layer = layer;
            c.outline = QPolygonF(QRectF(QPointF(x0, y0), QPointF(x1, y1)));
            parts << c;
        };
        rect(metal, 0, 0, l, width);
        if (feed.coplanar) {
            if (feed.ground[0] > 0) rect(metal, 0, -feed.gap[0] - feed.ground[0], l, -feed.gap[0]);
            if (feed.ground[1] > 0) rect(metal, 0, width + feed.gap[1], l, width + feed.gap[1] + feed.ground[1]);
            for (const Feed::Via& v : feed.vias) {
                if (v.wall) {
                    rect(v.layer, v.in0, v.across0, l - v.in0, v.across1);
                    continue;
                }
                const double centre = 0.5 * (v.in0 + v.in1), half = 0.5 * (v.in1 - v.in0);
                for (double c = centre; c <= l - centre + 1e-6 * l; c += feed.pitch)
                    rect(v.layer, c - half, v.across0, c + half, v.across1);
            }
        }
        // A feed returning through faces on its own face's line: its returns
        // along the strip, each a face terminal at both its ends.
        for (const Feed::Return& r : feed.returns) rect(r.metal, 0, r.across0, l, r.across1);
        const Mesh mesh = meshOf(parts, how, stack, top, micrometre);
        out.facing = std::max(out.facing, mesh.facing);
        if (!mesh.problems.isEmpty() || mesh.cells.isEmpty()) {
            out.problem = tr("A calibration strip of %1 by %2 µm on %3 could not be meshed: %4")
                              .arg(micronsText(l), micronsText(width))
                              .arg(metal, mesh.problems.join(QLatin1Char(' ')));
            return out;
        }
        FullWavePort near, far;
        near.name = QStringLiteral("A");
        near.at = QPointF(0, width / 2);
        near.metal = metal;
        near.facing = QPointF(-1, 0);
        near.coplanar = feed.coplanar;
        far.name = QStringLiteral("B");
        far.at = QPointF(l, width / 2);
        far.metal = metal;
        far.facing = QPointF(1, 0);
        far.coplanar = feed.coplanar;
        for (int k = 0; k < feed.returns.size(); ++k) {
            const Feed::Return& r = feed.returns.at(k);
            for (FullWavePort* end : {&near, &far}) {
                PortTerminal t;
                t.name = QStringLiteral("%1%2").arg(end == &near ? QStringLiteral("RA") : QStringLiteral("RB")).arg(k + 1);
                t.metal = r.metal;
                t.at = QPointF(end == &near ? 0.0 : l, 0.5 * (r.across0 + r.across1));
                t.face = true;
                t.facing = end->facing;
                end->terminals = true;
                end->returns << t;
            }
        }
        const FullWave fw = fullWaveOf(mesh, parts, stack, {near, far}, out.at, micrometre, control);
        if (fw.tooLarge && cut) {
            out.tooLarge = true;
            return out;
        }
        if (!fw.ok()) {
            out.problem = tr("A calibration strip %1 µm long would not solve: %2")
                              .arg(micronsText(l))
                              .arg(fw.problems.join(QLatin1Char(' ')));
            return out;
        }
        // (From S where Z has an infinite term: at 0 Hz, where the strip is
        //  a thru, no current back but along it.)
        for (int k = 0; k < fw.z.size(); ++k)
            chains[i] << (finite(fw.z.at(k)) || k >= fw.s.size() ? chainOf(fw.z.at(k)) : chainOfScattering(fw.s.at(k), fw.references));
        // (What makes a strip's answer doubtful is the calibration's too:
        //  a strip's GMRES short of its residual was taken as solved, unsaid.)
        // (A layer that ends past its static polarization's reach kept
        //  apart: where the structure says the same, said once, by it -
        //  each strip said it again - and where the strips reach farther,
        //  said of them, stripsEndStatic().)
        for (const QString& w : fw.warnings)
            if (!fw.endsStatic.contains(w)) out.warnings << tr("A calibration strip %1 µm long: %2").arg(micronsText(l), w);
            else if (!out.endsStatic.contains(w)) out.endsStatic << w;
    }

    // At each frequency, up from the lowest: E from E E' = T_l T_2l^-1 T_l,
    // its D one; the line from L(l) = E^-1 T_l E'^-1, and its phase followed
    // from the frequency before - a sweep's step can be many turns of a long
    // strip, but not of the change in its effective permittivity.
    const double length = between * micrometre, third = out.third * micrometre;
    double beta = 0, previous = 0;   // (beta l at the frequency before, and that frequency)
    // (From where the stack carries a second surface wave the line may leak
    //  into it, its loss its own: a conductor-backed coplanar line on 500 µm
    //  of alumina lost 15-38 dB/m so at 80-100 GHz, and taken lossless that
    //  went into its ports' boxes, the line de-embedded gaining.
    //  A microstrip on 100 µm of it carries none to 250 GHz.)
    double leakFrom = 0;
    if (!loses && !out.at.isEmpty()) leakFrom = secondSurfaceWave(stack, 2 * *std::max_element(out.at.cbegin(), out.at.cend()));
    if (leakFrom > 0) out.leakFrom = leakFrom;
    for (int k = 0; k < out.at.size(); ++k) {
        Chain t[3] = {chains[0].at(k), chains[1].at(k), chains[2].at(k)};
        // (Each strip is symmetric: its two ends' terms averaged.)
        for (Chain& each : t) {
            const Complex mean = 0.5 * (each[0] + each[3]);
            each[0] = each[3] = mean;
        }
        const Chain m = times(times(t[0], inverse(t[1])), t[0]);
        const Complex m11 = 0.5 * (m[0] + m[3]);
        const Chain e = {(m11 + 1.0) / 2.0, m[1] / (m11 + 1.0), m[2] / 2.0, Complex(1, 0)};
        if (!(out.at.at(k) > 0)) {
            // At 0 Hz the line is its metal's resistance alone - no field,
            // no charge: no propagation constant and no impedance to it
            // (gamma nought, Z infinite, their product its resistance a
            // metre). That from the shorter strip, the third held to it.
            const Chain l1 = times(times(inverse(e), t[0]), inverse(reversed(e)));
            const Chain l3 = times(times(inverse(e), t[2]), inverse(reversed(e)));
            const double r = l1[1].real() / length;
            const Complex scale(r * length > 0 ? r * length : 1.0, 0);
            out.residual << std::max(apart(l1, Chain{Complex(1, 0), Complex(r * length, 0), Complex(0, 0), Complex(1, 0)}, scale),
                                     apart(l3, Chain{Complex(1, 0), Complex(r * third, 0), Complex(0, 0), Complex(1, 0)}, scale));
            out.error << (offset > 0 ? times(e, Chain{Complex(1, 0), Complex(-r * offset * micrometre, 0), Complex(0, 0), Complex(1, 0)})
                                     : e);
            out.gamma << Complex(0, 0);
            out.impedance << Complex(std::numeric_limits<double>::infinity(), 0);
            out.series << r;
            continue;
        }
        const Chain l1 = times(times(inverse(e), t[0]), inverse(reversed(e)));
        const Chain l3 = times(times(inverse(e), t[2]), inverse(reversed(e)));
        const auto impedanceOf = [](const Chain& line) {
            Complex z = std::sqrt(line[1] / line[2]);
            return z.real() < 0 ? -z : z;
        };
        const Complex z1 = impedanceOf(l1), z3 = impedanceOf(l3);
        const Complex c = 0.5 * (l1[0] + l1[3]), s = 0.5 * (l1[2] * z1 + l1[1] / z1);
        Complex wave = std::log(c + s);   // gamma l
        if (previous > 0) {
            const double predicted = beta * out.at.at(k) / previous;
            wave += Complex(0, 2 * M_PI * std::round((predicted - wave.imag()) / (2 * M_PI)));
        }
        beta = wave.imag();
        previous = out.at.at(k);
        // (Where nothing of the feed can lose, the line loses nothing - but
        //  the strips' two ports reach one another past it through the
        //  substrate, and two strips read that as the line's loss or gain:
        //  E L_x fits them as E does, for any x, and what the line is lent E
        //  is lent back. A perfect metal's microstrip on 100 µm of alumina,
        //  read as gaining 7 to 22 dB/m from 40 to 90 GHz, its E as losing
        //  the same, de-embedded gave back 2 % at 80 GHz. There the line is
        //  taken lossless and the piece x = (l - wave / gamma) / 2 that
        //  makes it so taken out of E: what the ports radiate stays theirs.)
        Chain eLossless = e;
        if (!loses && !(leakFrom > 0 && out.at.at(k) >= leakFrom)) {
            const Complex lossless(0, wave.imag() / length);
            const Complex theta = -lossless * 0.5 * (length - wave / lossless);
            const Complex z0 = impedanceOf(l1);
            eLossless = times(e, Chain{std::cosh(theta), z0 * std::sinh(theta), std::sinh(theta) / z0, std::cosh(theta)});
            wave = Complex(0, wave.imag());
        }
        const Complex gamma = wave / length;
        // (Where the shorter strip is within a quarter turn of a whole
        //  number of half waves its chain matrix is all but the identity,
        //  and the impedance is found poorly from it: from the third there,
        //  where that is the further from one. Elsewhere the shorter's, as
        //  the line it is of and the ends its E was found at.)
        const double turns = wave.imag() / M_PI;
        const bool nearHalf = turns > 0.75 && std::abs(turns - std::round(turns)) < 0.25;
        const Complex z = nearHalf && std::abs(std::sinh(gamma * third)) > std::abs(std::sinh(wave)) ? z3 : z1;
        const Chain line1 = times(times(inverse(eLossless), t[0]), inverse(reversed(eLossless)));
        const Chain line3 = times(times(inverse(eLossless), t[2]), inverse(reversed(eLossless)));
        out.residual << std::max(apart(line1, lineOf(gamma, z, length), z), apart(line3, lineOf(gamma, z, third), z));
        if (turns > 0.9 && std::abs(turns - std::round(turns)) < 0.1) out.halfWaves << out.at.at(k);
        // (A line gives nothing back. Two strips read a little of what the
        //  ports radiate to one another as the line's loss or gain - a few
        //  parts in 1e3 of a strip, inside the de-embedding's own error - but
        //  where the substrate's surface wave carries it, it falls off too
        //  slowly for any strip to put the ports apart: 254 µm of alumina from
        //  20 GHz gave back a percent and more.)
        if (wave.real() < -5e-3) out.gains << out.at.at(k);
        // (E P ends at the feed's first via: the line taken back from there
        //  to the face, so that the reference plane is at the face.)
        const Complex lossless(std::max(0.0, wave.real()) / length, wave.imag() / length);
        out.error << (offset > 0 ? times(eLossless, lineOf(lossless, z, -offset * micrometre)) : eLossless);
        out.gamma << gamma;
        out.impedance << z;
        out.series << 0.0;
    }
    return out;
}

} // namespace

int Calibration::indexOf(double frequency) const
{
    for (int i = 0; i < frequencies.size(); ++i)
        if (std::abs(frequencies.at(i) - frequency) <= 1e-9 * std::max(1.0, std::abs(frequency))) return i;
    return -1;
}

Calibration calibrate(const Stack& stack, const MeshSettings& how, double top, const QString& metal, double width,
                      const QList<double>& frequencies, double micrometre, const FullWaveControl* control, double chosen)
{
    Feed feed;
    feed.metal = metal;
    feed.width = width;
    return calibrate(stack, how, top, feed, frequencies, micrometre, control, chosen);
}

static Calibration calibrateOnce(const Stack& stack, const MeshSettings& how, double top, const Feed& feed,
                                      const QList<double>& frequencies, double micrometre, const FullWaveControl* control, double chosen)
{
    Calibration out;
    const QString& metal = feed.metal;
    const double width = feed.width;
    out.metal = metal;
    out.width = width;
    out.feed = feed;
    out.frequencies = frequencies;
    if (!(width > 0) || !std::isfinite(width)) {
        out.problems << tr("A feed of no width cannot be calibrated.");
        return out;
    }
    if (frequencies.isEmpty()) {
        out.problems << tr("No frequency to calibrate at.");
        return out;
    }
    const double h = metalHeight(stack, metal);
    if (!(h > 0)) {
        out.problems << tr("%1 is no metal over the ground: a feed on it cannot be calibrated.").arg(metal);
        return out;
    }
    if (!feed.unlike.isEmpty()) {
        out.problems << tr("Strips of its feed cannot be made like it: %1.").arg(feed.unlike);
        return out;
    }

    // The strips' length: the ports' near fields reach out over the metal's
    // height and the feed's width, and must not meet, or what is taken for
    // the port's own discontinuity would be the two ports' together. (At
    // four heights they did: a line de-embedded to a thru was 0.4 degrees
    // out at 20 GHz, and |S11| 4e-3; at eight, 0.005 degrees and 5e-4. A
    // coplanar feed's at a quarter of that read a line of 32 dB/m where it
    // lost nothing, at 60 GHz.) Where the feed has rows of vias, the line
    // between the ends' first vias is a whole number of their periods. A
    // structure's own feed must run as far as half of it - one port's
    // field - for the port there to be what its strips find.
    double epsMax = 1;
    for (const Layer& l : stack.layers)
        if (l.kind == Layer::Dielectric || l.kind == Layer::Substrate) epsMax = std::max(epsMax, l.epsr);
    // With no ground plane under the stack, a coplanar feed's field is across
    // its gaps, between its signal and the conductors beside it: the metal's
    // height over the bottom of the stack - all of a thick substrate - is
    // no reach of it. Its strips are then as long as eight of its signal
    // and gaps and twice its width, as a grounded feed's are of eight
    // heights. (A feed 50 µm wide in gaps of 6 µm over 500 µm of silicon:
    // strips of 4.1, 8.3 and 6.7 mm took a 1 s solve to 102 s; from 400 µm
    // up the strips read the same line and discontinuity, within their own
    // scatter - eps_eff 4.13, 1.44 fF - at 110 GHz. Nor is a thin
    // substrate's height a bound on them: with no plane, it bounds nothing.)
    bool plane = false;
    for (const Layer& l : stack.layers) plane = plane || (l.kind == Layer::Ground && l.variant != QLatin1String("open"));
    // (A feed returning through faces beside it: its span to them,
    //  as a coplanar feed's to its grounds.)
    double low = 0, high = width;
    for (const Feed::Return& r : feed.returns) {
        low = std::min(low, r.across0);
        high = std::max(high, r.across1);
    }
    const double span = feed.coplanar ? width + feed.gap[0] + feed.gap[1] : high - low;
    const double byHeight = 8 * h / micrometre + 2 * width;
    const bool byGaps = (feed.coplanar || !feed.returns.isEmpty()) && !plane && span > width;
    const double made = byGaps ? 8 * span + 2 * width : byHeight;   // the layout's units
    const double first = chosen > 0 ? chosen : made;
    // A length given shorter than the ports' own fields reach, half the
    // length made: the strips' two ports meet, and what they read is theirs
    // together. A perfect metal's microstrip over 1 mm of 9.8 given 1000 µm
    // strips, a quarter of its 4.1 mm reach, read its line as losing
    // -508 dB/m at 30 GHz - a gain -, and nothing said.
    // (The length it names may be raised below, where the strips are too
    //  short for the line's loss too: one length named in both.)
    const auto meetingLine = [&](double give) {
        return tr("Its Calibration strips, %1 µm, are shorter than the ports' own fields reach along the feed, %2 µm: "
                  "the strips' two ports meet, and what they read of the line and of the ports is theirs together. "
                  "Give strips of %3 µm, or clear the length for strips made.")
            .arg(micronsText(chosen), micronsText(0.5 * made), micronsText(std::ceil(give)));
    };
    qsizetype meetingAt = -1;
    if (chosen > 0 && chosen < 0.5 * made * (1 - 1e-9)) {
        meetingAt = out.warnings.size();
        out.warnings << meetingLine(made);
    }
    // (The strips' own: half the length made - four heights and its width;
    //  a coplanar feed's, or one returning beside it, with no plane under
    //  it, four of its span and its width. The two ports at a line's ends
    //  nearer than that meet as the strips' do: a coplanar line 50 µm wide
    //  in gaps of 25 µm on 254 µm of alumina, its reach 450 µm, 400 µm of it
    //  de-embedded read eps_eff 0.5 % high and its loss 30 % low at 88 GHz,
    //  ten of them in a chain 0.24 dB and 2.3 degrees off the line solved
    //  whole, 300 µm gave back 0.6 % more than it was given, and from 500 µm
    //  it read the line - and nothing was said of the 400.)
    out.reach = 0.5 * made;
    const double offset = feed.offset();
    // Where the strips at that length are more than a dense solve takes on
    // this mesh - a coplanar feed's three conductors at eight cells across -
    // they are cut to a half and then a quarter, and it is said: their ports
    // the nearer, the line they read the less sure.
    Strips base;
    double used = first, whole = 0;
    for (int attempt = 0;; ++attempt) {
        used = first / double(1 << attempt);
        base = solveStrips(stack, how, top, feed, frequencies, micrometre, control, used, epsMax, attempt < 2 && chosen <= 0);
        if (attempt == 0) whole = base.strip;
        if (!base.tooLarge) break;
    }
    if (!base.problem.isEmpty()) {
        out.problems << base.problem;
        return out;
    }

    // Where they do not agree on one line between two ends alike at every
    // frequency asked - unless a length was given - shorter strips too; each
    // frequency taken from the longest that agree within a percent there,
    // whose ports are the furthest apart, else from the longest. None
    // shorter than the ports' own fields reach, half the strips' first
    // length - four heights and the width, or a coplanar feed's four of its
    // signal and gaps and its width -, and agreeing best no ground to take
    // shorter ones: strips whose ports' fields meet agree with one another
    // as well as any, all three alike wrong. A perfect metal's microstrip on
    // 100 µm of alumina, 990 µm strips, read 124 µm ones beside them, that
    // agreed best from 102 GHz, as losing 247 to 1464 dB/m - the 990 µm
    // ones -12 to 69 -, and de-embedded lost 3 to 7 % where it loses
    // nothing; between, it gave back 2 % from 495 µm ones.
    QList<Strips> sets{base};
    const auto best = [&sets](double f) {
        for (int i = 0; i < sets.size(); ++i)
            if (sets.at(i).residual.at(sets.at(i).indexOf(f)) <= kStripsAgree) return i;
        return 0;
    };
    const double shortest = 0.5 * first;   // the layout's units: the ports' own fields' reach
    for (int halving = 1; halving <= 3 && chosen <= 0 && used / double(1 << halving) >= shortest * (1 - 1e-9); ++halving) {
        bool all = true;
        for (const double f : frequencies) {
            const Strips& s = sets.at(best(f));
            all = all && s.residual.at(s.indexOf(f)) <= kStripsAgree;
        }
        if (all) break;
        if (control != nullptr && control->stop != nullptr && control->stop->load()) break;
        Strips shorter = solveStrips(stack, how, top, feed, frequencies, micrometre, control, used / double(1 << halving), epsMax, false);
        if (!shorter.problem.isEmpty() || !(shorter.between < sets.last().between)) break;
        sets << shorter;
    }
    double shorterFrom = 0;   // Hz: the lowest frequency taken from shorter strips
    // (Where the two strips' lines differ by half a wavelength, or a whole
    //  number of halves, what they read of the line is ill-conditioned: a
    //  coplanar line's Zc 67 Ohm for 77, eps_eff 1.5 % low and false loss at
    //  100-110 GHz, its 1 and 2 mm strips half a wavelength apart, and
    //  nothing said. Within some 12 degrees of it.)
    // (Each band of them said: around pi and around 2 pi, the good
    //  frequencies between, were one band - the review of 26ff2805.)
    QList<std::pair<double, double>> halfBands;
    double halfApart = 0;
    bool halfLast = false;
    // Where one set of strips takes over from another, the two blended
    // across 3 % either side of the change: taken whole, S stepped there by
    // some 0.02 against a slope ten times smaller - a spiral's S21 -2.11,
    // -2.23, then -2.13 dB at 94, 95 and 96 GHz -, which an adaptive fit
    // bent to meet. Each set was solved at every
    // frequency; the one taken away is as good as the other a little way
    // past where it falls short.
    QList<int> chosenAt;
    for (const double f : frequencies) chosenAt << best(f);
    QList<std::pair<double, std::pair<int, int>>> changes;   // (Hz between the two, from set, to set)
    for (int k = 1; k < frequencies.size(); ++k)
        if (chosenAt.at(k) != chosenAt.at(k - 1))
            changes << std::make_pair(0.5 * (frequencies.at(k - 1) + frequencies.at(k)), std::make_pair(chosenAt.at(k - 1), chosenAt.at(k)));
    constexpr double kBlend = 0.03;   // either side, as a share of the frequency
    int blended = 0;
    for (const double f : frequencies) {
        const int b = best(f);
        const Strips& s = sets.at(b);
        const int k = s.indexOf(f);
        // (The other set, and its weight: nought outside every change's band.)
        int other = -1;
        double weight = 0;
        for (const auto& [at, pair] : std::as_const(changes)) {
            const double t = (f - at) / (2 * kBlend * at) + 0.5;   // 0 at the band's low end, 1 at its high
            if (t <= 0 || t >= 1) continue;
            const int mine = f < at ? pair.first : pair.second;
            if (mine != b) continue;
            other = f < at ? pair.second : pair.first;
            weight = f < at ? t : 1 - t;   // the other's share, a half at the change
        }
        if (other >= 0 && weight > 0) {
            const Strips& o = sets.at(other);
            const int j = o.indexOf(f);
            const auto mix = [weight](const Complex& a, const Complex& c) { return (1 - weight) * a + weight * c; };
            Chain e = s.error.at(k);
            for (int m = 0; m < int(e.size()); ++m) e[m] = mix(s.error.at(k)[m], o.error.at(j)[m]);
            out.discontinuity << e;
            out.gamma << mix(s.gamma.at(k), o.gamma.at(j));
            out.impedance << mix(s.impedance.at(k), o.impedance.at(j));
            out.series << (1 - weight) * s.series.at(k) + weight * o.series.at(j);
            ++blended;
        } else {
            out.discontinuity << s.error.at(k);
            out.gamma << s.gamma.at(k);
            out.impedance << s.impedance.at(k);
            out.series << s.series.at(k);
        }
        out.residual << s.residual.at(k);
        out.stripAt << s.strip;
        if (b > 0 && (shorterFrom == 0 || f < shorterFrom)) shorterFrom = f;
        const double turn = s.gamma.at(k).imag() * s.between * micrometre;
        const bool half = turn > M_PI / 2 && std::abs(std::sin(turn)) < 0.2;
        if (half) {
            if (!halfLast) halfBands << std::make_pair(f, f);
            halfBands.last().second = f;
            halfApart = s.between;
        }
        halfLast = half;
    }
    if (!halfBands.isEmpty()) {
        QStringList bands;
        for (const auto& [from, to] : std::as_const(halfBands))
            bands << (from == to ? tr("at %1 GHz").arg(from / 1e9, 0, 'g', 4)
                                 : tr("from %1 to %2 GHz").arg(from / 1e9, 0, 'g', 4).arg(to / 1e9, 0, 'g', 4));
        out.warnings << tr("Its strips' lines differ by %1 µm, a whole number of half wavelengths %2: what they read of the "
                           "line there is ill-conditioned - its impedance and eps_eff, and the de-embedding of a port on it, "
                           "not to be trusted there. Strips of another length (the port's own) move it.")
                            .arg(micronsText(halfApart))
                            .arg(bands.join(tr(", and ")));
    }
    for (const Strips& s : std::as_const(sets)) {
        out.warnings << s.warnings;
        for (const QString& w : s.endsStatic)
            if (!out.endsStatic.contains(w)) out.endsStatic << w;
    }
    // A feed over a plane that returns through it, a microstrip's: where
    // its strips' two ends are less than a quarter of a wavelength apart in
    // free space they radiate together, unlike a longer strip's, so the
    // strips' lines differ by more than their length, and what they read of
    // the line's loss is high. A copper microstrip 100 µm wide over 100 µm
    // read 29.5 dB/m at 30 GHz from strips of 1 and 2 mm, where it loses
    // 23.2 (lines of 4 and 8 mm, one less the other; a 2D solve 22.2): 25.7
    // from strips of 1.5 mm, then 23.4, 22.3, 23.2 and 22.6 from 1.8, 2.5, 4
    // and 6 mm. The excess went as f^3 (0.2 dB/m at 10 GHz): below some
    // 0.03 of k0 h at the top frequency, 3 % of that line's loss, not said.
    // Said, with the length to give: not made so, since strips that long on
    // a substrate of high permittivity are half a guided wavelength apart
    // below the top frequency (ill-conditioned, said above), and dearer to
    // solve. Said of the strips the top frequency was read from, given or
    // made (a given 1000 µm read the loss as high), and only where the line
    // loses there: a lossless feed's line is taken lossless, its loss in no
    // answer. Where eps_eff passes 4 the length named is half a guided
    // wavelength at or below the top frequency, (pi/2) sqrt(eps_eff) of a
    // turn at it: said with it, where the sweep has a frequency near it (as
    // the strips' own check above, each frequency's beta) - a microstrip on
    // 9.8 given 2499 µm read its band at 22 to 24 GHz. (Not of a sweep with
    // none there: 26 to 30 GHz on that microstrip were told to move away
    // from 23.1 GHz.)
    if (plane && !feed.coplanar && feed.returns.isEmpty() && !frequencies.isEmpty()) {
        const int kTop = int(std::max_element(frequencies.cbegin(), frequencies.cend()) - frequencies.cbegin());
        const double fTop = frequencies.at(kTop);
        const double k0 = 2 * M_PI * fTop / kC0, quarter = 0.5 * M_PI / k0 / micrometre;
        const double strip = kTop < out.stripAt.size() ? out.stripAt.at(kTop) : base.strip;
        const bool lossy = base.loses || (base.leakFrom > 0 && fTop >= base.leakFrom);
        if (lossy && k0 * h > kRadiatingEnds && strip < quarter) {
            // (The length to give: the quarter, or where the strips read are
            //  under the ports' reach too - given so, which the line above
            //  says, or cut to solve on this mesh - the larger of it and the
            //  length made, named in both lines. Over 1 mm of 9.8 given
            //  1000 µm at 5 GHz, the quarter 14990 µm and the length made
            //  8200 were named apart; cut from 8200 to 2050 µm by a dense
            //  limit at 30 GHz, the quarter, 2499, was under the 4100 µm
            //  reach.)
            const bool meet = strip < 0.5 * made * (1 - 1e-9);
            const double give = meet ? std::max(std::ceil(quarter), std::ceil(made)) : std::ceil(quarter);
            if (meetingAt >= 0) out.warnings[meetingAt] = meetingLine(give);
            QString line = tr("At %1 GHz its strips' ends, %2 µm apart, are nearer than a quarter of a wavelength in free space, "
                              "%3 µm: they radiate together, as a longer strip's do not, and the loss they read of its line is "
                              "high - a copper microstrip over 100 µm read 29.5 dB/m at 30 GHz from strips of 1 mm, where it "
                              "loses 23.2. Give the port Calibration strips of %4 µm or more.")
                               .arg(fTop / 1e9, 0, 'g', 4)
                               .arg(micronsText(strip))
                               .arg(std::ceil(quarter), 0, 'f', 0)
                               .arg(give, 0, 'f', 0);
            // (Of strips cut, as the line above says them: not of shorter
            //  strips read beside the longer, where those disagree.)
            if (chosen <= 0 && base.strip < whole * (1 - 1e-9))
                line += QLatin1Char(' ') + tr("Strips that long need a coarser mesh: these were cut to solve on this one (above).");
            // (The named strips' lines differ by their length less the
            //  ends' offsets, as these strips' do.)
            const double apart = (give - (base.strip - base.between)) * micrometre;
            QList<int> order;
            for (int k = 0; k < frequencies.size() && k < out.gamma.size(); ++k) order << k;
            std::sort(order.begin(), order.end(), [&frequencies](int a, int b) { return frequencies.at(a) < frequencies.at(b); });
            QList<std::pair<double, double>> near;
            bool nearLast = false;
            double eps = 0;
            for (const int k : std::as_const(order)) {
                const double beta = out.gamma.at(k).imag(), turn = beta * apart;
                const bool half = apart > 0 && turn > M_PI / 2 && std::abs(std::sin(turn)) < 0.2;
                if (half) {
                    if (!nearLast) near << std::make_pair(frequencies.at(k), frequencies.at(k));
                    near.last().second = frequencies.at(k);
                    if (eps == 0) eps = std::pow(beta * kC0 / (2 * M_PI * frequencies.at(k)), 2);
                }
                nearLast = half;
            }
            if (!near.isEmpty()) {
                QStringList bands;
                for (const auto& [from, to] : std::as_const(near))
                    bands << (from == to ? tr("at %1 GHz").arg(from / 1e9, 0, 'g', 4)
                                         : tr("from %1 to %2 GHz").arg(from / 1e9, 0, 'g', 4).arg(to / 1e9, 0, 'g', 4));
                line += QLatin1Char(' ')
                        + tr("Strips that long are a whole number of half guided wavelengths apart %1 (its eps_eff is %2): "
                             "what they would read there is ill-conditioned, so take the sweep's frequencies away from "
                             "there, or keep these strips and the loss read high.")
                              .arg(bands.join(tr(", and ")))
                              .arg(eps, 0, 'f', 2);
            }
            // (What following it costs, said with it: given 2499 µm, that
            //  microstrip read 22.3 dB/m, and its de-embedded S gave back
            //  0.24 % more than it was given at 30 GHz.)
            line += QLatin1Char(' ')
                    + tr("Read so, the loss is near the line's own, though the de-embedded S may give back a few tenths of a "
                         "per cent more than it is given at the top frequency - said where it does.");
            out.warnings << line;
        }
    }
    if (base.leakFrom > 0)
        out.lines << tr("Nothing of the feed loses, but from %1 GHz the stack carries a second surface wave, into which its "
                        "line may leak: there the line's loss is as its strips read it, not taken as nought.")
                         .arg(base.leakFrom / 1e9, 0, 'g', 4);
    out.length = base.between;
    out.unit = micrometre;
    out.strip = base.strip;
    out.third = base.third;
    for (const Strips& s : std::as_const(sets)) out.tried << s.strip;
    // Up to where they agree, and where first not; the most they differ.
    QList<int> order;
    for (int i = 0; i < frequencies.size(); ++i) order << i;
    std::sort(order.begin(), order.end(), [&frequencies](int a, int b) { return frequencies.at(a) < frequencies.at(b); });
    double offFrom = 0;
    for (const int i : std::as_const(order)) {
        if (out.residual.at(i) > kStripsAgree) {
            offFrom = frequencies.at(i);
            break;
        }
        out.agreedTo = frequencies.at(i);
    }
    for (int i = 0; i < frequencies.size(); ++i)
        if (out.residual.at(i) > out.worst) {
            out.worst = out.residual.at(i);
            out.worstAt = frequencies.at(i);
        }
    double baseAgreed = 0;
    for (const int i : std::as_const(order)) {
        const double f = frequencies.at(i);
        if (base.residual.at(base.indexOf(f)) > kStripsAgree) break;
        baseAgreed = f;
    }

    const int last = int(order.last());
    const double w = 2 * M_PI * frequencies.at(last);
    const double c0 = 1.0 / std::sqrt(kMu0 * kEps0);
    // (Its frequency in GHz from 999.5 MHz up, which rounds to 1 GHz: in
    //  MHz it had read "1.89e+03 MHz", and just under 1 GHz "1e+03 MHz".)
    const QString following = !base.anchored          ? QString()
                              : base.anchor >= 999.5e6 ? tr(" and at %1 GHz to follow the phase up from").arg(figuresText(base.anchor / 1e9, 3))
                                                       : tr(" and at %1 MHz to follow the phase up from").arg(figuresText(base.anchor / 1e6, 3));
    const double thirdStrip = 2 * offset + base.third;
    if (!feed.coplanar) {
        QStringList through;
        for (const Feed::Return& r : feed.returns)
            through << tr("%1 from %2 to %3 µm across").arg(r.metal).arg(r.across0, 0, 'g', 4).arg(r.across1, 0, 'g', 4);
        out.lines << tr("Three strips of the feed, %1 µm wide on %2, %3, %4 and %5 µm long - the third's line %6 times the "
                        "shorter's, to check the other two by - solved at the %7 frequency(ies)%8.%9")
                         .arg(width, 0, 'g', 4)
                         .arg(metal)
                         .arg(micronsText(base.strip))
                         .arg(micronsText(base.strip + base.between))
                         .arg(micronsText(thirdStrip))
                         .arg(base.third / base.between, 0, 'g', 4)
                         .arg(frequencies.size())
                         .arg(following)
                         .arg(through.isEmpty() ? QString()
                                                : tr(" Their ports return through faces at both ends, as the feed's does: %1.")
                                                      .arg(through.join(QStringLiteral("; "))));
    } else {
        QStringList beside;
        for (int k = 0; k < 2; ++k)
            if (feed.ground[k] > 0)
                beside << tr("%1 µm wide %2 µm from it").arg(feed.ground[k], 0, 'g', 4).arg(feed.gap[k], 0, 'g', 4);
        int rows = 0, walls = 0;
        for (const Feed::Via& v : feed.vias) (v.wall ? walls : rows) += 1;
        QStringList what;
        if (rows > 0)
            what << tr("%1 row(s) of vias every %2 µm, the first %3 µm in from each end").arg(rows).arg(feed.pitch, 0, 'g', 4)
                        .arg(offset, 0, 'g', 4);
        if (walls > 0) what << tr("%1 wall(s) of vias").arg(walls);
        const QString vias = what.isEmpty() ? tr("no vias") : what.join(tr(" and "));
        out.lines << tr("Three strips of the coplanar feed on %1 - the signal %2 µm wide, the conductor(s) beside it %3, "
                        "%4 - %5, %6 and %7 µm long, the third's line %8 times the shorter's to check the other two by, "
                        "their ports coplanar too, solved at the %9 frequency(ies)%10.")
                         .arg(metal)
                         .arg(width, 0, 'g', 4)
                         .arg(beside.join(tr(" and ")), vias)
                         .arg(micronsText(base.strip))
                         .arg(micronsText(base.strip + base.between))
                         .arg(micronsText(thirdStrip))
                         .arg(base.third / base.between, 0, 'g', 4)
                         .arg(frequencies.size())
                         .arg(following);
        if (byGaps && chosen <= 0)
            out.lines << tr("There is no ground plane under the stack: the strips as long as eight of the feed's signal and "
                            "gaps, %1 µm, and twice its width, not as eight of the metal's %2 µm over the bottom of the stack.")
                             .arg(span, 0, 'g', 4)
                             .arg(h / micrometre, 0, 'g', 4);
        // (Meshed as the structure was - its mesh's settings, narrow gaps
        //  graded as its own are - so that the cells at a port are the cells
        //  at its own.)
        if (base.facing > 0)
            out.lines << tr("The strips meshed as the structure is: %1 side(s) facing the feed's gaps, their outermost cells "
                            "halved until they are no wider than a quarter of the gap.")
                             .arg(base.facing);
        if (offset > 0)
            out.lines << tr("The port's own discontinuity found to the feed's first via, %1 µm in from its face, where "
                            "the line its rows make begins; the line taken back from there to the face.")
                             .arg(offset, 0, 'g', 4);
    }
    if (!(w > 0))
        out.lines << tr("At 0 Hz: the line its metal's resistance alone, %1 Ohm/m; the port's own discontinuity %2 Ohm in "
                        "series at the port%3.")
                         .arg(figuresText(out.series.at(last), 4))
                         .arg(figuresText(out.discontinuity.at(last)[1].real(), 3))
                         .arg(out.residual.at(last) > kStripsAgree ? tr(" - neither to be trusted: the strips do not agree on one line there")
                                                                   : QString());
    else
    out.lines << tr("At %1 GHz: the line %2 Ohm, eps_eff %3, %4 dB/m (within some %8, its strips' residual over the line "
                    "between them); the port's own discontinuity %5 fF at its face and %6 pH at the port%7.")
                     .arg(frequencies.at(last) / 1e9, 0, 'g', 4)
                     .arg(figuresText(out.impedance.at(last).real(), 4))
                     .arg(figuresText(std::pow(out.gamma.at(last).imag() * c0 / w, 2), 4))
                     .arg(figuresText(20 / std::log(10.0) * out.gamma.at(last).real(), 3))
                     .arg(figuresText(out.discontinuity.at(last)[2].imag() / w * 1e15, 3))
                     .arg(figuresText(out.discontinuity.at(last)[1].imag() / w * 1e12, 3))
                     .arg(out.residual.at(last) > kStripsAgree ? tr(" - neither to be trusted: the strips do not agree on one line there")
                                                               : QString())
                     .arg(figuresText(20 / std::log(10.0) * alphaWithinOf(out, last), 2));
    if (offFrom == 0)
        out.lines << tr("The three agree on one line between two ends alike over the sweep: the third differs from it by "
                        "%1 at most, at %2 GHz.")
                         .arg(out.worst, 0, 'g', 2)
                         .arg(out.worstAt / 1e9, 0, 'g', 4);
    else
        out.lines << tr("From %1 GHz the strips do not agree on one line between two ends alike: the third differs from the "
                        "line the other two read by up to %2, at %3 GHz - the ports at a strip's two ends reach one another "
                        "past the line, through the substrate's surface wave, and the de-embedding is not to be trusted "
                        "there.")
                         .arg(offFrom / 1e9, 0, 'g', 4)
                         .arg(out.worst, 0, 'g', 2)
                         .arg(out.worstAt / 1e9, 0, 'g', 4);
    if (sets.size() > 1) {
        QStringList lengths;
        for (int i = 1; i < sets.size(); ++i) lengths << micronsText(sets.at(i).strip);
        // (Where they agree at none of the frequencies, and where the
        //  shorter are taken at none - "to 0 GHz", "from 0 GHz".)
        const QString agreed = baseAgreed > 0 ? tr("agreed within a percent to %1 GHz").arg(baseAgreed / 1e9, 0, 'g', 4)
                                              : tr("agreed within a percent at none of the frequencies");
        const QString taken = shorterFrom > 0 ? tr("the shorter from %1 GHz").arg(shorterFrom / 1e9, 0, 'g', 4)
                                              : tr("the shorter at none, the longest taken at every one");
        out.lines << tr("Strips of %1 µm %2; shorter ones, %3 µm - none shorter than the "
                        "ports' own fields reach -, were solved beside them, and each frequency is taken from the longest that agree "
                        "within a percent there, else from the longest - %4.")
                         .arg(micronsText(base.strip), agreed, lengths.join(tr(" and ")), taken);
        if (blended > 0)
            out.lines << tr("Where one set of strips takes over from another, the two are blended over 3 % of the frequency "
                            "either side - %1 frequency(ies) -, so that the de-embedded S does not step there.")
                             .arg(blended);
    }
    if (out.strip < whole)
        out.lines << tr("Strips of %1 µm, eight heights and twice the width, were more than a dense solve takes on this "
                        "mesh: they were cut to %2 µm, their ports the nearer and the line they read the less sure. A "
                        "coarser mesh takes them whole.")
                         .arg(micronsText(whole))
                         .arg(micronsText(out.strip));
    if (!base.halfWaves.isEmpty())
        out.lines << tr("At %1 GHz the shorter strip is a whole number of half waves long, where its line gives the "
                        "impedance poorly: the third strip's is taken there.")
                         .arg(base.halfWaves.first() / 1e9, 0, 'g', 4);
    if (!base.gains.isEmpty())
        out.lines << tr("From %1 GHz the line comes out giving back more than it is given: the strips' two ports couple "
                        "through the substrate's surface wave there, which they take for the line's own, and the "
                        "de-embedding is the less sure for it.")
                         .arg(base.gains.first() / 1e9, 0, 'g', 4);
    return out;
}

Calibration calibrate(const Stack& stack, const MeshSettings& how, double top, const Feed& feed,
                      const QList<double>& frequencies, double micrometre, const FullWaveControl* control, double chosen)
{
    Calibration out = calibrateOnce(stack, how, top, feed, frequencies, micrometre, control, chosen);
    // Its strips' solve not converged - an 8.2 mm strip held compressed,
    // past the dense bound -: tried once more with its cells twice as long
    // along them, few enough to solve dense, and said
    // (there was no retry). (Here, not in the solve alone: any caller
    // has it, and a test reaches it - the review of 26ff2805.)
    const bool stopped = control != nullptr && control->stop != nullptr && control->stop->load();
    if (out.ok() || stopped || !out.problems.join(QLatin1Char(' ')).contains(QLatin1String("GMRES"))) return out;
    MeshSettings longer = how;
    longer.stretch = std::max(2 * how.stretch, 8.0);
    Calibration again = calibrateOnce(stack, longer, top, feed, frequencies, micrometre, control, chosen);
    if (!again.ok()) return out;
    again.lines.prepend(tr("Its strips solved again with cells %1 times as long as wide along them: with cells as the "
                           "structure's they did not converge (%2).")
                            .arg(longer.stretch, 0, 'g', 3)
                            .arg(out.problems.join(QLatin1Char(' '))));
    return again;
}

QStringList stripsEndStatic(const Calibration& calibration, const FullWave& structure)
{
    QStringList out;
    for (const QString& w : calibration.endsStatic)
        if (!structure.endsStatic.contains(w)) out << tr("Its feed's calibration strips, each on its one metal: %1").arg(w);
    return out;
}

QStringList shortFeedWarnings(const FullWave& solved, const QList<bool>& beside)
{
    QStringList out;
    for (const QList<int>& group :
         shortFeedsOf(solved, [&](int p) { return beside.value(p) ? QStringLiteral("beside") : QStringLiteral("alone"); })) {
        const PortDeembedding& said = solved.deembedding.at(group.first());
        QStringList owners;
        for (const int p : group) owners << tr("%1's").arg(solved.portNames.at(p));
        const bool one = group.size() == 1;
        const QString feed = micronsText(said.feedLength), reach = micronsText(said.reach);
        const int share = int(std::round(100 * said.feedLength / said.reach));
        if (beside.value(group.first()))
            out << (one ? tr("%1 feed runs straight for %2 µm in from its face, %3 % of the some %4 µm the port's own "
                                      "field reaches along it")
                                 : tr("%1 feeds each run straight for %2 µm in from their faces, %3 % of the some %4 µm each "
                                      "port's own field reaches along its feed"))
                                    .arg(namesText(owners), feed)
                                    .arg(share)
                                    .arg(reach)
                                + tr(" - half its strips' length made, as they are held to: what lies past that, another "
                                     "port's own field where the line ends at one, is in what the strips found of the port "
                                     "alone, and the de-embedding is out by it - more as the feed is the shorter and the "
                                     "frequency the higher. For example, a coplanar line 50 µm wide in gaps of 25 µm on "
                                     "254 µm of alumina, its reach 450 µm: 400 µm of it de-embedded read eps_eff 0.5 % high "
                                     "and its loss 30 % low at 88 GHz; ten in a chain were 0.24 dB and 2.3 degrees off the "
                                     "line solved whole; 300 µm gave back more than it was given. A feed as long takes it "
                                     "out.");
        else
            // (How much it moves the answer is said by how short the feed is,
            //  not as "not to be trusted at any frequency": a spiral with feeds
            //  at nine tenths of the reach moved its L and Q by a few tenths of
            //  a per cent to 15 GHz, 1.4 % at 30.)
            out << (one ? tr("%1 feed is as wide as its face and alone for %2 µm in from it, %3 % of the some %4 µm "
                                      "the port's own field reaches along it")
                                 : tr("%1 feeds are each as wide as their faces and alone for %2 µm in from them, %3 % of the "
                                      "some %4 µm each port's own field reaches along its feed"))
                                    .arg(namesText(owners), feed)
                                    .arg(share)
                                    .arg(reach)
                                + tr(" - four heights over the ground and its width: the port's own discontinuity there is "
                                     "not quite the one its strips find, and the de-embedding leaves the difference in. It "
                                     "grows as the feed is the shorter and the frequency the higher: for example, a spiral's "
                                     "feeds at nine tenths of the reach moved its L and Q by a few tenths of a per cent to "
                                     "15 GHz, 1.4 % at 30. A feed as long takes it out.");
    }
    return out;
}

QStringList shortFeedNotes(const FullWave& solved)
{
    QStringList out;
    for (const QList<int>& group : shortFeedsOf(solved)) {
        const PortDeembedding& d = solved.deembedding.at(group.first());
        QStringList names;
        for (const int p : group) names << solved.portNames.at(p);
        out << (group.size() == 1 ? tr("%1 de-embedded on a feed of %2 µm, short of the some %3 µm its own field reaches "
                                       "along it: its de-embedding is out by it, more as the frequency is the higher")
                                  : tr("%1 de-embedded on feeds of %2 µm each, short of the some %3 µm each one's own field "
                                       "reaches along it: their de-embedding is out by it, more as the frequency is the higher"))
                   .arg(namesText(names), micronsText(d.feedLength), micronsText(d.reach));
    }
    return out;
}

QStringList deembeddingNotes(const FullWave& solved)
{
    QStringList out;
    // Where each reference plane is - a port's definition is where
    // comparisons with other solvers go wrong.
    QStringList planes;
    for (int p = 0; p < solved.portNames.size(); ++p) {
        const PortDeembedding d = solved.deembedding.value(p);
        const QString name = solved.portNames.at(p);
        const QString along = d.givenLine ? tr("along a given line of %1 Ohm, eps_eff %2")
                                                .arg(d.impedance.real(), 0, 'g', 4).arg(d.epsEff, 0, 'g', 4)
                                          : tr("along its feed");
        // (One that names its returns is a source between its cells and
        //  theirs: a probe's own loop, its tips up to it, is not in it.)
        if (!d.done && solved.namesReturns.value(p))
            planes << tr("%1's at the cells it drives and those it returns through, a source between them: the probe's "
                         "own loop not in it")
                          .arg(name);
        // (An edge port's stubs from its face in to its cells carry their
        //  sheet's impedance, not their own field: its R's plane is at
        //  the face, its reactance's still at the cells' centres -
        //  addPortStubs().)
        else if (!d.done && solved.faceWidths.value(p) > 0)
            planes << tr("%1's at its face for its resistance - the way in to the centres of the cells it drives in "
                         "its impedance - and at those centres for its reactance, its series L short by half its end "
                         "cells")
                          .arg(name);
        else if (!d.done)
            planes << tr("%1's at the centres of the cells it drives").arg(name);
        // (Moved along its line from where the solve put it, an edge
        //  port's alone having a De-embed: its face for R, the cells'
        //  centres for the reactance.)
        else if (!d.calibrated)
            planes << tr("%1's %2 µm %3 from its face for its resistance and from the centres of the cells it drives "
                         "for its reactance, %4, its own discontinuity left in")
                          .arg(name)
                          .arg(std::abs(d.shift) * 1e6, 0, 'g', 4)
                          .arg(d.shift > 0 ? tr("in") : tr("out"), along);
        else if (d.shift == 0)
            planes << tr("%1's at its edge, its own discontinuity taken out").arg(name);
        else
            planes << tr("%1's %2 µm %3 from its edge %4, its own discontinuity taken out")
                          .arg(name)
                          .arg(std::abs(d.shift) * 1e6, 0, 'g', 4)
                          .arg(d.shift > 0 ? tr("in") : tr("out"), along);
    }
    out << tr("The reference planes: %1").arg(planes.join(QStringLiteral("; ")));
    out << shortFeedNotes(solved);
    return out;
}

FullWave deembedded(const FullWave& solved, const QList<Deembedding>& ports)
{
    FullWave out = solved;
    if (!solved.ok()) return out;
    const int np = int(solved.portNames.size());
    bool any = false;
    for (int p = 0; p < std::min(np, int(ports.size())); ++p) any = any || ports.at(p).any();
    if (!any) return out;
    out.zSolved = solved.z;
    out.z.clear();
    out.s.clear();
    out.asymmetry = out.gain = out.gainAt = 0;
    out.deembedding = QList<PortDeembedding>(np);
    // What the structure as solved gives back at each frequency, beside what
    // de-embedded it does: a de-embedding that gives back where the
    // structure does not is the de-embedding's.
    QList<double> solvedGiven;
    int worst = -1;
    const int top = int(std::max_element(solved.frequencies.begin(), solved.frequencies.end()) - solved.frequencies.begin());
    QList<double> gave(np, 0.0);   // Np/m: the most each port's line was read as giving back
    const double c0 = 1.0 / std::sqrt(kMu0 * kEps0);
    for (int k = 0; k < solved.frequencies.size(); ++k) {
        const double f = solved.frequencies.at(k), w = 2 * M_PI * f;
        Eigen::VectorXcd a = Eigen::VectorXcd::Ones(np), b = Eigen::VectorXcd::Zero(np), c = Eigen::VectorXcd::Zero(np),
                         d = Eigen::VectorXcd::Ones(np);
        for (int p = 0; p < std::min(np, int(ports.size())); ++p) {
            const Deembedding& each = ports.at(p);
            if (!each.any()) continue;
            // Its own discontinuity, where strips of its feed found it; and
            // the line its reference plane moves along: the feed's, or one
            // given (lossless, gamma = j w sqrt(eps)/c0).
            const bool calibrated = each.calibration != nullptr && each.calibration->ok();
            const bool given = each.impedance > 0 && each.eps > 0;
            Chain e = {Complex(1, 0), Complex(0, 0), Complex(0, 0), Complex(1, 0)};
            Complex gamma(0, w * std::sqrt(std::max(each.eps, 0.0)) / c0), impedance(each.impedance, 0);
            double series = -1;   // Ohm/m: at 0 Hz, the feed's line's resistance; else none
            int i = -1;
            if (calibrated) {
                i = each.calibration->indexOf(f);
                if (i < 0) {
                    out.problems << tr("%1's calibration was not solved at %2 GHz.").arg(solved.portNames.at(p)).arg(f / 1e9, 0, 'g', 6);
                    return out;
                }
                e = each.calibration->discontinuity.at(i);
                if (!given && !(f > 0)) {
                    // (At 0 Hz the line its metal's resistance alone:
                    //  Calibration::series.)
                    series = each.calibration->series.value(i);
                } else if (!given) {
                    gamma = each.calibration->gamma.at(i);
                    impedance = each.calibration->impedance.at(i);
                    // A line gives nothing back: where the strips read it as
                    // gaining - their own two ends coupling past it, which a
                    // longer pair of strips reads less of - a plane is moved
                    // along it as losing nothing (-2 to -6 dB/m of a perfect metal's line at 60 GHz from
                    // two lines 0.9 mm apart, -1.6 from strips 1.8 mm apart).
                    if (gamma.real() < 0) {
                        gave[p] = std::min(gave.at(p), gamma.real());
                        gamma = Complex(0, gamma.imag());
                    }
                }
            }
            const Chain line = series >= 0 ? Chain{Complex(1, 0), Complex(series * each.shift, 0), Complex(0, 0), Complex(1, 0)}
                                           : lineOf(gamma, impedance, each.shift);
            const Chain total = each.shift != 0 ? times(e, line) : e;
            a(p) = total[0];
            b(p) = total[1];
            c(p) = total[2];
            d(p) = total[3];
            if (k == top) {
                PortDeembedding& said = out.deembedding[p];
                said.done = true;
                said.calibrated = calibrated;
                said.givenLine = given;
                said.shift = each.shift;
                said.length = calibrated ? each.calibration->strip : 0;
                said.longer = calibrated ? each.calibration->strip + each.calibration->length : 0;
                said.coplanar = calibrated && each.calibration->feed.coplanar;
                said.firstVia = calibrated ? each.calibration->feed.offset() : 0;
                said.impedance = series >= 0 ? Complex(std::numeric_limits<double>::infinity(), 0) : impedance;
                // (At 0 Hz - the sweep that is of it alone - no phase, no
                //  reactance: nought, and its resistances said.)
                said.epsEff = w > 0 ? std::pow(gamma.imag() * c0 / w, 2) : given ? each.eps : 0.0;
                said.alpha = gamma.real();
                said.shuntC = w > 0 ? e[2].imag() / w : 0.0;
                said.seriesL = w > 0 ? e[1].imag() / w : 0.0;
                said.seriesR = w > 0 ? 0.0 : e[1].real();
                said.lineR = std::max(series, 0.0);
                said.feedLength = solved.feeds.value(p).length;
                if (calibrated) {
                    const Calibration& cal = *each.calibration;
                    said.agreedTo = cal.agreedTo;
                    said.worst = cal.worst;
                    said.worstAt = cal.worstAt;
                    for (int j = 0; j < cal.frequencies.size(); ++j)
                        if (cal.residual.value(j) > kStripsAgree && (said.offFrom == 0 || cal.frequencies.at(j) < said.offFrom))
                            said.offFrom = cal.frequencies.at(j);
                    said.topAgrees = cal.residual.value(i) <= kStripsAgree;
                    said.strips = cal.tried;
                    said.third = 2 * cal.feed.offset() + cal.third;
                    said.reach = cal.reach;
                    if (!given && f > 0) said.alphaWithin = alphaWithinOf(cal, i);
                }
            }
        }
        // In waves, each port's F its own two-port in its reference at both
        // ends: S = E11 + E12 S' (1 - E22 S')^-1 E21, so
        //     S' = (1 + X E22)^-1 X,   X = E12^-1 (S - E11) E21^-1.
        // In Z, as it was, (A - Z C)^-1 (Z D - B) is no number where the
        // two planes meet and what is between them is a thru - which has no
        // Z: a line de-embedded half way from each end came out 59 % active
        // (its own thru meshed as its strips).
        const MatrixC measured = matrixOf(solved.s.at(k));
        Eigen::VectorXcd e11(np), e12(np), e21(np), e22(np);
        for (int p = 0; p < np; ++p) {
            const double r = out.references.at(p);
            const Complex den = a(p) + b(p) / r + c(p) * r + d(p);
            e11(p) = (a(p) + b(p) / r - c(p) * r - d(p)) / den;
            e12(p) = 2.0 * (a(p) * d(p) - b(p) * c(p)) / den;
            e21(p) = 2.0 / den;
            e22(p) = (-a(p) + b(p) / r - c(p) * r + d(p)) / den;
        }
        MatrixC x = measured;
        x.diagonal() -= e11;
        x = e12.cwiseInverse().asDiagonal() * x * e21.cwiseInverse().asDiagonal();
        MatrixC grown = x * e22.asDiagonal();
        grown.diagonal().array() += 1.0;
        const MatrixC s = Eigen::PartialPivLU<MatrixC>(grown).solve(x);
        if (!s.allFinite()) {
            out.problems << tr("De-embedding at %1 GHz came to nothing finite.").arg(f / 1e9, 0, 'g', 6);
            return out;
        }
        out.s << rowsOf(s);
        // Z from it, R^1/2 (1 - S)^-1 (1 + S) R^1/2: none worth the name for
        // a thru, whose S stands. (At 0 Hz with infinite terms between ports
        // open there: impedanceOfScattering().)
        if (!(f > 0)) {
            out.z << impedanceOfScattering(rowsOf(s), out.references);
        } else {
            Eigen::VectorXd root(np);
            for (int p = 0; p < np; ++p) root(p) = std::sqrt(out.references.at(p));
            MatrixC minus = -s, plus = s;
            minus.diagonal().array() += 1.0;
            plus.diagonal().array() += 1.0;
            const auto scale = root.cast<Complex>().asDiagonal();
            out.z << rowsOf(scale * Eigen::PartialPivLU<MatrixC>(minus).solve(plus) * scale);
        }
        const double largest = s.cwiseAbs().maxCoeff();
        if (largest > 0) out.asymmetry = std::max(out.asymmetry, (s - s.transpose()).cwiseAbs().maxCoeff() / largest);
        const Eigen::SelfAdjointEigenSolver<MatrixC> eig(s.adjoint() * s);
        if (eig.info() == Eigen::Success && eig.eigenvalues().maxCoeff() - 1 > out.gain) {
            out.gain = eig.eigenvalues().maxCoeff() - 1;
            out.gainAt = f;
            worst = k;
        }
        const Eigen::SelfAdjointEigenSolver<MatrixC> raw(measured.adjoint() * measured);
        solvedGiven << (raw.info() == Eigen::Success ? raw.eigenvalues().maxCoeff() - 1 : 0.0);
    }
    for (int p = 0; p < np; ++p) {
        if (gave.at(p) < 0) out.deembedding[p].gave = gave.at(p);
        const PortDeembedding& said = out.deembedding.at(p);
        if (!said.done) continue;
        const QString plane = said.shift == 0 ? tr("at its face")
                                              : tr("moved %1 µm %2 from its face").arg(std::abs(said.shift) * 1e6, 0, 'g', 4)
                                                    .arg(said.shift > 0 ? tr("in") : tr("out"));
        // (A sweep of 0 Hz alone: its feed's line its metal's resistance,
        //  its own discontinuity a series resistance.)
        const bool dc = !(solved.frequencies.at(top) > 0);
        const QString line = dc && said.calibrated && !said.givenLine
                                 ? tr("along its feed's line, its metal's resistance alone, %1 Ohm/m").arg(said.lineR, 0, 'g', 4)
                                 : tr("%1 a line of %2 Ohm, eps_eff %3")
                                       .arg(said.givenLine ? tr("along a given line,") : tr("along"))
                                       .arg(said.impedance.real(), 0, 'g', 4)
                                       .arg(said.epsEff, 0, 'g', 4);
        const QString gaining = gave.at(p) < 0 && said.shift != 0 ? tr(" - which its strips read as giving back up to %1 dB/m, their own ends "
                                                    "coupling past it, and which is moved along as losing nothing")
                                                     .arg(-20 / std::log(10.0) * gave.at(p), 0, 'g', 3)
                                               : QString();
        // (Given at the top: where its strips do not agree there, said so.)
        const QString untrusted = said.calibrated && !said.topAgrees
                                      ? tr(" - %1 not to be trusted at %2 GHz: its strips do not agree on one line from %3 GHz")
                                            .arg(said.givenLine || said.shift == 0 ? tr("its own discontinuity") : tr("its own discontinuity and the line"))
                                            .arg(solved.frequencies.at(top) / 1e9, 0, 'g', 4)
                                            .arg(said.offFrom / 1e9, 0, 'g', 4)
                                      : QString();
        if (said.calibrated && dc)
            out.lines << tr("%1 de-embedded: its own discontinuity, %2 Ohm in series at the port at 0 Hz, taken out by two "
                            "strips of its %3feed, %4 and %5 µm long; its reference plane %6%7%8.")
                             .arg(solved.portNames.at(p))
                             .arg(said.seriesR, 0, 'g', 3)
                             .arg(said.coplanar ? tr("coplanar ") : QString())
                             .arg(micronsText(said.length))
                             .arg(micronsText(said.longer))
                             .arg(plane, said.shift == 0 ? QString() : QStringLiteral(" ") + line)
                             .arg(untrusted);
        else if (said.calibrated)
            out.lines << tr("%1 de-embedded: its own discontinuity, %2 fF at its face and %3 pH at the port at %4 GHz, taken "
                            "out by two strips of its %5feed, %6 and %7 µm long; its reference plane %8%9%10%11.")
                             .arg(solved.portNames.at(p))
                             .arg(said.shuntC * 1e15, 0, 'g', 3)
                             .arg(said.seriesL * 1e12, 0, 'g', 3)
                             .arg(solved.frequencies.at(top) / 1e9, 0, 'g', 4)
                             .arg(said.coplanar ? tr("coplanar ") : QString())
                             .arg(micronsText(said.length))
                             .arg(micronsText(said.longer))
                             .arg(plane, said.shift == 0 ? QString() : QStringLiteral(" ") + line, gaining)
                             .arg(untrusted);
        else
            out.lines << tr("%1's reference plane %2 %3; its own discontinuity left in, as solved.")
                             .arg(solved.portNames.at(p), plane, line);
    }
    // What makes it not to be trusted, said aloud: strips that do not agree
    // on one line, a feed shorter than the port's own field reaches - the
    // MOM capacitor of the phase E check, its feeds 50 µm long over a ground
    // 305 µm down - and a de-embedding that gives back where the structure
    // as solved does not.
    for (int p = 0; p < std::min(np, int(ports.size())); ++p) {
        const PortDeembedding& said = out.deembedding.at(p);
        const Calibration* cal = ports.at(p).calibration;
        if (!said.done || !said.calibrated || cal == nullptr) continue;
        if (said.offFrom > 0)
            out.warnings << tr("%1's calibration strips do not agree on one line from %2 GHz - the third differs from the "
                               "line the other two read by up to %3, at %4 GHz: its de-embedding is not to be trusted there.")
                                .arg(solved.portNames.at(p))
                                .arg(said.offFrom / 1e9, 0, 'g', 4)
                                .arg(said.worst, 0, 'g', 2)
                                .arg(said.worstAt / 1e9, 0, 'g', 4);
    }
    // (A feed shorter than its reach, said once of the ports whose feeds
    //  read alike - a symmetric line's two -: coplanar or returning beside
    //  it, held to its strips' reach, or alone over a ground.)
    QList<bool> beside;
    for (int p = 0; p < out.deembedding.size(); ++p) {
        const Calibration* cal = p < ports.size() ? ports.at(p).calibration : nullptr;
        beside << (out.deembedding.at(p).coplanar || (cal != nullptr && !cal->feed.returns.isEmpty()));
    }
    out.warnings << shortFeedWarnings(out, beside);
    if (out.gain > 1e-6 && worst >= 0 && solvedGiven.value(worst) < 0.5 * out.gain)
        out.warnings << tr("De-embedded, it gives back %1 % more than it is given at %2 GHz, where as solved it gives back "
                           "%3: that is the de-embedding's, not the structure's.")
                            .arg(100 * out.gain, 0, 'g', 3)
                            .arg(out.gainAt / 1e9, 0, 'g', 4)
                            .arg(solvedGiven.value(worst) > 1e-6 ? tr("%1 %").arg(100 * solvedGiven.value(worst), 0, 'g', 3)
                                                                   : tr("nothing"));
    out.lines << out.warnings.mid(solved.warnings.size());
    return out;
}

} // namespace qucs_s::rf25
