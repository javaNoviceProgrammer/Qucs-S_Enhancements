/*
 * test_rf25_deembed.cpp - an edge port's own discontinuity taken out of a
 * full-wave solve by two calibration strips of its feed, and its reference
 * plane moved along its line (rf25/rf25_deembed.h); and the Touchstone 2.0
 * that carries each port's own reference.
 *
 * Held to what does not rest on the calibration: a line de-embedded half
 * way from each end is a thru; the feed's line is phase B's quasi-static
 * line; an open line de-embedded is its open end, whose extension
 * Kirschning, Jansen and Koster give in closed form.
 */
#include <QtTest>
#include <QTemporaryDir>

#include "rf25/rf25_deembed.h"
#include "rf25/rf25_kept.h"
#include "rf25/rf25_static.h"

#include <cmath>
#include <complex>

namespace rf = qucs_s::rf25;
using Complex = std::complex<double>;

namespace {

constexpr double kMu0 = 4e-7 * M_PI;
const double kC0 = 1.0 / std::sqrt(kMu0 * rf::kEps0);

/// A ground plane, a substrate of \a epsr and \a height (m), M1 on it.
rf::Stack grounded(double epsr, double height, double tand = 0)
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
    sub.thickness = height;
    sub.epsr = epsr;
    sub.tand = tand;
    rf::Layer metal;
    metal.kind = rf::Layer::Metal;
    metal.name = QStringLiteral("M1");
    metal.tag = QStringLiteral("m1");
    s.layers << ground << sub << metal;
    return s;
}

rf::Conductor strip(double x, double y, double w, double h)
{
    rf::Conductor c;
    c.layer = QStringLiteral("M1");
    c.outline = QPolygonF(QRectF(x, y, w, h));
    return c;
}

rf::FullWavePort edgePort(QPointF at, QPointF facing, double impedance = 50)
{
    rf::FullWavePort p;
    p.at = at;
    p.facing = facing;
    p.impedance = impedance;
    return p;
}

/// \a stack with V1, vias from its ground to M1.
rf::Stack withVias(rf::Stack stack)
{
    rf::Layer via;
    via.kind = rf::Layer::Via;
    via.name = QStringLiteral("V1");
    via.tag = QStringLiteral("v1");
    via.from = QStringLiteral("GND");
    via.to = QStringLiteral("M1");
    stack.layers << via;
    return stack;
}

/// A via \a side µm square from the ground at \a x, \a y (its lower corner).
rf::Conductor via(double x, double y, double side = 50)
{
    rf::Conductor c = strip(x, y, side, side);
    c.layer = QStringLiteral("V1");
    return c;
}

/// A grounded coplanar line \a length µm long: a 100 µm signal on y = 0,
/// 50 µm gaps, 150 µm grounds, and a 50 µm via down the middle of each
/// ground at each of \a rows (µm in along it) - the recheck's line, on 100
/// µm of substrate rather than 200.
QList<rf::Conductor> groundedCpw(double length, const QList<double>& rows)
{
    QList<rf::Conductor> out = {strip(0, -50, length, 100), strip(0, 100, length, 150), strip(0, -250, length, 150)};
    for (const double x : rows) out << via(x, 150) << via(x, -200);
    return out;
}

/// Cells \a across a conductor, none longer than \a largest µm, twice as
/// long as wide along a strip: the structure's and its strips' alike.
rf::MeshSettings meshing(int across, double largest)
{
    rf::MeshSettings how;
    how.maximum = largest * 1e-6;
    how.cellsAcross = across;
    how.stretch = 2;
    return how;
}

QString why(const rf::FullWave& fw)
{
    return fw.problems.join(QStringLiteral(" | "));
}

/// Whether this build is one whose dense solves are many times slower - a
/// sanitized one, as CI's Linux job is (QUCS_TEST_SLOW: its path in any).
bool slowBuild()
{
    if (qEnvironmentVariableIsSet("QUCS_TEST_SLOW")) return true;
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
    return false;
}

/// The S matrix [S11, S21, S12, S22] of a line \a length (m) of propagation
/// constant \a gamma and impedance \a z between two ports of \a reference.
std::array<Complex, 4> lineS(Complex gamma, Complex z, double length, double reference)
{
    const Complex c = std::cosh(gamma * length), s = std::sinh(gamma * length);
    const Complex den = 2.0 * c + z * s / reference + s * reference / z;
    const Complex s11 = (z * s / reference - s * reference / z) / den;
    return {s11, 2.0 / den, 2.0 / den, s11};
}

/// Kirschning, Jansen and Koster's open end of a microstrip (Electron. Lett.
/// 17 (1981) 123): its extension over its height, for a strip \a u = w/h
/// wide on a substrate of \a epsr whose quasi-static effective permittivity
/// is \a eps. Good to 2.5 % for 0.01 <= u <= 100, epsr to 128.
double openEnd(double u, double epsr, double eps)
{
    const double e = std::pow(eps, 0.81), p = std::pow(u, 0.8544);
    const double x1 = 0.434907 * (e + 0.26) / (e - 0.189) * (p + 0.236) / (p + 0.87);
    const double x2 = 1 + std::pow(u, 0.371) / (2.358 * epsr + 1);
    const double x3 = 1 + 0.5274 * std::atan(0.084 * std::pow(u, 1.9413 / x2)) / std::pow(eps, 0.9236);
    const double x4 = 1 + 0.0377 * std::atan(0.067 * std::pow(u, 1.456)) * (6 - 5 * std::exp(0.036 * (1 - epsr)));
    const double x5 = 1 - 0.218 * std::exp(-7.5 * u);
    return x1 * x3 * x5 / x4;
}

} // namespace

class TestRf25Deembed : public QObject
{
    Q_OBJECT

private slots:
    // A calibration's strips solved compressed whose GMRES stops short of
    // its residual: the calibration says so, each strip's own warning in
    // its warnings. A strip short of it was taken as solved with nothing
    // said - and a coplanar line's eps_eff moved 2.6 % with the mesh on
    // such strips.
    void aCalibrationSaysWhatItsStripsSolvesSaid()
    {
        const double h = 100e-6, w = 100;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(4, 50);
        rf::FullWaveControl held;
        held.matrix = rf::FullWaveControl::Matrix::Compressed;
        const rf::Calibration whole = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, {10e9}, 1e-6, &held);
        QVERIFY2(whole.ok() && whole.warnings.isEmpty(), qPrintable((whole.problems + whole.warnings).join(" | ")));
        // The limit raised from too few to solve at all until the strips
        // solve, short of the residual: said there.
        bool said = false;
        for (int most = 2; most <= 60 && !said; ++most) {
            held.mostIterations = most;
            const rf::Calibration shortOf = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, {10e9}, 1e-6, &held);
            if (!shortOf.ok()) {
                QVERIFY2(shortOf.problems.join(" ").contains(QStringLiteral("did not converge")), qPrintable(shortOf.problems.join(" | ")));
                continue;
            }
            QVERIFY2(!shortOf.warnings.isEmpty() && shortOf.warnings.first().contains(QStringLiteral("A calibration strip"))
                         && shortOf.warnings.first().contains(QStringLiteral("GMRES")),
                     qPrintable(QStringLiteral("at %1 iterations: %2").arg(most).arg(shortOf.warnings.join(" | "))));
            said = true;
        }
        QVERIFY(said);
    }

    // A line of a known length de-embedded to within a degree of phase. A
    // line of 3 mm, 100 µm wide on 100 µm of 9.8, its
    // ports' own discontinuity taken out by two strips of its feed (1 and
    // 2 mm, as the calibration chooses), its reference planes moved 1.5 mm
    // in from each end: a thru, S21 one and S11 nothing. Moved 0.5 mm in:
    // the 2 mm of line between, as the calibration's own line says it.
    // Strips whose lines differ by half a wavelength read an ill-conditioned
    // line there, and it is said (a coplanar line's
    // 1 and 2 mm strips half a wavelength apart near 89 GHz gave Zc 67 Ohm
    // for 77 and false loss, with no word): a microstrip's 1 and 2 mm on
    // 100 µm of 9.8, half a wavelength apart near 58 GHz - said there, and
    // not at 20 GHz.
    void stripsHalfAWavelengthApartAreSaid()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(4, 50);
        const rf::Calibration low = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {20e9});
        QVERIFY2(low.ok() && !low.warnings.join(' ').contains(QStringLiteral("half wavelengths")), qPrintable((low.problems + low.warnings).join(" | ")));
        const rf::Calibration high = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {56e9, 58e9, 60e9}, 1e-6, nullptr, 1000);
        QVERIFY2(high.ok(), qPrintable(high.problems.join(" | ")));
        QVERIFY2(high.warnings.join(' ').contains(QStringLiteral("a whole number of half wavelengths from 56 to 60 GHz")), qPrintable(high.warnings.join(" | ")));
        // Two bands, around pi and 2 pi (eps_eff rising, short of twice the
        // first): each said, not the good frequencies between them (the
        // review of 26ff2805).
        const rf::Calibration two = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {58e9, 87e9, 104e9, 107e9, 110e9, 113e9}, 1e-6, nullptr, 1000);
        QVERIFY2(two.ok(), qPrintable(two.problems.join(" | ")));
        QVERIFY2(two.warnings.join(' ').contains(QStringLiteral("half wavelengths at 58 GHz, and from 110 to 113 GHz:")), qPrintable(two.warnings.join(" | ")));
        // A lossless feed's line is taken lossless only where it cannot leak
        // into a second surface wave of the stack (a
        // coplanar line on 500 µm of alumina leaked 15-38 dB/m at 80-100 GHz,
        // which went into its ports' boxes, the line de-embedded gaining):
        // on 500 µm, from some 50 GHz, said; on 100 µm, to 250 GHz, not.
        const rf::Calibration thick = rf::calibrate(grounded(9.8, 500e-6), how, 0, QStringLiteral("M1"), 100, {60e9}, 1e-6, nullptr, 1000);
        QVERIFY2(thick.ok() && thick.lines.join(' ').contains(QStringLiteral("second surface wave")), qPrintable((thick.problems + thick.lines).join(" | ")));
        QVERIFY2(!high.lines.join(' ').contains(QStringLiteral("second surface wave")), qPrintable(high.lines.join(" | ")));
    }

    // A calibration whose strips' solve does not converge (its retry tested
    // at the review of 26ff2805): GMRES capped at
    // one iteration, the strips past a dense bound that their cells twice
    // as long fall within - solved again with those, and said.
    void aCalibrationThatDidNotConvergeIsTriedAgain()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(4, 1000);
        rf::FullWaveControl control;
        control.mostIterations = 1;
        control.mostUnknowns = 400;
        const rf::Calibration again = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {20e9}, 1e-6, &control);
        QVERIFY2(again.ok() && again.lines.value(0).startsWith(QStringLiteral("Its strips solved again with cells 8 times as long")),
                 qPrintable((again.problems + again.lines).join(" | ")));
        // (What it reads of the line: the uncapped calibration's, near.)
        const rf::Calibration free = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {20e9});
        QVERIFY2(free.ok() && !free.lines.value(0).startsWith(QStringLiteral("Its strips solved again")), qPrintable(free.lines.value(0)));
        QVERIFY2(std::abs(again.impedance.at(0) / free.impedance.at(0) - 1.0) < 0.02,
                 qPrintable(QStringLiteral("%1 against %2").arg(std::abs(again.impedance.at(0))).arg(std::abs(free.impedance.at(0)))));
        // (Capped below what even longer cells hold: not converged, said.)
        control.mostUnknowns = 100;
        const rf::Calibration never = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {20e9}, 1e-6, &control);
        QVERIFY2(!never.ok() && never.problems.join(' ').contains(QStringLiteral("GMRES")), qPrintable(never.problems.join(" | ")));
    }

    // A microstrip feed's strips nearer than a quarter of a free-space
    // wavelength, their ends radiating together, read the line's loss high
    // (29.5 dB/m at 30 GHz where it loses 23.2, 100 µm of copper over
    // 100 µm): said, with the length to give - not at 5 GHz, where the ends
    // hardly radiate, nor where a length is given.
    void shortStripsForALinesLossAreSaid()
    {
        // (Copper 1 um thick: a perfect metal's line is taken lossless, and
        //  the loss the warning speaks of is in no answer - said of one.)
        const auto copper = [](double epsr) {
            rf::Stack st = grounded(epsr, 100e-6);
            st.layers.last().thickness = 1e-6;
            st.layers.last().sigma = 5.8e7;
            return st;
        };
        const rf::Stack stack = copper(3.8);
        const rf::MeshSettings how = meshing(4, 100);
        const auto said = [](const rf::Calibration& c) {
            for (const QString& w : c.warnings)
                if (w.contains(QStringLiteral("radiate together"))) return w;
            return QString();
        };
        const rf::Calibration high = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {30e9});
        QVERIFY2(high.ok(), qPrintable(high.problems.join(" | ")));
        QVERIFY2(said(high).contains(QStringLiteral("Give the port Calibration strips of 2499 µm or more"))
                     && said(high).contains(QStringLiteral("may give back a few tenths of a per cent more than it is given at the top frequency")),
                 qPrintable(high.warnings.join(" | ")));
        // (On 3.8 the length named is no half wave below 30 GHz.)
        QVERIFY2(!said(high).contains(QStringLiteral("half a guided wavelength")), qPrintable(said(high)));
        const rf::Calibration low = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {5e9});
        QVERIFY2(low.ok() && said(low).isEmpty(), qPrintable(low.warnings.join(" | ")));
        // A length given: said where it is short, not where it is long enough.
        const rf::Calibration shortGiven = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {30e9}, 1e-6, nullptr, 1000);
        QVERIFY2(shortGiven.ok() && said(shortGiven).contains(QStringLiteral("1000 µm apart")), qPrintable(shortGiven.warnings.join(" | ")));
        const rf::Calibration given = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {30e9}, 1e-6, nullptr, 2500);
        QVERIFY2(given.ok() && said(given).isEmpty(), qPrintable(given.warnings.join(" | ")));
        // A perfect metal's: its line lossless, nothing said.
        const rf::Calibration perfect = rf::calibrate(grounded(3.8, 100e-6), how, 0, QStringLiteral("M1"), 100, {30e9});
        QVERIFY2(perfect.ok() && said(perfect).isEmpty(), qPrintable(perfect.warnings.join(" | ")));
        // On 9.8, eps_eff past 4: the length named is half a guided
        // wavelength at 23.1 GHz, said where the sweep has a frequency there
        // - not of 30 GHz alone, where strips that long are 1.3 pi apart.
        const rf::Calibration alumina = rf::calibrate(copper(9.8), how, 0, QStringLiteral("M1"), 100, {30e9});
        QVERIFY2(alumina.ok() && said(alumina).contains(QStringLiteral("Give the port Calibration strips of 2499 µm or more")),
                 qPrintable(alumina.warnings.join(" | ")));
        QVERIFY2(!said(alumina).contains(QStringLiteral("half guided wavelengths")), qPrintable(said(alumina)));
        // (Not at 1 GHz, where they are 0.04 of a turn apart: within the
        //  band of a whole number of half turns, nought, but no half wave.)
        const rf::Calibration across = rf::calibrate(copper(9.8), how, 0, QStringLiteral("M1"), 100, {1e9, 23e9, 30e9});
        QVERIFY2(across.ok() && said(across).contains(QStringLiteral("a whole number of half guided wavelengths apart at 23 GHz (its eps_eff is")),
                 qPrintable(across.warnings.join(" | ")));

        // A feed nothing of which loses, past its stack's second surface
        // wave: its line leaks there, and the loss is as its strips read it.
        // A perfect metal over 1 mm of 9.8 leaks from some 25 GHz: given
        // strips of 1000 µm, said at 30 GHz. They are besides shorter than
        // the ports' own fields reach there, 4.1 mm: their two ports meet,
        // said too - not of strips as long as the reach.
        const auto meet = [](const rf::Calibration& c) {
            for (const QString& w : c.warnings)
                if (w.contains(QStringLiteral("shorter than the ports' own fields reach"))) return w;
            return QString();
        };
        const rf::Stack thick = grounded(9.8, 1e-3);
        const rf::Calibration meeting = rf::calibrate(thick, meshing(4, 100), 0, QStringLiteral("M1"), 100, {30e9}, 1e-6, nullptr, 1000);
        QVERIFY2(meeting.ok() && said(meeting).contains(QStringLiteral("1000 µm apart")), qPrintable(meeting.warnings.join(" | ")));
        // (One length named in both: the length made, 8200 µm, past the
        //  quarter, 2499.)
        QVERIFY2(said(meeting).contains(QStringLiteral("Give the port Calibration strips of 8200 µm or more")), qPrintable(said(meeting)));
        QVERIFY2(meet(meeting).contains(QStringLiteral("Its Calibration strips, 1000 µm, are shorter than the ports' own fields reach along the feed, 4100 µm")),
                 qPrintable(meeting.warnings.join(" | ")));
        // (The half wave of the length named, 8200 µm: at 29.5 GHz, its
        //  eps_eff 6.13 - not of the quarter's, 2499 µm, which comes near
        //  one elsewhere.)
        const rf::Calibration halfNamed = rf::calibrate(thick, meshing(4, 100), 0, QStringLiteral("M1"), 100, {25.5e9, 29.5e9, 30e9}, 1e-6, nullptr, 1000);
        QVERIFY2(halfNamed.ok() && said(halfNamed).contains(QStringLiteral("Give the port Calibration strips of 8200 µm or more. Strips that long are a "
                                                                           "whole number of half guided wavelengths apart at 29.5 GHz (")),
                 qPrintable(said(halfNamed)));
        const rf::Calibration reaching = rf::calibrate(thick, meshing(4, 100), 0, QStringLiteral("M1"), 100, {30e9}, 1e-6, nullptr, 4100);
        QVERIFY2(reaching.ok() && meet(reaching).isEmpty(), qPrintable(reaching.warnings.join(" | ")));
        QVERIFY2(meet(given).isEmpty() && meet(shortGiven).isEmpty(), qPrintable(meet(given) + meet(shortGiven)));

        // One length in both where the quarter is the longer: copper over
        // 1 mm given 1000 µm at 5 GHz, the quarter 14990 µm past the length
        // made, 8200 - the two were named apart.
        rf::Stack thickCopper = thick;
        thickCopper.layers.last().thickness = 1e-6;
        thickCopper.layers.last().sigma = 5.8e7;
        const rf::Calibration lower = rf::calibrate(thickCopper, meshing(4, 100), 0, QStringLiteral("M1"), 100, {5e9}, 1e-6, nullptr, 1000);
        QVERIFY2(lower.ok() && said(lower).contains(QStringLiteral("Give the port Calibration strips of 14990 µm or more"))
                     && meet(lower).contains(QStringLiteral("Give strips of 14990 µm")),
                 qPrintable(lower.warnings.join(" | ")));
        // Given past the reach, the quarter alone: 5000 µm at 12 GHz, the
        // quarter 6246 µm, not the 8200 made.
        const rf::Calibration past = rf::calibrate(thickCopper, meshing(4, 100), 0, QStringLiteral("M1"), 100, {12e9}, 1e-6, nullptr, 5000);
        QVERIFY2(past.ok() && said(past).contains(QStringLiteral("Give the port Calibration strips of 6246 µm or more")) && meet(past).isEmpty(),
                 qPrintable(past.warnings.join(" | ")));
        // Strips made and cut below the reach to solve on this mesh: the
        // length made named, not the quarter under the reach, and the
        // coarser mesh.
        // (The limit between the unknowns of a strip of 4100 µm and one of
        //  8200, the longer of the reach's pair and of the pair made.)
        const auto unknowns = [&](double l) {
            const QList<rf::Conductor> one = {strip(0, 0, l, 100)};
            const rf::FullWave fw = rf::fullWaveOf(rf::meshOf(one, meshing(4, 100), thick, 0), one, thick,
                                                   {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(l, 50), QPointF(1, 0))},
                                                   {1e9});
            return fw.runs + fw.cells;
        };
        const int reachPair = unknowns(4100), madePair = unknowns(8200);
        QVERIFY2(reachPair < madePair, qPrintable(QStringLiteral("%1 %2").arg(reachPair).arg(madePair)));
        rf::FullWaveControl dense;
        dense.matrix = rf::FullWaveControl::Matrix::Dense;
        dense.mostUnknowns = (reachPair + madePair) / 2;
        const rf::Calibration cut = rf::calibrate(thick, meshing(4, 100), 0, QStringLiteral("M1"), 100, {30e9}, 1e-6, &dense);
        QVERIFY2(cut.ok() && cut.strip < 4100, qPrintable(cut.problems.join(" | ") + QString::number(cut.strip)));
        QVERIFY2(said(cut).contains(QStringLiteral("Give the port Calibration strips of 8200 µm or more"))
                     && said(cut).contains(QStringLiteral("need a coarser mesh")),
                 qPrintable(cut.warnings.join(" | ")));
        // Lengths past 10 mm whole: over 1.5 mm, 12200 µm made, not
        // 1.22e+04.
        const rf::Calibration board = rf::calibrate(grounded(9.8, 1.5e-3), meshing(4, 100), 0, QStringLiteral("M1"), 100, {30e9}, 1e-6, nullptr, 1000);
        QVERIFY2(board.ok() && meet(board).contains(QStringLiteral("Give strips of 12200 µm")) && !board.warnings.join(' ').contains(QStringLiteral("e+")),
                 qPrintable(board.warnings.join(" | ")));
        // (Nor in its lines: the phase followed up from 1.89 GHz, not
        //  "1.89e+03 MHz".)
        QVERIFY2(!board.lines.join(' ').contains(QStringLiteral("e+")), qPrintable(board.lines.join(" | ")));
    }

    // Numbers in the calibration's lines without an exponent past their
    // figures, judged as rounded: 999.6 to three figures was "1e+03".
    void numbersAreSaidWithoutAnExponent()
    {
        QCOMPARE(rf::figuresText(904.2, 3), QStringLiteral("904"));
        QCOMPARE(rf::figuresText(999.4, 3), QStringLiteral("999"));
        QCOMPARE(rf::figuresText(999.6, 3), QStringLiteral("1000"));
        QCOMPARE(rf::figuresText(-1018.3, 3), QStringLiteral("-1018"));
        QCOMPARE(rf::figuresText(9999.6, 4), QStringLiteral("10000"));
        QCOMPARE(rf::figuresText(0.25, 3), QStringLiteral("0.25"));
        QCOMPARE(rf::micronsText(12200), QStringLiteral("12200"));
        QCOMPARE(rf::micronsText(2499.4), QStringLiteral("2499"));
        QCOMPARE(rf::micronsText(999.96), QStringLiteral("1000"));
        QCOMPARE(rf::micronsText(12.5), QStringLiteral("12.5"));
        QCOMPARE(rf::micronsText(123.46), QStringLiteral("123.5"));   // (four figures, the fourth shown)
        // The phase followed up from just under 1 GHz: "at 1 GHz", where it
        // read "1e+03 MHz"; a little lower, in MHz. (A perfect metal over
        // 1.5 mm of 9.8 given 4790 µm strips: 0.05 c0 / (4790 µm sqrt 9.8),
        // 999.6 MHz.)
        const auto anchorOf = [](double strip) {
            const rf::Calibration c = rf::calibrate(grounded(9.8, 1.5e-3), meshing(4, 100), 0, QStringLiteral("M1"), 100, {2e9}, 1e-6, nullptr, strip);
            return c.lines.join(QStringLiteral(" | "));
        };
        const QString at = anchorOf(4790), under = anchorOf(4795);
        QVERIFY2(at.contains(QStringLiteral("and at 1 GHz to follow the phase up from")), qPrintable(at));
        QVERIFY2(under.contains(QStringLiteral("and at 999 MHz to follow the phase up from")), qPrintable(under));
    }

    // Shorter strips read beside the longer where those disagree are not
    // strips cut to solve: no coarser mesh is asked for them. And where
    // the longest agree at none of the frequencies, or the shorter are
    // taken at none, it is said so, not "to 0 GHz" or "from 0 GHz".
    void shorterStripsReadBesideAreNotCut()
    {
        rf::Stack board = grounded(9.8, 254e-6);
        board.layers.last().thickness = 1e-6;
        board.layers.last().sigma = 5.8e7;
        const auto said = [](const rf::Calibration& c) {
            for (const QString& w : c.warnings)
                if (w.contains(QStringLiteral("radiate together"))) return w;
            return QString();
        };
        const rf::Calibration top = rf::calibrate(board, meshing(3, 100), 0, QStringLiteral("M1"), 250, {26e9});
        QVERIFY2(top.ok() && top.tried.size() > 1 && top.stripAt.first() < top.tried.first(),
                 qPrintable(top.problems.join(" | ") + top.lines.join(" | ")));
        QVERIFY2(!said(top).isEmpty() && !said(top).contains(QStringLiteral("coarser mesh")), qPrintable(said(top)));
        // (Said of the strips the top frequency was read from, the shorter,
        //  not of those made.)
        QVERIFY2(said(top).contains(QStringLiteral("its strips' ends, %1 µm apart").arg(rf::micronsText(top.stripAt.first()))),
                 qPrintable(said(top)));
        QVERIFY2(top.lines.join(' ').contains(QStringLiteral("agreed within a percent at none of the frequencies")),
                 qPrintable(top.lines.join(" | ")));
        // (The loss's uncertainty over the line of the strips it was read
        //  from, the shorter: here, no vias, their length.)
        {
            const QString within = QStringLiteral("within some %1")
                                       .arg(rf::figuresText(20 / std::log(10.0) * top.residual.first() / (top.stripAt.first() * 1e-6), 2));
            QVERIFY2(top.lines.join(' ').contains(within), qPrintable(within + " | " + top.lines.join(" | ")));
        }
        QVERIFY2(!top.lines.join(' ').contains(QStringLiteral(" 0 GHz")), qPrintable(top.lines.join(" | ")));

        rf::Stack thin = grounded(9.8, 100e-6);
        thin.layers.last().thickness = 1e-6;
        thin.layers.last().sigma = 5.8e7;
        const rf::Calibration none = rf::calibrate(thin, meshing(4, 100), 0, QStringLiteral("M1"), 100, {30e9, 60e9, 90e9, 120e9, 140e9});
        QVERIFY2(none.ok(), qPrintable(none.problems.join(" | ")));
        QVERIFY2(none.lines.join(' ').contains(QStringLiteral("the shorter at none, the longest taken at every one")),
                 qPrintable(none.lines.join(" | ")));
    }

    void aLineDeembeddedHalfWayIsAThru()
    {
        const double h = 100e-6, w = 100, l = 3000;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(4, 50);
        const QList<double> fs = {1e9, 5e9, 10e9, 20e9};
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QCOMPARE(cal.length, 1000.0);   // (8 heights and 2 widths)
        QCOMPARE(cal.discontinuity.size(), fs.size());
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        QCOMPARE(raw.faceWidths, (QList<double>{w, w}));
        QCOMPARE(raw.faceMetals, (QStringList{QStringLiteral("M1"), QStringLiteral("M1")}));

        const rf::FullWave thru = rf::deembedded(raw, {{&cal, 1500e-6}, {&cal, 1500e-6}});
        QVERIFY2(thru.ok(), qPrintable(why(thru)));
        QCOMPARE(thru.zSolved.size(), fs.size());
        for (int k = 0; k < fs.size(); ++k) {
            const Complex s21 = thru.s.at(k).at(1).at(0), s11 = thru.s.at(k).at(0).at(0);
            qWarning().noquote() << QStringLiteral("a thru at %1 GHz: S21 %2 at %3 deg, |S11| %4")
                                        .arg(fs.at(k) / 1e9).arg(std::abs(s21), 0, 'f', 6).arg(std::arg(s21) * 180 / M_PI, 0, 'f', 4)
                                        .arg(std::abs(s11), 0, 'e', 2);
            QVERIFY2(std::abs(s21 - 1.0) < 2e-3 && std::abs(s11) < 2e-3,
                     qPrintable(QStringLiteral("%1 GHz: S21 %2 %3, |S11| %4").arg(fs.at(k) / 1e9).arg(s21.real()).arg(s21.imag()).arg(std::abs(s11))));
            // (Within a tenth of a degree to 20 GHz, where the surface wave
            //  couples the two ports a little over the strips' lengths and
            //  the line's, which differ: measured 0.002 degrees at 1 GHz,
            //  0.05 at 20.)
            QVERIFY2(std::abs(std::arg(s21)) * 180 / M_PI < 0.1, "within a tenth of a degree");
        }
        const rf::FullWave part = rf::deembedded(raw, {{&cal, 500e-6}, {&cal, 500e-6}});
        QVERIFY2(part.ok(), qPrintable(why(part)));
        for (int k = 0; k < fs.size(); ++k) {
            const std::array<Complex, 4> want = lineS(cal.gamma.at(k), cal.impedance.at(k), 2e-3, 50);
            const Complex s21 = part.s.at(k).at(1).at(0), s11 = part.s.at(k).at(0).at(0);
            const double degrees = std::abs(std::arg(s21 / want[1])) * 180 / M_PI;
            QVERIFY2(degrees < 0.1 && std::abs(s21 - want[1]) < 2e-3 && std::abs(s11 - want[0]) < 3e-3,
                     qPrintable(QStringLiteral("%1 GHz: %2 deg from the line's own phase, S11 %3 off")
                                    .arg(fs.at(k) / 1e9).arg(degrees).arg(std::abs(s11 - want[0]))));
        }
        // The currents are the solve's, driven at the ports as solved,
        // whatever the reference planes were moved to.
        for (int k = 0; k < fs.size(); ++k) QCOMPARE(rf::currentDensity(thru, k, 0, true), rf::currentDensity(raw, k, 0, true));
        // What each port had, at the top frequency, and said.
        QVERIFY(thru.deembedding.value(0).done && thru.deembedding.value(1).done);
        QCOMPARE(thru.deembedding.value(0).shift, 1500e-6);
        QCOMPARE(thru.deembedding.value(0).length, 1000.0);
        QCOMPARE(thru.deembedding.value(0).seriesR, 0.0);   // (said of a sweep of 0 Hz alone)
        QVERIFY2(thru.lines.join(' ').contains(QStringLiteral("P1 de-embedded")), qPrintable(thru.lines.join(" | ")));
        QVERIFY2(cal.lines.join(' ').contains(QStringLiteral("Three strips of the feed")), qPrintable(cal.lines.join(" | ")));
        // The line's loss, about how far off: its strips' residual at the top
        // over the line between the two it is read from - said, and kept in
        // a solution (format 8).
        {
            const int top = cal.indexOf(*std::max_element(fs.begin(), fs.end()));
            const double between = (cal.stripAt.at(top) - (cal.strip - cal.length)) * 1e-6;
            const double within = cal.residual.at(top) / between;
            const rf::PortDeembedding& d = thru.deembedding.value(0);
            QVERIFY2(within > 0 && std::abs(d.alphaWithin / within - 1) < 1e-12,
                     qPrintable(QStringLiteral("%1 Np/m, the residual %2 over %3 m").arg(d.alphaWithin).arg(cal.residual.at(top)).arg(between)));
            const QString figure = QStringLiteral("within some %1").arg(rf::figuresText(20 / std::log(10.0) * within, 2));
            QVERIFY2(cal.lines.join(' ').contains(figure), qPrintable(figure + " | " + cal.lines.join(" | ")));
            QTemporaryDir dir;
            rf::KeptSolution kept;
            kept.fullWave = std::make_shared<rf::FullWave>(thru);
            kept.solvedAt = QDateTime::currentDateTimeUtc();
            QString said;
            QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("thru.solution")), kept, &said), qPrintable(said));
            const std::optional<rf::KeptSolution> back = rf::readSolution(dir.filePath(QStringLiteral("thru.solution")), &said);
            QVERIFY2(back && back->fullWave, qPrintable(said));
            QCOMPARE(back->fullWave->deembedding.value(0).alphaWithin, d.alphaWithin);
            QVERIFY(!back->fullWave->trlCalibrated);
            // (Whether it is TRL's, kept since format 9, and its error boxes
            //  poorly told, since 11: true read back true.)
            {
                rf::KeptSolution trl = kept;
                auto calibrated = std::make_shared<rf::FullWave>(thru);
                calibrated->trlCalibrated = true;
                calibrated->trlPoorlyTold = true;
                trl.fullWave = calibrated;
                QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("trl.solution")), trl, &said), qPrintable(said));
                const std::optional<rf::KeptSolution> trlBack = rf::readSolution(dir.filePath(QStringLiteral("trl.solution")), &said);
                QVERIFY2(trlBack && trlBack->fullWave && trlBack->fullWave->trlCalibrated && trlBack->fullWave->trlPoorlyTold, qPrintable(said));
            }
            // (Solutions of formats before 11, written from one of 11 or
            //  later less what they did not hold - each the wave's last -:
            //  \a from read, the poorly-told flag; before 9 the TRL flag
            //  too; and, of format 7, each port's alphaWithin taken off.
            //  Format 10 added nothing to a full-wave answer.)
            const auto older = [&](const QString& from, quint32 to, const QString& name) -> std::optional<rf::KeptSolution> {
                QFile file(dir.filePath(from));
                if (!file.open(QIODevice::ReadOnly)) return std::nullopt;
                QDataStream in(&file);
                in.setVersion(QDataStream::Qt_6_0);
                QByteArray magic(8, '\0');
                if (in.readRawData(magic.data(), 8) != 8) return std::nullopt;
                quint32 format = 0;
                QByteArray model, layout, packed;
                qint32 cells = 0;
                QString by;
                QDateTime at;
                quint8 kind = 0;
                in >> format >> model >> layout >> cells >> by >> at >> kind >> packed;
                if (in.status() != QDataStream::Ok || format < 11u) return std::nullopt;
                QByteArray body = qUncompress(packed);
                body.chop(to < 9 ? 2 : 1);   // (format 11's poorly-told flag, and 9's TRL flag, each a bool)
                if (to < 8) body.chop(qsizetype(sizeof(double)) * thru.deembedding.size());
                QByteArray bytes;
                {
                    QDataStream out(&bytes, QIODevice::WriteOnly);
                    out.setVersion(QDataStream::Qt_6_0);
                    out.writeRawData(magic.constData(), 8);
                    out << to << model << layout << cells << by << at << kind << qCompress(body, 6);
                }
                QFile written(dir.filePath(name));
                if (!written.open(QIODevice::WriteOnly) || written.write(bytes) != bytes.size()) return std::nullopt;
                written.close();
                return rf::readSolution(written.fileName(), &said);
            };
            // Format 7, before alphaWithin was kept: read with it nought and
            // the rest as written.
            {
                const std::optional<rf::KeptSolution> old = older(QStringLiteral("thru.solution"), 7, QStringLiteral("seven.solution"));
                QVERIFY2(old && old->fullWave, qPrintable(said));
                QCOMPARE(old->fullWave->deembedding.value(0).alphaWithin, 0.0);
                QCOMPARE(old->fullWave->deembedding.value(0).alpha, d.alpha);
                QCOMPARE(old->fullWave->deembedding.value(0).lineR, d.lineR);
                QCOMPARE(old->fullWave->s, thru.s);
            }
            // Format 10, before the poorly-told flag: a TRL answer's file of
            // 11 less it reads as TRL's, not poorly told - not a byte past
            // its end read for the flag.
            {
                const std::optional<rf::KeptSolution> ten = older(QStringLiteral("trl.solution"), 10, QStringLiteral("ten.solution"));
                QVERIFY2(ten && ten->fullWave, qPrintable(said));
                QVERIFY(ten->fullWave->trlCalibrated && !ten->fullWave->trlPoorlyTold);
                QCOMPARE(ten->fullWave->s, thru.s);
            }
            // Format 8, before the TRL flag: a TRL answer's file of 9 less
            // its flag reads as not TRL's, its alphaWithin as written - not a
            // byte past its end read for the flag.
            {
                const std::optional<rf::KeptSolution> eight = older(QStringLiteral("trl.solution"), 8, QStringLiteral("eight.solution"));
                QVERIFY2(eight && eight->fullWave, qPrintable(said));
                QVERIFY(!eight->fullWave->trlCalibrated);
                QCOMPARE(eight->fullWave->deembedding.value(0).alphaWithin, d.alphaWithin);
                QCOMPARE(eight->fullWave->s, thru.s);
            }
            // (A line given has no strips' residual.)
            const rf::FullWave givenLine = rf::deembedded(raw, {{&cal, 500e-6, 50, 6.5}, {&cal, 500e-6, 50, 6.5}});
            QVERIFY2(givenLine.ok(), qPrintable(why(givenLine)));
            QCOMPARE(givenLine.deembedding.value(0).alphaWithin, 0.0);
        }
    }

    // At 0 Hz the feed's line is its metal's resistance alone - no
    // propagation constant, no impedance (gamma nought, Z infinite), its
    // resistance a metre 1/(sigma t w) - and its strips' chains are read
    // from S, Z being infinite. A copper line 3 mm by 100 µm, 3 µm thick,
    // de-embedded half way from each end is a thru at 0 Hz as at 1 GHz;
    // moved 0.5 mm in, the 2 mm between are 20 squares of 1/(sigma t). A
    // sweep of 0 Hz alone says its discontinuity as a resistance.
    void aLineDeembeddedAtNoughtIsItsResistance()
    {
        const double sigma = 5.8e7, t = 3e-6, w = 100, l = 3000;
        rf::Stack stack = grounded(9.8, 100e-6);
        stack.layers.last().thickness = t;
        stack.layers.last().sigma = sigma;
        const rf::MeshSettings how = meshing(4, 50);
        const QList<double> fs = {0, 1e9};
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QCOMPARE(cal.series.size(), fs.size());
        const double perMetre = 1 / (sigma * t * w * 1e-6);
        QVERIFY2(std::abs(cal.series.at(0) / perMetre - 1) < 1e-3,
                 qPrintable(QStringLiteral("%1 Ohm/m, 1/(sigma t w) %2").arg(cal.series.at(0)).arg(perMetre)));
        QCOMPARE(cal.series.at(1), 0.0);
        QCOMPARE(cal.gamma.at(0), Complex(0, 0));
        QVERIFY(std::isinf(cal.impedance.at(0).real()));
        QVERIFY2(cal.residual.at(0) < 1e-6, qPrintable(QString::number(cal.residual.at(0))));
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave thru = rf::deembedded(raw, {{&cal, 1500e-6}, {&cal, 1500e-6}});
        QVERIFY2(thru.ok(), qPrintable(why(thru)));
        const Complex s21 = thru.s.at(0).at(1).at(0), s11 = thru.s.at(0).at(0).at(0);
        QVERIFY2(std::abs(s21 - 1.0) < 1e-6 && std::abs(s11) < 1e-6,
                 qPrintable(QStringLiteral("S21 %1%2j, |S11| %3").arg(s21.real(), 0, 'g', 9).arg(s21.imag()).arg(std::abs(s11))));
        QVERIFY(std::isinf(thru.z.at(0).at(0).at(0).real()));
        QVERIFY(thru.gain < 1e-9);
        const rf::FullWave part = rf::deembedded(raw, {{&cal, 500e-6}, {&cal, 500e-6}});
        QVERIFY2(part.ok(), qPrintable(why(part)));
        const double r = 20 / (sigma * t), want = 100 / (100 + r);
        QVERIFY2(std::abs(part.s.at(0).at(1).at(0) - want) < 1e-6,
                 qPrintable(QStringLiteral("S21 %1, the 2 mm's %2").arg(part.s.at(0).at(1).at(0).real(), 0, 'g', 9).arg(want, 0, 'g', 9)));
        // A sweep of 0 Hz alone.
        const rf::Calibration dc = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, {0});
        QVERIFY2(dc.ok() && dc.lines.join(' ').contains(QStringLiteral("At 0 Hz: the line its metal's resistance alone")),
                 qPrintable((dc.problems + dc.lines).join(" | ")));
        const rf::FullWave rawDc = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                  {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, {0});
        const rf::FullWave alone = rf::deembedded(rawDc, {{&dc, 500e-6}, {&dc, 500e-6}});
        QVERIFY2(alone.ok() && alone.lines.join(' ').contains(QStringLiteral("Ohm in series at the port at 0 Hz")),
                 qPrintable((alone.problems + alone.lines).join(" | ")));
        QVERIFY2(alone.lines.join(' ').contains(QStringLiteral("its metal's resistance alone")), qPrintable(alone.lines.join(" | ")));
        QVERIFY2(std::abs(alone.s.at(0).at(1).at(0) - want) < 1e-6, qPrintable(QString::number(alone.s.at(0).at(1).at(0).real(), 'g', 9)));
        const rf::PortDeembedding d = alone.deembedding.value(0);
        // (An edge port across the strip's whole width feeds it as the line
        //  carries it: at 0 Hz its own discontinuity is nothing, -7e-13 Ohm.)
        QVERIFY2(std::abs(d.lineR / perMetre - 1) < 1e-3 && std::abs(d.seriesR) < 1e-6 && std::isinf(d.impedance.real()),
                 qPrintable(QStringLiteral("%1 Ohm/m, %2 Ohm").arg(d.lineR).arg(d.seriesR)));
        QCOMPARE(d.alphaWithin, 0.0);   // (no loss read at 0 Hz, nor how far off)
        // (Kept in a solution and read back: format 7.)
        QTemporaryDir dir;
        rf::KeptSolution kept;
        kept.fullWave = std::make_shared<rf::FullWave>(alone);
        kept.solvedAt = QDateTime::currentDateTimeUtc();
        QString said;
        QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("dc.solution")), kept, &said), qPrintable(said));
        const std::optional<rf::KeptSolution> back = rf::readSolution(dir.filePath(QStringLiteral("dc.solution")), &said);
        QVERIFY2(back && back->fullWave, qPrintable(said));
        QCOMPARE(back->fullWave->deembedding.value(0).lineR, d.lineR);
        QCOMPARE(back->fullWave->deembedding.value(0).seriesR, d.seriesR);
        QVERIFY(std::isinf(back->fullWave->z.at(0).at(0).at(0).real()));
    }

    // The feed's line is the line: its impedance and effective permittivity
    // at 1 GHz against phase B's quasi-static extraction of the same cross-
    // section; and an open line, its port's own discontinuity taken out, is
    // the line and its open end - whose extension Kirschning, Jansen and
    // Koster give in closed form, 31.7 µm here. Six cells across, as the
    // mesh converges there (four: 29.6 µm, six 31.0, eight 31.5).
    void theFeedIsALineAndAnOpenEndIsItsOwn()
    {
        const double h = 100e-6, w = 100, l = 1500, f = 1e9;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(6, 33);
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, {f});
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        const QList<rf::Conductor> piece = {strip(0, 0, 1000, w)};
        const rf::Extraction ex = rf::extract(rf::meshOf(piece, how, stack, 0), piece, stack);
        QVERIFY2(ex.ok(), qPrintable(ex.problems.join(" | ")));
        const rf::LineParameters quasi = rf::lineParameters(ex, 0, 1000e-6, f);
        const Complex z = cal.impedance.at(0), gamma = cal.gamma.at(0);
        const double eps = std::pow(gamma.imag() * kC0 / (2 * M_PI * f), 2);
        qWarning().noquote() << QStringLiteral("the feed: %1 Ohm, eps_eff %2; phase B %3 Ohm, %4")
                                    .arg(z.real(), 0, 'f', 3).arg(eps, 0, 'f', 4).arg(quasi.z0, 0, 'f', 3).arg(quasi.epsilonEff, 0, 'f', 4);
        QVERIFY2(std::abs(z.real() / quasi.z0 - 1) < 1e-2, "the impedance, phase B's");
        QVERIFY2(std::abs(eps / quasi.epsilonEff - 1) < 1.5e-2, "the effective permittivity, phase B's");
        QVERIFY2(std::abs(z.imag()) < 1e-3 * z.real() && gamma.real() < 1e-3 * gamma.imag(), "a line with no loss");

        const QList<rf::Conductor> open = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(open, how, stack, 0), open, stack, {edgePort(QPointF(0, w / 2), QPointF(-1, 0))}, {f});
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave d = rf::deembedded(raw, {{&cal, 0}});
        QVERIFY2(d.ok(), qPrintable(why(d)));
        // Z_in = Z0 coth(gamma (l + dl)).
        const Complex length = std::atanh(z / d.z.at(0).at(0).at(0)) / gamma;
        const double extension = length.real() - l * 1e-6;
        const double want = openEnd(w * 1e-6 / h, 9.8, quasi.epsilonEff) * h;
        qWarning().noquote() << QStringLiteral("the open end: %1 um; Kirschning, Jansen and Koster %2 um (%3)")
                                    .arg(extension * 1e6, 0, 'f', 2).arg(want * 1e6, 0, 'f', 2).arg(extension / want - 1, 0, 'e', 2);
        // (Within 6 % of the closed form: the charge spread as the line's
        //  edges and end have it - the plan's phase 5 - reads 33.28 µm at six
        //  across and 33.36 at twelve, where each cell's charge even read
        //  30.98 and 32.19 on its way there at the first order: the closed
        //  form is 5 % under what the solve converges to, and the even
        //  charge's 2.4 % at six across was its mesh's error against it.)
        QVERIFY2(std::abs(extension / want - 1) < 6e-2, "the open end's own extension");
        // Solved as it is, the port's own discontinuity is in it: the same
        // line read as an open end comes out otherwise.
        const Complex rawLength = std::atanh(z / raw.z.at(0).at(0).at(0)) / gamma;
        QVERIFY2(std::abs(rawLength.real() - length.real()) > 5e-6,
                 qPrintable(QStringLiteral("as solved %1 um").arg((rawLength.real() - l * 1e-6) * 1e6)));
    }

    // De-embedding keeps what physics allows: the de-embedded two-port is
    // reciprocal, and passive where the solve was, but for what the strips
    // and the structure's own feed differ by - the solve's own checks kept
    // beside it. A step between two widths takes a calibration of each feed.
    void deembeddingKeepsWhatPhysicsAllows()
    {
        const double h = 100e-6;
        const rf::Stack stack = grounded(9.8, h, 0.002);
        const rf::MeshSettings how = meshing(4, 50);
        const QList<double> fs = {2e9, 12e9};
        QPolygonF outline;   // (100 µm wide for 1.5 mm, then 200 µm for 1.5 mm)
        outline << QPointF(0, 0) << QPointF(1500, 0) << QPointF(1500, -50) << QPointF(3000, -50) << QPointF(3000, 150)
                << QPointF(1500, 150) << QPointF(1500, 100) << QPointF(0, 100);
        rf::Conductor step;
        step.layer = QStringLiteral("M1");
        step.outline = outline;
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf({step}, how, stack, 0), {step}, stack,
                                                {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(3000, 50), QPointF(1, 0), 25)}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        QCOMPARE(raw.faceWidths, (QList<double>{100, 200}));
        const rf::Calibration narrow = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, fs);
        const rf::Calibration wide = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 200, fs);
        QVERIFY2(narrow.ok() && wide.ok(), qPrintable(narrow.problems.join(" | ") + wide.problems.join(" | ")));
        QVERIFY2(wide.impedance.at(0).real() < 0.8 * narrow.impedance.at(0).real(), "the wider feed the lower line");
        const rf::FullWave d = rf::deembedded(raw, {{&narrow, 200e-6}, {&wide, 200e-6}});
        QVERIFY2(d.ok(), qPrintable(why(d)));
        qWarning().noquote() << QStringLiteral("a step: asymmetry %1, gain %2 (as solved %3)").arg(d.asymmetry).arg(d.gain).arg(d.solvedGain);
        QVERIFY2(d.asymmetry < 1e-12, "reciprocal");
        QVERIFY2(d.solvedGain <= 1e-12 && d.gain < 1e-4, "passive as solved, and nearly so de-embedded");
        QCOMPARE(d.solvedAsymmetry, raw.asymmetry);
        // Each port into its own reference, the de-embedded Z's own S.
        QCOMPARE(d.references, (QList<double>{50, 25}));
        for (int k = 0; k < fs.size(); ++k) {
            const QList<QList<Complex>> own = rf::scatteringOf(d.z.at(k), QList<double>{50, 25});
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) QVERIFY(std::abs(d.s.at(k).at(i).at(j) - own.at(i).at(j)) < 1e-14);
        }
        // A port not de-embedded is as solved: only the other's reference
        // plane moves. Nothing to de-embed: the solve as it was.
        const rf::FullWave one = rf::deembedded(raw, {{&narrow, 0}, {}});
        QVERIFY(one.deembedding.value(0).done && !one.deembedding.value(1).done);
        const rf::FullWave none = rf::deembedded(raw, {{}, {}});
        QVERIFY(none.zSolved.isEmpty() && none.z == raw.z && none.deembedding.isEmpty());
    }

    // The strips' phase followed up from a frequency below the sweep: 4 mm
    // strips on 100 µm of 9.8 at 18 and 20 GHz are more than half a wave
    // long, their phase past pi before the lowest frequency asked, and only
    // the anchor below says how many turns. The feed's effective
    // permittivity is then the line's - near its quasi-static 6.5, rising,
    // and all but lossless - and a line de-embedded half way is a thru. (On
    // 635 µm of alumina at 30 GHz the strips' ports reach one another past
    // the line through the substrate's surface wave, the shorter strips' too:
    // said. On 254 µm they did from 20 GHz, and the line came out with gain,
    // while the ports' paths up from the ground had no field - G9 of the
    // phase E check, addPortPaths(); with it they agree there.)
    // De-embedding up to mm-waves: a perfect metal's microstrip, 95 µm on
    // 100 µm of alumina - which loses nothing: its mode bound, as Palace's
    // 2D solve has it, its eps_eff RF 2.5D's L-2L's within 0.3 % to 150
    // GHz -, 1000 µm long, de-embedded at both ends, loses nothing either.
    // Shorter strips solved where the first disagreed - 124 µm ones, their
    // ports' fields meeting - agreed best from 102 GHz and were taken,
    // reading the line as losing 247 to 1464 dB/m: de-embedded, it lost 3
    // to 7 %. And where nothing of a feed can lose, what two strips read as
    // the line's loss or gain is their ports reaching one another past it:
    // read as gaining 7 to 22 dB/m from 40 to 90 GHz, lent to the box as
    // loss, it gave back 0.3 %. Now no strips shorter than the ports' own
    // fields reach, the longest taken where none agree, and the line lossless
    // where nothing loses: within 1e-3 of what it is given, alpha under 3
    // dB/m (0.18, 0.61, 0.28, 0.27, 1.16 at 60, 90, 102, 110, 130 GHz; at
    // 102 the 495 µm strips beside the first agree the better, neither
    // within a percent, and taken there it lost 0.95 %, 51 dB/m).
    void aMicrostripDeembeddedToMmWavesLosesNothing()
    {
        const double h = 100e-6, w = 95, l = 1000;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(6, 20);
        const QList<double> fs = {60e9, 90e9, 102e9, 110e9, 130e9};
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        for (const double tried : cal.tried)
            QVERIFY2(tried >= 0.5 * cal.tried.first() * (1 - 1e-9), qPrintable(QStringLiteral("strips of %1 um tried").arg(tried)));
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave d = rf::deembedded(raw, {{&cal, 0}, {&cal, 0}});
        QVERIFY2(d.ok(), qPrintable(why(d)));
        for (int k = 0; k < fs.size(); ++k) {
            const Complex s11 = d.s.at(k).at(0).at(0), s21 = d.s.at(k).at(1).at(0), s12 = d.s.at(k).at(0).at(1), s22 = d.s.at(k).at(1).at(1);
            const double lost = 1 - std::norm(s11) - std::norm(s21);
            // Its attenuation from its chain matrix: (A + D)/2 = cosh(gamma l).
            const Complex a = ((1.0 + s11) * (1.0 - s22) + s12 * s21) / (2.0 * s21), dd = ((1.0 - s11) * (1.0 + s22) + s12 * s21) / (2.0 * s21);
            const double alpha = std::abs(std::acosh((a + dd) / 2.0).real()) / (l * 1e-6) * 20 / std::log(10.0);
            qWarning().noquote() << QStringLiteral("%1 GHz: de-embedded, loses %2 of what it is given, %3 dB/m")
                                        .arg(fs.at(k) / 1e9).arg(lost, 0, 'e', 2).arg(alpha, 0, 'f', 2);
            QVERIFY2(std::abs(lost) < 1e-3 && alpha < 3, qPrintable(QStringLiteral("%1 GHz: %2, %3 dB/m").arg(fs.at(k) / 1e9).arg(lost).arg(alpha)));
        }
    }

    void aLongStripsPhaseIsFollowedFromBelow()
    {
        const double h = 100e-6, w = 100, l = 6000;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(2, 100);
        const QList<double> fs = {18e9, 20e9};
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, fs, 1e-6, nullptr, 4000);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QCOMPARE(cal.length, 4000.0);
        QVERIFY2(cal.gamma.at(0).imag() * cal.length * 1e-6 > M_PI, "past half a wave");
        double eps[2];
        for (int k = 0; k < 2; ++k) eps[k] = std::pow(cal.gamma.at(k).imag() * kC0 / (2 * M_PI * fs.at(k)), 2);
        qWarning().noquote() << QStringLiteral("eps_eff %1 at 18 GHz, %2 at 20; %3 and %4 dB/m")
                                    .arg(eps[0], 0, 'f', 4).arg(eps[1], 0, 'f', 4)
                                    .arg(20 / std::log(10.0) * cal.gamma.at(0).real(), 0, 'f', 1)
                                    .arg(20 / std::log(10.0) * cal.gamma.at(1).real(), 0, 'f', 1);
        QVERIFY2(eps[0] > 6.2 && eps[1] < 7.2 && eps[1] > eps[0], "the line's, rising");
        // (A lossless bound mode: no loss but the little of what the ports
        //  radiate to each other that two strips read as the line's.)
        for (int k = 0; k < 2; ++k)
            QVERIFY2(std::abs(cal.gamma.at(k).real()) * cal.length * 1e-6 < 5e-3, "all but lossless");
        QVERIFY2(cal.lines.join(' ').contains(QStringLiteral("to follow the phase up from")), qPrintable(cal.lines.join(" | ")));
        // (With 0 Hz in the sweep too: the phase still followed up from the
        //  anchor below 18 GHz - 0 Hz has no phase to follow -, the line at
        //  18 and 20 GHz as without it.)
        {
            const rf::Calibration fromDc = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, {0, 18e9, 20e9}, 1e-6, nullptr, 4000);
            QVERIFY2(fromDc.ok(), qPrintable(fromDc.problems.join(" | ")));
            QVERIFY2(fromDc.lines.join(' ').contains(QStringLiteral("to follow the phase up from")), qPrintable(fromDc.lines.join(" | ")));
            for (int k = 0; k < 2; ++k)
                QVERIFY2(std::abs(fromDc.gamma.at(k + 1) - cal.gamma.at(k)) < 1e-9 * std::abs(cal.gamma.at(k)),
                         qPrintable(QStringLiteral("%1 GHz: beta %2, without 0 Hz %3")
                                        .arg(fs.at(k) / 1e9).arg(fromDc.gamma.at(k + 1).imag()).arg(cal.gamma.at(k).imag())));
        }
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave thru = rf::deembedded(raw, {{&cal, l * 0.5e-6}, {&cal, l * 0.5e-6}});
        QVERIFY2(thru.ok(), qPrintable(why(thru)));
        for (int k = 0; k < 2; ++k)
            QVERIFY2(std::abs(thru.s.at(k).at(1).at(0) - 1.0) < 1e-2 && std::abs(thru.s.at(k).at(0).at(0)) < 1e-2,
                     qPrintable(QStringLiteral("%1 GHz: S21 %2 %3").arg(fs.at(k) / 1e9).arg(thru.s.at(k).at(1).at(0).real())
                                    .arg(thru.s.at(k).at(1).at(0).imag())));
        // The thick alumina's: the strips not one line, and said.
        const rf::Calibration thick = rf::calibrate(grounded(9.8, 635e-6), meshing(3, 200), 0, QStringLiteral("M1"), 600, {30e9});
        QVERIFY2(thick.ok(), qPrintable(thick.problems.join(" | ")));
        QVERIFY2(thick.lines.join(' ').contains(QStringLiteral("surface wave")), qPrintable(thick.lines.join(" | ")));
        QVERIFY2(!cal.lines.join(' ').contains(QStringLiteral("surface wave")), qPrintable(cal.lines.join(" | ")));
    }

    // A reference plane moved along a line given rather than the feed's:
    // the calibration's own line given, at its own frequency, is the feed's
    // to rounding; and with no strips at all - the port's own discontinuity
    // left in - a line of the ports' own 50 Ohm moves the planes by phase
    // alone, every term of S turned by exp(j beta (d_i + d_j)).
    void aReferencePlaneMovesAlongAGivenLine()
    {
        const double h = 100e-6, w = 100, l = 2000, f = 6e9;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(4, 50);
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, {f});
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, {f});
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const double eps = std::pow(cal.gamma.at(0).imag() * kC0 / (2 * M_PI * f), 2);
        const rf::FullWave feed = rf::deembedded(raw, {{&cal, 300e-6}, {&cal, 300e-6}});
        const rf::FullWave given = rf::deembedded(raw, {{&cal, 300e-6, cal.impedance.at(0).real(), eps}, {&cal, 300e-6, cal.impedance.at(0).real(), eps}});
        QVERIFY2(feed.ok() && given.ok(), qPrintable(why(feed) + why(given)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                QVERIFY2(std::abs(feed.s.at(0).at(i).at(j) - given.s.at(0).at(i).at(j)) < 1e-4,
                         qPrintable(QStringLiteral("S%1%2 %3 off").arg(i + 1).arg(j + 1).arg(std::abs(feed.s.at(0).at(i).at(j) - given.s.at(0).at(i).at(j)))));
        QVERIFY(given.deembedding.value(0).calibrated && given.deembedding.value(0).givenLine);

        // No strips: the planes moved 100 and 250 µm along a given 50 Ohm
        // line of eps_eff 6.5, by phase alone.
        const double beta = 2 * M_PI * f * std::sqrt(6.5) / kC0, d[2] = {100e-6, 250e-6};
        const rf::FullWave moved = rf::deembedded(raw, {{nullptr, d[0], 50, 6.5}, {nullptr, d[1], 50, 6.5}});
        QVERIFY2(moved.ok(), qPrintable(why(moved)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                const Complex want = raw.s.at(0).at(i).at(j) * std::exp(Complex(0, beta * (d[i] + d[j])));
                QVERIFY2(std::abs(moved.s.at(0).at(i).at(j) - want) < 1e-12,
                         qPrintable(QStringLiteral("S%1%2 %3 off").arg(i + 1).arg(j + 1).arg(std::abs(moved.s.at(0).at(i).at(j) - want))));
            }
        QVERIFY(moved.deembedding.value(0).done && !moved.deembedding.value(0).calibrated && moved.deembedding.value(0).givenLine);
        QVERIFY2(moved.lines.join(' ').contains(QStringLiteral("discontinuity left in")), qPrintable(moved.lines.join(" | ")));
        // A given line with no shift and no strips is nothing to do.
        QVERIFY(rf::deembedded(raw, {{nullptr, 0, 50, 6.5}, {}}).zSolved.isEmpty());
    }

    // Touchstone 2.0 carries each port's own reference: [Reference], the
    // two-port's order said, the S as solved (no renormalising), [End].
    void aTouchstone2CarriesEachPortsReference()
    {
        const double h = 100e-6, w = 100;
        const rf::Stack stack = grounded(9.8, h);
        const QList<rf::Conductor> line = {strip(0, 0, 1000, w)};
        const rf::FullWave fw = rf::fullWaveOf(rf::meshOf(line, meshing(4, 50), stack, 0), line, stack,
                                               {edgePort(QPointF(0, w / 2), QPointF(-1, 0), 50), edgePort(QPointF(1000, w / 2), QPointF(1, 0), 25)},
                                               {1e9, 3e9});
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        const QString text = rf::touchstone2Of(fw, {QStringLiteral("a line")});
        const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        for (const char* key : {"[Version] 2.0", "[Number of Ports] 2", "[Two-Port Data Order] 21_12", "[Number of Frequencies] 2",
                                "[Reference] 50 25", "[Network Data]"})
            QVERIFY2(lines.contains(QLatin1String(key)), key);
        QCOMPARE(lines.last(), QStringLiteral("[End]"));
        QVERIFY(lines.first().startsWith(QStringLiteral("! a line")));
        // The keywords in the order 2.0 asks: [Version] first of them,
        // [Reference] before [Network Data].
        QVERIFY(lines.indexOf(QStringLiteral("[Version] 2.0")) < lines.indexOf(QStringLiteral("[Number of Ports] 2")));
        QVERIFY(lines.indexOf(QStringLiteral("[Reference] 50 25")) < lines.indexOf(QStringLiteral("[Network Data]")));
        const int at = int(lines.indexOf(QStringLiteral("[Network Data]")));
        const QStringList first = lines.at(at + 1).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        QCOMPARE(first.size(), 9);
        QCOMPARE(first.at(0).toDouble(), 1e9);
        // S11 S21 S12 S22, each port into its own reference: the solve's S.
        const QList<QList<Complex>>& s = fw.s.at(0);
        const Complex values[4] = {s[0][0], s[1][0], s[0][1], s[1][1]};
        for (int i = 0; i < 4; ++i) {
            QVERIFY(std::abs(first.at(1 + 2 * i).toDouble() - values[i].real()) < 1e-11);
            QVERIFY(std::abs(first.at(2 + 2 * i).toDouble() - values[i].imag()) < 1e-11);
        }
        // And 1.1 renormalises every port into one, as before.
        const QString old = rf::touchstoneOf(fw, 50);
        QVERIFY(!old.contains(QStringLiteral("[Version]")) && old.contains(QStringLiteral("# Hz S RI R 50")));
        QVERIFY(rf::touchstone2Of(rf::FullWave()).isEmpty());
    }

    // Its thru - a line de-embedded
    // half way in from each end, the two reference planes meeting - came out
    // passive: false. Most of that is the strips' own accuracy, a reflection
    // of -56 dB beside a whole transmission; but the de-embedding went
    // through Z, and a thru has none: a line meshed as the longer strip is,
    // de-embedded to its middle, came out 59 % active. In waves it is the
    // thru it is.
    void aThruWhosePlanesMeetIsAThru()
    {
        const double h = 100e-6, w = 100;
        const rf::Stack stack = grounded(9.8, h);
        const rf::MeshSettings how = meshing(4, 50);
        const QList<double> fs = {1e9, 10e9, 20e9};
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), w, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        const double l = cal.strip + cal.length;   // the longer strip's own, 2000 µm
        QCOMPARE(l, 2000.0);
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, w / 2), QPointF(-1, 0)), edgePort(QPointF(l, w / 2), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave thru = rf::deembedded(raw, {{&cal, l / 2 * 1e-6}, {&cal, l / 2 * 1e-6}});
        QVERIFY2(thru.ok(), qPrintable(why(thru)));
        for (int k = 0; k < fs.size(); ++k) {
            const Complex s21 = thru.s.at(k).at(1).at(0), s11 = thru.s.at(k).at(0).at(0);
            // (|S21| 0.99998 at 10 GHz and 0.99979 at 20, |S11| 2e-7 and
            //  1.2e-6: the strips' ports reach one another past the line,
            //  which neither the box nor a line that loses nothing holds -
            //  left in the thru, where it was lent to the line, which then
            //  read as losing what a perfect metal on alumina cannot.)
            QVERIFY2(std::abs(s11) < 1e-5 && std::abs(s21 - 1.0) < 1e-3,
                     qPrintable(QStringLiteral("%1 GHz: |S11| %2, S21 %3 %4").arg(fs.at(k) / 1e9).arg(std::abs(s11))
                                    .arg(s21.real()).arg(s21.imag())));
        }
        QVERIFY2(thru.gain < 1e-9 && thru.asymmetry < 1e-9, qPrintable(QStringLiteral("%1, %2").arg(thru.gain).arg(thru.asymmetry)));
    }

    // An edge port that returns through a face at its own port wall - a
    // lower metal's return under its line, as a probe's tip lands - is
    // calibrated, its strips having that return along them and the same face
    // terminal at both ends (the double delay was done by hand before). A
    // 10 µm line on M2 2 µm over a 50 µm
    // return on M1, in air with no plane under the stack: the thru, its
    // planes moved to its middle, a thru.
    void aPortReturningThroughAFaceAtItsWallIsCalibrated()
    {
        rf::Stack stack;
        rf::Layer ground;
        ground.kind = rf::Layer::Ground;
        ground.name = QStringLiteral("GND");
        ground.tag = QStringLiteral("gnd");
        ground.variant = QStringLiteral("open");
        rf::Layer sub;
        sub.kind = rf::Layer::Substrate;
        sub.name = QStringLiteral("SUB");
        sub.tag = QStringLiteral("sub");
        sub.thickness = 100e-6;
        sub.epsr = 1;
        rf::Layer m1;
        m1.kind = rf::Layer::Metal;
        m1.name = QStringLiteral("M1");
        m1.tag = QStringLiteral("m1");
        rf::Layer ild;
        ild.kind = rf::Layer::Dielectric;
        ild.name = QStringLiteral("ILD");
        ild.tag = QStringLiteral("ild");
        ild.thickness = 2e-6;
        ild.epsr = 4;
        rf::Layer m2 = m1;
        m2.name = QStringLiteral("M2");
        m2.tag = QStringLiteral("m2");
        stack.layers << ground << sub << m1 << ild << m2;
        const rf::MeshSettings how = meshing(2, 100);
        const QList<double> fs = {20e9};
        const auto port = [](const QString& name, double x, QPointF facing) {
            rf::FullWavePort p;
            p.name = name;
            p.at = QPointF(x, 5);
            p.metal = QStringLiteral("M2");
            p.facing = facing;
            p.calibrate = true;
            p.terminals = true;
            rf::PortTerminal t;
            t.name = QStringLiteral("T") + name;
            t.metal = QStringLiteral("M1");
            t.at = QPointF(x, 5);
            t.face = true;
            t.facing = facing;
            p.returns = {t};
            return p;
        };
        const auto line = [](double l) {
            rf::Conductor signal = strip(0, 0, l, 10), back = strip(0, -20, l, 50);
            signal.layer = QStringLiteral("M2");
            back.layer = QStringLiteral("M1");
            return QList<rf::Conductor>{signal, back};
        };
        // The feed found: its return M1 from 20 µm below the face to 30 above.
        const double first = 1000;
        const rf::FullWave probe = rf::fullWaveOf(rf::meshOf(line(first), how, stack, 0), line(first), stack,
                                                  {port(QStringLiteral("P1"), 0, QPointF(-1, 0)), port(QStringLiteral("P2"), first, QPointF(1, 0))}, fs);
        QVERIFY2(probe.ok(), qPrintable(why(probe)));
        const rf::Feed& feed = probe.feeds.at(0);
        QVERIFY2(feed.unlike.isEmpty() && feed.returns.size() == 1 && feed.returns.first().metal == QLatin1String("M1"),
                 qPrintable(feed.unlike + QStringLiteral(" %1").arg(feed.returns.size())));
        // (Its return from 20 µm past the face's one end to 30 past the other's
        //  start - the same whichever end the face is read from.)
        const double a0 = feed.returns.first().across0, a1 = feed.returns.first().across1;
        QVERIFY2(std::abs(a0 + 20) < 1e-6 && std::abs(a1 - 30) < 1e-6, qPrintable(QStringLiteral("%1 to %2").arg(a0).arg(a1)));
        const rf::Calibration cal = rf::calibrate(stack, how, 0, feed, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QVERIFY2(cal.lines.join(' ').contains(QStringLiteral("return through faces at both ends")), qPrintable(cal.lines.join(" | ")));
        // (With no plane, its strips as long as eight of its span to the
        //  return and twice its width, as a coplanar feed's are of its gaps.)
        QVERIFY2(std::abs(cal.strip - 420) < 1e-6, qPrintable(QString::number(cal.strip)));
        const double l = cal.strip + cal.length;
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line(l), how, stack, 0), line(l), stack,
                                                {port(QStringLiteral("P1"), 0, QPointF(-1, 0)), port(QStringLiteral("P2"), l, QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave thru = rf::deembedded(raw, {{&cal, l / 2 * 1e-6}, {&cal, l / 2 * 1e-6}});
        QVERIFY2(thru.ok(), qPrintable(why(thru)));
        // (Its return under it no other conductor: the feed the line's whole
        //  length, past its reach - half its strips' 420 µm, by its span as
        //  they are made, not four heights over a stack with no plane - and
        //  nothing said of it. Taken for one under it, the feed was nought
        //  long and a uniform line's ports were told to return beside it.)
        QCOMPARE(cal.reach, 210.0);
        QVERIFY2(std::abs(raw.feeds.value(0).length - l) <= 5 && std::abs(raw.feeds.value(1).length - l) <= 5,
                 qPrintable(QStringLiteral("%1, %2 of %3").arg(raw.feeds.value(0).length).arg(raw.feeds.value(1).length).arg(l)));
        QVERIFY2(!thru.warnings.join(' ').contains(QStringLiteral("feed")), qPrintable(thru.warnings.join(" | ")));
        // (Its return ending 100 µm in ends the feed there, as its strips
        //  have it all along.)
        {
            QList<rf::Conductor> stub = line(first);
            stub[1] = strip(0, -20, 100, 50);
            stub[1].layer = QStringLiteral("M1");
            const rf::FullWave ends = rf::fullWaveOf(rf::meshOf(stub, how, stack, 0), stub, stack,
                                                     {port(QStringLiteral("P1"), 0, QPointF(-1, 0))}, fs);
            QVERIFY2(ends.ok(), qPrintable(why(ends)));
            QVERIFY2(std::abs(ends.feeds.value(0).length - 100) <= 5, qPrintable(QString::number(ends.feeds.value(0).length)));
            // (Said as its strips' reach, half their length made - not as a
            //  feed over a ground, four heights and its width.)
            const rf::FullWave said = rf::deembedded(ends, {{&cal, 0}});
            QVERIFY2(said.ok(), qPrintable(why(said)));
            const QString words = said.warnings.join(' ');
            QVERIFY2(words.contains(QStringLiteral("feed runs straight for")) && words.contains(QStringLiteral("of the some 210 µm"))
                         && !words.contains(QStringLiteral("four heights")),
                     qPrintable(said.warnings.join(" | ")));
        }
        // (A return drawn in two pieces, abutting half way: each its return
        //  where it holds its point, the feed the line's whole length - not
        //  ended at the joint by the half that did not hold it at the face.)
        {
            QList<rf::Conductor> halves = line(first);
            halves[1] = strip(0, -20, first / 2, 50);
            halves[1].layer = QStringLiteral("M1");
            rf::Conductor other = strip(first / 2, -20, first / 2, 50);
            other.layer = QStringLiteral("M1");
            halves << other;
            const rf::FullWave pieces = rf::fullWaveOf(rf::meshOf(halves, how, stack, 0), halves, stack,
                                                       {port(QStringLiteral("P1"), 0, QPointF(-1, 0)), port(QStringLiteral("P2"), first, QPointF(1, 0))}, fs);
            QVERIFY2(pieces.ok(), qPrintable(why(pieces)));
            QVERIFY2(pieces.feeds.value(0).length >= first - 5 && pieces.feeds.value(1).length >= first - 5,
                     qPrintable(QStringLiteral("%1, %2").arg(pieces.feeds.value(0).length).arg(pieces.feeds.value(1).length)));
        }
        // (Over 10 µm, its return 90 µm wide: looked along as far as its
        //  strips are made by its span - by heights, 232 µm of a uniform line
        //  was all that was seen, and short of its reach of 370.)
        {
            rf::Stack low = stack;
            low.layers[1].thickness = 10e-6;
            QList<rf::Conductor> wide = line(first);
            wide[1] = strip(0, -40, first, 90);
            wide[1].layer = QStringLiteral("M1");
            const rf::FullWave seen = rf::fullWaveOf(rf::meshOf(wide, how, low, 0), wide, low,
                                                     {port(QStringLiteral("P1"), 0, QPointF(-1, 0)), port(QStringLiteral("P2"), first, QPointF(1, 0))}, fs);
            QVERIFY2(seen.ok(), qPrintable(why(seen)));
            QVERIFY2(seen.feeds.value(0).length >= first - 5 && seen.feeds.value(1).length >= first - 5,
                     qPrintable(QStringLiteral("%1, %2").arg(seen.feeds.value(0).length).arg(seen.feeds.value(1).length)));
        }
        // (A coplanar line on M2 over a plane on M1 its strips do not have:
        //  the plane another conductor under its feed, which is nought long,
        //  as with no ground it would be the whole line.)
        {
            const auto cpw = [](bool plane) {
                QList<rf::Conductor> out = {strip(0, 0, 1000, 10), strip(0, 16, 1000, 40), strip(0, -46, 1000, 40)};
                for (rf::Conductor& c : out) c.layer = QStringLiteral("M2");
                if (plane) {
                    rf::Conductor under = strip(0, -100, 1000, 210);
                    under.layer = QStringLiteral("M1");
                    out << under;
                }
                return out;
            };
            rf::FullWavePort a = edgePort(QPointF(0, 5), QPointF(-1, 0)), b = edgePort(QPointF(1000, 5), QPointF(1, 0));
            a.metal = b.metal = QStringLiteral("M2");
            a.coplanar = b.coplanar = true;
            for (const bool plane : {true, false}) {
                const rf::FullWave over = rf::fullWaveOf(rf::meshOf(cpw(plane), how, stack, 0), cpw(plane), stack, {a, b}, fs);
                QVERIFY2(over.ok(), qPrintable(why(over)));
                const double length = over.feeds.value(0).length;
                QVERIFY2(plane ? length <= 5 : length >= 995, qPrintable(QStringLiteral("%1 over %2").arg(length).arg(plane ? "a plane" : "none")));
            }
        }
        // (A return whose face is not on the port's own face's line - its
        //  metal reaching 5 µm past the port's face -: no strip has it so,
        //  and the feed says why.)
        {
            QList<rf::Conductor> past = line(first);
            past[1] = strip(-5, -20, first + 5, 50);
            past[1].layer = QStringLiteral("M1");
            rf::FullWavePort p1 = port(QStringLiteral("P1"), 0, QPointF(-1, 0));
            p1.returns.first().at = QPointF(-5, 5);
            const rf::FullWave w = rf::fullWaveOf(rf::meshOf(past, how, stack, 0), past, stack, {p1, port(QStringLiteral("P2"), first, QPointF(1, 0))}, fs);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QVERIFY2(w.feeds.at(0).unlike.contains(QStringLiteral("is no face on its own face's line")), qPrintable(w.feeds.at(0).unlike));
        }
        for (int k = 0; k < fs.size(); ++k) {
            const Complex s21 = thru.s.at(k).at(1).at(0), s11 = thru.s.at(k).at(0).at(0);
            qWarning("a port returning through a face at its wall, its thru de-embedded at %g GHz: |S11| %.2e, S21 %.6f %+.6f",
                     fs.at(k) / 1e9, std::abs(s11), s21.real(), s21.imag());
            QVERIFY2(std::abs(s11) < 1e-3 && std::abs(s21 - 1.0) < 1e-3,
                     qPrintable(QStringLiteral("%1 GHz: |S11| %2, S21 %3 %4").arg(fs.at(k) / 1e9).arg(std::abs(s11)).arg(s21.real()).arg(s21.imag())));
        }
    }

    // A perfect metal's coplanar line
    // read -2 to -6 dB/m at 50-60 GHz from two lines 0.9 mm apart - their
    // ends coupling past the line - and strips 1.8 mm apart still read -1.6.
    // A line gives nothing back: a plane is moved along one read as gaining
    // as along one losing nothing, and what was read is kept and said.
    void aLineReadAsGainingIsMovedAlongAsLosingNothing()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(4, 50);
        const QList<rf::Conductor> line = {strip(0, 0, 1500, 100)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(1500, 50), QPointF(1, 0))},
                                                {10e9});
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        // Two calibrations alike but for the line's loss: one read as gaining
        // 1 Np/m, one as losing nothing; no discontinuity of their own.
        rf::Calibration gaining;
        gaining.metal = QStringLiteral("M1");
        gaining.width = 100;
        gaining.length = gaining.strip = 1000;
        gaining.frequencies = {10e9};
        gaining.discontinuity = {{Complex(1, 0), Complex(0, 0), Complex(0, 0), Complex(1, 0)}};
        gaining.gamma = {Complex(-1.0, 520.0)};
        gaining.impedance = {Complex(48, 0)};
        QVERIFY(gaining.ok());
        rf::Calibration lossless = gaining;
        lossless.gamma = {Complex(0.0, 520.0)};
        const rf::FullWave moved = rf::deembedded(raw, {{&gaining, 500e-6}, {&gaining, 500e-6}});
        const rf::FullWave plain = rf::deembedded(raw, {{&lossless, 500e-6}, {&lossless, 500e-6}});
        QVERIFY2(moved.ok() && plain.ok(), qPrintable(why(moved) + why(plain)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                QVERIFY2(std::abs(moved.s.at(0).at(i).at(j) - plain.s.at(0).at(i).at(j)) < 1e-12,
                         qPrintable(QStringLiteral("S%1%2").arg(i + 1).arg(j + 1)));
        QCOMPARE(moved.deembedding.value(0).gave, -1.0);
        QCOMPARE(moved.deembedding.value(0).alpha, 0.0);
        QVERIFY(plain.deembedding.value(0).gave == 0);
        QVERIFY2(moved.lines.join(' ').contains(QStringLiteral("as losing nothing")), qPrintable(moved.lines.join(" | ")));
        QVERIFY2(!plain.lines.join(' ').contains(QStringLiteral("as losing nothing")), qPrintable(plain.lines.join(" | ")));
    }

    // A coplanar port kept its own
    // discontinuity - |S11| -15 dB at 60 GHz on a 1 mm grounded coplanar
    // line whose line alone reflects -37 - since no strips of a coplanar
    // feed were solved. Its strips are its feed whole: the signal, the
    // grounds beside it as wide and as far from it as at the port, and the
    // vias down them, the first as far in from each end as the feed's, the
    // longer strip twice the shorter's periods between. The line here, 1.3
    // mm, is neither strip, and has a row of vias down each ground every
    // 150 µm from 25 µm in.
    void aCoplanarPortsFeedIsItsGroundsAndItsVias()
    {
        const rf::Stack stack = withVias(grounded(9.8, 100e-6));
        QList<double> rows;
        for (double x = 25; x < 1300; x += 150) rows << x;
        const QList<rf::Conductor> line = groundedCpw(1300, rows);
        const rf::MeshSettings how = meshing(2, 100);
        rf::FullWavePort near = edgePort(QPointF(0, 0), QPointF(-1, 0)), far = edgePort(QPointF(1300, 0), QPointF(1, 0));
        near.coplanar = far.coplanar = true;
        const QList<double> fs = {10e9, 40e9};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack, {near, far}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));

        // The feed as the solve found it at the port: the grounds beside the
        // signal on the edge's line, and the rows of vias down them.
        QCOMPARE(raw.feeds.size(), 2);
        const rf::Feed& feed = raw.feeds.at(0);
        QVERIFY(feed.coplanar);
        QVERIFY2(feed.unlike.isEmpty(), qPrintable(feed.unlike));
        QCOMPARE(feed.width, 100.0);
        for (int k = 0; k < 2; ++k) {
            QVERIFY2(std::abs(feed.gap[k] - 50) < 1e-6 && std::abs(feed.ground[k] - 150) < 1e-6,
                     qPrintable(QStringLiteral("%1: gap %2, ground %3").arg(k).arg(feed.gap[k]).arg(feed.ground[k])));
        }
        QCOMPARE(feed.vias.size(), 2);
        QVERIFY2(std::abs(feed.pitch - 150) < 1e-6, qPrintable(QString::number(feed.pitch)));
        // Its grounds beside it are no widening, nor their vias over them:
        // the feed runs straight the line's whole length.
        QVERIFY2(std::abs(feed.length - 1300) <= 25, qPrintable(QString::number(feed.length)));
        QVERIFY2(std::abs(feed.offset() - 50) < 1e-6, qPrintable(QString::number(feed.offset())));
        // The far port's feed is the near one's mirror image: one calibration.
        QCOMPARE(raw.feeds.at(1).key(), feed.key());
        // So too where the grounds differ, and the two ends see them - and
        // the rows of vias down them - the other way round: 150 µm one side,
        // 250 the other.
        {
            QList<rf::Conductor> uneven = {strip(0, -50, 1300, 100), strip(0, 100, 1300, 150), strip(0, -350, 1300, 250)};
            for (const double x : rows) uneven << via(x, 150) << via(x, -250);
            const rf::FullWave twoSided = rf::fullWaveOf(rf::meshOf(uneven, how, stack, 0), uneven, stack, {near, far}, {1e9});
            QVERIFY2(twoSided.ok(), qPrintable(why(twoSided)));
            const rf::Feed& a = twoSided.feeds.at(0);
            const rf::Feed& b = twoSided.feeds.at(1);
            QVERIFY2(a.ground[0] == b.ground[1] && a.ground[1] == b.ground[0] && a.ground[0] != a.ground[1],
                     qPrintable(QStringLiteral("%1/%2 and %3/%4").arg(a.ground[0]).arg(a.ground[1]).arg(b.ground[0]).arg(b.ground[1])));
            QCOMPARE(a.vias.size(), 2);
            QCOMPARE(a.key(), b.key());
        }

        const rf::Calibration cal = rf::calibrate(stack, how, 0, feed, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        // Eight heights and twice the width, 1000 µm: 900 µm between the
        // ends' first vias, six periods; the longer strip twelve.
        QVERIFY2(std::abs(cal.length - 900) < 1e-6 && std::abs(cal.strip - 1000) < 1e-6,
                 qPrintable(QStringLiteral("%1 between, %2 long").arg(cal.length).arg(cal.strip)));
        const QString said = cal.lines.join(QStringLiteral(" | "));
        QVERIFY2(said.contains(QStringLiteral("coplanar feed")) && said.contains(QStringLiteral("row(s) of vias every 150 µm"))
                     && said.contains(QStringLiteral("1000, 1900 and 1600 µm long")) && said.contains(QStringLiteral("first via, 50 µm")),
                 qPrintable(said));

        // De-embedded at both ends, the 1.3 mm is a line of the calibration's
        // own gamma and impedance; as solved, it was its ports' own
        // discontinuity that set it apart from that line.
        const rf::FullWave d = rf::deembedded(raw, {{&cal, 0}, {&cal, 0}});
        QVERIFY2(d.ok(), qPrintable(why(d)));
        // (Its loss's uncertainty over the 900 µm between the ends' first
        //  vias, which the loss is read over - not the strip's 1000.)
        {
            const int top = cal.indexOf(40e9);
            QCOMPARE(cal.stripAt.at(top), 1000.0);
            const double within = cal.residual.at(top) / 900e-6;
            QVERIFY2(std::abs(d.deembedding.value(0).alphaWithin / within - 1) < 1e-9,
                     qPrintable(QStringLiteral("%1 against %2").arg(d.deembedding.value(0).alphaWithin).arg(within)));
        }
        QVERIFY(d.deembedding.value(0).calibrated && d.deembedding.value(0).coplanar);
        for (int k = 0; k < fs.size(); ++k) {
            const auto ideal = lineS(cal.gamma.at(k), cal.impedance.at(k), 1.3e-3, 50);
            const Complex s11 = d.s.at(k).at(0).at(0), s21 = d.s.at(k).at(1).at(0);
            const double phase = std::abs(std::arg(s21 / ideal[1])) * 180 / M_PI;
            const double off = std::abs(s11 - ideal[0]), rawOff = std::abs(raw.s.at(k).at(0).at(0) - ideal[0]);
            QVERIFY2(phase < 0.1 && off < 2e-3 && rawOff > 20 * off,
                     qPrintable(QStringLiteral("%1 GHz: S21 %2 degrees from the line's; S11 %3 from the line's, as solved %4")
                                    .arg(fs.at(k) / 1e9).arg(phase).arg(off).arg(rawOff)));
        }
        // And half way in from each end - at a via, four periods from the
        // feed's first - it is a thru.
        const rf::FullWave thru = rf::deembedded(raw, {{&cal, 0.65e-3}, {&cal, 0.65e-3}});
        QVERIFY2(thru.ok(), qPrintable(why(thru)));
        for (int k = 0; k < fs.size(); ++k) {
            const Complex s11 = thru.s.at(k).at(0).at(0), s21 = thru.s.at(k).at(1).at(0);
            QVERIFY2(std::abs(s11) < 2e-3 && std::abs(std::abs(s21) - 1) < 1e-3 && std::abs(std::arg(s21)) * 180 / M_PI < 0.1,
                     qPrintable(QStringLiteral("%1 GHz: |S11| %2, |S21| %3, %4 degrees").arg(fs.at(k) / 1e9).arg(std::abs(s11))
                                    .arg(std::abs(s21)).arg(std::arg(s21) * 180 / M_PI)));
        }
    }

    // A coplanar feed over a thick substrate with no ground plane under it:
    // its field is across its gaps, and its strips are as long as eight of
    // its signal and gaps and twice its width - 596 µm here, not the 4.1 mm
    // of eight of the metal's 500 µm over the bottom of the stack, which
    // took a 1 s solve to 102 s and read the same. The longer strips read
    // the same line and the same de-embedded structure. Over a ground plane,
    // eight heights it stays; with none under a thin substrate, by the gaps
    // still.
    void aCoplanarFeedWithNoGroundPlaneIsCalibratedByItsGaps()
    {
        rf::Stack open = grounded(11.7, 500e-6);
        open.layers[0].variant = QStringLiteral("open");
        const double length = 1000;
        const QList<rf::Conductor> line = {strip(0, 0, length, 50), strip(0, 56, length, 200), strip(0, -206, length, 200)};
        // (Cells of 50 µm along the strips under the sanitizers: 0.9 s in
        // Release where 25 took 6.6, and 600 s sanitized here - CI's Linux
        // job cut it at 900. The strips' lengths are the gaps', not the
        // mesh's, and the longer strips are compared on the same mesh.)
        const rf::MeshSettings how = meshing(2, slowBuild() ? 50 : 25);
        rf::FullWavePort near = edgePort(QPointF(0, 25), QPointF(-1, 0)), far = edgePort(QPointF(length, 25), QPointF(1, 0));
        near.coplanar = far.coplanar = true;
        const QList<double> fs = {20e9, 60e9};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, open, 0), line, open, {near, far}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::Feed& feed = raw.feeds.at(0);
        QVERIFY(feed.coplanar);
        QVERIFY2(std::abs(feed.width - 50) < 1e-6 && std::abs(feed.gap[0] - 6) < 1e-6 && std::abs(feed.gap[1] - 6) < 1e-6,
                 qPrintable(QStringLiteral("%1 wide, gaps %2 and %3").arg(feed.width).arg(feed.gap[0]).arg(feed.gap[1])));

        const rf::Calibration cal = rf::calibrate(open, how, 0, feed, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QVERIFY2(std::abs(cal.strip - 596) < 1e-6, qPrintable(QString::number(cal.strip)));
        QVERIFY2(cal.worst <= rf::kStripsAgree, qPrintable(QStringLiteral("%1 at %2 GHz").arg(cal.worst).arg(cal.worstAt / 1e9)));
        const QString said = cal.lines.join(QStringLiteral(" | "));
        QVERIFY2(said.contains(QStringLiteral("There is no ground plane under the stack: the strips as long as eight of the "
                                              "feed's signal and gaps, 62 µm")),
                 qPrintable(said));
        // Strips two and a half times as long read the same line, and the
        // same structure de-embedded.
        const rf::Calibration longer = rf::calibrate(open, how, 0, feed, fs, 1e-6, nullptr, 1500);
        QVERIFY2(longer.ok(), qPrintable(longer.problems.join(" | ")));
        QVERIFY(!longer.lines.join(QLatin1Char(' ')).contains(QStringLiteral("no ground plane")));   // (a length given)
        const rf::FullWave d = rf::deembedded(raw, {{&cal, 0}, {&cal, 0}});
        const rf::FullWave dl = rf::deembedded(raw, {{&longer, 0}, {&longer, 0}});
        QVERIFY2(d.ok() && dl.ok(), qPrintable(why(d) + why(dl)));
        for (int k = 0; k < fs.size(); ++k) {
            const double eps = std::pow(cal.gamma.at(k).imag() * kC0 / (2 * M_PI * fs.at(k)), 2);
            const double epsLonger = std::pow(longer.gamma.at(k).imag() * kC0 / (2 * M_PI * fs.at(k)), 2);
            const double z = std::abs(cal.impedance.at(k) / longer.impedance.at(k) - 1.0);
            const Complex s21 = d.s.at(k).at(1).at(0), s21l = dl.s.at(k).at(1).at(0);
            const Complex s11 = d.s.at(k).at(0).at(0), s11l = dl.s.at(k).at(0).at(0);
            QVERIFY2(std::abs(eps / epsLonger - 1) < 5e-3 && z < 1e-2 && std::abs(s21 - s21l) < 1e-2 && std::abs(s11 - s11l) < 1e-2,
                     qPrintable(QStringLiteral("%1 GHz: eps_eff %2 against %3, Z %4 apart, S21 %5 apart, S11 %6 apart")
                                    .arg(fs.at(k) / 1e9).arg(eps).arg(epsLonger).arg(z).arg(std::abs(s21 - s21l))
                                    .arg(std::abs(s11 - s11l))));
        }

        // Its two ports nearer than its field reaches - half the strips'
        // length made, 298 µm, as they are held to - meet as the strips'
        // would: a line of 200 µm said, the 1000 µm one not. (Ten coplanar
        // lines of 400 µm against a reach of 450, de-embedded and chained,
        // were 0.24 dB and 2.3 degrees off the line solved whole at 88 GHz,
        // and nothing said.)
        QCOMPARE(cal.reach, 298.0);
        const auto short_ = [](const QStringList& warnings) {
            for (const QString& w : warnings)
                if (w.contains(QStringLiteral("feed runs straight for")) || w.contains(QStringLiteral("feeds each run straight for")))
                    return w;
            return QString();
        };
        const auto shorts = [](const QStringList& warnings) {
            int n = 0;
            for (const QString& w : warnings) n += w.contains(QStringLiteral(" straight for ")) ? 1 : 0;
            return n;
        };
        QVERIFY2(short_(d.warnings).isEmpty(), qPrintable(d.warnings.join(" | ")));
        {
            const double near200 = 200;
            const QList<rf::Conductor> stub = {strip(0, 0, near200, 50), strip(0, 56, near200, 200), strip(0, -206, near200, 200)};
            rf::FullWavePort a = edgePort(QPointF(0, 25), QPointF(-1, 0)), b = edgePort(QPointF(near200, 25), QPointF(1, 0));
            a.coplanar = b.coplanar = true;
            const rf::FullWave rawShort = rf::fullWaveOf(rf::meshOf(stub, how, open, 0), stub, open, {a, b}, fs);
            QVERIFY2(rawShort.ok(), qPrintable(why(rawShort)));
            const rf::FullWave dShort = rf::deembedded(rawShort, {{&cal, 0}, {&cal, 0}});
            QVERIFY2(dShort.ok(), qPrintable(why(dShort)));
            const double measured = dShort.deembedding.value(0).feedLength;
            QVERIFY2(std::abs(measured - near200) <= 25, qPrintable(QString::number(measured)));
            const QString said = short_(dShort.warnings);
            QVERIFY2(said.contains(QStringLiteral("%1 % of the some 298 µm").arg(int(std::round(100 * measured / 298))))
                         && !said.contains(QStringLiteral("four heights")),
                     qPrintable(dShort.warnings.join(" | ")));
            // (Its two ports' feeds alike, said once of both - not twice in
            //  the same words -, and its numbers said to be an example's,
            //  not this line's.)
            QVERIFY2(said.startsWith(QStringLiteral("P1's and P2's feeds each run straight for")) && shorts(dShort.warnings) == 1
                         && said.contains(QStringLiteral("For example, a coplanar line 50 µm wide")),
                     qPrintable(dShort.warnings.join(" | ")));
            // (And in what a file of its S says, cascaded long after.)
            const QStringList notes = rf::shortFeedNotes(dShort);
            QVERIFY2(notes.size() == 1 && notes.first().startsWith(QStringLiteral("P1 and P2 de-embedded on feeds of "))
                         && notes.first().contains(QStringLiteral("short of the some 298 µm")),
                     qPrintable(notes.join(" | ")));
            QVERIFY2(rf::shortFeedNotes(d).isEmpty(), qPrintable(rf::shortFeedNotes(d).join(" | ")));
        }
        // (Its grounds ending 100 µm in end its feed there: what runs with
        //  it, as its strips have it all along. Taken for 1000 µm of feed,
        //  nothing was said of a line whose S21 was -11 dB where with its
        //  grounds all along it is -0.55.)
        {
            const QList<rf::Conductor> early = {strip(0, 0, length, 50), strip(0, 56, 100, 200), strip(0, -206, 100, 200),
                                                strip(length - 100, 56, 100, 200), strip(length - 100, -206, 100, 200)};
            const rf::FullWave rawEarly = rf::fullWaveOf(rf::meshOf(early, how, open, 0), early, open, {near, far}, {20e9});
            QVERIFY2(rawEarly.ok(), qPrintable(why(rawEarly)));
            QVERIFY2(std::abs(rawEarly.feeds.value(0).length - 100) <= 13, qPrintable(QString::number(rawEarly.feeds.value(0).length)));
            const rf::Calibration at20 = rf::calibrate(open, how, 0, rawEarly.feeds.at(0), {20e9});
            QVERIFY2(at20.ok(), qPrintable(at20.problems.join(" | ")));
            const rf::FullWave dEarly = rf::deembedded(rawEarly, {{&at20, 0}, {&at20, 0}});
            QVERIFY2(dEarly.ok() && !short_(dEarly.warnings).isEmpty(), qPrintable(dEarly.warnings.join(" | ")));
            // (Its grounds ending 100 µm in at one end and 200 at the other:
            //  the two feeds not alike, each said of its own port.)
            {
                const QList<rf::Conductor> uneven = {strip(0, 0, length, 50), strip(0, 56, 100, 200), strip(0, -206, 100, 200),
                                                     strip(length - 200, 56, 200, 200), strip(length - 200, -206, 200, 200)};
                const rf::FullWave rawUneven = rf::fullWaveOf(rf::meshOf(uneven, how, open, 0), uneven, open, {near, far}, {20e9});
                QVERIFY2(rawUneven.ok(), qPrintable(why(rawUneven)));
                const rf::FullWave dUneven = rf::deembedded(rawUneven, {{&at20, 0}, {&at20, 0}});
                QVERIFY2(dUneven.ok(), qPrintable(why(dUneven)));
                const QString words = dUneven.warnings.join(" | ");
                QVERIFY2(shorts(dUneven.warnings) == 2 && words.contains(QStringLiteral("P1's feed runs straight for"))
                             && words.contains(QStringLiteral("P2's feed runs straight for")),
                         qPrintable(words));
                const QStringList notes = rf::shortFeedNotes(dUneven);
                QVERIFY2(notes.size() == 2 && notes.at(0).startsWith(QStringLiteral("P1 de-embedded on a feed of "))
                             && notes.at(1).startsWith(QStringLiteral("P2 de-embedded on a feed of ")),
                         qPrintable(notes.join(" | ")));
            }
            // (Either ground ending alone ends it too: each side followed.)
            for (const int side : {0, 1}) {
                QList<rf::Conductor> one = {strip(0, 0, length, 50)};
                one << (side == 0 ? strip(0, 56, 100, 200) : strip(0, 56, length, 200));
                one << (side == 1 ? strip(0, -206, 100, 200) : strip(0, -206, length, 200));
                const rf::FullWave rawOne = rf::fullWaveOf(rf::meshOf(one, how, open, 0), one, open, {near, far}, {20e9});
                QVERIFY2(rawOne.ok(), qPrintable(why(rawOne)));
                QVERIFY2(std::abs(rawOne.feeds.value(0).length - 100) <= 13,
                         qPrintable(QStringLiteral("side %1: %2").arg(side).arg(rawOne.feeds.value(0).length)));
            }
            // (A gap widening, its grounds there but set back, ends it too.)
            const QList<rf::Conductor> wider = {strip(0, 0, length, 50), strip(0, 56, 100, 200), strip(0, -206, 100, 200),
                                                strip(100, 80, length - 100, 176), strip(100, -206, length - 100, 176)};
            const rf::FullWave rawWider = rf::fullWaveOf(rf::meshOf(wider, how, open, 0), wider, open, {near, far}, {20e9});
            QVERIFY2(rawWider.ok(), qPrintable(why(rawWider)));
            QVERIFY2(std::abs(rawWider.feeds.value(0).length - 100) <= 13, qPrintable(QString::number(rawWider.feeds.value(0).length)));
        }
        // (Its feed looked along as far as twice that: over 20 µm with no
        //  plane, gaps of 100 µm reach 1050 µm, past the 520 of eight
        //  heights and twice its width looked along twice - a long line's
        //  feed would have been taken for one of 520.)
        {
            rf::Stack thin = grounded(11.7, 20e-6);
            thin.layers[0].variant = QStringLiteral("open");
            const double length = 2400;
            const QList<rf::Conductor> wide = {strip(0, 0, length, 50), strip(0, 150, length, 100), strip(0, -200, length, 100)};
            rf::FullWavePort a = edgePort(QPointF(0, 25), QPointF(-1, 0)), b = edgePort(QPointF(length, 25), QPointF(1, 0));
            a.coplanar = b.coplanar = true;
            const rf::FullWave rawWide = rf::fullWaveOf(rf::meshOf(wide, meshing(2, 100), thin, 0), wide, thin, {a, b}, {20e9});
            QVERIFY2(rawWide.ok(), qPrintable(why(rawWide)));
            QVERIFY2(rawWide.feeds.value(0).length >= 1050, qPrintable(QString::number(rawWide.feeds.value(0).length)));
        }

        // Over a ground plane 100 µm down, the strips are eight heights and
        // twice the width, 900 µm, though the gaps would make them 596.
        const rf::Stack plane = grounded(11.7, 100e-6);
        const rf::FullWave rawPlane = rf::fullWaveOf(rf::meshOf(line, how, plane, 0), line, plane, {near, far}, {20e9});
        QVERIFY2(rawPlane.ok(), qPrintable(why(rawPlane)));
        const rf::Calibration overPlane = rf::calibrate(plane, how, 0, rawPlane.feeds.at(0), {20e9});
        QVERIFY2(overPlane.ok(), qPrintable(overPlane.problems.join(" | ")));
        QVERIFY2(std::abs(overPlane.strip - 900) < 1e-6, qPrintable(QString::number(overPlane.strip)));
        QVERIFY(!overPlane.lines.join(QLatin1Char(' ')).contains(QStringLiteral("no ground plane")));
        // With no plane under a thin substrate, by its gaps still: eight of
        // its 20 µm over the bottom of the stack, 260 µm, would be shorter
        // than its field across them reaches.
        rf::Stack thin = grounded(11.7, 20e-6);
        thin.layers[0].variant = QStringLiteral("open");
        const rf::FullWave rawThin = rf::fullWaveOf(rf::meshOf(line, how, thin, 0), line, thin, {near, far}, {20e9});
        QVERIFY2(rawThin.ok(), qPrintable(why(rawThin)));
        const rf::Calibration overThin = rf::calibrate(thin, how, 0, rawThin.feeds.at(0), {20e9});
        QVERIFY2(overThin.ok(), qPrintable(overThin.problems.join(" | ")));
        QVERIFY2(std::abs(overThin.strip - 596) < 1e-6, qPrintable(QString::number(overThin.strip)));
    }

    // Strips too large for a dense solve on the structure's mesh - the
    // recheck's coplanar line at eight cells across, three conductors 3.7
    // mm long, past the build's limit, and not calibrated at all - are cut
    // to a half, then a quarter, and it is said, a dense solve asked; past
    // that, refused with why. The automatic choice holds them compressed
    // past the limit, and solves them whole - as a dense solve of them
    // does. (The limit lowered here, so that strips of a few hundred
    // unknowns meet it.)
    void stripsTooLargeAreCutAndSaid()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(2, 100);
        const auto unknowns = [&](double l) {
            const QList<rf::Conductor> one = {strip(0, 0, l, 100)};
            const rf::FullWave fw = rf::fullWaveOf(rf::meshOf(one, how, stack, 0), one, stack,
                                                   {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(l, 50), QPointF(1, 0))},
                                                   {1e9});
            return fw.runs + fw.cells;
        };
        const int whole = unknowns(2000), half = unknowns(1000), quarter = unknowns(500);
        QVERIFY2(quarter < half && half < whole, qPrintable(QStringLiteral("%1 %2 %3").arg(quarter).arg(half).arg(whole)));
        rf::FullWaveControl limited;
        limited.mostUnknowns = (half + whole) / 2;
        limited.matrix = rf::FullWaveControl::Matrix::Dense;
        const rf::Calibration cut = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {1e9}, 1e-6, &limited);
        QVERIFY2(cut.ok(), qPrintable(cut.problems.join(" | ")));
        QCOMPARE(cut.strip, 500.0);
        QVERIFY2(cut.lines.join(' ').contains(QStringLiteral("Strips of 1000 µm")) && cut.lines.join(' ').contains(QStringLiteral("cut to 500 µm")),
                 qPrintable(cut.lines.join(" | ")));
        limited.mostUnknowns = quarter / 2;
        const rf::Calibration refused = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {1e9}, 1e-6, &limited);
        QVERIFY(!refused.ok());
        QVERIFY2(refused.problems.join(' ').contains(QStringLiteral("dense complex matrix")), qPrintable(refused.problems.join(" | ")));
        // The structure's own length asked for is not cut: its strips are
        // what it asked, or nothing.
        limited.mostUnknowns = (half + whole) / 2;
        QVERIFY(!rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {1e9}, 1e-6, &limited, 1000).ok());
        rf::FullWaveControl automatic;
        automatic.mostUnknowns = (half + whole) / 2;
        const rf::Calibration held = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {1e9}, 1e-6, &automatic);
        rf::FullWaveControl dense;
        dense.matrix = rf::FullWaveControl::Matrix::Dense;
        const rf::Calibration reference = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {1e9}, 1e-6, &dense);
        QVERIFY2(held.ok() && reference.ok(), qPrintable(held.problems.join(" | ") + reference.problems.join(" | ")));
        QCOMPARE(held.strip, 1000.0);
        QCOMPARE(reference.strip, 1000.0);
        QVERIFY2(std::abs(held.impedance.first() / reference.impedance.first() - 1.0) < 1e-6
                     && std::abs(held.gamma.first() / reference.gamma.first() - 1.0) < 1e-6,
                 qPrintable(QStringLiteral("Z %1 %2j / %3 %4j, gamma %5 %6j / %7 %8j")
                                .arg(held.impedance.first().real()).arg(held.impedance.first().imag())
                                .arg(reference.impedance.first().real()).arg(reference.impedance.first().imag())
                                .arg(held.gamma.first().real()).arg(held.gamma.first().imag())
                                .arg(reference.gamma.first().real()).arg(reference.gamma.first().imag())));
    }

    // What strips cannot copy of a coplanar feed is said and not calibrated:
    // one via of a row near the port, whose period nothing tells; rows
    // staggered by other than half a period, which no strip has alike at
    // both ends; a via on the signal itself, which is no line.
    void whatACoplanarFeedsStripsCannotCopyIsSaid()
    {
        const rf::Stack stack = withVias(grounded(9.8, 100e-6));
        const rf::MeshSettings how = meshing(2, 100);
        rf::FullWavePort near = edgePort(QPointF(0, 0), QPointF(-1, 0)), far = edgePort(QPointF(1000, 0), QPointF(1, 0));
        near.coplanar = far.coplanar = true;
        const auto feedOf = [&](const QList<rf::Conductor>& line) {
            const rf::FullWave fw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack, {near, far}, {1e9});
            return fw.ok() ? fw.feeds.value(0) : rf::Feed();
        };
        const rf::Feed lone = feedOf(groundedCpw(1000, {500}));
        QVERIFY2(lone.unlike.contains(QStringLiteral("only one via of a row")), qPrintable(lone.unlike));
        QList<rf::Conductor> staggered = groundedCpw(1000, {});
        for (double x = 25; x < 1000; x += 150) staggered << via(x, 150);
        for (double x = 75; x < 1000; x += 150) staggered << via(x, -200);
        const rf::Feed third = feedOf(staggered);
        QVERIFY2(third.unlike.contains(QStringLiteral("staggered")), qPrintable(third.unlike));
        QList<rf::Conductor> shorted = groundedCpw(1000, {25, 175, 325});
        shorted << via(400, -25);
        const rf::Feed onSignal = feedOf(shorted);
        QVERIFY2(onSignal.unlike.contains(QStringLiteral("own conductor")), qPrintable(onSignal.unlike));
        // Calibrated, each is refused with its reason.
        const rf::Calibration refused = rf::calibrate(stack, how, 0, third, {1e9});
        QVERIFY(!refused.ok());
        QVERIFY2(refused.problems.join(' ').contains(QStringLiteral("staggered")), qPrintable(refused.problems.join(' ')));
        // Rows staggered by half a period are a feed strips can have.
        QList<rf::Conductor> half = groundedCpw(1000, {});
        for (double x = 25; x < 1000; x += 150) half << via(x, 150);
        for (double x = 100; x < 1000; x += 150) half << via(x, -200);
        const rf::Feed halfway = feedOf(half);
        QVERIFY2(halfway.unlike.isEmpty() && halfway.vias.size() == 2, qPrintable(halfway.unlike));
    }

    // What cannot be calibrated is said, not answered: a feed of no width, a
    // metal that is not over the ground, no frequency; a de-embedding asked
    // at a frequency its calibration was not solved at.
    // A third strip checks the other two:
    // on 100 µm of alumina they are one line between two ends alike over
    // the sweep, and only the strips asked are solved. On 254 µm the strips
    // of eight heights stop agreeing at 26 GHz - their ends reach one another
    // past the line through the surface wave - and shorter strips, solved
    // beside them, agree further; each frequency is taken from the longest
    // that agree, said, and a length given is solved as given. (They stopped
    // at 12 GHz while the ports' paths up from the ground had no field - G9
    // of the phase E check, addPortPaths().)
    void aThirdStripSaysWhereTheStripsAreOneLine()
    {
        const bool slow = slowBuild();
        const rf::Calibration thin = rf::calibrate(grounded(9.8, 100e-6), meshing(slow ? 3 : 4, slow ? 100 : 50), 0,
                                                   QStringLiteral("M1"), 100, {2e9, 10e9, 20e9});
        QVERIFY2(thin.ok(), qPrintable(thin.problems.join(" | ")));
        qWarning() << "thin: residuals" << thin.residual << "agreed to" << thin.agreedTo;
        QCOMPARE(thin.third, 1000 * 1.6180339887498949);
        QCOMPARE(thin.tried.size(), 1);
        QCOMPARE(thin.tried.first(), 1000.0);
        QCOMPARE(thin.residual.size(), 3);
        // (Never nought: the third is a strip of its own, which the line the
        //  other two read fits only as far as they are one line.)
        for (const double r : thin.residual) QVERIFY2(r > 1e-7 && r < 3e-3, qPrintable(QString::number(r)));
        QCOMPARE(thin.agreedTo, 20e9);
        QVERIFY2(thin.lines.join(' ').contains(QStringLiteral("The three agree on one line")), qPrintable(thin.lines.join(" | ")));
        QVERIFY2(!thin.lines.join(' ').contains(QStringLiteral("neither to be trusted")), qPrintable(thin.lines.join(" | ")));

        const rf::Stack thick = grounded(9.8, 254e-6);
        const rf::MeshSettings how = meshing(3, slow ? 200 : 100);
        const QList<double> fs = slow ? QList<double>{6e9, 26e9} : QList<double>{6e9, 12e9, 20e9, 26e9};
        const rf::Calibration chosen = rf::calibrate(thick, how, 0, QStringLiteral("M1"), 250, fs);
        const rf::Calibration fixed = rf::calibrate(thick, how, 0, QStringLiteral("M1"), 250, fs, 1e-6, nullptr, 8 * 254 + 2 * 250);
        QVERIFY2(chosen.ok() && fixed.ok(), qPrintable(chosen.problems.join(" | ") + fixed.problems.join(" | ")));
        qWarning() << "thick: chosen" << chosen.residual << chosen.tried << chosen.stripAt << "agreed to" << chosen.agreedTo;
        qWarning() << "thick: fixed " << fixed.residual << fixed.tried << "agreed to" << fixed.agreedTo;
        QCOMPARE(fixed.tried.size(), 1);
        QCOMPARE(fixed.tried.first(), 2532.0);
        QVERIFY2(fixed.residual.last() > rf::kStripsAgree, "eight heights' strips do not agree at the top");
        // The line and the discontinuity they read there said not to be
        // trusted, where they are given.
        QVERIFY2(fixed.lines.join(' ').contains(QStringLiteral("at the port - neither to be trusted: the strips do not agree on one "
                                                               "line there.")),
                 qPrintable(fixed.lines.join(" | ")));
        QCOMPARE(chosen.lines.join(' ').contains(QStringLiteral("neither to be trusted")), chosen.residual.last() > rf::kStripsAgree);
        QVERIFY2(chosen.tried.size() > 1 && chosen.tried.at(1) < chosen.tried.at(0), "shorter strips solved beside them");
        QVERIFY2(chosen.residual.last() < 0.5 * fixed.residual.last(), "and they agree the better there");
        QVERIFY2(chosen.agreedTo >= fixed.agreedTo, "as far up at least");
        QVERIFY2(fixed.residual.first() > 1e-6, qPrintable(QString::number(fixed.residual.first())));
        // Where the longest agree they are taken, whatever shorter ones say.
        for (int k = 0; k < fs.size(); ++k)
            if (fixed.residual.at(k) <= rf::kStripsAgree) {
                QCOMPARE(chosen.residual.at(k), fixed.residual.at(k));
                QCOMPARE(chosen.stripAt.at(k), 2532.0);
            }
        QVERIFY2(chosen.lines.join(' ').contains(QStringLiteral("shorter ones")), qPrintable(chosen.lines.join(" | ")));
        // A length given is solved as given, whatever its strips say.
        const rf::Calibration given = rf::calibrate(thick, how, 0, QStringLiteral("M1"), 250, {20e9}, 1e-6, nullptr, 800);
        QVERIFY2(given.ok(), qPrintable(given.problems.join(" | ")));
        QCOMPARE(given.tried.size(), 1);
        QCOMPARE(given.tried.first(), 800.0);
        QCOMPARE(given.strip, 800.0);
    }

    // Where one set of strips takes over from another the two are blended
    // (a spiral's S21 stepped by 0.1 dB at 95-96 GHz
    // where shorter strips took over).
    void stripsTakingOverAreBlended()
    {
        const rf::Stack thick = grounded(9.8, 254e-6);
        const rf::MeshSettings how = meshing(3, 100);
        QList<double> fs;
        for (double f = 16e9; f <= 28e9 + 1; f += 0.5e9) fs << f;
        const rf::Calibration c = rf::calibrate(thick, how, 0, QStringLiteral("M1"), 250, fs);
        QVERIFY2(c.ok(), qPrintable(c.problems.join(" | ")));
        // (The 2532 µm strips to 25 GHz, the 1266 µm ones from 25.5.)
        const int at = int(fs.indexOf(25.5e9));
        QVERIFY2(at > 0 && c.stripAt.at(at - 1) > c.stripAt.at(at), qPrintable(QStringLiteral("%1").arg(at)));
        QVERIFY2(c.lines.join(' ').contains(QStringLiteral("blended over 3 % of the frequency either side - 4 frequency(ies)")),
                 qPrintable(c.lines.join(" | ")));
        // Each alone, unblended: their discontinuity steps between the two;
        // in the sweep, blended, by some half of that a step (a third of the
        // jump each over three steps, the two sets' own slopes beside it:
        // 0.185 against 0.353).
        const rf::Calibration below = rf::calibrate(thick, how, 0, QStringLiteral("M1"), 250, {25e9});
        const rf::Calibration above = rf::calibrate(thick, how, 0, QStringLiteral("M1"), 250, {25.5e9});
        QVERIFY(below.ok() && above.ok() && below.stripAt.first() > above.stripAt.first());
        const auto step = [](const std::array<std::complex<double>, 4>& a, const std::array<std::complex<double>, 4>& b) {
            double d = 0;
            for (int m = 0; m < 4; ++m) d = std::max(d, std::abs(a[m] - b[m]));
            return d;
        };
        const double raw = step(below.discontinuity.first(), above.discontinuity.first());
        double blended = 0;
        for (int k = at - 2; k <= at + 2; ++k) blended = std::max(blended, step(c.discontinuity.at(k - 1), c.discontinuity.at(k)));
        QVERIFY2(blended < 0.6 * raw, qPrintable(QStringLiteral("blended steps %1 at most, against %2 taken whole").arg(blended).arg(raw)));
    }

    // Where the shorter strip is a whole number of half waves long its line
    // is all but the identity, and gave the line's impedance poorly - 124
    // Ohm among 145s on the phase E check's feed at 26 GHz. The third strip
    // is not, and its impedance is taken there: strips of 3 mm on 100 µm of
    // alumina, a half wave at 19.5 GHz, read the line's impedance there as
    // either side of it.
    void aHalfWaveTakesItsImpedanceFromTheThird()
    {
        const bool slow = slowBuild();
        const QList<double> fs = {18.5e9, 19.47e9, 20.5e9};
        const rf::Calibration cal = rf::calibrate(grounded(9.8, 100e-6), meshing(slow ? 2 : 3, slow ? 100 : 50), 0,
                                                  QStringLiteral("M1"), 100, fs, 1e-6, nullptr, 3000);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        for (int k = 0; k < fs.size(); ++k)
            qWarning().noquote() << QStringLiteral("%1 GHz: %2 Ohm, %3 half waves, residual %4")
                                        .arg(fs.at(k) / 1e9).arg(std::abs(cal.impedance.at(k)), 0, 'f', 3)
                                        .arg(cal.gamma.at(k).imag() * cal.length * 1e-6 / M_PI, 0, 'f', 3).arg(cal.residual.at(k), 0, 'e', 2);
        const double turns = cal.gamma.at(1).imag() * cal.length * 1e-6 / M_PI;
        QVERIFY2(std::abs(turns - 1) < 0.05, qPrintable(QString::number(turns)));
        const double either = 0.5 * (std::abs(cal.impedance.at(0)) + std::abs(cal.impedance.at(2)));
        QVERIFY2(std::abs(std::abs(cal.impedance.at(1)) / either - 1) < 1e-2,
                 qPrintable(QStringLiteral("%1 Ohm at the half wave, %2 either side").arg(std::abs(cal.impedance.at(1))).arg(either)));
        QVERIFY2(cal.lines.join(' ').contains(QStringLiteral("the third strip's is taken there")), qPrintable(cal.lines.join(" | ")));
    }

    // A structure's own feed must run straight as far as its port's own field
    // reaches - four heights over the ground and its width - for the port
    // there to be what its strips find: the phase E check's MOM capacitor,
    // its feeds 50 µm long over a ground 305 µm down, came out de-embedded
    // giving back 16 times what it was given. A feed of 50 µm into a pad on
    // 100 µm of alumina is said not to be trusted; one of 600 µm is not.
    // Ports whose feeds are short alike - kind, feed and reach - said once,
    // naming each of them; any that differs in one said apart.
    void shortFeedsAreSaidOnceOfThePortsAlike()
    {
        rf::FullWave w;
        w.portNames = QStringList{QStringLiteral("P1"), QStringLiteral("P2"), QStringLiteral("P3"), QStringLiteral("P4")};
        rf::PortDeembedding d;
        d.done = d.calibrated = true;
        d.feedLength = 200;
        d.reach = 298;
        w.deembedding = {d, d, d, d};
        const QList<bool> coplanar = {true, true, true, true};
        // (Four alike: every name, not the first and the last.)
        QCOMPARE(rf::shortFeedNotes(w).size(), 1);
        QVERIFY2(rf::shortFeedNotes(w).first().startsWith(QStringLiteral("P1, P2, P3 and P4 de-embedded on feeds of 200 µm each")),
                 qPrintable(rf::shortFeedNotes(w).join(" | ")));
        QStringList said = rf::shortFeedWarnings(w, coplanar);
        QVERIFY2(said.size() == 1 && said.first().startsWith(QStringLiteral("P1's, P2's, P3's and P4's feeds each run straight for 200 µm")),
                 qPrintable(said.join(" | ")));
        // (Of two kinds, alike in feed and reach: each kind in its own
        //  words, not one group said as the first's.)
        said = rf::shortFeedWarnings(w, {true, false, true, false});
        QVERIFY2(said.size() == 2 && said.at(0).startsWith(QStringLiteral("P1's and P3's feeds each run straight for"))
                     && said.at(1).startsWith(QStringLiteral("P2's and P4's feeds are each as wide as their faces")),
                 qPrintable(said.join(" | ")));
        // (Alike in feed, its reach not: said with its own reach.)
        {
            rf::FullWave reaches = w;
            reaches.deembedding[1].reach = 450;
            said = rf::shortFeedWarnings(reaches, coplanar);
            QVERIFY2(said.size() == 2 && said.at(0).startsWith(QStringLiteral("P1's, P3's and P4's feeds"))
                         && said.at(0).contains(QStringLiteral("of the some 298 µm"))
                         && said.at(1).startsWith(QStringLiteral("P2's feed runs straight for 200 µm"))
                         && said.at(1).contains(QStringLiteral("of the some 450 µm")),
                     qPrintable(said.join(" | ")));
            const QStringList notes = rf::shortFeedNotes(reaches);
            QVERIFY2(notes.size() == 2 && notes.at(0).startsWith(QStringLiteral("P1, P3 and P4 de-embedded"))
                         && notes.at(1).startsWith(QStringLiteral("P2 de-embedded on a feed of 200 µm, short of the some 450 µm")),
                     qPrintable(notes.join(" | ")));
        }
        // (P1 and P4 alike with P2 and P3 between them, each of those its
        //  own: three, the first's group first.)
        {
            rf::FullWave apart = w;
            apart.deembedding[1].reach = 450;
            apart.deembedding[2].feedLength = 100;
            const QStringList notes = rf::shortFeedNotes(apart);
            QVERIFY2(notes.size() == 3 && notes.at(0).startsWith(QStringLiteral("P1 and P4 de-embedded"))
                         && notes.at(1).startsWith(QStringLiteral("P2 ")) && notes.at(2).startsWith(QStringLiteral("P3 de-embedded on a feed of 100 µm")),
                     qPrintable(notes.join(" | ")));
        }
        // (Feeds printed alike are alike.)
        {
            rf::FullWave near = w;
            near.deembedding[0].feedLength = 200.04;
            near.deembedding[1].feedLength = 199.96;
            QCOMPARE(rf::shortFeedNotes(near).size(), 1);
        }
        // (None short: a feed as long as its reach, one not looked at, a
        //  reach of nought, a port not calibrated, one not de-embedded.)
        for (int k = 0; k < 5; ++k) {
            rf::FullWave none;
            none.portNames = QStringList{QStringLiteral("P1")};
            none.deembedding = {d};
            rf::PortDeembedding& one = none.deembedding[0];
            if (k == 0) one.feedLength = one.reach;
            if (k == 1) one.feedLength = -1;
            if (k == 2) one.reach = 0;
            if (k == 3) one.calibrated = false;
            if (k == 4) one.done = false;
            QVERIFY2(rf::shortFeedNotes(none).isEmpty() && rf::shortFeedWarnings(none, {true}).isEmpty(), qPrintable(QString::number(k)));
        }
    }

    void aFeedShorterThanItsPortsFieldIsSaid()
    {
        const bool slow = slowBuild();
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(slow ? 2 : 3, slow ? 100 : 50);
        const QList<double> fs = {5e9};
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, fs);
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QCOMPARE(cal.reach, 500.0);
        // (Laid out in millimetres, the same strips: its unit kept, and the
        //  loss's uncertainty, over its line in metres, the same.)
        {
            const rf::Calibration mm = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 0.1, fs, 1e-3);
            QVERIFY2(mm.ok(), qPrintable(mm.problems.join(" | ")));
            QCOMPARE(cal.unit, 1e-6);
            QCOMPARE(mm.unit, 1e-3);
            QVERIFY2(std::abs(mm.strip * 1e3 / cal.strip - 1) < 1e-9, qPrintable(QString::number(mm.strip)));
            const auto within = [](const rf::Calibration& c) {
                const QRegularExpressionMatch m = QRegularExpression(QStringLiteral("within some ([-0-9.e+]+)")).match(c.lines.join(' '));
                return m.hasMatch() ? m.captured(1).toDouble() : -1.0;
            };
            QVERIFY2(within(cal) > 0 && std::abs(within(mm) / within(cal) - 1) < 0.05,
                     qPrintable(QStringLiteral("%1 dB/m in mm, %2 in µm").arg(within(mm)).arg(within(cal))));
        }
        for (const double feed : {50.0, 600.0}) {
            QPolygonF outline;   // (the feed 100 µm wide, then a pad 500 µm square)
            outline << QPointF(0, 0) << QPointF(feed, 0) << QPointF(feed, -200) << QPointF(feed + 500, -200)
                    << QPointF(feed + 500, 300) << QPointF(feed, 300) << QPointF(feed, 100) << QPointF(0, 100);
            rf::Conductor pad;
            pad.layer = QStringLiteral("M1");
            pad.outline = outline;
            const rf::FullWave raw = rf::fullWaveOf(rf::meshOf({pad}, how, stack, 0), {pad}, stack,
                                                    {edgePort(QPointF(0, 50), QPointF(-1, 0))}, fs);
            QVERIFY2(raw.ok(), qPrintable(why(raw)));
            qWarning() << "a feed of" << feed << "um: measured" << raw.feeds.value(0).length;
            QVERIFY2(std::abs(raw.feeds.value(0).length - feed) <= 25, qPrintable(QString::number(raw.feeds.value(0).length)));
            const rf::FullWave d = rf::deembedded(raw, {{&cal, 0}});
            QVERIFY2(d.ok(), qPrintable(why(d)));
            QCOMPARE(d.deembedding.value(0).reach, 500.0);
            const bool said = d.warnings.join(' ').contains(QStringLiteral("feed is as wide as its face and alone for"));
            QVERIFY2(said == (feed < 500), qPrintable(d.warnings.join(" | ")));
            // (Said by how short it is against the reach, not as "not to be
            //  trusted at any frequency".)
            if (said)
                QVERIFY2(d.warnings.join(' ').contains(QStringLiteral("%1 % of the some 500 µm").arg(int(std::round(100 * d.deembedding.value(0).feedLength / 500))))
                             && !d.warnings.join(' ').contains(QStringLiteral("at any frequency")),
                         qPrintable(d.warnings.join(" | ")));
        }
        // A straight line's feed is as long as was looked: no warning.
        const QList<rf::Conductor> line = {strip(0, 0, 3000, 100)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(3000, 50), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        QVERIFY2(raw.feeds.value(0).length >= 500 && raw.feeds.value(1).length >= 500,
                 qPrintable(QStringLiteral("%1, %2").arg(raw.feeds.value(0).length).arg(raw.feeds.value(1).length)));
    }

    // A de-embedding that gives back where the structure as solved does not
    // is said to be the de-embedding's: a line taken out through a
    // discontinuity that loses, which it does not.
    void aDeembeddingThatGivesBackIsSaid()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(2, 100);
        const QList<double> fs = {5e9};
        const QList<rf::Conductor> line = {strip(0, 0, 2000, 100)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(2000, 50), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok() && raw.gain <= 1e-9, qPrintable(why(raw)));
        rf::Calibration lossy;
        lossy.metal = QStringLiteral("M1");
        lossy.width = 100;
        lossy.frequencies = fs;
        lossy.discontinuity = {{Complex(1, 0), Complex(20, 0), Complex(0, 0), Complex(1, 0)}};   // (20 Ohm in series)
        lossy.gamma = {Complex(0, 200)};
        lossy.impedance = {Complex(50, 0)};
        lossy.residual = {0};
        lossy.agreedTo = 5e9;
        const rf::FullWave d = rf::deembedded(raw, {{&lossy, 0}, {&lossy, 0}});
        QVERIFY2(d.ok(), qPrintable(why(d)));
        QVERIFY2(d.gain > 0.1 && d.gainAt == 5e9, qPrintable(QString::number(d.gain)));
        QVERIFY2(d.warnings.join(' ').contains(QStringLiteral("that is the de-embedding's")), qPrintable(d.warnings.join(" | ")));
        QVERIFY2(d.lines.join(' ').contains(QStringLiteral("that is the de-embedding's")), "said among the lines too");
        // The structure's own loss taken out is no gain: nothing said.
        lossy.discontinuity = {{Complex(1, 0), Complex(0, 0), Complex(0, 0), Complex(1, 0)}};
        const rf::FullWave plain = rf::deembedded(raw, {{&lossy, 0}, {&lossy, 0}});
        QVERIFY2(!plain.warnings.join(' ').contains(QStringLiteral("de-embedding's")), qPrintable(plain.warnings.join(" | ")));
    }

    // What a port's de-embedding gives at the top of the sweep - its feed's
    // line and its own discontinuity - is said not to be trusted where its
    // strips do not agree on one line there, from where they first do not
    // (the port's line, 166 Ω, eps_eff 5.36 and 2374 dB/m at 100 GHz, was
    // printed as if valid); not where they agree at the top though not below it -
    // the warning says where -, nor where they agree throughout.
    void whatItsStripsDoNotAgreeOnAtTheTopIsNotToBeTrusted()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<double> fs = {5e9, 10e9};
        const QList<rf::Conductor> line = {strip(0, 0, 2000, 100)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, meshing(2, 100), stack, 0), line, stack,
                                                {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(2000, 50), QPointF(1, 0))}, fs);
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        rf::Calibration cal;
        cal.metal = QStringLiteral("M1");
        cal.width = 100;
        cal.frequencies = fs;
        const std::array<Complex, 4> through{Complex(1, 0), Complex(0, 0), Complex(0, 0), Complex(1, 0)};
        cal.discontinuity = {through, through};
        cal.gamma = {Complex(0, 200), Complex(0, 400)};
        cal.impedance = {Complex(50, 0), Complex(50, 0)};
        // Not one line from 5 GHz, nor at the top: the first port's plane
        // moved along its feed's line, the second's at its face.
        cal.residual = {0.02, 0.05};
        rf::FullWave d = rf::deembedded(raw, {{&cal, 50e-6}, {&cal, 0}});
        QVERIFY2(d.ok(), qPrintable(why(d)));
        QVERIFY(!d.deembedding.value(0).topAgrees && !d.deembedding.value(1).topAgrees);
        QCOMPARE(d.deembedding.value(0).offFrom, 5e9);
        const QString lines = d.lines.join(QStringLiteral(" | "));
        QVERIFY2(lines.contains(QStringLiteral("along a line of 50 Ohm, eps_eff 3.643 - its own discontinuity and the line not to be "
                                               "trusted at 10 GHz: its strips do not agree on one line from 5 GHz.")),
                 qPrintable(lines));
        QVERIFY2(lines.contains(QStringLiteral("its reference plane at its face - its own discontinuity not to be trusted at 10 GHz")),
                 qPrintable(lines));
        QVERIFY2(d.warnings.join(' ').contains(QStringLiteral("do not agree on one line from 5 GHz")), qPrintable(d.warnings.join(" | ")));
        // One line at the top, though not below it: the values there stand,
        // and where they do not agree is warned of all the same.
        cal.residual = {0.02, 0.001};
        d = rf::deembedded(raw, {{&cal, 50e-6}, {&cal, 0}});
        QVERIFY(d.deembedding.value(0).topAgrees);
        QCOMPARE(d.deembedding.value(0).offFrom, 5e9);
        QVERIFY2(!d.lines.join(' ').contains(QStringLiteral("not to be trusted at 10 GHz")), qPrintable(d.lines.join(" | ")));
        QVERIFY2(d.warnings.join(' ').contains(QStringLiteral("do not agree on one line from 5 GHz")), qPrintable(d.warnings.join(" | ")));
        // One line throughout: nothing said.
        cal.residual = {0.001, 0.001};
        d = rf::deembedded(raw, {{&cal, 50e-6}, {&cal, 0}});
        QVERIFY(d.deembedding.value(0).topAgrees);
        QCOMPARE(d.deembedding.value(0).offFrom, 0.0);
        QVERIFY2(!d.lines.join(' ').contains(QStringLiteral("not to be trusted")) && d.warnings.isEmpty(), qPrintable(d.lines.join(" | ")));
    }

    void whatCannotBeCalibratedIsSaid()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const rf::MeshSettings how = meshing(4, 50);
        const rf::Calibration narrow = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 0, {1e9});
        QVERIFY(!narrow.ok());
        QVERIFY2(narrow.problems.join(' ').contains(QStringLiteral("no width")), qPrintable(narrow.problems.join(' ')));
        const rf::Calibration nowhere = rf::calibrate(stack, how, 0, QStringLiteral("M9"), 100, {1e9});
        QVERIFY(!nowhere.ok());
        QVERIFY2(nowhere.problems.join(' ').contains(QStringLiteral("no metal over the ground")), qPrintable(nowhere.problems.join(' ')));
        QVERIFY(!rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {}).ok());
        const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {1e9});
        QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
        QCOMPARE(cal.indexOf(1e9), 0);
        QCOMPARE(cal.indexOf(2e9), -1);
        const QList<rf::Conductor> line = {strip(0, 0, 1500, 100)};
        const rf::FullWave raw = rf::fullWaveOf(rf::meshOf(line, how, stack, 0), line, stack,
                                                {edgePort(QPointF(0, 50), QPointF(-1, 0)), edgePort(QPointF(1500, 50), QPointF(1, 0))},
                                                {1e9, 2e9});
        QVERIFY2(raw.ok(), qPrintable(why(raw)));
        const rf::FullWave d = rf::deembedded(raw, {{&cal, 0}, {}});
        QVERIFY(!d.ok());
        QVERIFY2(d.problems.join(' ').contains(QStringLiteral("was not solved at 2 GHz")), qPrintable(d.problems.join(' ')));
    }
};

QTEST_MAIN(TestRf25Deembed)
#include "test_rf25_deembed.moc"
