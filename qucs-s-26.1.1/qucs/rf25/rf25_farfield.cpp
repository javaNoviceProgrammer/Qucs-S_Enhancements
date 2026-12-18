/*
 * rf25_farfield.cpp - RF 2.5D: the far field of a full-wave solve's currents
 * by reciprocity (rf25_farfield.h).
 */
#include "rf25_farfield.h"

#include <Eigen/Dense>

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

namespace qucs_s::rf25 {

namespace {

using Complex = std::complex<double>;
using MatrixC = Eigen::MatrixXcd;
const Complex kJ(0, 1);
constexpr double kMu0 = 4e-7 * M_PI;

QString tr(const char* text)
{
    return QCoreApplication::translate("RF25FarField", text);
}

/// sin(x)/x, at nought one.
Complex sinc(Complex x)
{
    return std::abs(x) < 1e-6 ? Complex(1, 0) - x * x / 6.0 : std::sin(x) / x;
}

/*!
 * One of the stack's two lines for a plane wave from (theta, .) above: its
 * voltage and current at any height, the incident wave's tangential E at the
 * top \a incident (1 for TE, cos theta for TM), in the medium over the stack
 * (Layers::epsrAbove, murAbove); the ground a short, or with none the
 * half-space below (epsrBelow, murBelow) the wave goes on into.
 */
struct PlaneLine {
    struct Slab {
        double z0 = 0, z1 = 0;
        Complex kz, a, b;       ///< a = Z kz, b = kz / Z: finite at kz nought
        Complex epsZ;           ///< F/m, along z (E_z = k_r I / (w eps_z))
        Complex v, i;           ///< at its bottom, scaled
    };
    QList<Slab> slabs;
    bool ok = false;

    PlaneLine(const Layers& layers, double frequency, double theta, bool tm, Complex incident)
    {
        const double w = 2 * M_PI * frequency;
        const double epsA = kEps0 * layers.epsrAbove, muA = kMu0 * layers.murAbove, kA = w * std::sqrt(muA * epsA);
        const double kr = kA * std::sin(theta);
        // (Im kz <= 0: the wave that goes, or dies, away from its source.)
        const auto kzOf = [](Complex k2) {
            Complex v = std::sqrt(k2);
            return v.imag() > 0 ? -v : v;
        };
        // At the bottom the ground's short (V nought), or the half-space below
        // it goes on into: V / -I its wave impedance there.
        Complex v(0, 0), i(1, 0);
        if (!layers.groundBelow) {
            const double epsB = kEps0 * layers.epsrBelow, muB = kMu0 * layers.murBelow;
            const Complex kzB = kzOf(w * w * muB * epsB - kr * kr);
            if (std::abs(kzB) == 0) {
                // (Grazing along it: TE an open, TM a short.)
                if (!tm) {
                    v = Complex(1, 0);
                    i = Complex(0, 0);
                }
            } else {
                v = -(tm ? kzB / (w * epsB) : w * muB / kzB);
            }
        }
        for (const Layers::Slab& s : layers.slabs) {
            Slab out;
            out.z0 = s.z0;
            out.z1 = s.z1;
            const Complex eps = kEps0 * s.permittivityAt(frequency) - Complex(0, s.sigma / w);
            const Complex epsZ = s.uniaxial() ? kEps0 * s.permittivityZAt(frequency) - Complex(0, s.sigma / w) : eps;
            const Complex mu = kMu0 * s.mur * Complex(1, -s.mtand);
            if (tm) {
                out.kz = std::sqrt(eps / epsZ) * kzOf(w * w * mu * epsZ - kr * kr);
                out.a = out.kz * out.kz / (w * eps);
                out.b = w * eps;
            } else {
                out.kz = kzOf(w * w * mu * eps - kr * kr);
                out.a = w * mu;
                out.b = out.kz * out.kz / (w * mu);
            }
            out.epsZ = epsZ;
            out.v = v;
            out.i = i;
            const double h = s.z1 - s.z0;
            const Complex c = std::cos(out.kz * h), si = h * sinc(out.kz * h);
            const Complex nv = v * c - kJ * out.a * si * i, ni = i * c - kJ * out.b * si * v;
            v = nv;
            i = ni;
            slabs << out;
        }
        // The medium over it: the incident wave and what the stack sends back.
        const double kz0 = kA * std::cos(theta);
        const Complex z0 = tm ? Complex(kz0 / (w * epsA), 0) : Complex(w * muA / std::max(kz0, 1e-300), 0);
        if (std::abs(i) == 0) return;
        const Complex zin = -v / i;
        const Complex gamma = (zin - z0) / (zin + z0);
        const Complex top = incident * (1.0 + gamma);
        if (std::abs(v) == 0) return;
        const Complex scale = top / v;
        for (Slab& s : slabs) {
            s.v *= scale;
            s.i *= scale;
        }
        ok = true;
    }

    /// The slab \a z (m) is in, or -1.
    int slabAt(double z) const
    {
        for (int n = 0; n < slabs.size(); ++n)
            if (z >= slabs.at(n).z0 - 1e-15 && z <= slabs.at(n).z1 + 1e-15) return n;
        return -1;
    }
    /// V and I at \a z.
    void at(double z, Complex* v, Complex* i) const
    {
        const int n = slabAt(z);
        if (n < 0) {
            *v = *i = Complex(0, 0);
            return;
        }
        const Slab& s = slabs.at(n);
        const double d = z - s.z0;
        const Complex c = std::cos(s.kz * d), si = d * sinc(s.kz * d);
        *v = s.v * c - kJ * s.a * si * s.i;
        *i = s.i * c - kJ * s.b * si * s.v;
    }
    /// E_z at \a z: k_r I / (w eps_z).
    Complex ez(double z, double kr, double w) const
    {
        Complex v, i;
        at(z, &v, &i);
        const int n = slabAt(z);
        return n < 0 ? Complex(0, 0) : kr * i / (w * slabs.at(n).epsZ);
    }
};

/// The stack turned upside down - z to its height less z, the half-spaces
/// swapped -, and \a sources with it, an upward current then downward: the
/// field of a plane wave from below is the turned stack's from above.
Layers turned(const Layers& layers)
{
    Layers out = layers;
    const double top = layers.height();
    out.slabs.clear();
    for (auto it = layers.slabs.crbegin(); it != layers.slabs.crend(); ++it) {
        Layers::Slab s = *it;
        s.z0 = top - it->z1;
        s.z1 = top - it->z0;
        out.slabs << s;
    }
    out.epsrAbove = layers.epsrBelow;
    out.murAbove = layers.murBelow;
    out.epsrBelow = layers.epsrAbove;
    out.murBelow = layers.murAbove;
    out.groundBelow = out.groundAbove = false;
    return out;
}
QList<FarSource> turned(const Layers& layers, const QList<FarSource>& sources)
{
    const double top = layers.height();
    QList<FarSource> out;
    for (FarSource s : sources) {
        const double z0 = s.z0, z1 = s.z1;
        s.z0 = top - z1;
        s.z1 = top - z0;
        if (s.from == s.to && z1 > z0) s.current = -s.current;
        out << s;
    }
    return out;
}

FarFieldAt fromAbove(const Layers& layers, double frequency, const QList<FarSource>& sources, double theta, double phi);

/// Gauss-Legendre's \a n nodes and weights on [-1, 1].
void gaussLegendre(int n, std::vector<double>* x, std::vector<double>* wt)
{
    x->assign(std::size_t(n), 0);
    wt->assign(std::size_t(n), 0);
    for (int i = 0; i < n; ++i) {
        double z = std::cos(M_PI * (i + 0.75) / (n + 0.5)), dp = 0;
        for (int it = 0; it < 100; ++it) {
            double p0 = 1, p1 = z;
            for (int k = 2; k <= n; ++k) {
                const double p2 = ((2 * k - 1) * z * p1 - (k - 1) * p0) / k;
                p0 = p1;
                p1 = p2;
            }
            dp = n * (z * p1 - p0) / (z * z - 1);
            const double dz = p1 / dp;
            z -= dz;
            if (std::abs(dz) < 1e-16) break;
        }
        (*x)[std::size_t(i)] = z;
        (*wt)[std::size_t(i)] = 2 / ((1 - z * z) * dp * dp);
    }
}

} // namespace

double Radiation::directivity() const
{
    return power > 0 ? 4 * M_PI * most / power : 0;
}

FarFieldAt farFieldOf(const Layers& layers, double frequency, const QList<FarSource>& sources, double theta, double phi)
{
    // Below the stack - with no ground under it - the turned stack's above,
    // theta from the other pole; the theta unit vector turned with z.
    if (theta > M_PI / 2) {
        if (layers.groundBelow || layers.slabs.isEmpty()) return FarFieldAt{};
        FarFieldAt out = fromAbove(turned(layers), frequency, turned(layers, sources), M_PI - theta, phi);
        out.theta = -out.theta;
        return out;
    }
    return fromAbove(layers, frequency, sources, theta, phi);
}

double farIntensityOf(const Layers& layers, const FarFieldAt& e, double theta)
{
    // (In the medium the direction is in: its wave impedance.)
    const bool below = theta > M_PI / 2;
    const double eta = std::sqrt(kMu0 / kEps0) * std::sqrt(below ? layers.murBelow / layers.epsrBelow : layers.murAbove / layers.epsrAbove);
    return (std::norm(e.theta) + std::norm(e.phi)) / (2 * eta);
}

namespace {

FarFieldAt fromAbove(const Layers& layers, double frequency, const QList<FarSource>& sources, double theta, double phi)
{
    FarFieldAt out;
    const double w = 2 * M_PI * frequency, muA = kMu0 * layers.murAbove, kA = w * std::sqrt(muA * kEps0 * layers.epsrAbove);
    const double kr = kA * std::sin(theta);
    const PlaneLine te(layers, frequency, theta, false, 1.0), tm(layers, frequency, theta, true, std::cos(theta));
    if (!te.ok || !tm.ok) return out;
    const double cp = std::cos(phi), sp = std::sin(phi);
    std::vector<double> gx, gw;
    gaussLegendre(8, &gx, &gw);
    Complex eTheta(0, 0), ePhi(0, 0);
    for (const FarSource& s : sources) {
        const QPointF d = s.to - s.from;
        const double length = std::hypot(d.x(), d.y());
        if (length > 0) {
            // In the plane: the tangential field along it, its phase across it.
            const double tx = d.x() / length, ty = d.y() / length;
            const QPointF mid = 0.5 * (s.from + s.to);
            const double u = kr * (tx * cp + ty * sp);
            const Complex along = s.current * length * sinc(0.5 * u * length) * std::exp(kJ * kr * (mid.x() * cp + mid.y() * sp));
            Complex v, i;
            tm.at(s.z0, &v, &i);
            eTheta += along * v * (tx * cp + ty * sp);
            te.at(s.z0, &v, &i);
            ePhi += along * v * (-tx * sp + ty * cp);
        } else if (s.z1 > s.z0) {
            // Up z: E_z along it, the TM line's alone, slab by slab.
            Complex sum(0, 0);
            for (const PlaneLine::Slab& slab : tm.slabs) {
                const double lo = std::max(s.z0, slab.z0), hi = std::min(s.z1, slab.z1);
                if (!(hi > lo)) continue;
                for (std::size_t g = 0; g < gx.size(); ++g) {
                    const double z = 0.5 * (lo + hi) + 0.5 * (hi - lo) * gx[g];
                    sum += 0.5 * (hi - lo) * gw[g] * tm.ez(z, kr, w);
                }
            }
            eTheta += s.current * sum * std::exp(kJ * kr * (s.from.x() * cp + s.from.y() * sp));
        }
    }
    const Complex factor = -kJ * w * muA / (4 * M_PI);
    out.theta = factor * eTheta;
    out.phi = factor * ePhi;
    return out;
}

} // namespace

Radiation radiationOf(const Layers& layers, double frequency, const QList<FarSource>& sources, int order)
{
    Radiation out;
    std::vector<double> x, wt;
    gaussLegendre(order, &x, &wt);
    // The upper half-space, and with no ground under the stack the lower too.
    const bool below = !layers.groundBelow;
    for (int half = 0; half < (below ? 2 : 1); ++half)
        for (std::size_t a = 0; a < x.size(); ++a) {
            const double theta = half * M_PI / 2 + M_PI / 4 * (1 + x[a]), wTheta = M_PI / 4 * wt[a];
            for (int quarter = 0; quarter < 4; ++quarter)
                for (std::size_t b = 0; b < x.size(); ++b) {
                    const double phi = quarter * M_PI / 2 + M_PI / 4 * (1 + x[b]), wPhi = M_PI / 4 * wt[b];
                    const double u = farIntensityOf(layers, farFieldOf(layers, frequency, sources, theta, phi), theta);
                    const double p = u * std::sin(theta) * wTheta * wPhi;
                    out.power += p;
                    if (half == 1) out.powerBelow += p;
                    if (u > out.most) {
                        out.most = u;
                        out.thetaMost = theta;
                        out.phiMost = phi;
                    }
                }
        }
    // The peak between the nodes: the golden section about the best, in
    // theta and phi in turn, each over a node's spacing either side.
    const auto intensity = [&](double theta, double phi) { return farIntensityOf(layers, farFieldOf(layers, frequency, sources, theta, phi), theta); };
    const double spacing = M_PI / 2 / order * 2;
    const auto golden = [&](double lo, double hi, const std::function<double(double)>& f) {
        const double g = 0.5 * (std::sqrt(5.0) - 1);
        double a = lo, b = hi, c = b - g * (b - a), d = a + g * (b - a), fc = f(c), fd = f(d);
        for (int i = 0; i < 40; ++i) {
            if (fc > fd) {
                b = d;
                d = c;
                fd = fc;
                c = b - g * (b - a);
                fc = f(c);
            } else {
                a = c;
                c = d;
                fc = fd;
                d = a + g * (b - a);
                fd = f(d);
            }
        }
        return 0.5 * (a + b);
    };
    for (int round = 0; round < 3; ++round) {
        // (Within its own half-space.)
        const bool down = out.thetaMost > M_PI / 2;
        const double lo = down ? M_PI / 2 * 1.0001 : 0.0, hi = down ? M_PI : M_PI / 2 * 0.9999;
        const double t = golden(std::max(lo, out.thetaMost - spacing), std::min(hi, out.thetaMost + spacing),
                                [&](double theta) { return intensity(theta, out.phiMost); });
        if (intensity(t, out.phiMost) > out.most) {
            out.thetaMost = t;
            out.most = intensity(t, out.phiMost);
        }
        const double p = golden(out.phiMost - 2 * spacing, out.phiMost + 2 * spacing, [&](double phi) { return intensity(out.thetaMost, phi); });
        if (intensity(out.thetaMost, p) > out.most) {
            out.phiMost = p;
            out.most = intensity(out.thetaMost, p);
        }
    }
    return out;
}

QList<FarSource> farSourcesOf(const FullWave& wave, int k, int port, QStringList* notes)
{
    QList<FarSource> out;
    if (k < 0 || k >= wave.currents.size() || port < 0 || port >= wave.currents.at(k).size()) return out;
    const QList<Complex>& currents = wave.currents.at(k).at(port);
    for (int a = 0; a < wave.geometry.size() && a < currents.size(); ++a) {
        const Filament& f = wave.geometry.at(a);
        FarSource s;
        s.from = f.from;
        s.to = f.to;
        s.z0 = std::min(f.z0, f.z1);
        s.z1 = std::max(f.z0, f.z1);
        s.current = f.z1 < f.z0 ? -currents.at(a) : currents.at(a);
        out << s;
    }
    for (const FullWave::PortPathLeg& leg : wave.portPaths) {
        if (leg.port != port) continue;
        FarSource s;
        s.from = s.to = leg.at;
        s.z0 = leg.z0;
        s.z1 = leg.z1;
        s.current = leg.current;
        out << s;
    }
    if (notes != nullptr && port < wave.namesReturns.size() && wave.namesReturns.at(port))
        *notes << tr("%1 returns through what it names: its own leg across to them is not in the far field.").arg(wave.portNames.value(port));
    return out;
}

AntennaFigures antennaFiguresOf(const FullWave& wave, const Stack& stack, int k, int port, bool othersOpen)
{
    AntennaFigures out;
    const Layers layers = layersOf(stack);
    if (!layers.ok()) {
        out.problems += layers.problems;
        return out;
    }
    if (layers.groundAbove) {
        out.problems << tr("A stack under a lid radiates nothing out of it: it has no far field.");
        return out;
    }
    if (k < 0 || k >= wave.frequencies.size() || port < 0 || port >= wave.portNames.size() || k >= wave.currents.size()) {
        out.problems << tr("No such port or frequency of the solve.");
        return out;
    }
    if (!(wave.frequencies.at(k) > 0)) {
        out.problems << tr("At 0 Hz nothing radiates: the far field is of a frequency above it.");
        return out;
    }
    if (wave.currents.at(k).isEmpty()) {
        const int near = wave.nearestKept(k);
        out.problems << (near < 0 ? tr("The solve kept no currents, which the far field is of.")
                                  : tr("The solve's currents were not kept at %1 GHz - a long sweep keeps them at some of its "
                                       "frequencies alone -: the nearest it kept them at is %2 GHz.")
                                        .arg(wave.frequencies.at(k) / 1e9, 0, 'g', 6)
                                        .arg(wave.frequencies.at(near) / 1e9, 0, 'g', 6));
        return out;
    }
    // The ports' currents: the port's alone with the others open, or driven
    // through its reference, the others ended by theirs - (Z + Z_ref) I =
    // V_s e_p, V_s a volt.
    const int n = int(wave.portNames.size());
    out.othersOpen = othersOpen || n == 1;
    std::vector<Complex> current(std::size_t(n), Complex(0, 0));
    Complex vSource(0, 0);
    const auto ref = [&wave](int q) { return q < wave.references.size() && wave.references.at(q) > 0 ? wave.references.at(q) : 50.0; };
    if (out.othersOpen) {
        current[std::size_t(port)] = 1;
        vSource = wave.z.at(k).at(port).at(port) + ref(port);
    } else {
        MatrixC a(n, n);
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) a(i, j) = wave.z.at(k).at(i).at(j) + (i == j ? ref(i) : 0.0);
        Eigen::VectorXcd e = Eigen::VectorXcd::Zero(n);
        e(port) = 1;
        const Eigen::VectorXcd i = Eigen::PartialPivLU<MatrixC>(a).solve(e);
        for (int q = 0; q < n; ++q) current[std::size_t(q)] = i(q);
        vSource = 1;
    }
    Complex vPort(0, 0);
    for (int q = 0; q < n; ++q) vPort += wave.z.at(k).at(port).at(q) * current[std::size_t(q)];
    out.accepted = 0.5 * (vPort * std::conj(current[std::size_t(port)])).real();
    for (int q = 0; q < n; ++q)
        if (q != port && !out.othersOpen) out.loads += 0.5 * std::norm(current[std::size_t(q)]) * ref(q);
    out.incident = std::norm(vSource) / (8 * ref(port));
    QList<FarSource> sources;
    for (int q = 0; q < n; ++q) {
        if (std::abs(current[std::size_t(q)]) == 0) continue;
        for (FarSource s : farSourcesOf(wave, k, q, q == port ? &out.notes : nullptr)) {
            s.current *= current[std::size_t(q)];
            sources << s;
        }
    }
    out.notes << (out.othersOpen ? (n == 1 ? QString() : tr("The other ports are open, as the solve's currents are taken."))
                                 : tr("The other ports are ended by their references, as a measurement's are."));
    out.notes.removeAll(QString());
    const double f = wave.frequencies.at(k);
    out.sources = sources;
    const Radiation r = radiationOf(layers, f, sources);
    out.radiated = r.power;
    out.radiatedBelow = r.powerBelow;
    // (With no ground under it, into the half-space below too: counted, and
    //  said - an antenna on an open substrate had none of its figures.)
    if (!layers.groundBelow && r.power > 0)
        out.notes << tr("With no ground under it, it radiates into the half-space below as well (relative permittivity %1): "
                        "%2 % of what it radiates goes there, counted in its radiated power, directivity, gains and "
                        "efficiency.")
                         .arg(layers.epsrBelow, 0, 'g', 4)
                         .arg(100 * r.powerBelow / r.power, 0, 'f', 1);
    out.directivity = r.directivity();
    out.gain = out.accepted > 0 ? 4 * M_PI * r.most / out.accepted : 0;
    out.realizedGain = out.incident > 0 ? 4 * M_PI * r.most / out.incident : 0;
    const double taken = out.accepted - out.loads;
    out.efficiency = taken > 0 ? r.power / taken : 0;
    // (Radiated past what the structure takes - a patch over vacuum 1.002 to
    //  1.005, its gain over its directivity, the solve's error in the two
    //  powers' difference: held at one, the gains with it, and said.)
    if (out.efficiency > 1) {
        out.notes << tr("It radiates %1 % more than it takes, which is the solve's error in the two: its efficiency is taken "
                        "as one, and its gains as its directivity's.")
                         .arg(100 * (out.efficiency - 1), 0, 'g', 2);
        out.gain /= out.efficiency;
        out.realizedGain /= out.efficiency;
        out.efficiency = 1;
    }
    out.thetaMost = r.thetaMost;
    out.phiMost = r.phiMost;
    return out;
}

} // namespace qucs_s::rf25
