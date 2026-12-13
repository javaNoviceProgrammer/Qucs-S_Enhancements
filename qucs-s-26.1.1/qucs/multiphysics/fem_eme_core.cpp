/*
 * fem_eme_core.cpp - what an eigenmode expansion is whatever its
 *                    dimension (fem_eme_core.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_eme_core.h"

#include <Eigen/Dense>

#include <QCoreApplication>

#include <algorithm>
#include <cmath>

namespace qucs_s::fem {

namespace {

using cd = std::complex<double>;
constexpr double C0 = 299792458.0;
const cd J(0, 1);

QString tr(const char* text)
{
    return QCoreApplication::translate("Eme3", text);
}

/// Where the line O + u A crosses a straight piece from p0 to p1 (N across
/// the line): its u, into \a out. A piece along the line gives both ends.
void crossStraight(QPointF p0, QPointF p1, QPointF O, QPointF A, QPointF N, std::vector<double>& out)
{
    auto dist = [&](QPointF p) { return (p.x() - O.x()) * N.x() + (p.y() - O.y()) * N.y(); };
    auto along = [&](QPointF p) { return (p.x() - O.x()) * A.x() + (p.y() - O.y()) * A.y(); };
    const double d0 = dist(p0), d1 = dist(p1);
    if (d0 == 0 && d1 == 0) {
        out.push_back(along(p0));
        out.push_back(along(p1));
        return;
    }
    if ((d0 < 0 && d1 < 0) || (d0 > 0 && d1 > 0)) return;
    const double w = d0 / (d0 - d1);
    out.push_back(along(p0 + (p1 - p0) * w));
}

} // namespace

// ---------------------------------------------------------------- the cut

void emeLineCrossings(const Topology& plan, const Topology::Segment& seg, QPointF O, QPointF A, QPointF N, std::vector<double>& out)
{
    const QPointF p0 = plan.vertices[std::size_t(seg.v0)], p1 = plan.vertices[std::size_t(seg.v1)];
    if (seg.curve < 0 || seg.curve >= int(plan.curves.size())) return crossStraight(p0, p1, O, A, N, out);
    const Curve& c = plan.curves[std::size_t(seg.curve)];
    const double lo = std::min(seg.t0, seg.t1), hi = std::max(seg.t0, seg.t1);
    switch (c.kind) {
    case Curve::Line: crossStraight(p0, p1, O, A, N, out); return;
    case Curve::Polyline:
        for (int i = int(std::floor(lo)); i < int(std::ceil(hi)); ++i) {
            const double a = std::max(lo, double(i)), b = std::min(hi, double(i + 1));
            if (b > a) crossStraight(c.at(a), c.at(b), O, A, N, out);
        }
        return;
    case Curve::Arc: {
        // (c + a cos t + b sin t - O)·N = k + R cos(t - φ) = 0.
        const double an = c.a.x() * N.x() + c.a.y() * N.y(), bn = c.b.x() * N.x() + c.b.y() * N.y();
        const double k = (c.c.x() - O.x()) * N.x() + (c.c.y() - O.y()) * N.y();
        const double R = std::hypot(an, bn);
        if (!(R > 0)) return;
        const double q = -k / R;
        if (q < -1 - 1e-12 || q > 1 + 1e-12) return;
        const double phi = std::atan2(bn, an), alpha = std::acos(std::clamp(q, -1.0, 1.0));
        const double eps = 1e-12 * std::max(1.0, std::abs(hi - lo));
        for (double t : {phi + alpha, phi - alpha}) {
            // (Into [lo, hi] by whole turns.)
            const double tt = t + 2 * M_PI * std::ceil((lo - eps - t) / (2 * M_PI));
            if (tt > hi + eps) continue;
            const QPointF p = c.at(tt);
            out.push_back((p.x() - O.x()) * A.x() + (p.y() - O.y()) * A.y());
        }
        return;
    }
    }
}


// ---------------------------------------------------------------- the path

bool emePath(const std::vector<QPointF>& pts, double R, std::vector<EmePiece>* pieces, QString* why)
{
    pieces->clear();
    if (pts.size() < 2) {
        *why = tr("its path wants two points at least");
        return false;
    }
    if (!(R > 0)) {
        *why = tr("its bend radius must be more than nought");
        return false;
    }
    auto unit = [](QPointF v) {
        const double n = std::hypot(v.x(), v.y());
        return n > 0 ? v / n : QPointF();
    };
    QPointF at = pts.front();
    double before = 0;   // the last corner's tangent length along this piece
    for (std::size_t i = 1; i < pts.size(); ++i) {
        const QPointF d1 = unit(pts[i] - pts[i - 1]);
        const double piece = std::hypot(pts[i].x() - pts[i - 1].x(), pts[i].y() - pts[i - 1].y());
        double t = 0, theta = 0;
        if (i + 1 < pts.size()) {
            const QPointF d2 = unit(pts[i + 1] - pts[i]);
            theta = std::atan2(d1.x() * d2.y() - d1.y() * d2.x(), d1.x() * d2.x() + d1.y() * d2.y());
            t = R * std::tan(std::abs(theta) / 2);
        }
        if (piece < before + t - 1e-9 * std::max(1.0, piece) || !(piece > 0)) {
            *why = tr("its path's piece %1 is %2 long, its bends need %3 of it: points further apart, or a smaller radius")
                       .arg(i)
                       .arg(formatNumber(piece, 4), formatNumber(before + t, 4));
            return false;
        }
        const QPointF end = pts[i] - d1 * t;
        const double straight = std::hypot(end.x() - at.x(), end.y() - at.y());
        if (straight > 1e-9 * std::max(1.0, piece)) {
            EmePiece s;
            s.start = at;
            s.dir = d1;
            s.length = straight;
            pieces->push_back(s);
        }
        if (t > 0 && std::abs(theta) > 1e-12) {
            EmePiece a;
            a.arc = true;
            a.radius = R;
            a.sweep = theta;
            const QPointF normal = theta > 0 ? QPointF(-d1.y(), d1.x()) : QPointF(d1.y(), -d1.x());
            a.center = end + normal * R;
            a.angle0 = std::atan2(end.y() - a.center.y(), end.x() - a.center.x());
            a.length = R * std::abs(theta);
            pieces->push_back(a);
            const QPointF d2 = unit(pts[i + 1] - pts[i]);
            at = pts[i] + d2 * t;
        } else
            at = end;
        before = t;
    }
    return true;
}

EmeFrame emeFrameAt(const std::vector<EmePiece>& path, QPointF origin, QPointF along, QPointF across, double s)
{
    EmeFrame f;
    if (path.empty()) {
        f.point = origin + along * s;
        f.along = along;
        f.across = across;
        return f;
    }
    double from = 0;
    for (int i = 0; i < int(path.size()); ++i) {
        const EmePiece& p = path[std::size_t(i)];
        if (s <= from + p.length || i + 1 == int(path.size())) {
            const double t = std::clamp(s - from, 0.0, p.length);
            if (!p.arc) {
                f.point = p.start + p.dir * t;
                f.along = p.dir;
            } else {
                const double sign = p.sweep >= 0 ? 1.0 : -1.0;
                const double phi = p.angle0 + sign * t / p.radius;
                f.point = p.center + QPointF(std::cos(phi), std::sin(phi)) * p.radius;
                f.along = sign > 0 ? QPointF(-std::sin(phi), std::cos(phi)) : QPointF(std::sin(phi), -std::cos(phi));
                f.bendRadius = p.radius;
                f.bendCenter = sign * p.radius;
            }
            f.across = QPointF(-f.along.y(), f.along.x());
            f.piece = i;
            return f;
        }
        from += p.length;
    }
    return f;
}

// ----------------------------------------------------------- the S-matrices

SMatrix identityS(int n)
{
    SMatrix s;
    s.s11 = Eigen::MatrixXcd::Zero(n, n);
    s.s22 = Eigen::MatrixXcd::Zero(n, n);
    s.s12 = Eigen::MatrixXcd::Identity(n, n);
    s.s21 = Eigen::MatrixXcd::Identity(n, n);
    return s;
}

SMatrix interfaceS(const Eigen::MatrixXcd& O)
{
    const int n1 = int(O.rows()), n2 = int(O.cols());
    const Eigen::MatrixXcd I1 = Eigen::MatrixXcd::Identity(n1, n1), I2 = Eigen::MatrixXcd::Identity(n2, n2);
    const Eigen::MatrixXcd OOt = O * O.transpose(), OtO = O.transpose() * O;
    const Eigen::PartialPivLU<Eigen::MatrixXcd> lu1(I1 + OOt), lu2(I2 + OtO);
    SMatrix s;
    s.s11 = lu1.solve(I1 - OOt);
    s.s21 = lu2.solve(2.0 * O.transpose());
    s.s22 = -lu2.solve(I2 - OtO);
    s.s12 = lu1.solve(2.0 * O);
    return s;
}

SMatrix junctionS(const Eigen::MatrixXcd& ab, const Eigen::MatrixXcd& ba)
{
    // E on the right's h and H on the left's e; and the other way - the
    // interface seen from the right, turned round.
    SMatrix s = interfaceS(ab);
    const SMatrix back = interfaceS(ba);
    s.s11 = 0.5 * (s.s11 + back.s22);
    s.s22 = 0.5 * (s.s22 + back.s11);
    s.s12 = 0.5 * (s.s12 + back.s21);
    s.s21 = 0.5 * (s.s21 + back.s12);
    return s;
}

SMatrix propagationS(const std::vector<cd>& beta, double length)
{
    const int n = int(beta.size());
    SMatrix s;
    s.s11 = Eigen::MatrixXcd::Zero(n, n);
    s.s22 = Eigen::MatrixXcd::Zero(n, n);
    Eigen::VectorXcd p(n);
    for (int i = 0; i < n; ++i) p(i) = std::exp(-J * beta[std::size_t(i)] * length);
    s.s12 = p.asDiagonal();
    s.s21 = p.asDiagonal();
    return s;
}

SMatrix cascade(const SMatrix& a, const SMatrix& b)
{
    // a: left -> middle, b: middle -> right. X = (I - b11 a22)⁻¹, Y = (I - a22 b11)⁻¹.
    const int m = int(a.s22.rows());
    const Eigen::MatrixXcd I = Eigen::MatrixXcd::Identity(m, m);
    const Eigen::PartialPivLU<Eigen::MatrixXcd> X(I - b.s11 * a.s22), Y(I - a.s22 * b.s11);
    const Eigen::MatrixXcd Xb12 = X.solve(b.s12);
    SMatrix s;
    s.s11 = a.s11 + a.s12 * X.solve(b.s11 * a.s21);
    s.s12 = a.s12 * Xb12;
    s.s21 = b.s21 * Y.solve(a.s21);
    s.s22 = b.s22 + b.s21 * (a.s22 * Xb12);
    return s;
}

SMatrix powerS(const SMatrix& s, long long n)
{
    // (Powers of one S-matrix: the star product is associative and they
    // commute, so by its binary digits - s, s², s⁴... - those wanted.)
    SMatrix result = identityS(s.left()), base = s;
    for (bool first = true; n > 0; n >>= 1) {
        if (!first) base = cascade(base, base);
        first = false;
        if (n & 1) result = cascade(result, base);
    }
    return result;
}

// ---------------------------------------------------------------- the cascade

std::vector<std::pair<int, int>> emeJunctions(const std::vector<EmeCell>& cells, const std::vector<EmePeriodic>& periodic, double stol)
{
    std::vector<std::pair<int, int>> pairs;
    std::map<std::pair<int, int>, int> seen;
    auto need = [&](int a, int b) {
        if (a != b && seen.emplace(std::make_pair(a, b), 0).second) pairs.push_back({a, b});
    };
    for (std::size_t c = 1; c < cells.size(); ++c) need(cells[c - 1].section, cells[c].section);
    for (const EmePeriodic& p : periodic) {
        if (p.periods < 2) continue;
        std::size_t c0 = cells.size(), c1 = 0;
        for (std::size_t c = 0; c < cells.size(); ++c)
            if (cells[c].s0 >= p.s0 - stol && cells[c].s1 <= p.s1 + stol) {
                c0 = std::min(c0, c);
                c1 = c;
            }
        if (c0 < cells.size()) need(cells[c1].section, cells[c0].section);
    }
    return pairs;
}

EmeCascade emeCascade(const std::vector<EmeCell>& cells, const std::vector<EmePeriodic>& periodic, double stol,
                      const std::function<SMatrix(std::size_t)>& carried, const std::function<const SMatrix&(int, int)>& junction)
{
    // (The cells from first to last, with the interfaces between them.)
    auto run = [&](std::size_t first, std::size_t last) {
        SMatrix s = carried(first);
        for (std::size_t c = first + 1; c <= last; ++c) s = cascade(cascade(s, junction(cells[c - 1].section, cells[c].section)), carried(c));
        return s;
    };
    EmeCascade out;
    for (std::size_t c = 0, previous = 0; c < cells.size();) {
        std::size_t last = c;
        long long periods = 1;
        for (const EmePeriodic& p : periodic)
            if (std::abs(cells[c].s0 - p.s0) <= stol) {
                while (last + 1 < cells.size() && cells[last + 1].s1 <= p.s1 + stol) ++last;
                periods = p.periods;
                break;
            }
        SMatrix block = run(c, last);
        for (std::size_t k = c + 1; k <= last; ++k) out.uses[{cells[k - 1].section, cells[k].section}] += periods;
        if (periods > 1) {
            const SMatrix period = cascade(block, junction(cells[last].section, cells[c].section));
            block = cascade(powerS(period, periods - 1), block);
            out.repeated += periods;
            out.uses[{cells[last].section, cells[c].section}] += periods - 1;
        }
        if (c > 0) ++out.uses[{cells[previous].section, cells[c].section}];
        out.total = c == 0 ? block : cascade(cascade(out.total, junction(cells[previous].section, cells[c].section)), block);
        previous = last;
        c = last + 1;
    }
    return out;
}

void emePortS(EmeResult& r, const std::vector<EmePort>& ports, const SMatrix& total, const std::vector<Eigen::RowVectorXcd>& projL,
              const std::vector<Eigen::RowVectorXcd>& projR, int firstCount, int lastCount)
{
    // S between the port modes: [left; right] of the cells' S.
    const int nL = int(projL.size()), nR = int(projR.size()), N = nL + nR;
    Eigen::MatrixXcd QL = Eigen::MatrixXcd::Zero(nL, firstCount), QR = Eigen::MatrixXcd::Zero(nR, lastCount);
    for (int i = 0; i < nL; ++i) QL.row(i) = projL[std::size_t(i)];
    for (int i = 0; i < nR; ++i) QR.row(i) = projR[std::size_t(i)];
    Eigen::MatrixXcd S = Eigen::MatrixXcd::Zero(N, N);
    if (nL > 0) S.block(0, 0, nL, nL) = QL * total.s11 * QL.transpose();
    if (nL > 0 && nR > 0) {
        S.block(0, nL, nL, nR) = QL * total.s12 * QR.transpose();
        S.block(nL, 0, nR, nL) = QR * total.s21 * QL.transpose();
    }
    if (nR > 0) S.block(nL, nL, nR, nR) = QR * total.s22 * QR.transpose();
    // In the model's order of ports: left ones first came from the loop's
    // order; put each port mode at its own place.
    std::vector<int> order;   // S's row of each port mode in r.portModes' order
    {
        int li = 0, ri = 0;
        for (const EmeResult::PortMode& pm : r.portModes) order.push_back(ports[std::size_t(pm.port)].atEnd ? nL + ri++ : li++);
    }
    r.S = Eigen::MatrixXcd::Zero(N, N);
    for (int i = 0; i < N; ++i)
        for (int j = 0; j < N; ++j) r.S(i, j) = S(order[std::size_t(i)], order[std::size_t(j)]);
    r.balance.assign(std::size_t(N), 0.0);
    for (int j = 0; j < N; ++j) r.balance[std::size_t(j)] = r.S.col(j).squaredNorm();
}

// ---------------------------------------------------------------- the globals

QString emeGlobalPart(const QString& name)
{
    QString out;
    for (const QChar c : name) out += c.isLetterOrNumber() || c == QLatin1Char('_') ? c : QLatin1Char('_');
    return out;
}

void emeGlobals(const QString& tag, const std::vector<EmePort>& ports, const EmeResult& r, const EmeGlobalSetter& set, const QString& teFraction)
{
    const QString p = tag + QLatin1Char('.');
    set(p + QStringLiteral("lambda0"), C0 / r.frequency, Dim::length(), tr("free-space wavelength"));
    set(p + QStringLiteral("freq"), r.frequency, Dim::of(0, 0, -1), tr("frequency"));
    const int N = int(r.portModes.size());
    const double k0 = 2 * M_PI * r.frequency / C0;
    auto portOf = [&](int i) { return r.portModes[std::size_t(i)].port; };
    for (int i = 0; i < N; ++i) {
        const EmeResult::PortMode& pm = r.portModes[std::size_t(i)];
        const QString name = ports[std::size_t(pm.port)].name;
        const QString id = emeGlobalPart(name) + QLatin1Char('_') + pm.label;
        const QString of = tr("port %1's %2 (S-parameter port %3)").arg(name, pm.label).arg(i + 1);
        set(p + QStringLiteral("neff_") + id, pm.neff.real(), Dim(), tr("%1: its effective index").arg(of));
        set(p + QStringLiteral("alpha_") + id, -2 * k0 * pm.neff.imag(), Dim::of(-1), tr("%1: its power's loss per metre").arg(of));
        set(p + QStringLiteral("TEfraction_") + id, pm.te, Dim(),
            teFraction.isEmpty() ? tr("%1: of its transverse |E|², the part across the axis in the plane").arg(of) : tr("%1: %2").arg(of, teFraction));
    }
    int first = -1;
    for (int j = 0; j < N; ++j) {
        if (!ports[std::size_t(portOf(j))].excite) continue;
        if (first < 0) first = j;
        for (int i = 0; i < N; ++i) {
            const std::complex<double> v = r.S(i, j);
            const QString base = N <= 9 ? p + QStringLiteral("S%1%2").arg(i + 1).arg(j + 1) : p + QStringLiteral("S_%1_%2").arg(i + 1).arg(j + 1);
            const QString what = tr("S-parameter %1 %2: into port %3's %4 of port %5's %6")
                                     .arg(i + 1)
                                     .arg(j + 1)
                                     .arg(ports[std::size_t(portOf(i))].name, r.portModes[std::size_t(i)].label)
                                     .arg(ports[std::size_t(portOf(j))].name, r.portModes[std::size_t(j)].label);
            set(base, v.real(), Dim(), what + tr(", its real part"));
            set(base + QStringLiteral("_im"), v.imag(), Dim(), what + tr(", its imaginary part"));
            set(base + QStringLiteral("dB"), 20 * std::log10(std::abs(v)), Dim(), what + tr(" in dB (of power, 10 log |S|²)"));
            set(base + QStringLiteral("_abs"), std::abs(v), Dim(), what + tr(", its magnitude"));
            set(base + QStringLiteral("_arg"), std::arg(v) * 180 / M_PI, Dim(), what + tr(", its phase in degrees"));
        }
    }
    if (first < 0) return;
    double R = 0, T = 0;
    for (int i = 0; i < N; ++i) (portOf(i) == portOf(first) ? R : T) += std::norm(r.S(i, first));
    const QString fed = tr("of port %1's %2 fed").arg(ports[std::size_t(portOf(first))].name, r.portModes[std::size_t(first)].label);
    set(p + QStringLiteral("R"), R, Dim(), tr("reflectance %1: the power back in its port's modes").arg(fed));
    set(p + QStringLiteral("T"), T, Dim(), tr("transmittance %1: the power out by the other ports' modes").arg(fed));
    // (A full wave's: over every mode carrying power at the ports, those
    // taken as S-parameter ports or not - its ports absorb, or their PMLs
    // take, them all: a window's own modes too, radiation reaching the
    // port's plane.)
    if (int(r.back.size()) == N && int(r.balance.size()) == N) {
        const double back = r.back[std::size_t(first)];
        set(p + QStringLiteral("Rall"), back, Dim(),
            tr("reflectance %1 in every mode carrying power at its port, taken or not (its window's own, radiation, too)").arg(fed));
        set(p + QStringLiteral("Tall"), r.balance[std::size_t(first)] - back, Dim(),
            tr("transmittance %1 in every mode carrying power at the other ports, taken or not (their windows' own, radiation, too)").arg(fed));
    }
    set(p + QStringLiteral("L"), 1 - R - T, Dim(), tr("what is lost %1: radiated, absorbed, or into modes no port takes").arg(fed));
}

// ------------------------------------------------------------- Touchstone

QString emeTouchstone(const std::vector<EmePort>& devicePorts, bool fullWave, const std::vector<EmeResult>& results, const QStringList& comments,
                      int* ports, QString* error, bool rf, const QString& method)
{
    if (results.empty()) {
        if (error) *error = tr("nothing is solved");
        return {};
    }
    const EmeResult& first = results.front();
    const int N = int(first.portModes.size());
    for (const EmeResult& r : results)
        if (int(r.portModes.size()) != N || r.S.rows() != N) {
            if (error) *error = tr("the wavelengths' port modes differ in number");
            return {};
        }
    if (N == 0) {
        if (error) *error = tr("there is no port mode");
        return {};
    }
    if (ports) *ports = N;
    auto num = [](double v) { return QString::number(v, 'g', 12); };
    QString out;
    for (const QString& c : comments)
        for (const QString& line : c.split(QLatin1Char('\n'))) out += QStringLiteral("! ") + line + QLatin1Char('\n');
    double reference = 50;
    if (rf) {
        // An RF solve's: its lumped ports' reference impedance - the first's.
        bool firstLumped = true, differ = false, modal = false;
        for (const EmeResult::PortMode& pm : results.front().portModes) {
            const EmePort& p = devicePorts[std::size_t(pm.port)];
            if (!p.lumped) {
                modal = true;
                continue;
            }
            if (firstLumped) reference = p.impedance;
            else if (std::abs(p.impedance - reference) > 1e-9 * reference) differ = true;
            firstLumped = false;
        }
        out += QStringLiteral("! RF S-parameters by the finite element method in full\n");
        if (differ)
            out += QStringLiteral("! The lumped ports' reference impedances differ: each port's S is of its own (below), not of the R this file says\n");
        if (modal) out += QStringLiteral("! A waveguide port's modes are normalized to 1 W: their S of no impedance, the file's R a placeholder for them\n");
        for (int i = 0; i < N; ++i) {
            const EmeResult::PortMode& pm = first.portModes[std::size_t(i)];
            const EmePort& p = devicePorts[std::size_t(pm.port)];
            if (p.lumped) out += QStringLiteral("! Port %1: lumped port %2, %3 ohms\n").arg(i + 1).arg(p.name, num(p.impedance));
            else
                out += QStringLiteral("! Port %1: port %2's mode %3 (neff %4 at %5)\n")
                           .arg(i + 1)
                           .arg(p.name, pm.label, formatNumber(pm.neff.real(), 6), formatQuantity(first.frequency, Dim::of(0, 0, -1)));
        }
    } else
        out += QStringLiteral("! Optical S-parameters by %1: each port an optical port's mode, normalized to 1 W - the reference "
                              "impedance below a placeholder, the same at every port\n")
                   .arg(method.isEmpty() ? QStringLiteral("eigenmode expansion") : method);
    for (int i = 0; i < N && !rf; ++i) {
        const EmeResult::PortMode& pm = first.portModes[std::size_t(i)];
        if (fullWave)
            out += QStringLiteral("! Port %1: optical port %2's %3 (neff %4 at %5)\n")
                       .arg(i + 1)
                       .arg(devicePorts[std::size_t(pm.port)].name, pm.label, formatNumber(pm.neff.real(), 6),
                            formatQuantity(C0 / first.frequency, Dim::length()));
        else
            out += QStringLiteral("! Port %1: optical port %2's %3, at the %4 of the device (neff %5 at %6)\n")
                       .arg(i + 1)
                       .arg(devicePorts[std::size_t(pm.port)].name, pm.label,
                            devicePorts[std::size_t(pm.port)].atEnd ? QStringLiteral("end") : QStringLiteral("start"),
                            formatNumber(pm.neff.real(), 6), formatQuantity(C0 / first.frequency, Dim::length()));
    }
    out += QStringLiteral("# Hz S RI R %1\n").arg(num(reference));
    std::vector<int> order(results.size());
    for (std::size_t k = 0; k < order.size(); ++k) order[k] = int(k);
    std::sort(order.begin(), order.end(), [&](int a, int b) { return results[std::size_t(a)].frequency < results[std::size_t(b)].frequency; });
    for (int k : order) {
        const EmeResult& r = results[std::size_t(k)];
        // Two ports: S11 S21 S12 S22; else by rows, four to a line.
        std::vector<std::pair<int, int>> cells;
        if (N == 2) cells = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
        else
            for (int i = 0; i < N; ++i)
                for (int j = 0; j < N; ++j) cells.push_back({i, j});
        QString line = num(r.frequency);
        int onLine = 0;
        for (const auto& [i, j] : cells) {
            if (N > 2 && onLine == 4) {
                out += line + QLatin1Char('\n');
                line.clear();
                onLine = 0;
            }
            line += QLatin1Char(' ') + num(r.S(i, j).real()) + QLatin1Char(' ') + num(r.S(i, j).imag());
            ++onLine;
            if (N > 2 && j == N - 1) {
                out += line + QLatin1Char('\n');
                line.clear();
                onLine = 0;
            }
        }
        if (!line.isEmpty()) out += line + QLatin1Char('\n');
    }
    return out;
}

} // namespace qucs_s::fem
