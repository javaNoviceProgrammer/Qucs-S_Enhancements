/*
 * test_rf25_farfield.cpp - the far field of a full-wave solve's currents
 * (rf25/rf25_farfield.h): a short horizontal dipole and a short monopole
 * over a ground in vacuum, against their closed forms - the image theory's
 * array factors - and their radiated power, integrated here; a dipole on a
 * grounded slab against the slab's own line written here; and, in a full
 * solve of a patch over vacuum, the power it accepts radiated, nothing else
 * carrying any away.
 */
#include <QtTest>

#include "rf25/rf25_farfield.h"
#include "rf25/rf25_fullwave.h"
#include "rf25/rf25_kept.h"
#include "rf25/rf25_mesh.h"

#include <algorithm>
#include <cmath>
#include <complex>

namespace rf = qucs_s::rf25;
using Complex = std::complex<double>;

namespace {

constexpr double kMu0 = 4e-7 * M_PI;
const Complex kJ(0, 1);
const double kEta0 = std::sqrt(kMu0 / rf::kEps0);

/// A ground under \a h (m) of \a epsr, air above.
rf::Layers grounded(double epsr, double h)
{
    rf::Layers l;
    l.groundBelow = true;
    rf::Layers::Slab s;
    s.z1 = h;
    s.epsr = epsr;
    l.slabs << s;
    return l;
}

rf::Stack stackOf(double epsr, double h)
{
    rf::Stack s;
    rf::Layer ground;
    ground.kind = rf::Layer::Ground;
    ground.name = QStringLiteral("GND");
    ground.tag = QStringLiteral("gnd");
    rf::Layer sub;
    sub.kind = rf::Layer::Substrate;
    sub.name = QStringLiteral("SUB");
    sub.tag = QStringLiteral("sub");
    sub.thickness = h;
    sub.epsr = epsr;
    rf::Layer metal;
    metal.kind = rf::Layer::Metal;
    metal.name = QStringLiteral("M1");
    metal.tag = QStringLiteral("m1");
    s.layers << ground << sub << metal;
    return s;
}

} // namespace

class TestRf25FarField : public QObject
{
    Q_OBJECT

private slots:
    // A short horizontal current along x, l = 0.01 µm at 2 mm over a ground, in
    // vacuum, at 10 GHz: with its image, |E_theta| = w mu0 I l/(4 pi) cos
    // theta |cos phi| 2|sin(k0 h cos theta)| and |E_phi| the same with
    // |sin phi| for cos theta |cos phi| - each to 1e-9; and its power,
    // integrated here from those, to 1e-6.
    void aDipoleOverAGroundIsItsImagesPair()
    {
        const double f = 10e9, w = 2 * M_PI * f, k0 = w / 299792458.0, h = 2e-3, l = 1e-8;
        const rf::Layers layers = grounded(1, 5e-3);
        const QList<rf::FarSource> dipole{{QPointF(-l / 2, 0), QPointF(l / 2, 0), h, h, Complex(1, 0)}};
        const double scale = w * kMu0 * l / (4 * M_PI);
        for (const double theta : {0.1, 0.5, 1.0, 1.4})
            for (const double phi : {0.0, 0.7, 1.9, 4.0}) {
                const rf::FarFieldAt e = rf::farFieldOf(layers, f, dipole, theta, phi);
                const double array = 2 * std::abs(std::sin(k0 * h * std::cos(theta)));
                const double wantTheta = scale * std::cos(theta) * std::abs(std::cos(phi)) * array, wantPhi = scale * std::abs(std::sin(phi)) * array;
                QVERIFY2(std::abs(std::abs(e.theta) - wantTheta) <= 1e-9 * scale && std::abs(std::abs(e.phi) - wantPhi) <= 1e-9 * scale,
                         qPrintable(QStringLiteral("%1, %2: %3 %4 against %5 %6").arg(theta).arg(phi).arg(std::abs(e.theta)).arg(std::abs(e.phi))
                                        .arg(wantTheta).arg(wantPhi)));
            }
        // Its power: the closed forms' intensity over the half-space, by the
        // midpoint rule on a fine grid.
        double power = 0;
        const int n = 2000;
        for (int a = 0; a < n; ++a) {
            const double theta = (a + 0.5) * (M_PI / 2) / n;
            const double array = 2 * std::sin(k0 * h * std::cos(theta));
            // (Over phi: cos^2 and sin^2 each average a half.)
            const double u = scale * scale * array * array * (std::cos(theta) * std::cos(theta) + 1) * M_PI / (2 * kEta0);
            power += u * std::sin(theta) * (M_PI / 2) / n;
        }
        const rf::Radiation r = rf::radiationOf(layers, f, dipole);
        QVERIFY2(std::abs(r.power / power - 1) < 1e-6, qPrintable(QStringLiteral("%1 W against %2").arg(r.power).arg(power)));
    }

    // A short monopole on the ground, 1 mm up, in vacuum at 10 GHz: with its
    // image, |E_theta| = w mu0 I/(4 pi) sin theta 2|sin(k0 l cos theta)/(k0
    // cos theta)|, to 1e-9.
    void aMonopoleOnTheGroundIsItsImagesPair()
    {
        const double f = 10e9, w = 2 * M_PI * f, k0 = w / 299792458.0, l = 1e-3;
        const rf::Layers layers = grounded(1, 5e-3);
        const QList<rf::FarSource> monopole{{QPointF(0, 0), QPointF(0, 0), 0, l, Complex(1, 0)}};
        const double scale = w * kMu0 / (4 * M_PI);
        for (const double theta : {0.2, 0.8, 1.3})
            for (const double phi : {0.0, 2.0}) {
                const rf::FarFieldAt e = rf::farFieldOf(layers, f, monopole, theta, phi);
                const double want = scale * std::sin(theta) * 2 * std::abs(std::sin(k0 * l * std::cos(theta)) / (k0 * std::cos(theta)));
                QVERIFY2(std::abs(std::abs(e.theta) - want) <= 1e-9 * scale * l && std::abs(e.phi) <= 1e-12 * scale * l,
                         qPrintable(QStringLiteral("%1: %2 against %3").arg(theta).arg(std::abs(e.theta)).arg(want)));
            }
    }

    // A short dipole on a grounded slab, 0.5 mm of eps_r 4 (tan d 0.01) at
    // 20 GHz, on its top: each line's tangential field there by the slab's
    // own line written here - Z_in = j Z1 tan(kz1 h), V = V+ 2 Z_in/(Z_in +
    // Z0), V+ 1 for TE and cos theta for TM -, to 1e-9.
    void aDipoleOnASlabIsItsLines()
    {
        const double f = 20e9, w = 2 * M_PI * f, k0 = w / 299792458.0, h = 0.5e-3, l = 1e-8;
        rf::Layers layers = grounded(4, h);
        layers.slabs[0].tand = 0.01;
        const QList<rf::FarSource> dipole{{QPointF(-l / 2, 0), QPointF(l / 2, 0), h, h, Complex(1, 0)}};
        const Complex eps = rf::kEps0 * Complex(4, -0.04);
        const double scale = w * kMu0 * l / (4 * M_PI);
        for (const double theta : {0.15, 0.6, 1.2}) {
            const double phi = 0.6, kr = k0 * std::sin(theta), kz0 = k0 * std::cos(theta);
            Complex kz1 = std::sqrt(w * w * kMu0 * eps - kr * kr);
            if (kz1.imag() > 0) kz1 = -kz1;
            const Complex zinE = kJ * kz1 / (w * eps) * std::tan(kz1 * h), zinH = kJ * w * kMu0 / kz1 * std::tan(kz1 * h);
            const double z0E = kz0 / (w * rf::kEps0), z0H = w * kMu0 / kz0;
            const Complex vE = std::cos(theta) * 2.0 * zinE / (zinE + z0E), vH = 2.0 * zinH / (zinH + z0H);
            const rf::FarFieldAt e = rf::farFieldOf(layers, f, dipole, theta, phi);
            const double wantTheta = scale * std::abs(vE * std::cos(phi)), wantPhi = scale * std::abs(vH * std::sin(phi));
            QVERIFY2(std::abs(std::abs(e.theta) - wantTheta) <= 1e-9 * scale && std::abs(std::abs(e.phi) - wantPhi) <= 1e-9 * scale,
                     qPrintable(QStringLiteral("%1: %2 %3 against %4 %5").arg(theta).arg(std::abs(e.theta)).arg(std::abs(e.phi)).arg(wantTheta).arg(wantPhi)));
        }
    }

    // With no ground under the stack it radiates into the half-space below
    // too (it had no far field at all): a short dipole in vacuum, along x
    // and up z, radiates eta0 k0^2 (I l)^2 / 12 pi, half of it each way, its
    // directivity 1.5 - each to 1e-6.
    void aDipoleWithNoGroundRadiatesBothWays()
    {
        const double f = 10e9, k0 = 2 * M_PI * f / 299792458.0, l = 1e-8;
        rf::Layers layers;
        rf::Layers::Slab air;
        air.z1 = 2e-3;
        layers.slabs << air;
        const double want = kEta0 * k0 * k0 * l * l / (12 * M_PI);
        for (const bool upright : {false, true}) {
            const QList<rf::FarSource> dipole{upright ? rf::FarSource{QPointF(0, 0), QPointF(0, 0), 1e-3 - l / 2, 1e-3 + l / 2, Complex(1, 0)}
                                                      : rf::FarSource{QPointF(-l / 2, 0), QPointF(l / 2, 0), 1e-3, 1e-3, Complex(1, 0)}};
            const rf::Radiation r = rf::radiationOf(layers, f, dipole);
            QVERIFY2(std::abs(r.power / want - 1) < 1e-6 && std::abs(r.powerBelow / (want / 2) - 1) < 1e-6 && std::abs(r.directivity() / 1.5 - 1) < 1e-6,
                     qPrintable(QStringLiteral("%1: %2 W (%3 below) against %4, D %5").arg(upright).arg(r.power).arg(r.powerBelow).arg(want).arg(r.directivity())));
        }
        // In a medium of eps_r 4 throughout - the half-spaces too -: eta k^2
        // (I l)^2 / 12 pi with eta eta0 / 2 and k 2 k0, twice vacuum's, half
        // each way; the field there in that medium's terms.
        rf::Layers dense = layers;
        dense.slabs[0].epsr = 4;
        dense.epsrAbove = dense.epsrBelow = 4;
        for (const bool upright : {false, true}) {
            const QList<rf::FarSource> dipole{upright ? rf::FarSource{QPointF(0, 0), QPointF(0, 0), 1e-3 - l / 2, 1e-3 + l / 2, Complex(1, 0)}
                                                      : rf::FarSource{QPointF(-l / 2, 0), QPointF(l / 2, 0), 1e-3, 1e-3, Complex(1, 0)}};
            const rf::Radiation r = rf::radiationOf(dense, f, dipole);
            QVERIFY2(std::abs(r.power / (2 * want) - 1) < 1e-6 && std::abs(r.powerBelow / want - 1) < 1e-6 && std::abs(r.directivity() / 1.5 - 1) < 1e-6,
                     qPrintable(QStringLiteral("eps_r 4, %1: %2 W (%3 below) against %4").arg(upright).arg(r.power).arg(r.powerBelow).arg(2 * want)));
        }
        // The two at one point, in phase: E_theta goes as cos theta cos phi -
        // sin theta, above and below alike - the upright one's current turned
        // round with the stack, or the two would add the other way below.
        const QList<rf::FarSource> both{{QPointF(-l / 2, 0), QPointF(l / 2, 0), 1e-3, 1e-3, Complex(1, 0)},
                                        {QPointF(0, 0), QPointF(0, 0), 1e-3 - l / 2, 1e-3 + l / 2, Complex(1, 0)}};
        const double scale = 2 * M_PI * f * kMu0 * l / (4 * M_PI);
        for (const double theta : {0.4, 1.2, 1.9, 2.6})
            for (const double phi : {0.0, 0.8}) {
                const rf::FarFieldAt e = rf::farFieldOf(layers, f, both, theta, phi);
                const double want = scale * std::abs(std::cos(theta) * std::cos(phi) - std::sin(theta)), wantPhi = scale * std::abs(std::sin(phi));
                QVERIFY2(std::abs(std::abs(e.theta) - want) <= 1e-9 * scale && std::abs(std::abs(e.phi) - wantPhi) <= 1e-9 * scale,
                         qPrintable(QStringLiteral("%1, %2: %3 %4 against %5 %6").arg(theta).arg(phi).arg(std::abs(e.theta)).arg(std::abs(e.phi)).arg(want).arg(wantPhi)));
            }
    }

    // A short dipole on a dielectric half-space (eps_r 4, the slab it lies on
    // and what is below it alike), at 20 GHz: above, each line's tangential
    // field 2 Z1 / (Z1 + Z0) of the incident wave's - the matched line's own
    // impedance, the wave going on down -; below, by the wave from there,
    // 2 Z0 / (Z0 + Z1) in the dielectric's own terms, past the critical angle
    // too (the air's kz then imaginary) - each to 1e-9.
    void aDipoleOnAHalfSpaceIsItsLines()
    {
        const double f = 20e9, w = 2 * M_PI * f, k0 = w / 299792458.0, h = 0.5e-3, l = 1e-8, er = 4;
        rf::Layers layers;
        rf::Layers::Slab slab;
        slab.z1 = h;
        slab.epsr = er;
        layers.slabs << slab;
        layers.epsrBelow = er;
        const QList<rf::FarSource> dipole{{QPointF(-l / 2, 0), QPointF(l / 2, 0), h, h, Complex(1, 0)}};
        const double scale = w * kMu0 * l / (4 * M_PI), phi = 0.6, k1 = k0 * std::sqrt(er);
        const auto kz = [](double k, double kr) {
            Complex v = std::sqrt(Complex(k * k - kr * kr, 0));
            return v.imag() > 0 ? -v : v;
        };
        for (const double theta : {0.15, 0.6, 1.2}) {
            // Above: the wave in air.
            const double kr = k0 * std::sin(theta);
            const Complex kz0 = kz(k0, kr), kz1 = kz(k1, kr);
            const Complex z0E = kz0 / (w * rf::kEps0), z1E = kz1 / (w * rf::kEps0 * er), z0H = w * kMu0 / kz0, z1H = w * kMu0 / kz1;
            const Complex vE = std::cos(theta) * 2.0 * z1E / (z1E + z0E), vH = 2.0 * z1H / (z1H + z0H);
            const rf::FarFieldAt e = rf::farFieldOf(layers, f, dipole, theta, phi);
            const double wantTheta = scale * std::abs(vE * std::cos(phi)), wantPhi = scale * std::abs(vH * std::sin(phi));
            QVERIFY2(std::abs(std::abs(e.theta) - wantTheta) <= 1e-9 * scale && std::abs(std::abs(e.phi) - wantPhi) <= 1e-9 * scale,
                     qPrintable(QStringLiteral("above, %1: %2 %3 against %4 %5").arg(theta).arg(std::abs(e.theta)).arg(std::abs(e.phi)).arg(wantTheta).arg(wantPhi)));
            // Below: the wave in the dielectric, theta from the lower pole.
            const double krB = k1 * std::sin(theta);
            const Complex kzA = kz(k0, krB), kzB = kz(k1, krB);
            const Complex aE = kzA / (w * rf::kEps0), bE = kzB / (w * rf::kEps0 * er), aH = w * kMu0 / kzA, bH = w * kMu0 / kzB;
            const Complex uE = std::cos(theta) * 2.0 * aE / (aE + bE), uH = 2.0 * aH / (aH + bH);
            const rf::FarFieldAt d = rf::farFieldOf(layers, f, dipole, M_PI - theta, phi);
            const double belowTheta = scale * std::abs(uE * std::cos(phi)), belowPhi = scale * std::abs(uH * std::sin(phi));
            QVERIFY2(std::abs(std::abs(d.theta) - belowTheta) <= 1e-9 * scale && std::abs(std::abs(d.phi) - belowPhi) <= 1e-9 * scale,
                     qPrintable(QStringLiteral("below, %1: %2 %3 against %4 %5").arg(theta).arg(std::abs(d.theta)).arg(std::abs(d.phi)).arg(belowTheta).arg(belowPhi)));
        }
        // Its intensity below in the dielectric's wave impedance, eta0 / 2;
        // above in air's.
        const rf::FarFieldAt unit{Complex(1, 0), Complex(0, 0)};
        QVERIFY(std::abs(rf::farIntensityOf(layers, unit, M_PI - 0.3) * kEta0 - 1) < 1e-12);
        QVERIFY(std::abs(rf::farIntensityOf(layers, unit, 0.3) * 2 * kEta0 - 1) < 1e-12);
        // Over a ground, nothing below.
        rf::Layers grounded = layers;
        grounded.groundBelow = true;
        const rf::FarFieldAt none = rf::farFieldOf(grounded, f, dipole, M_PI - 0.3, phi);
        QVERIFY(none.theta == Complex(0, 0) && none.phi == Complex(0, 0));
    }

    // A stack alike upside down - air, 0.5 mm of eps_r 4, air -, a dipole
    // along x, or one up z, at its middle: its field below the mirror of its
    // field above, each way to 1e-9, and half its power below. (Both at once
    // are not: the mirror turns the upright one round, and they add
    // otherwise.)
    void aStackAlikeUpsideDownRadiatesAlikeBothWays()
    {
        const double f = 30e9, l = 1e-8;
        rf::Layers layers;
        rf::Layers::Slab slab;
        slab.z1 = 0.5e-3;
        slab.epsr = 4;
        layers.slabs << slab;
        for (const QList<rf::FarSource>& sources :
             {QList<rf::FarSource>{{QPointF(-l / 2, 0), QPointF(l / 2, 0), 0.25e-3, 0.25e-3, Complex(1, 0)}},
              QList<rf::FarSource>{{QPointF(0, 0), QPointF(0, 0), 0.25e-3 - l / 2, 0.25e-3 + l / 2, Complex(0, 1)}}}) {
        for (const double theta : {0.2, 0.9, 1.4})
            for (const double phi : {0.0, 1.1, 2.5}) {
                const rf::FarFieldAt up = rf::farFieldOf(layers, f, sources, theta, phi), down = rf::farFieldOf(layers, f, sources, M_PI - theta, phi);
                const double most = std::max(std::abs(up.theta), std::abs(up.phi));
                QVERIFY2(std::abs(std::abs(up.theta) - std::abs(down.theta)) <= 1e-9 * most && std::abs(std::abs(up.phi) - std::abs(down.phi)) <= 1e-9 * most,
                         qPrintable(QStringLiteral("%1, %2: %3 %4 against %5 %6").arg(theta).arg(phi).arg(std::abs(up.theta)).arg(std::abs(up.phi))
                                        .arg(std::abs(down.theta)).arg(std::abs(down.phi))));
            }
        const rf::Radiation r = rf::radiationOf(layers, f, sources);
        QVERIFY2(r.power > 0 && std::abs(r.powerBelow / r.power - 0.5) < 1e-9, qPrintable(QStringLiteral("%1 of %2").arg(r.powerBelow).arg(r.power)));
        }
    }

    // A patch 10 by 6 mm over 1 mm of vacuum, fed at an edge, at 12 and 14
    // GHz: the power its port accepts is radiated - vacuum over a perfect
    // ground carries no surface wave, nor loses any - within 3 % (1.0020 and
    // 1.0044), the far field of its runs and its port's path up from the
    // ground; broadside its strongest, its directivity a patch's few (7.5
    // and 8.7).
    void aPatchRadiatesWhatItAccepts()
    {
        rf::Conductor patch;
        patch.layer = QStringLiteral("M1");
        patch.outline = QPolygonF(QRectF(0, 0, 10000, 6000));
        rf::MeshSettings how;
        how.maximum = 0.5e-3;
        how.cellsAcross = 8;
        const rf::Mesh mesh = rf::meshOf({patch}, how, rf::Stack(), 0);
        rf::FullWavePort port;
        port.name = QStringLiteral("P1");
        port.at = QPointF(0, 3000);
        port.impedance = 50;
        port.metal = QStringLiteral("M1");
        port.facing = QPointF(-1, 0);
        const rf::Stack stack = stackOf(1, 1e-3);
        const rf::FullWave wave = rf::fullWaveOf(mesh, {patch}, stack, {port}, {12e9, 14e9});
        QVERIFY2(wave.ok(), qPrintable(wave.problems.join(" | ")));
        for (int k = 0; k < 2; ++k) {
            const rf::AntennaFigures a = rf::antennaFiguresOf(wave, stack, k, 0);
            QVERIFY2(a.ok(), qPrintable(a.problems.join(" | ")));
            qWarning("a patch over vacuum at %g GHz: accepted %.5g W, radiated %.5g W (efficiency %.4f), directivity %.3g, gain %.3g, at theta %.3g",
                     wave.frequencies.at(k) / 1e9, a.accepted, a.radiated, a.efficiency, a.directivity, a.gain, a.thetaMost);
            QVERIFY2(std::abs(a.efficiency - 1) < 0.03, qPrintable(QString::number(a.efficiency)));
            QVERIFY(a.directivity > 2 && a.directivity < 12);
            QVERIFY(std::abs(a.gain / a.directivity - a.efficiency) < 1e-9);
            // (Radiated past what it accepts, by the solve's error: held at
            //  one, its gain its directivity, and said - it read 1.002 and
            //  1.004, the gain over the directivity.)
            QVERIFY(a.efficiency <= 1);
            if (a.radiated > a.accepted)
                QVERIFY2(a.efficiency == 1 && a.notes.join(' ').contains(QStringLiteral("more than it takes")), qPrintable(a.notes.join(" | ")));
        }
        // At 0 Hz - the full wave's DC, solved - nothing radiates: refused.
        {
            const rf::FullWave dc = rf::fullWaveOf(mesh, {patch}, stack, {port}, {0});
            QVERIFY2(dc.ok(), qPrintable(dc.problems.join(" | ")));
            const rf::AntennaFigures none = rf::antennaFiguresOf(dc, stack, 0, 0);
            QVERIFY2(!none.ok() && none.problems.join(' ').contains(QStringLiteral("At 0 Hz nothing radiates")),
                     qPrintable(none.problems.join(" | ")));
        }
        // Realized gain: over what the source offers, the port's mismatch in
        // it - the gain times 1 - |S11|^2, to 1e-9.
        const rf::AntennaFigures one = rf::antennaFiguresOf(wave, stack, 0, 0);
        const double mismatch = 1 - std::norm(wave.s.at(0).at(0).at(0));
        QVERIFY2(std::abs(one.realizedGain / (one.gain * mismatch) - 1) < 1e-9,
                 qPrintable(QStringLiteral("%1 against %2").arg(one.realizedGain).arg(one.gain * mismatch)));
        // Its ports' paths kept beside the model, with the rest (format 5), so
        // that a solution read back has the same far field.
        QVERIFY(!wave.portPaths.isEmpty());
        QTemporaryDir dir;
        rf::KeptSolution kept;
        kept.fullWave = std::make_shared<rf::FullWave>(wave);
        kept.solvedAt = QDateTime::currentDateTimeUtc();
        QString why;
        QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("p.solution")), kept, &why), qPrintable(why));
        const std::optional<rf::KeptSolution> back = rf::readSolution(dir.filePath(QStringLiteral("p.solution")), &why);
        QVERIFY2(back && back->fullWave, qPrintable(why));
        QCOMPARE(back->fullWave->portPaths.size(), wave.portPaths.size());
        const rf::AntennaFigures again = rf::antennaFiguresOf(*back->fullWave, stack, 0, 0);
        QVERIFY(again.ok() && again.radiated == rf::antennaFiguresOf(wave, stack, 0, 0).radiated);
        // A frequency whose currents were not kept (keptCurrentsOf(): a long
        // sweep keeps them at some alone): refused, the nearest kept said.
        {
            rf::FullWave thinned = wave;
            thinned.currents[1].clear();
            QCOMPARE(thinned.nearestKept(1), 0);
            const rf::AntennaFigures none = rf::antennaFiguresOf(thinned, stack, 1, 0);
            QVERIFY2(!none.ok() && none.problems.join(' ').contains(QStringLiteral("nearest it kept them at is 12 GHz")),
                     qPrintable(none.problems.join(" | ")));
            QVERIFY(rf::currentDensity(thinned, 1, 0).isEmpty() && !rf::currentDensity(thinned, 0, 0).isEmpty());
        }
        // With no ground: its figures, the half-space below in them, said.
        rf::Stack open = stack;
        open.layers.removeFirst();
        const rf::AntennaFigures both = rf::antennaFiguresOf(wave, open, 0, 0);
        QVERIFY2(both.ok() && both.radiatedBelow > 0 && both.radiatedBelow < both.radiated, qPrintable(both.problems.join(" | ")));
        QVERIFY2(both.notes.join(' ').contains(QStringLiteral("With no ground under it, it radiates into the half-space below as well")),
                 qPrintable(both.notes.join(" | ")));
        // Under a lid: none of its own, said.
        rf::Stack lidded = stack;
        rf::Layer lid;
        lid.kind = rf::Layer::Cover;
        lid.variant = QStringLiteral("perfect");
        lid.thickness = 5e-3;
        lid.name = QStringLiteral("LID");
        lid.tag = QStringLiteral("lid");
        lidded.layers << lid;
        const rf::AntennaFigures covered = rf::antennaFiguresOf(wave, lidded, 0, 0);
        QVERIFY2(!covered.ok() && covered.problems.join(' ').contains(QStringLiteral("under a lid")), qPrintable(covered.problems.join(" | ")));
    }

    // A two-port (the review of eac3641e: the solve's currents are each
    // port's with the others open): a line 12 mm over 1 mm of vacuum at 10
    // GHz, driven at one end. With the other port ended by its reference -
    // as a measurement has it, and the default - it radiates what it takes,
    // accepted less what that load takes, within 3 %; with it open (asked
    // for), what it accepts, as a standing wave; and the two differ.
    void aTwoPortRadiatesWhatItTakesItsOtherEnded()
    {
        rf::Conductor strip;
        strip.layer = QStringLiteral("M1");
        strip.outline = QPolygonF(QRectF(0, 0, 12000, 3000));
        rf::MeshSettings how;
        how.maximum = 0.5e-3;
        how.cellsAcross = 6;
        const rf::Mesh mesh = rf::meshOf({strip}, how, rf::Stack(), 0);
        rf::FullWavePort a, b;
        a.name = QStringLiteral("P1");
        a.at = QPointF(0, 1500);
        a.metal = QStringLiteral("M1");
        a.facing = QPointF(-1, 0);
        b = a;
        b.name = QStringLiteral("P2");
        b.at = QPointF(12000, 1500);
        b.facing = QPointF(1, 0);
        const rf::Stack stack = stackOf(1, 1e-3);
        const rf::FullWave wave = rf::fullWaveOf(mesh, {strip}, stack, {a, b}, {10e9});
        QVERIFY2(wave.ok(), qPrintable(wave.problems.join(" | ")));
        const rf::AntennaFigures ended = rf::antennaFiguresOf(wave, stack, 0, 0), open = rf::antennaFiguresOf(wave, stack, 0, 0, true);
        QVERIFY(ended.ok() && open.ok() && !ended.othersOpen && open.othersOpen);
        qWarning("a line over vacuum: ended, accepted %.4g W, its load %.4g, radiated %.4g (efficiency %.4f); open, accepted %.4g, radiated %.4g (%.4f)",
                 ended.accepted, ended.loads, ended.radiated, ended.efficiency, open.accepted, open.radiated, open.efficiency);
        QVERIFY2(std::abs(ended.efficiency - 1) < 0.03 && ended.loads > 0, qPrintable(QString::number(ended.efficiency)));
        QVERIFY2(std::abs(open.efficiency - 1) < 0.03, qPrintable(QString::number(open.efficiency)));
        QVERIFY(std::abs(ended.directivity / open.directivity - 1) > 0.01);
        QVERIFY(ended.notes.join(' ').contains(QStringLiteral("ended by their references")));
    }

    // A narrow beam: sixteen short dipoles along y half a wavelength apart,
    // 3 mm over a ground in vacuum at 10 GHz. Its peak falls between the
    // quadrature's nodes; refined, the directivity is that of a fine search
    // (the intensity along phi 90 degrees every hundredth of a degree, the
    // power by four times the order) within 0.2 %.
    void aNarrowBeamsPeakIsFoundBetweenTheNodes()
    {
        const double f = 10e9, lambda = 299792458.0 / f;
        const rf::Layers layers = grounded(1, 5e-3);
        QList<rf::FarSource> array;
        for (int i = 0; i < 16; ++i) {
            const double y = (i - 7.5) * lambda / 2;
            array << rf::FarSource{QPointF(-1e-6, y), QPointF(1e-6, y), 3e-3, 3e-3, std::complex<double>(1, 0)};
        }
        const rf::Radiation r = rf::radiationOf(layers, f, array);
        const rf::Radiation fine = rf::radiationOf(layers, f, array, 96);
        double most = 0;
        for (int i = 0; i <= 9000; ++i) {
            const double theta = i * 0.01 * M_PI / 180;
            const rf::FarFieldAt e = rf::farFieldOf(layers, f, array, theta, M_PI / 2);
            most = std::max(most, (std::norm(e.theta) + std::norm(e.phi)) / (2 * std::sqrt(kMu0 / rf::kEps0)));
        }
        const double want = 4 * M_PI * most / fine.power;
        qWarning("sixteen dipoles: directivity %.5g, the fine search's %.5g", r.directivity(), want);
        QVERIFY2(std::abs(r.directivity() / want - 1) < 0.002, qPrintable(QStringLiteral("%1 against %2").arg(r.directivity()).arg(want)));
    }

    // Which frequencies keep their currents: every one within
    // kKeptCurrentsBytes; past it as many as fit, evenly spread, the ends
    // and the highest among them. A 10,001-point sweep of a four-port of
    // 30,000 runs, 1.9 MB a frequency, keeps 139
    // (19 GB, all of it written to the .solution file).
    void aLongSweepKeepsSomeCurrents()
    {
        const QList<bool> all = rf::keptCurrentsOf(51, 58e3, 50);
        QCOMPARE(int(std::count(all.begin(), all.end(), true)), 51);
        const double each = 16.0 * 4 * 30000;
        const QList<bool> some = rf::keptCurrentsOf(10001, each, 10000);
        const int kept = int(std::count(some.begin(), some.end(), true));
        QCOMPARE(kept, int(std::floor(rf::kKeptCurrentsBytes / each)));
        QVERIFY(some.first() && some.last());
        QVERIFY(kept * each <= rf::kKeptCurrentsBytes);
        // (Evenly: no gap between kept ones past twice the mean.)
        int last = 0, widest = 0;
        for (int i = 1; i < some.size(); ++i)
            if (some.at(i)) {
                widest = std::max(widest, i - last);
                last = i;
            }
        QVERIFY2(widest <= 2 * 10000 / (kept - 1) + 1, qPrintable(QString::number(widest)));
        // The highest where it is not at an end, and one alone where only one
        // fits.
        const QList<bool> mid = rf::keptCurrentsOf(10001, each, 5003);
        QVERIFY(mid.at(5003));
        // (In place of the spread's nearest, not beside them: it kept 140 of
        //  139 - the review of f2e35fa9.)
        QCOMPARE(int(std::count(mid.begin(), mid.end(), true)), kept);
        const QList<bool> one = rf::keptCurrentsOf(100, rf::kKeptCurrentsBytes, 37);
        QCOMPARE(int(std::count(one.begin(), one.end(), true)), 1);
        QVERIFY(one.at(37));
        // A solve's, its budget lowered to three frequencies' worth: the
        // others' currents dropped - in the sweep's worker, as each is solved
        // (thinned after the sweep, the solve still held them all as it ended:
        // the review of f2e35fa9) -, the far field refusing them, and said.
        rf::Conductor patch;
        patch.layer = QStringLiteral("M1");
        patch.outline = QPolygonF(QRectF(0, 0, 4000, 3000));
        rf::MeshSettings how;
        how.maximum = 1e-3;
        how.cellsAcross = 4;
        const rf::Mesh mesh = rf::meshOf({patch}, how, rf::Stack(), 0);
        rf::FullWavePort port;
        port.at = QPointF(0, 1500);
        port.metal = QStringLiteral("M1");
        port.facing = QPointF(-1, 0);
        const QList<double> fs{8e9, 9e9, 10e9, 11e9, 12e9, 13e9, 14e9};
        const rf::FullWave whole = rf::fullWaveOf(mesh, {patch}, stackOf(1, 1e-3), {port}, fs);
        QVERIFY2(whole.ok(), qPrintable(whole.problems.join(" | ")));
        rf::FullWaveControl small;
        small.keptCurrentsBytes = 3.5 * 16.0 * whole.runs;
        const rf::FullWave few = rf::fullWaveOf(mesh, {patch}, stackOf(1, 1e-3), {port}, fs, 1e-6, &small);
        QVERIFY2(few.ok(), qPrintable(few.problems.join(" | ")));
        int keptAt = 0;
        for (const auto& at : few.currents) keptAt += at.isEmpty() ? 0 : 1;
        QCOMPARE(keptAt, 3);
        QVERIFY(!few.currents.first().isEmpty() && !few.currents.last().isEmpty());
        QVERIFY2(few.lines.join(' ').contains(QStringLiteral("kept at 3 of the 7 frequencies")), qPrintable(few.lines.join(" | ")));
        for (int k = 0; k < fs.size(); ++k)
            if (!few.currents.at(k).isEmpty()) QCOMPARE(few.currents.at(k), whole.currents.at(k));
    }
};

QTEST_GUILESS_MAIN(TestRf25FarField)
#include "test_rf25_farfield.moc"
