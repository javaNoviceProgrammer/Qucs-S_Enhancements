/*
 * fem_eme.cpp - light through a 2D model's waveguides by eigenmode
 *               expansion (fem_eme.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_eme.h"

#include "fem_model.h"

#include <Eigen/Dense>

#include <QCoreApplication>
#include <QDataStream>
#include <QElapsedTimer>
#include <QIODevice>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>

namespace qucs_s::fem {

namespace {

using cd = std::complex<double>;
constexpr double C0 = 299792458.0;
constexpr double Mu0 = 1.25663706127e-6;
constexpr double Eps0 = 8.8541878188e-12;
const cd J(0, 1);
const double NaN = std::numeric_limits<double>::quiet_NaN();
// The most cells a device is cut into (each a cut of the device solved).
constexpr int kMostCells = 50000;

QString tr(const char* text)
{
    return QCoreApplication::translate("Eme2D", text);
}

/// Gauss-Legendre's rule of \a n points (1 to 5) on [0, 1]: (t, weight).
const std::vector<std::array<double, 2>>& gaussRule(int n)
{
    static const std::array<std::vector<std::array<double, 2>>, 5> rules = [] {
        // (On [-1, 1]: point, weight.)
        const std::vector<std::vector<std::array<double, 2>>> onSym = {
            {{0.0, 2.0}},
            {{-0.5773502691896257, 1.0}, {0.5773502691896257, 1.0}},
            {{-0.7745966692414834, 0.5555555555555556}, {0.0, 0.8888888888888888}, {0.7745966692414834, 0.5555555555555556}},
            {{-0.8611363115940526, 0.3478548451374538},
             {-0.3399810435848563, 0.6521451548625461},
             {0.3399810435848563, 0.6521451548625461},
             {0.8611363115940526, 0.3478548451374538}},
            {{-0.9061798459386640, 0.2369268850561891},
             {-0.5384693101056831, 0.4786286704993665},
             {0.0, 0.5688888888888889},
             {0.5384693101056831, 0.4786286704993665},
             {0.9061798459386640, 0.2369268850561891}}};
        std::array<std::vector<std::array<double, 2>>, 5> out;
        for (std::size_t k = 0; k < 5; ++k)
            for (const auto& p : onSym[k]) out[k].push_back({0.5 + 0.5 * p[0], 0.5 * p[1]});
        return out;
    }();
    return rules[std::size_t(std::clamp(n, 1, 5) - 1)];
}

/// Lagrange's shapes of \a order (1 or 2) at t in [0, 1] and their
/// derivatives in t: the element's left node, (its middle,) its right.
void shapes(int order, double t, double N[3], double dN[3])
{
    if (order == 1) {
        N[0] = 1 - t;
        N[1] = t;
        dN[0] = -1;
        dN[1] = 1;
        return;
    }
    N[0] = (1 - t) * (1 - 2 * t);
    N[1] = 4 * t * (1 - t);
    N[2] = t * (2 * t - 1);
    dN[0] = 4 * t - 3;
    dN[1] = 4 - 8 * t;
    dN[2] = 4 * t - 1;
}

/// The element of rising ends \a x that holds \a u (the first or the last
/// beyond them).
int elementOf(const std::vector<double>& x, double u)
{
    const int E = int(x.size()) - 1;
    const int e = int(std::upper_bound(x.begin(), x.end(), u) - x.begin()) - 1;
    return std::clamp(e, 0, std::max(0, E - 1));
}

bool sameSignature(const std::vector<cd>& a, const std::vector<cd>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::abs(a[i] - b[i]) > 1e-9 * std::max(1.0, std::max(std::abs(a[i]), std::abs(b[i])))) return false;
    return true;
}

/// The cuts solved, kept (fem_eme_core.h): keyed by their mesh, its media,
/// the settings that make their modes and the frequency.
EmeCutCache<EmeCutModes>& cutCache()
{
    static EmeCutCache<EmeCutModes> cache(std::size_t(1) << 30);
    return cache;
}

} // namespace

// ------------------------------------------------------------------ the cut

bool EmeCut::sameAs(const EmeCut& o, double tolerance) const
{
    if (pieces.size() != o.pieces.size()) return false;
    if (std::abs(u0 - o.u0) > tolerance || std::abs(u1 - o.u1) > tolerance) return false;
    if (std::abs(bendRadius - o.bendRadius) > tolerance || std::abs(bendCenter - o.bendCenter) > tolerance) return false;
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        const Piece &a = pieces[i], &b = o.pieces[i];
        if (a.domain != b.domain || std::abs(a.u0 - b.u0) > tolerance || std::abs(a.u1 - b.u1) > tolerance) return false;
    }
    return true;
}

EmeCut cutAcross2D(const Topology& topology, QPointF origin, QPointF across, double u0, double u1, QString* error)
{
    EmeCut cut;
    cut.u0 = u0;
    cut.u1 = u1;
    cut.origin = origin;
    cut.across = across;
    if (!(u1 > u0)) {
        if (error) *error = tr("the window of the cut is empty");
        return cut;
    }
    const QPointF N(across.y(), -across.x());
    std::vector<double> us{u0, u1};
    for (const Topology::Segment& seg : topology.segments) emeLineCrossings(topology, seg, origin, across, N, us);
    const double tol = 1e-9 * std::max({1.0, std::abs(u0), std::abs(u1), u1 - u0});
    std::sort(us.begin(), us.end());
    std::vector<double> ends;
    for (double u : us) {
        if (u < u0 - tol || u > u1 + tol) continue;
        const double v = std::clamp(u, u0, u1);
        if (ends.empty() || v - ends.back() > tol) ends.push_back(v);
    }
    for (std::size_t i = 0; i + 1 < ends.size(); ++i) {
        const double ua = ends[i], ub = ends[i + 1];
        if (ub - ua <= tol) continue;
        const double um = (ua + ub) / 2;
        const int d = topology.domainAt(cut.at(um));
        if (d < 0) {
            if (error)
                *error = tr("the cut's window reaches outside the geometry at u = %1 (%2, %3 in the geometry's unit): give it a window inside "
                            "it, or a domain round the guides (the cladding)")
                             .arg(formatNumber(um, 6), formatNumber(cut.at(um).x(), 6), formatNumber(cut.at(um).y(), 6));
            cut.pieces.clear();
            return cut;
        }
        if (!cut.pieces.empty() && cut.pieces.back().domain == d && std::abs(cut.pieces.back().u1 - ua) <= tol) cut.pieces.back().u1 = ub;
        else cut.pieces.push_back({ua, ub, d});
    }
    if (cut.pieces.empty() && error) *error = tr("the cut crosses no domain");
    return cut;
}

// ---------------------------------------------------------------- the modes

cd EmeCutModes::stretch(double u) const
{
    if (!(sigma0 > 0) || !(depth > 0)) return 1.0;
    double d = 0;
    if (u < inner0) d = inner0 - u;
    else if (u > inner1) d = u - inner1;
    else return 1.0;
    const double xi = std::clamp(d / depth, 0.0, 1.0);
    return cd(1.0, -sigma0 * xi * xi);
}

cd EmeCutModes::bend(double u) const
{
    if (!(cut.bendRadius > 0)) return 1.0;
    // (Its distance from the axis along the cut stretched: u + ∫ (s - 1) du
    // from the window's edge - the bend's own radiation's PML, r/R analytic
    // in it.)
    cd stretched = u;
    if (sigma0 > 0 && depth > 0) {
        if (u > inner1) stretched -= J * sigma0 * std::pow(std::min(u - inner1, depth), 3) / (3 * depth * depth);
        else if (u < inner0) stretched += J * sigma0 * std::pow(std::min(inner0 - u, depth), 3) / (3 * depth * depth);
    }
    return (cut.bendCenter > 0 ? cut.bendCenter - stretched : stretched - cut.bendCenter) / cut.bendRadius;
}

bool EmeCutModes::inWindow(int m) const
{
    if (m < 0 || m >= count()) return false;
    const cd n = neff(m);
    const double layered = std::size_t(m) < inLayers.size() ? inLayers[std::size_t(m)] : 0.0;
    return layered < 0.5 && std::abs(n.imag()) <= 0.05 * std::max(std::abs(n.real()), 1e-12);
}

QString EmeCutModes::label(int m) const
{
    if (!inWindow(m)) return QStringLiteral("PML%1").arg(m + 1);
    int k = 0;
    for (int i = 0; i < m; ++i)
        if (inWindow(i)) ++k;
    return (hz ? QStringLiteral("TM") : QStringLiteral("TE")) + QString::number(k);
}

int EmeCutModes::find(const QString& text) const
{
    const QString t = text.trimmed().toUpper();
    bool numeric = false;
    const int n = t.toInt(&numeric);
    if (numeric) {
        // (The n-th of the window's modes, by index.)
        int k = 0;
        for (int m = 0; m < count(); ++m)
            if (inWindow(m) && ++k == n) return m;
        return -1;
    }
    for (int m = 0; m < count(); ++m)
        if (label(m) == t) return m;
    return -1;
}

void EmeCutModes::valuesAt(int e, double u, Eigen::RowVectorXcd& f) const
{
    const double t = (u - x[std::size_t(e)]) / (x[std::size_t(e) + 1] - x[std::size_t(e)]);
    double N[3], dN[3];
    shapes(order, t, N, dN);
    f = Eigen::RowVectorXcd::Zero(count());
    for (int k = 0; k <= order; ++k) f += N[k] * F.row(order * e + k);
}

cd EmeCutModes::valueAt(int m, double u) const
{
    if (x.size() < 2 || u < x.front() || u > x.back() || m < 0 || m >= count()) return 0.0;
    const int e = elementOf(x, u);
    Eigen::RowVectorXcd f;
    valuesAt(e, u, f);
    return f(m);
}

EmeCutModes solveCutModes(const EmeCut& cut, double frequency, double unitScale, const Eme2DSettings& st, const EmeMediumAt& medium,
                          QString* error)
{
    EmeCutModes m;
    m.cut = cut;
    m.hz = st.hz;
    m.frequency = frequency;
    m.k0 = 2 * M_PI * frequency / C0;
    m.unitScale = unitScale;
    m.order = st.order == 1 ? 1 : 2;
    if (cut.pieces.empty() || !(frequency > 0)) {
        *error = cut.pieces.empty() ? tr("the cut crosses no domain") : tr("no frequency to solve at");
        return m;
    }
    const double k0 = m.k0, omega = 2 * M_PI * frequency;
    const double lambda = st.meshWavelength > 0 ? st.meshWavelength : C0 / frequency;
    auto indexOf = [](const EmeMedium& md) { return std::sqrt(std::max(1.0, std::abs(md.q / md.pt))); };
    auto sizeIn = [&](const EmeMedium& md) { return lambda / (indexOf(md) * std::max(st.resolution, 1.0)) / unitScale; };
    // Each piece's elements: λ0/(n N) long or less, four at least.
    std::vector<EmeMedium> pieceMedium;
    for (const EmeCut::Piece& p : cut.pieces) {
        EmeMedium md;
        QString why;
        if (!medium(p.domain, cut.at((p.u0 + p.u1) / 2), cut.across, &md, &why)) {
            *error = why;
            return m;
        }
        pieceMedium.push_back(md);
    }
    const bool absorbing = st.sides == QLatin1String("absorbing"), pml = st.sides == QLatin1String("pml");
    const double T = absorbing || pml ? st.layerThickness : 0.0;
    if ((absorbing || pml) && !(T > 0)) {
        *error = tr("the walls' layer has no thickness");
        return m;
    }
    m.inner0 = cut.u0;
    m.inner1 = cut.u1;
    m.depth = pml ? T : 0.0;
    // The layers' media: the window's edges', read just inside them.
    EmeMedium edge[2];
    const double inside = 1e-9 * std::max(1.0, cut.u1 - cut.u0);
    if (T > 0)
        for (int side = 0; side < 2; ++side) {
            const EmeCut::Piece& p = side == 0 ? cut.pieces.front() : cut.pieces.back();
            QString why;
            if (!medium(p.domain, cut.at(side == 0 ? cut.u0 + inside : cut.u1 - inside), cut.across, &edge[side], &why)) {
                *error = why;
                return m;
            }
        }
    // The elements' ends, and by element its medium and whether in a layer.
    std::vector<double>& x = m.x;
    std::vector<EmeMedium> media;
    std::vector<char>& layer = m.layer;
    const int steps = absorbing ? std::clamp(st.absorberLayers, 1, 20) : 1;
    // A layer's medium in its step from the window out (1 to steps): an
    // absorber's ε that of n - jκ, κ growing as the square of the depth.
    auto layerMedium = [&](int side, int step) {
        EmeMedium md = edge[side];
        if (!absorbing) return md;
        const double kappa = st.absorberKappa * double(step * step) / double(steps * steps);
        const cd eps = st.hz ? 1.0 / md.pn : md.q;
        const double n0 = std::sqrt(std::max(1e-12, eps.real()));
        const cd r = std::pow(cd(n0, -kappa) / n0, 2);
        if (st.hz) {
            md.pt /= r;
            md.pn /= r;
        } else
            md.q *= r;
        return md;
    };
    // (Each step its elements, two at least.)
    auto layerElements = [&](int side) { return steps * std::max(2, int(std::ceil(T / steps / sizeIn(edge[side]) - 1e-9))); };
    if (T > 0) {
        const int n = layerElements(0), per = n / steps;
        x.push_back(cut.u0 - T);
        for (int k = 0; k < n; ++k) {
            // (Element k from the outside in: n - 1 - k from the window.)
            x.push_back(k + 1 == n ? cut.u0 : cut.u0 - T + T * (k + 1) / n);
            media.push_back(layerMedium(0, (n - 1 - k) / per + 1));
            layer.push_back(1);
        }
    } else
        x.push_back(cut.u0);
    for (std::size_t i = 0; i < cut.pieces.size(); ++i) {
        const EmeCut::Piece& p = cut.pieces[i];
        const int n = std::max(4, int(std::ceil((p.u1 - p.u0) / sizeIn(pieceMedium[i]) - 1e-9)));
        for (int k = 1; k <= n; ++k) {
            x.push_back(k == n ? p.u1 : p.u0 + (p.u1 - p.u0) * k / n);
            // (Each element's medium at its middle: a material of x or y.)
            const double um = p.u0 + (p.u1 - p.u0) * (k - 0.5) / n;
            EmeMedium md;
            QString why;
            if (!medium(p.domain, cut.at(um), cut.across, &md, &why)) {
                *error = why;
                return m;
            }
            media.push_back(md);
            layer.push_back(0);
        }
    }
    if (T > 0) {
        const int n = layerElements(1), per = n / steps;
        for (int k = 0; k < n; ++k) {
            x.push_back(cut.u1 + T * (k + 1) / n);
            media.push_back(layerMedium(1, k / per + 1));
            layer.push_back(1);
        }
    }
    const int E = int(x.size()) - 1;
    if (E < 1 || int(media.size()) != E) {
        *error = tr("the cut's mesh is empty");
        return m;
    }
    for (const EmeMedium& md : media) {
        m.pt.push_back(md.pt);
        m.pn.push_back(md.pn);
        m.q.push_back(md.q);
    }
    if (pml) m.sigma0 = 1.5 * std::log(1 / std::clamp(st.pmlReflection, 1e-300, 0.999)) / (k0 * T * unitScale);
    // A cut solved before: its mesh, media, walls and frequency alike.
    QByteArray key;
    {
        QDataStream out(&key, QIODevice::WriteOnly);
        out << frequency << unitScale << int(st.hz) << m.order << st.modes << st.sides << T << st.absorberKappa << steps << st.pmlReflection
            << int(st.openLow) << int(st.openHigh) << cut.bendRadius << cut.bendCenter;
        // (Its element ends to 1e-9 of its span: a geometry's union leaves
        // 0.6 as 0.59999999999999987 at one length and 0.60000000000000031
        // at the next - the same cut.)
        const double q = 1e-9 * (x.back() - x.front());
        for (double v : x) out << qint64(std::llround(v / q));
        for (int e = 0; e < E; ++e)
            out << m.pt[std::size_t(e)].real() << m.pt[std::size_t(e)].imag() << m.pn[std::size_t(e)].real() << m.pn[std::size_t(e)].imag()
                << m.q[std::size_t(e)].real() << m.q[std::size_t(e)].imag() << int(layer[std::size_t(e)]);
    }
    {
        EmeCutModes kept;
        if (cutCache().find(key, &kept)) {
            kept.cut = cut;
            kept.kept = true;
            return kept;
        }
    }
    // K = k0² ∫ q s N N - ∫ (pt/s) N' N', M = ∫ pn s N N (u in metres): K f = β² M f
    // - a bend's frame's media in them, pt and q times r/R, pn over it.
    const int order = m.order, n = order * E + 1;
    Eigen::MatrixXcd K = Eigen::MatrixXcd::Zero(n, n), M = Eigen::MatrixXcd::Zero(n, n);
    Eigen::MatrixXd Mabs = Eigen::MatrixXd::Zero(n, n);
    const auto& rule = gaussRule(order + 3);
    bool real = !(m.sigma0 > 0);
    for (int e = 0; e < E; ++e) {
        const EmeMedium& md = media[std::size_t(e)];
        real = real && md.pt.imag() == 0 && md.pn.imag() == 0 && md.q.imag() == 0;
        const double a = x[std::size_t(e)], h = (x[std::size_t(e) + 1] - a) * unitScale;
        for (const auto& g : rule) {
            const double u = a + g[0] * (x[std::size_t(e) + 1] - a);
            const cd s = m.stretch(u);
            const cd r = m.bend(u);
            double N[3], dN[3];
            shapes(order, g[0], N, dN);
            const double w = g[1] * h;
            for (int i = 0; i <= order; ++i)
                for (int j = 0; j <= order; ++j) {
                    const int I = order * e + i, Jj = order * e + j;
                    K(I, Jj) += w * r * (k0 * k0 * md.q * s * N[i] * N[j] - md.pt / s * dN[i] * dN[j] / (h * h));
                    M(I, Jj) += w * md.pn / r * s * N[i] * N[j];
                    Mabs(I, Jj) += w * std::abs(md.pn / r * s) * N[i] * N[j];
                }
        }
    }
    // The walls: metal (Ez nought there; Hz's normal derivative), a magnetic
    // wall the other way round; a layer's back is metal. An open end free.
    const bool dirichlet = st.hz ? st.sides == QLatin1String("pmc") : st.sides != QLatin1String("pmc");
    std::vector<int> free;
    for (int i = 0; i < n; ++i)
        if (!dirichlet || (i != 0 && i != n - 1) || (i == 0 && st.openLow) || (i == n - 1 && st.openHigh)) free.push_back(i);
    const int nf = int(free.size());
    if (nf < 1) {
        *error = tr("the cut's mesh has nothing free");
        return m;
    }
    Eigen::MatrixXcd Kf(nf, nf), Mf(nf, nf);
    for (int i = 0; i < nf; ++i)
        for (int j = 0; j < nf; ++j) {
            Kf(i, j) = K(free[std::size_t(i)], free[std::size_t(j)]);
            Mf(i, j) = M(free[std::size_t(i)], free[std::size_t(j)]);
        }
    if (st.cancelled && st.cancelled()) {
        *error = tr("cancelled");
        return m;
    }
    // Every mode: densely (a cut has hundreds of unknowns) - lossless, a
    // symmetric definite pencil; else the general one.
    Eigen::VectorXcd values;
    Eigen::MatrixXcd vectors;
    bool solved = false;
    if (real) {
        const Eigen::MatrixXd Kr = Kf.real(), Mr = Mf.real();
        Eigen::LLT<Eigen::MatrixXd> definite(Mr);
        if (definite.info() == Eigen::Success) {
            Eigen::GeneralizedSelfAdjointEigenSolver<Eigen::MatrixXd> es(Kr, Mr);
            if (es.info() == Eigen::Success) {
                values = es.eigenvalues().cast<cd>();
                vectors = es.eigenvectors().cast<cd>();
                solved = true;
            }
        }
    }
    if (!solved) {
        Eigen::ComplexEigenSolver<Eigen::MatrixXcd> es(Mf.partialPivLu().solve(Kf));
        if (es.info() != Eigen::Success) {
            *error = tr("the cut's modes were not found (its eigensolver did not converge)");
            return m;
        }
        values = es.eigenvalues();
        vectors = es.eigenvectors();
    }
    // Those nearest (k0 n)², n the window's largest index - as the 3D cuts'
    // are found, about it.
    double nmax = 1;
    for (int e = 0; e < E; ++e)
        if (!layer[std::size_t(e)]) nmax = std::max(nmax, std::sqrt(std::max(0.0, (media[std::size_t(e)].q / media[std::size_t(e)].pt).real())));
    const cd target = (k0 * nmax) * (k0 * nmax);
    std::vector<int> order0(static_cast<std::size_t>(nf));
    for (int i = 0; i < nf; ++i) order0[std::size_t(i)] = i;
    std::sort(order0.begin(), order0.end(), [&](int a, int b) {
        const double da = std::abs(values(a) - target), db = std::abs(values(b) - target);
        return da != db ? da < db : a < b;
    });
    const int wanted = std::clamp(st.modes, 1, nf);
    // Normalized: ⟨e_m, h_m⟩ = c_m fᵀ M f = 1, c_m β_m/ωµ0 (Ez: e f, h β pn f/ωµ0)
    // or β_m/ωε0 (Hz: e β pn f/ωε0, h f) - a degenerate cluster's made
    // bi-orthogonal first; one all but orthogonal to itself (a lossy cut's)
    // or not finite left out.
    std::vector<cd> beta;
    std::vector<Eigen::VectorXcd> f;
    const double c0 = omega * (st.hz ? Eps0 : Mu0);
    for (int k = 0; k < nf && int(beta.size()) < wanted; ++k) {
        const int i = order0[std::size_t(k)];
        cd b = std::sqrt(values(i));
        // Forward: decaying along +s, or propagating along it. A guided
        // mode's imaginary part where its tail reaches a PML is the layer's
        // (of either sign - the tail evanescent, the layer no absorber of
        // it - and some 1e-8 of it, or 5e-4 for a mode near its cut-off: a
        // 0.8 µm guide's TM1 at 1.449) or rounding: one that grows by under
        // 1e-2 of it taken for none, the mode forward. (Taken for a backward
        // wave decaying, the mode met at the device's ends was the one
        // coming in: an Hz bend's |S11| 1e-2, its |S21|² 0.14 dB off as the
        // PML deepened.) One that decays kept, however small: a material's
        // loss (a core's κ of 1e-6, 0.33 dB/cm, is 5e-7 of β). One that
        // grows by more is a backward wave's, decaying: a bend's radiation
        // in its PML, 0.1 of it and more - taken forward, a gain.
        if (b.real() < 0) b = -b;
        if (b.imag() > 0 && b.imag() <= 1e-2 * std::abs(b)) b = cd(b.real(), 0);
        if (b.imag() > 0) b = -b;
        if (!std::isfinite(b.real()) || !std::isfinite(b.imag())) continue;
        Eigen::VectorXcd full = Eigen::VectorXcd::Zero(n);
        for (int j = 0; j < nf; ++j) full(free[std::size_t(j)]) = vectors(j, i);
        // (A cluster's earlier members taken out.)
        for (std::size_t j = 0; j < beta.size(); ++j) {
            if (std::abs(beta[j] - b) > 1e-8 * std::abs(b)) continue;
            const cd gjj = (f[j].transpose() * M * f[j])(0), gji = (f[j].transpose() * M * full)(0);
            if (std::abs(gjj) > 1e-300) full -= (gji / gjj) * f[j];
        }
        const cd g = b / c0 * (full.transpose() * M * full)(0);
        const Eigen::VectorXd a = full.cwiseAbs();
        const double scale = std::abs(b) / c0 * (a.transpose() * Mabs * a)(0);
        if (!std::isfinite(g.real()) || !std::isfinite(g.imag()) || !(std::abs(g) > 1e-6 * scale)) continue;
        full /= std::sqrt(g);
        beta.push_back(b);
        f.push_back(full);
    }
    const int count = int(beta.size());
    if (count == 0) {
        *error = tr("the cut has no mode");
        return m;
    }
    m.beta = beta;
    m.F.resize(n, count);
    for (int k = 0; k < count; ++k) m.F.col(k) = f[std::size_t(k)];
    // Signs, and each mode's share in the layers.
    const double uc = (cut.u0 + cut.u1) / 2;
    Eigen::MatrixXcd I = Eigen::MatrixXcd::Zero(2, count);
    Eigen::VectorXd absInt = Eigen::VectorXd::Zero(count), all = Eigen::VectorXd::Zero(count), layered = Eigen::VectorXd::Zero(count);
    Eigen::RowVectorXcd v;
    for (int e = 0; e < E; ++e) {
        const double a = x[std::size_t(e)], h = x[std::size_t(e) + 1] - a;
        for (const auto& g : rule) {
            const double u = a + g[0] * h, w = g[1] * h * unitScale;
            m.valuesAt(e, u, v);
            for (int k = 0; k < count; ++k) {
                const double f2 = std::norm(v(k));
                all(k) += w * f2;
                if (layer[std::size_t(e)]) {
                    layered(k) += w * f2;
                    continue;
                }
                I(0, k) += w * v(k);
                I(1, k) += w * (u - uc) * unitScale * v(k);
                absInt(k) += w * std::abs(v(k));
            }
        }
    }
    m.inLayers.assign(std::size_t(count), 0.0);
    for (int k = 0; k < count; ++k) {
        m.inLayers[std::size_t(k)] = all(k) > 0 ? layered(k) / all(k) : 0.0;
        const double s = std::abs(I(0, k)) > 1e-3 * absInt(k) ? I(0, k).real() : I(1, k).real();
        if (s < 0) m.F.col(k) *= -1.0;
    }
    const std::size_t bytes = std::size_t(16) * std::size_t(n) * std::size_t(count) + std::size_t(64) * std::size_t(E);
    cutCache().keep(key, m, bytes);
    return m;
}

void clearEme2DCache()
{
    cutCache().clear();
}

// ------------------------------------------------------------- the overlaps

void cutOverlaps(const EmeCutModes& a, const EmeCutModes& b, Eigen::MatrixXcd* ab, Eigen::MatrixXcd* ba)
{
    const int Ma = a.count(), Mb = b.count();
    if (ab) *ab = Eigen::MatrixXcd::Zero(Ma, Mb);
    if (ba) *ba = Eigen::MatrixXcd::Zero(Mb, Ma);
    if (a.x.size() < 2 || b.x.size() < 2) return;
    const double lo = std::max(a.x.front(), b.x.front()), hi = std::min(a.x.back(), b.x.back());
    if (!(hi > lo)) return;
    // The two meshes' nodes merged over their common extent: on each piece
    // both fields are polynomials, the product exact by Gauss's rule.
    std::vector<double> ends{lo, hi};
    for (double u : a.x)
        if (u > lo && u < hi) ends.push_back(u);
    for (double u : b.x)
        if (u > lo && u < hi) ends.push_back(u);
    std::sort(ends.begin(), ends.end());
    const double tol = 1e-12 * std::max({1.0, std::abs(lo), std::abs(hi)});
    std::vector<double> merged;
    for (double u : ends)
        if (merged.empty() || u - merged.back() > tol) merged.push_back(u);
    const auto& rule = gaussRule(std::max(a.order, b.order) + 3);
    const int nq = int(merged.size() - 1) * int(rule.size());
    Eigen::MatrixXcd Fa(nq, Ma), Fb(nq, Mb);
    Eigen::VectorXcd wa(nq), wb(nq);
    Eigen::RowVectorXcd va, vb;
    int q = 0;
    for (std::size_t i = 0; i + 1 < merged.size(); ++i) {
        const double u0 = merged[i], h = merged[i + 1] - u0;
        const double mid = u0 + h / 2;
        const int ea = elementOf(a.x, mid), eb = elementOf(b.x, mid);
        for (const auto& g : rule) {
            const double u = u0 + g[0] * h, w = g[1] * h * a.unitScale;
            a.valuesAt(ea, u, va);
            b.valuesAt(eb, u, vb);
            Fa.row(q) = va;
            Fb.row(q) = vb;
            // (A PML's stretching the same in both: the device's. A bend's h
            // its frame's: pn over r/R.)
            const cd s = a.depth > 0 ? a.stretch(u) : b.stretch(u);
            wa(q) = w * s * a.pn[std::size_t(ea)] / a.bend(u);
            wb(q) = w * s * b.pn[std::size_t(eb)] / b.bend(u);
            ++q;
        }
    }
    const double omega = 2 * M_PI * a.frequency;
    Eigen::VectorXcd betaA(Ma), betaB(Mb);
    for (int k = 0; k < Ma; ++k) betaA(k) = a.beta[std::size_t(k)];
    for (int k = 0; k < Mb; ++k) betaB(k) = b.beta[std::size_t(k)];
    if (!a.hz) {
        // Ez: e f, h_u β pn f / ωµ0 - (e × h)·ŝ = -E_z H_u.
        const double c = omega * Mu0;
        if (ab) *ab = (Fa.transpose() * wb.asDiagonal() * Fb) * (betaB / c).asDiagonal();
        if (ba) *ba = (Fb.transpose() * wa.asDiagonal() * Fa) * (betaA / c).asDiagonal();
    } else {
        // Hz: e_u β pn f / ωε0, h f - (e × h)·ŝ = E_u H_z.
        const double c = omega * Eps0;
        if (ab) *ab = (betaA / c).asDiagonal() * (Fa.transpose() * wa.asDiagonal() * Fb);
        if (ba) *ba = (betaB / c).asDiagonal() * (Fb.transpose() * wb.asDiagonal() * Fa);
    }
}

Eigen::MatrixXcd cutPowers(const EmeCutModes& m)
{
    const int M = m.count();
    const auto& rule = gaussRule(m.order + 3);
    std::vector<int> window;
    for (int e = 0; e < m.elements(); ++e)
        if (!m.layer[std::size_t(e)]) window.push_back(e);
    const int nq = int(window.size() * rule.size());
    Eigen::MatrixXcd F(nq, M);
    Eigen::VectorXcd w(nq);
    Eigen::RowVectorXcd v;
    int q = 0;
    for (int e : window) {
        const double u0 = m.x[std::size_t(e)], h = m.x[std::size_t(e) + 1] - u0;
        for (const auto& g : rule) {
            const double u = u0 + g[0] * h;
            m.valuesAt(e, u, v);
            F.row(q) = v;
            w(q) = g[1] * h * m.unitScale * m.pn[std::size_t(e)] / m.bend(u);
            ++q;
        }
    }
    Eigen::VectorXcd beta(M);
    for (int k = 0; k < M; ++k) beta(k) = m.beta[std::size_t(k)];
    const double omega = 2 * M_PI * m.frequency;
    // As cutOverlaps(), h conjugated: Ez's e f, h β pn f / ωµ0; Hz's e
    // β pn f / ωε0, h f.
    if (!m.hz) return (F.transpose() * w.conjugate().asDiagonal() * F.conjugate()) * (beta.conjugate() / (omega * Mu0)).asDiagonal();
    return (beta / (omega * Eps0)).asDiagonal() * (F.transpose() * w.asDiagonal() * F.conjugate());
}

// ---------------------------------------------------------------- the cells

EmeCut cutAt2D(const Topology& topology, const Eme2DDevice& device, double s, QString* error)
{
    const EmeFrame f = emeFrameAt(device.path, device.origin, device.along, device.across, s);
    EmeCut cut = cutAcross2D(topology, f.point, f.across, device.u0, device.u1, error);
    cut.bendRadius = f.bendRadius;
    cut.bendCenter = f.bendCenter;
    return cut;
}

std::vector<EmeCell> emeCells2D(const Topology& topology, const Eme2DDevice& device, std::vector<EmeCut>* cuts, QString* error,
                                const EmeCutSignature& signature)
{
    std::vector<EmeCell> cells;
    cuts->clear();
    if (!(device.s1 > device.s0)) {
        *error = tr("the expansion's axis has no length");
        return cells;
    }
    const double span = device.s1 - device.s0;
    const double tol = 1e-9 * std::max({1.0, std::abs(device.s0), std::abs(device.s1)});
    const double utol = 1e-9 * std::max({1.0, std::abs(device.u0), std::abs(device.u1)});
    // Where the cut may change along a straight line (from origin along
    // `along`, s from sFrom to sTo there, \a offset more in the device's s):
    // the geometry's vertices across the window, where its boundaries cross
    // the window's sides, an arc's extreme along the line.
    std::vector<double> ss{device.s0, device.s1};
    auto straightBreaks = [&](QPointF origin, QPointF along, QPointF across, double sFrom, double sTo, double offset) {
        auto sOf = [&](QPointF p) { return (p.x() - origin.x()) * along.x() + (p.y() - origin.y()) * along.y(); };
        auto uOf = [&](QPointF p) { return (p.x() - origin.x()) * across.x() + (p.y() - origin.y()) * across.y(); };
        auto keep = [&](double s) {
            if (s >= sFrom - tol && s <= sTo + tol) ss.push_back(offset + s);
        };
        for (const QPointF& v : topology.vertices) {
            const double u = uOf(v);
            if (u >= device.u0 - utol && u <= device.u1 + utol) keep(sOf(v));
        }
        for (double side : {device.u0, device.u1}) {
            std::vector<double> at;
            const QPointF O = origin + across * side;
            for (const Topology::Segment& seg : topology.segments) emeLineCrossings(topology, seg, O, along, across, at);
            for (double s : at) keep(s);
        }
        for (const Curve& c : topology.curves) {
            if (c.kind != Curve::Arc) continue;
            const double aa = c.a.x() * along.x() + c.a.y() * along.y(), ba = c.b.x() * along.x() + c.b.y() * along.y();
            const double t0 = std::atan2(ba, aa);
            for (double t : {t0, t0 + M_PI}) {
                const double lo = std::min(c.t0, c.t1), hi = std::max(c.t0, c.t1);
                const double tt = t + 2 * M_PI * std::ceil((lo - t) / (2 * M_PI));
                if (tt > hi) continue;
                const QPointF p = c.at(tt);
                const double u = uOf(p);
                if (u >= device.u0 - utol && u <= device.u1 + utol) keep(sOf(p));
            }
        }
    };
    if (device.path.empty()) straightBreaks(device.origin, device.along, device.across, device.s0, device.s1, 0);
    else {
        // A path: each straight piece as an axis of its own; an arc's ends
        // (within, its cut the same all along where the geometry is
        // concentric with it - one cell of the bend's modes -, else in
        // steps). What a cut reaches toward a bend's axis - the window's
        // inner side and its walls' layer - stays short of it.
        const double layer = device.settings.sides == QLatin1String("absorbing") || device.settings.sides == QLatin1String("pml")
                                 ? device.settings.layerThickness
                                 : 0.0;
        double from = 0;
        for (const EmePiece& p : device.path) {
            ss.push_back(from);
            ss.push_back(from + p.length);
            if (!p.arc) straightBreaks(p.start, p.dir, QPointF(-p.dir.y(), p.dir.x()), 0, p.length, from);
            else {
                // (Turning left its axis is on the left, +u; turning right, -u.)
                const double inner = (p.sweep > 0 ? device.u1 : -device.u0) + layer;
                if (p.radius <= inner + utol) {
                    *error = tr("a bend of the path is %1 in radius, its cut reaching %2 toward its axis (the window's inner side%3): the cut "
                                "must stay within the bend's radius - a window narrower on the bend's inner side, or a thinner wall")
                                 .arg(formatNumber(p.radius, 4), formatNumber(inner, 4), layer > 0 ? tr(" and its wall's layer") : QString());
                    return cells;
                }
            }
            from += p.length;
        }
    }
    // (A periodic section's ends: no cell crosses them.)
    for (const EmePeriodic& p : device.periodic) {
        ss.push_back(p.s0);
        ss.push_back(p.s1);
    }
    auto periodEnd = [&](double s) {
        for (const EmePeriodic& p : device.periodic)
            if (std::abs(s - p.s0) <= tol || std::abs(s - p.s1) <= tol) return true;
        return false;
    };
    std::sort(ss.begin(), ss.end());
    std::vector<double> breaks;
    for (double s : ss) {
        if (s < device.s0 - tol || s > device.s1 + tol) continue;
        const double v = std::clamp(s, device.s0, device.s1);
        if (breaks.empty() || v - breaks.back() > tol) breaks.push_back(v);
    }
    const double ctol = 1e-9 * std::max({1.0, std::abs(device.u0), std::abs(device.u1)});
    std::vector<std::vector<cd>> signatures;
    auto sectionOf = [&](const EmeCut& cut, const std::vector<cd>& sig) {
        for (std::size_t i = 0; i < cuts->size(); ++i)
            if ((*cuts)[i].sameAs(cut, ctol) && sameSignature(signatures[i], sig)) return int(i);
        cuts->push_back(cut);
        signatures.push_back(sig);
        return int(cuts->size()) - 1;
    };
    auto sigOf = [&](const EmeCut& cut) { return signature ? signature(cut) : std::vector<cd>(); };
    for (std::size_t i = 0; i + 1 < breaks.size(); ++i) {
        const double a = breaks[i], b = breaks[i + 1];
        if (b - a <= tol) continue;
        const double in = std::min(1e-6 * (b - a), 1e-6 * span);
        QString why;
        const EmeCut left = cutAt2D(topology, device, a + in, &why), mid = cutAt2D(topology, device, (a + b) / 2, &why),
                     right = cutAt2D(topology, device, b - in, &why);
        if (!why.isEmpty()) {
            *error = why;
            cells.clear();
            return cells;
        }
        const double ptol = 1e-7 * std::max(1.0, std::abs(device.u1 - device.u0));
        const std::vector<cd> midSig = sigOf(mid);
        const bool uniform = left.sameAs(mid, ptol) && right.sameAs(mid, ptol) && sameSignature(sigOf(left), midSig) && sameSignature(sigOf(right), midSig);
        int n = 1;
        if (!uniform) {
            const double want = device.maxCell > 0 ? std::max(2.0, std::ceil((b - a) / device.maxCell - 1e-9)) : 8;
            if (!(want <= double(kMostCells) - double(cells.size()))) {
                *error = tr("its longest cell, %1, cuts the device into more than %2 cells (from s = %3 to %4 alone, %5): a longer "
                            "cell (the physics' Longest cell)")
                             .arg(formatNumber(device.maxCell, 4))
                             .arg(kMostCells)
                             .arg(formatNumber(a, 6), formatNumber(b, 6), formatNumber(want, 3));
                cells.clear();
                return cells;
            }
            n = int(want);
        }
        for (int k = 0; k < n; ++k) {
            if (device.settings.cancelled && device.settings.cancelled()) {
                *error = tr("cancelled");
                cells.clear();
                return cells;
            }
            const double c0 = a + (b - a) * k / n, c1 = a + (b - a) * (k + 1) / n;
            const EmeCut cut = n == 1 ? mid : cutAt2D(topology, device, (c0 + c1) / 2, &why);
            if (!why.isEmpty()) {
                *error = why;
                cells.clear();
                return cells;
            }
            const int sec = sectionOf(cut, n == 1 ? midSig : sigOf(cut));
            // (Cells of the same cut one after another made one - not across a
            // periodic section's end.)
            if (!cells.empty() && cells.back().section == sec && !periodEnd(c0)) cells.back().s1 = c1;
            else cells.push_back({c0, c1, sec});
        }
    }
    if (cells.empty()) *error = tr("the expansion's axis crosses no domain");
    return cells;
}

// ---------------------------------------------------------------- the solve

bool emeDeviceCoordinates(const Eme2DDevice& d, QPointF p, double* s, double* u)
{
    const Eme2DSettings& st = d.settings;
    const double layer = st.sides == QLatin1String("absorbing") || st.sides == QLatin1String("pml") ? st.layerThickness : 0.0;
    const double lo = d.u0 - layer, hi = d.u1 + layer, utol = 1e-9 * std::max({1.0, std::abs(lo), std::abs(hi)});
    auto dot = [](QPointF a, QPointF b) { return a.x() * b.x() + a.y() * b.y(); };
    if (d.path.empty()) {
        *s = dot(p - d.origin, d.along);
        *u = dot(p - d.origin, d.across);
        return *u >= lo - utol && *u <= hi + utol;
    }
    double from = 0, best = std::numeric_limits<double>::infinity();
    for (const EmePiece& piece : d.path) {
        double t = 0, w = 0;
        if (!piece.arc) {
            t = dot(p - piece.start, piece.dir);
            w = dot(p - piece.start, QPointF(-piece.dir.y(), piece.dir.x()));
        } else {
            // (Its angle from the arc's start, the way it turns; its distance
            // from the axis: turning left the axis on the left, u = R - r.)
            const double sign = piece.sweep >= 0 ? 1.0 : -1.0;
            const QPointF q = p - piece.center;
            const double dphi = std::remainder(std::atan2(q.y(), q.x()) - piece.angle0, 2 * M_PI);
            t = sign * dphi * piece.radius;
            const double r = std::hypot(q.x(), q.y());
            w = sign > 0 ? piece.radius - r : r - piece.radius;
        }
        const double stol = 1e-9 * std::max(1.0, piece.length);
        if (t >= -stol && t <= piece.length + stol && w >= lo - utol && w <= hi + utol && std::abs(w) < best) {
            best = std::abs(w);
            *s = from + std::clamp(t, 0.0, piece.length);
            *u = w;
        }
        from += piece.length;
    }
    return std::isfinite(best);
}

namespace {

/*
 * The field in the plane of \a in fed - at the start, or (\a fromEnd) at the
 * end -, by cell: what goes forward at its start (X) and back at its end (Y)
 * from the cascades on either side of it - L from the device's start to the
 * cell's (its s22 what comes back into the cell of what leaves it there),
 * R from the cell's end to the device's (its s11 the same at that end), P
 * the cell's e^-jβL: X = L21 a + L22 P Y, Y = R12 b + R11 P X. Each from the
 * end it is at, so that an evanescent mode's e^-jβL only ever damps.
 */
void fieldInPlane(const Eme2DDevice& device, const std::vector<EmeCell>& cells, const std::vector<EmeCutModes>& modes,
                  const std::function<SMatrix(std::size_t)>& carried, const std::function<const SMatrix&(int, int)>& junction, bool fromEnd,
                  const Eigen::VectorXcd& in, Eme2DField& field)
{
    const std::size_t N = cells.size();
    auto modesOf = [&](std::size_t c) -> const EmeCutModes& { return modes[std::size_t(cells[c].section)]; };
    std::vector<Eigen::MatrixXcd> L22(N), R11(N);
    std::vector<Eigen::VectorXcd> u(N), v(N);
    SMatrix L = identityS(modesOf(0).count());
    for (std::size_t c = 0; c < N; ++c) {
        if (c > 0) L = cascade(cascade(L, carried(c - 1)), junction(cells[c - 1].section, cells[c].section));
        L22[c] = L.s22;
        u[c] = fromEnd ? Eigen::VectorXcd(Eigen::VectorXcd::Zero(modesOf(c).count())) : Eigen::VectorXcd(L.s21 * in);
    }
    SMatrix R = identityS(modesOf(N - 1).count());
    for (std::size_t c = N; c-- > 0;) {
        if (c + 1 < N) R = cascade(junction(cells[c].section, cells[c + 1].section), cascade(carried(c + 1), R));
        R11[c] = R.s11;
        v[c] = fromEnd ? Eigen::VectorXcd(R.s12 * in) : Eigen::VectorXcd(Eigen::VectorXcd::Zero(modesOf(c).count()));
    }
    std::vector<Eigen::VectorXcd> X(N), Y(N);
    for (std::size_t c = 0; c < N; ++c) {
        const EmeCutModes& m = modesOf(c);
        const int M = m.count();
        Eigen::VectorXcd P(M);
        const double length = (cells[c].s1 - cells[c].s0) * device.unitScale;
        for (int k = 0; k < M; ++k) P(k) = std::exp(-J * m.beta[std::size_t(k)] * length);
        const Eigen::MatrixXcd A = Eigen::MatrixXcd::Identity(M, M) - L22[c] * P.asDiagonal() * R11[c] * P.asDiagonal();
        X[c] = A.partialPivLu().solve(u[c] + L22[c] * (P.asDiagonal() * v[c]));
        Y[c] = v[c] + R11[c] * (P.asDiagonal() * X[c]);
        L22[c].resize(0, 0);
        R11[c].resize(0, 0);
    }
    // Each point in its cell: Ez the same forward and back, Hz (H's
    // transverse part) turned. Fed from the end, the wave fed is a
    // backward one: its Hz -f, where a port there feeds +f (a frequency-
    // domain port's mode, the same field whichever way it goes) - the
    // whole field turned with it.
    const double back = device.settings.hz ? -1.0 : 1.0;
    const double fed = fromEnd ? back : 1.0;
    Eigen::RowVectorXcd f;
    for (std::size_t i = 0; i < field.points.size(); ++i) {
        double s = 0, w = 0;
        if (!emeDeviceCoordinates(device, field.points[i], &s, &w)) continue;
        if (s < cells.front().s0 || s > cells.back().s1) continue;
        std::size_t c = std::size_t(std::upper_bound(cells.begin(), cells.end(), s, [](double v, const EmeCell& cell) { return v < cell.s0; })
                                    - cells.begin());
        c = c > 0 ? c - 1 : 0;
        const EmeCutModes& m = modesOf(c);
        if (w < m.x.front() || w > m.x.back()) continue;
        m.valuesAt(elementOf(m.x, w), w, f);
        const double a = (s - cells[c].s0) * device.unitScale, b = (cells[c].s1 - s) * device.unitScale;
        cd sum = 0;
        for (int k = 0; k < m.count(); ++k) {
            const cd beta = m.beta[std::size_t(k)];
            sum += f(k) * (X[c](k) * std::exp(-J * beta * a) + back * Y[c](k) * std::exp(-J * beta * b));
        }
        field.values[i] = fed * sum;
    }
}

} // namespace

EmeResult solveEme2D(const Topology& topology, const Eme2DDevice& device, double frequency, const EmeMediumAt& medium,
                     const EmeCutSignature& signature, Eme2DField* field)
{
    if (field) {
        field->values.assign(field->points.size(), cd(0, 0));
        field->portMode = -1;
        field->why.clear();
    }
    EmeResult r;
    r.frequency = frequency;
    QElapsedTimer timer;
    timer.start();
    std::vector<EmeCut> cuts;
    QString why;
    r.cells = emeCells2D(topology, device, &cuts, &why, signature);
    if (r.cells.empty()) {
        r.error = why;
        return r;
    }
    r.sections = int(cuts.size());
    // The ports: at each end, one over the whole window - the end cell's own
    // modes - or intervals of it, each its own cut's modes.
    std::vector<int> atStart, atEnd;
    for (int p = 0; p < int(device.ports.size()); ++p) (device.ports[std::size_t(p)].atEnd ? atEnd : atStart).push_back(p);
    for (const std::vector<int>* end : {&atStart, &atEnd}) {
        int whole = 0;
        for (int p : *end) whole += device.ports[std::size_t(p)].whole ? 1 : 0;
        if (whole > 0 && end->size() > 1) {
            r.error = tr("an end of the expansion has a port over its whole window and another: each port at an end with two or more "
                         "takes an interval of the window (its waveguide's)");
            return r;
        }
    }
    QElapsedTimer stage;
    stage.start();
    std::vector<EmeCutModes> modes(cuts.size());
    for (std::size_t i = 0; i < cuts.size(); ++i) {
        if (device.settings.cancelled && device.settings.cancelled()) {
            r.error = tr("cancelled");
            return r;
        }
        QString err;
        modes[i] = solveCutModes(cuts[i], frequency, device.unitScale, device.settings, medium, &err);
        if (!err.isEmpty() || modes[i].count() == 0) {
            double s = NaN;
            for (const EmeCell& c : r.cells)
                if (c.section == int(i)) {
                    s = (c.s0 + c.s1) / 2;
                    break;
                }
            r.error = tr("the cut at s = %1: %2").arg(formatNumber(s, 6), err.isEmpty() ? tr("no mode found") : err);
            return r;
        }
    }
    // Ports over intervals: their own cuts, at the end cell's middle; their
    // few modes. An end at the window's side its wall (metal, or magnetic),
    // one inside it free, as a frequency domain port's line's.
    struct BoxPort {
        int port;
        EmeCutModes modes;
    };
    std::vector<BoxPort> boxes;
    for (int p = 0; p < int(device.ports.size()); ++p) {
        const EmePort& port = device.ports[std::size_t(p)];
        if (port.whole) continue;
        const EmeCell& cell = port.atEnd ? r.cells.back() : r.cells.front();
        const double s = (cell.s0 + cell.s1) / 2;
        QString err;
        const EmeFrame frame = emeFrameAt(device.path, device.origin, device.along, device.across, s);
        EmeCut cut = cutAcross2D(topology, frame.point, frame.across, port.u0, port.u1, &err);
        cut.bendRadius = frame.bendRadius;
        cut.bendCenter = frame.bendCenter;
        if (!err.isEmpty()) {
            r.error = tr("port %1: %2").arg(port.name, err);
            return r;
        }
        Eme2DSettings st = device.settings;
        st.sides = device.settings.sides == QLatin1String("pmc") ? QStringLiteral("pmc") : QStringLiteral("pec");
        const double utol = 1e-9 * std::max({1.0, std::abs(device.u0), std::abs(device.u1)});
        st.openLow = port.u0 > device.u0 + utol;
        st.openHigh = port.u1 < device.u1 - utol;
        int asked = 0;
        for (const QString& l : port.modes) {
            bool num = false;
            const int k = l.toInt(&num);
            asked = std::max(asked, num ? k : l.mid(2).toInt() + 1);
        }
        st.modes = std::max(6, 3 * asked + 2);
        BoxPort b{p, solveCutModes(cut, frequency, device.unitScale, st, medium, &err)};
        if (!err.isEmpty() || b.modes.count() == 0) {
            r.error = tr("port %1: %2").arg(port.name, err.isEmpty() ? tr("no mode found") : err);
            return r;
        }
        boxes.push_back(std::move(b));
    }
    const qint64 cutsMs = stage.restart();
    // A cut whose modes kept all propagate: what a junction scatters into the
    // window's other propagating modes has nowhere to go but back into these.
    // (Propagating: decaying by under 1e-2 of β, as the forward rule takes
    // it - a material's loss, however small, kept in β.)
    for (std::size_t i = 0; i < cuts.size(); ++i) {
        const EmeCutModes& m = modes[i];
        const cd last = m.beta.back();
        if (!(std::abs(last.imag()) <= 1e-2 * std::abs(last) && last.real() > 0)) continue;
        double s = NaN;
        for (const EmeCell& c : r.cells)
            if (c.section == int(i)) {
                s = (c.s0 + c.s1) / 2;
                break;
            }
        const QString w = tr("the cut at s = %1 keeps %2 modes, all of them propagating (the last at an index of %3): what a junction scatters "
                             "is not all carried, its S-parameters too large - ask for more modes, or an absorbing wall")
                              .arg(formatNumber(s, 4))
                              .arg(m.count())
                              .arg(formatNumber(last.real() / m.k0, 4));
        if (!r.warnings.contains(w)) r.warnings << w;
    }
    const double stol = 1e-9 * std::max({1.0, std::abs(device.s0), std::abs(device.s1)});
    const std::vector<std::pair<int, int>> pairs = emeJunctions(r.cells, device.periodic, stol);
    std::map<std::pair<int, int>, SMatrix> interfaces;
    for (const auto& [a, b] : pairs) {
        Eigen::MatrixXcd ab, ba;
        cutOverlaps(modes[std::size_t(a)], modes[std::size_t(b)], &ab, &ba);
        interfaces.emplace(std::make_pair(a, b), junctionS(ab, ba));
    }
    const EmeCutModes& first = modes[std::size_t(r.cells.front().section)];
    const EmeCutModes& last = modes[std::size_t(r.cells.back().section)];
    std::vector<Eigen::MatrixXcd> boxProjection;
    for (const BoxPort& b : boxes) {
        Eigen::MatrixXcd ab, ba;
        cutOverlaps(b.modes, device.ports[std::size_t(b.port)].atEnd ? last : first, &ab, &ba);
        boxProjection.push_back(0.5 * (ab + ba.transpose()));
    }
    const qint64 overlapsMs = stage.restart();
    if (device.settings.cancelled && device.settings.cancelled()) {
        r.error = tr("cancelled");
        return r;
    }
    auto junction = [&](int a, int b) -> const SMatrix& {
        auto it = interfaces.find({a, b});
        if (it == interfaces.end()) it = interfaces.emplace(std::make_pair(a, b), identityS(modes[std::size_t(a)].count())).first;   // (a == b)
        return it->second;
    };
    auto carried = [&](std::size_t c) {
        const EmeCell& cell = r.cells[c];
        return propagationS(modes[std::size_t(cell.section)].beta, (cell.s1 - cell.s0) * device.unitScale);
    };
    const EmeCascade cascaded = emeCascade(r.cells, device.periodic, stol, carried, junction);
    // The ports' modes: a whole window's its end cut's own; an interval's a
    // projection of the end cut's modes, ½(⟨e_p, h_n⟩ + ⟨e_n, h_p⟩).
    std::vector<Eigen::RowVectorXcd> projL, projR;
    for (int p = 0; p < int(device.ports.size()); ++p) {
        const EmePort& port = device.ports[std::size_t(p)];
        const EmeCutModes& end = port.atEnd ? last : first;
        const EmeCutModes* own = &end;
        const Eigen::MatrixXcd* projection = nullptr;
        for (std::size_t k = 0; k < boxes.size(); ++k)
            if (boxes[k].port == p) {
                own = &boxes[k].modes;
                projection = &boxProjection[k];
            }
        for (const QString& l : port.modes) {
            const int k = own->find(l);
            if (k < 0) {
                QStringList found;
                for (int i = 0; i < std::min(own->count(), 8); ++i)
                    found << QStringLiteral("%1 (%2)").arg(own->label(i), formatNumber(own->neff(i).real(), 5));
                r.error = tr("port %1 has no mode %2: its cut's modes are %3 - the field out of the plane %4, its modes %5")
                              .arg(port.name, l, found.join(QLatin1String(", ")), own->hz ? QStringLiteral("Hz") : QStringLiteral("Ez"),
                                   own->hz ? QStringLiteral("TM") : QStringLiteral("TE"));
                return r;
            }
            EmeResult::PortMode pm;
            pm.port = p;
            pm.label = own->label(k);
            pm.neff = own->neff(k);
            // (Of its transverse E, the part out of the plane: Ez's all of it.)
            pm.te = own->hz ? 0.0 : 1.0;
            r.portModes.push_back(pm);
            Eigen::RowVectorXcd row = Eigen::RowVectorXcd::Zero(end.count());
            if (projection) row = projection->row(k);
            else row(k) = 1;
            (port.atEnd ? projR : projL).push_back(row);
        }
    }
    emePortS(r, device.ports, cascaded.total, projL, projR, first.count(), last.count());
    // What each port mode fed puts out in every mode of the two end cuts,
    // taken by a port or not (Rall back by its own end, Tall by the other):
    // their power through each end's window, its modes' cross terms
    // counted - all of it, in a lossless closed device.
    {
        const Eigen::MatrixXcd GL = cutPowers(first), GR = cutPowers(last);
        auto power = [](const Eigen::MatrixXcd& G, const Eigen::VectorXcd& b) { return (b.transpose() * G * b.conjugate())(0, 0).real(); };
        const int N = int(r.portModes.size());
        r.back.assign(std::size_t(N), 0.0);
        r.balance.assign(std::size_t(N), 0.0);
        int li = 0, ri = 0;
        for (int j = 0; j < N; ++j) {
            const bool atEnd = device.ports[std::size_t(r.portModes[std::size_t(j)].port)].atEnd;
            const Eigen::VectorXcd a = (atEnd ? projR[std::size_t(ri++)] : projL[std::size_t(li++)]).transpose();
            const Eigen::VectorXcd bL = atEnd ? Eigen::VectorXcd(cascaded.total.s12 * a) : Eigen::VectorXcd(cascaded.total.s11 * a);
            const Eigen::VectorXcd bR = atEnd ? Eigen::VectorXcd(cascaded.total.s22 * a) : Eigen::VectorXcd(cascaded.total.s21 * a);
            const double left = power(GL, bL), right = power(GR, bR);
            r.back[std::size_t(j)] = atEnd ? right : left;
            r.balance[std::size_t(j)] = left + right;
        }
    }
    const qint64 cascadeMs = stage.restart();
    if (field) {
        bool repeats = false;
        for (const EmePeriodic& p : device.periodic) repeats = repeats || p.periods > 1;
        int fed = -1, li = 0, ri = 0;
        Eigen::VectorXcd in;
        for (int j = 0; j < int(r.portModes.size()); ++j) {
            const EmePort& port = device.ports[std::size_t(r.portModes[std::size_t(j)].port)];
            const Eigen::RowVectorXcd& row = port.atEnd ? projR[std::size_t(ri++)] : projL[std::size_t(li++)];
            if (fed < 0 && port.excite) {
                fed = j;
                in = row.transpose();
            }
        }
        if (repeats) field->why = tr("a periodic section repeats: the geometry shows one period of it, the S-parameters all its periods");
        else if (fed < 0) field->why = tr("no port is fed");
        else {
            field->portMode = fed;
            const bool fromEnd = device.ports[std::size_t(r.portModes[std::size_t(fed)].port)].atEnd;
            fieldInPlane(device, r.cells, modes, carried, junction, fromEnd, in, *field);
            // Its port mode fed as a frequency-domain port's is, ∫ p f² du
            // = 1 (p: Ez's 1/µr, Hz's 1/εr), not ∫ e h du = 1: f times
            // √(β/ωµ0) (Ez) or √(β/ωε0) (Hz) - the two fields compared
            // point by point.
            const double z0 = Mu0 * C0;
            const cd scale = std::sqrt(r.portModes[std::size_t(fed)].neff * (device.settings.hz ? z0 : 1 / z0));
            for (cd& v : field->values) v *= scale;
        }
    }
    const qint64 fieldMs = stage.elapsed();
    int keptCuts = 0;
    for (const EmeCutModes& m : modes) keptCuts += m.kept ? 1 : 0;
    r.log << tr("Eigenmode expansion in 2D at %1: %2 cells, %3 distinct cuts (%12 of them solved before) of %4 modes (%5), %6 port modes; "
                "%7 s - the cuts %8 s, the overlaps %9 s (%10 of them), the cascade %11 s%13")
                 .arg(formatQuantity(C0 / frequency, Dim::length()))
                 .arg(r.cells.size())
                 .arg(cuts.size())
                 .arg(device.settings.modes)
                 .arg(device.settings.hz ? QStringLiteral("Hz") : QStringLiteral("Ez"))
                 .arg(r.portModes.size())
                 .arg(timer.elapsed() / 1000.0, 0, 'f', 3)
                 .arg(cutsMs / 1000.0, 0, 'f', 3)
                 .arg(overlapsMs / 1000.0, 0, 'f', 3)
                 .arg(pairs.size() + boxes.size())
                 .arg(cascadeMs / 1000.0, 0, 'f', 3)
                 .arg(keptCuts)
                 .arg(field && field->why.isEmpty() ? tr(", the field in the plane %1 s").arg(fieldMs / 1000.0, 0, 'f', 3) : QString());
    return r;
}

// --------------------------------------------------------- kept as numbers

std::vector<double> emeResultNumbers(const EmeResult& r)
{
    const int N = int(r.portModes.size());
    std::vector<double> out{double(N), r.frequency};
    for (const EmeResult::PortMode& pm : r.portModes) {
        // (Its label: TE, TM or PML, and its number.)
        const int kind = pm.label.startsWith(QLatin1String("TM")) ? 1 : pm.label.startsWith(QLatin1String("PML")) ? 2 : 0;
        const double number = pm.label.mid(kind == 2 ? 3 : 2).toInt();
        out.insert(out.end(), {double(pm.port), pm.neff.real(), pm.neff.imag(), pm.te, double(kind), number});
    }
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j) out.insert(out.end(), {r.S(i, j).real(), r.S(i, j).imag()});
    for (int j = 0; j < N; ++j) out.push_back(j < int(r.balance.size()) ? r.balance[std::size_t(j)] : NaN);
    // (What each puts back by its own port in every mode: Rall, and Tall
    // from it - read back, they are the globals'.)
    for (int j = 0; j < N; ++j) out.push_back(j < int(r.back.size()) ? r.back[std::size_t(j)] : NaN);
    return out;
}

bool emeResultOfNumbers(const std::vector<double>& v, EmeResult* r)
{
    if (v.size() < 2 || !(v[0] >= 0) || v[0] > 1e6) return false;
    const std::size_t N = std::size_t(v[0]);
    // (Without each one's power back, as first kept: Rall and Tall none.)
    const std::size_t without = 2 + 6 * N + 2 * N * N + N;
    if (v.size() != without && v.size() != without + N) return false;
    EmeResult out;
    out.frequency = v[1];
    std::size_t k = 2;
    for (std::size_t i = 0; i < N; ++i, k += 6) {
        EmeResult::PortMode pm;
        pm.port = int(v[k]);
        pm.neff = cd(v[k + 1], v[k + 2]);
        pm.te = v[k + 3];
        const int kind = int(v[k + 4]);
        pm.label = (kind == 1 ? QStringLiteral("TM") : kind == 2 ? QStringLiteral("PML") : QStringLiteral("TE")) + QString::number(int(v[k + 5]));
        out.portModes.push_back(pm);
    }
    out.S = Eigen::MatrixXcd::Zero(int(N), int(N));
    for (std::size_t i = 0; i < N; ++i)
        for (std::size_t j = 0; j < N; ++j, k += 2) out.S(int(i), int(j)) = cd(v[k], v[k + 1]);
    for (std::size_t j = 0; j < N; ++j) out.balance.push_back(v[k++]);
    if (v.size() == without + N) {
        for (std::size_t j = 0; j < N; ++j) out.back.push_back(v[k++]);
        // (NaN: none kept.)
        if (std::any_of(out.back.begin(), out.back.end(), [](double x) { return !std::isfinite(x); })) out.back.clear();
    }
    *r = out;
    return true;
}

// ------------------------------------------------------- the physics' node

namespace {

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

} // namespace

bool readEme2DDevice(const Node& physics, const Topology& topology, const Scope& scope, Eme2DDevice* device, QString* error)
{
    Eme2DDevice d;
    d.unitScale = topology.unitScale;
    QStringList problems;
    const QString axis = physics.text(QStringLiteral("axis"));
    const bool onPath = axis == QLatin1String("path");
    const bool alongY = axis == QLatin1String("y");
    d.along = alongY ? QPointF(0, 1) : QPointF(1, 0);
    d.across = alongY ? QPointF(-1, 0) : QPointF(0, 1);
    const QRectF& b = topology.bounds;
    auto len = [&](const QString& text, double fallback, const QString& what) {
        if (text.trimmed().isEmpty()) return fallback;
        QString why;
        const double v = lengthIn(text, topology.unitScale, scope, &why);
        if (!why.isEmpty()) problems << tr("%1: %2: %3").arg(physics.name(), what, why);
        return v;
    };
    // (s along the axis, u across it: along +y, u is -x; across a path,
    // from its centre line, to its left.)
    d.s0 = len(physics.text(QStringLiteral("from")), alongY ? b.top() : b.left(), tr("where the device begins"));
    d.s1 = len(physics.text(QStringLiteral("to")), alongY ? b.bottom() : b.right(), tr("where it ends"));
    auto uRange = [&](const QStringList& pair, double* u0, double* u1, const QString& what) {
        const double a = len(pair.value(0), NaN, what), c = len(pair.value(1), NaN, what);
        *u0 = alongY && !onPath ? -std::max(a, c) : std::min(a, c);
        *u1 = alongY && !onPath ? -std::min(a, c) : std::max(a, c);
    };
    if (onPath) {
        // Its points, its corners rounded: straight pieces and arcs.
        std::vector<QPointF> pts;
        for (const QJsonValue& v : physics.value(QStringLiteral("points")).toArray()) {
            const QJsonArray xy = v.toArray();
            pts.push_back(QPointF(len(xy.at(0).toString(), NaN, tr("a point of its path")), len(xy.at(1).toString(), NaN, tr("a point of its path"))));
        }
        const double R = len(physics.text(QStringLiteral("radius")), 0, tr("its bend radius"));
        QString why;
        if (!emePath(pts, R, &d.path, &why)) problems << tr("%1: %2").arg(physics.name(), why);
        else {
            double total = 0;
            for (const EmePiece& p : d.path) total += p.length;
            d.s0 = 0;
            d.s1 = total;
        }
        if (physics.text(QStringLiteral("window")) != QLatin1String("box"))
            problems << tr("%1: a path's cross-section is a box of it (Cross-section: a box): across from its centre line").arg(physics.name());
    }
    if (physics.text(QStringLiteral("window")) == QLatin1String("box")) uRange(physics.pair(QStringLiteral("across")), &d.u0, &d.u1, tr("its cross-section across"));
    else {
        d.u0 = alongY ? -b.right() : b.top();
        d.u1 = alongY ? -b.left() : b.bottom();
    }
    Eme2DSettings& st = d.settings;
    st.hz = physics.text(QStringLiteral("polarization")) == QLatin1String("hz");
    st.modes = std::clamp(physics.integer(QStringLiteral("modes")), 1, 1000);
    st.order = physics.text(QStringLiteral("order")) == QLatin1String("1") ? 1 : 2;
    {
        const Expression e = Expression::compile(physics.text(QStringLiteral("resolution")), scope);
        const double v = e.isValid() && e.isConstant() ? e.constant() : NaN;
        if (!(v >= 2 && v <= 400)) problems << tr("%1: elements per wavelength from 2 to 400").arg(physics.name());
        else st.resolution = v;
    }
    const QString sides = physics.text(QStringLiteral("sides"));
    st.sides = sides == QLatin1String("pmc") || sides == QLatin1String("absorbing") || sides == QLatin1String("pml") ? sides : QStringLiteral("pec");
    if (st.sides == QLatin1String("absorbing") || st.sides == QLatin1String("pml")) {
        st.layerThickness = len(physics.text(QStringLiteral("absorberthickness")), 1e-6 / topology.unitScale, tr("its absorbing layer's thickness"));
        if (!(st.layerThickness > 0)) problems << tr("%1: its absorbing layer's thickness must be more than nought").arg(physics.name());
    }
    if (st.sides == QLatin1String("absorbing")) {
        const Expression k = Expression::compile(physics.text(QStringLiteral("absorberkappa")), scope);
        st.absorberKappa = k.isValid() && k.isConstant() ? k.constant() : NaN;
        st.absorberLayers = std::clamp(physics.integer(QStringLiteral("absorbersteps")), 1, 20);
        if (!(st.absorberKappa > 0)) problems << tr("%1: its absorbing layer's extinction must be more than nought").arg(physics.name());
    }
    d.maxCell = len(physics.text(QStringLiteral("cell")), 0, tr("its longest cell"));
    if (!(d.maxCell >= 0)) problems << tr("%1: its longest cell is no length").arg(physics.name());
    if (!(d.s1 > d.s0)) problems << tr("%1: the device ends where it begins, or before").arg(physics.name());
    if (!(d.u1 > d.u0)) problems << tr("%1: its cross-section is empty").arg(physics.name());
    QSet<QString> names;
    for (const Node& c : physics.children) {
        if (!c.enabled || c.type != QLatin1String("eme/port")) continue;
        EmePort p;
        p.name = c.text(QStringLiteral("name")).trimmed();
        if (p.name.isEmpty()) problems << tr("%1: a port without a name").arg(c.name());
        if (names.contains(p.name)) problems << tr("two ports named %1: each its own").arg(p.name);
        names.insert(p.name);
        p.atEnd = c.text(QStringLiteral("end")) == QLatin1String("end");
        p.whole = c.text(QStringLiteral("window")) != QLatin1String("box");
        if (p.whole) {
            p.u0 = d.u0;
            p.u1 = d.u1;
        } else {
            uRange(c.pair(QStringLiteral("across")), &p.u0, &p.u1, tr("port %1's interval across").arg(p.name));
            p.u0 = std::max(p.u0, d.u0);
            p.u1 = std::min(p.u1, d.u1);
            if (!(p.u1 > p.u0)) problems << tr("port %1: its interval is outside the cross-section").arg(p.name);
        }
        p.modes.clear();
        const QString kind = st.hz ? QStringLiteral("TM") : QStringLiteral("TE");
        for (const QString& m : c.text(QStringLiteral("modes")).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString t = m.trimmed().toUpper();
            static const QRegularExpression re(QStringLiteral("^(TE|TM)\\d+$|^\\d+$"));
            if (!re.match(t).hasMatch())
                problems << tr("port %1: a mode is %2, %3... or a number from 1, not %4").arg(p.name, kind + QLatin1Char('0'), kind + QLatin1Char('1'), m.trimmed());
            else if (!t.at(0).isDigit() && !t.startsWith(kind))
                problems << tr("port %1: its mode %2 is not one of this physics' - its field out of the plane %3, its modes %4 (%5, %6...)")
                                .arg(p.name, t, st.hz ? QStringLiteral("Hz") : QStringLiteral("Ez"), kind, kind + QLatin1Char('0'), kind + QLatin1Char('1'));
            else p.modes << t;
        }
        if (p.modes.isEmpty()) problems << tr("port %1 takes no mode").arg(p.name);
        p.excite = c.flag(QStringLiteral("excite"));
        d.ports.push_back(p);
    }
    if (d.ports.empty()) problems << tr("%1 has no Optical Port").arg(physics.name());
    // Periodic sections: their period's ends along the axis, how many in a row.
    for (const Node& c : physics.children) {
        if (!c.enabled || c.type != QLatin1String("eme/periodic")) continue;
        EmePeriodic p;
        const double a = len(c.text(QStringLiteral("from")), NaN, tr("%1's start").arg(c.name())),
                     e = len(c.text(QStringLiteral("to")), NaN, tr("%1's end").arg(c.name()));
        p.s0 = std::min(a, e);
        p.s1 = std::max(a, e);
        const Expression n = Expression::compile(c.text(QStringLiteral("periods")), scope);
        const double v = n.isValid() && n.isConstant() ? n.constant() : NaN;
        if (!(v >= 1 && v <= 1e9) || std::abs(v - std::round(v)) > 1e-9 * v)
            problems << tr("%1: its periods a whole number from 1, not %2").arg(c.name(), c.text(QStringLiteral("periods")));
        else p.periods = std::llround(v);
        const double tol = 1e-9 * std::max({1.0, std::abs(d.s0), std::abs(d.s1)});
        if (!std::isfinite(a) || !std::isfinite(e)) problems << tr("%1: its period's start and end are lengths along the axis").arg(c.name());
        else if (!(p.s1 > p.s0)) problems << tr("%1: its period ends where it begins").arg(c.name());
        else if (p.s0 < d.s0 - tol || p.s1 > d.s1 + tol)
            problems << tr("%1: its period, %2 to %3, reaches outside the device (%4 to %5)")
                            .arg(c.name(), formatNumber(p.s0, 6), formatNumber(p.s1, 6), formatNumber(d.s0, 6), formatNumber(d.s1, 6));
        d.periodic.push_back(p);
    }
    std::sort(d.periodic.begin(), d.periodic.end(), [](const EmePeriodic& x, const EmePeriodic& y) { return x.s0 < y.s0; });
    for (std::size_t i = 1; i < d.periodic.size(); ++i)
        if (d.periodic[i].s0 < d.periodic[i - 1].s1 - 1e-9 * std::max(1.0, std::abs(d.periodic[i].s0)))
            problems << tr("%1: two periodic sections overlap (%2 to %3 and %4 to %5)")
                            .arg(physics.name(), formatNumber(d.periodic[i - 1].s0, 6), formatNumber(d.periodic[i - 1].s1, 6),
                                 formatNumber(d.periodic[i].s0, 6), formatNumber(d.periodic[i].s1, 6));
    if (!problems.isEmpty()) {
        *error = problems.join(QLatin1Char('\n'));
        return false;
    }
    *device = d;
    return true;
}

} // namespace qucs_s::fem
