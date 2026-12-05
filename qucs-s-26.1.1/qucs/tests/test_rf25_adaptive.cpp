/*
 * test_rf25_adaptive.cpp - RF 2.5D's adaptive frequency sweep and the
 * convergence check's verdicts (rf25/rf25_adaptive.h), on answers known in
 * closed form: a resonator's two-port and a lossy line's, solved by a
 * stand-in for the full-wave solve that counts what it is asked for.
 */
#include <QtTest>

#include "rf25/rf25_adaptive.h"

#include <Eigen/Dense>

#include <cmath>
#include <limits>

namespace rf = qucs_s::rf25;

using cd = std::complex<double>;

namespace {

QList<double> sweepOf(double from, double to, int n)
{
    QList<double> f;
    for (int k = 0; k < n; ++k) f << from + (to - from) * k / (n - 1);
    return f;
}

// A series resonator between two ports, each port shunted by a capacitor:
// its Z at f (Hz). Q about 25 at 20 GHz.
QList<QList<cd>> resonatorZ(double f)
{
    const double w = 2 * M_PI * f;
    const cd ys = 1.0 / (cd(5, 0) + cd(0, w * 1e-9) + 1.0 / cd(0, w * 63e-15));
    const cd yp(0, w * 20e-15);
    Eigen::Matrix2cd y;
    y << ys + yp, -ys, -ys, ys + yp;
    const Eigen::Matrix2cd z = y.inverse();
    return {{z(0, 0), z(0, 1)}, {z(1, 0), z(1, 1)}};
}

// A lossy line 30 mm long, eps_eff 4, its loss rising as the root of f: no
// rational function of low degree, a resonance every 2.5 GHz.
QList<QList<cd>> lineZ(double f)
{
    const double c0 = 299792458.0, len = 0.03;
    const cd gamma(0.5 * std::sqrt(f / 1e9), 2 * M_PI * f * 2 / c0);
    const cd zc(50, 0);
    const cd z11 = zc / std::tanh(gamma * len), z12 = zc / std::sinh(gamma * len);
    return {{z11, z12}, {z12, z11}};
}

// What a solve's currents are, made of its Z: linear in it, so that they
// have its poles, as a structure's currents have its ports' Z's.
QList<QList<cd>> currentsOf(const QList<QList<cd>>& z)
{
    return {{z[0][0], z[1][0], z[0][0] + cd(0, 1) * z[1][0]}, {z[0][1], z[1][1], 2.0 * z[1][1]}};
}

// A stand-in for fullWaveOf: \a zOf at each frequency asked, in that order
// - at 0 Hz, as fullWaveOf() has a thru there, Z infinite and S through.
struct Solver {
    std::function<QList<QList<cd>>(double)> zOf;
    int asked = 0, rounds = 0;
    int failOn = -1;   // the round that fails (from 1), or none
    rf::FullWave operator()(const QList<double>& f)
    {
        ++rounds;
        asked += int(f.size());
        rf::FullWave w;
        w.portNames = {QStringLiteral("P1"), QStringLiteral("P2")};
        w.references = {50, 50};
        w.runs = 3;
        w.cells = 4;
        w.lines << QStringLiteral("solved %1").arg(f.size());
        if (rounds == failOn) {
            w.problems << QStringLiteral("It failed.");
            return w;
        }
        for (const double x : f) {
            if (!(x > 0)) {
                const double open = std::numeric_limits<double>::infinity();
                w.frequencies << x;
                w.z << QList<QList<cd>>{{open, open}, {open, open}};
                w.s << QList<QList<cd>>{{0, 1}, {1, 0}};
                w.currents << QList<QList<cd>>{{1, 1, 1}, {-1, -1, -1}};
                w.lines << QStringLiteral("At 0 Hz (DC) solved as the metals' resistance alone.");
                continue;
            }
            const QList<QList<cd>> z = zOf(x);
            w.frequencies << x;
            w.z << z;
            w.s << rf::scatteringOf(z, w.references);
            w.currents << currentsOf(z);
        }
        return w;
    }
};

double largest(const QList<QList<cd>>& a, const QList<QList<cd>>& b)
{
    double d = 0;
    for (int r = 0; r < a.size(); ++r)
        for (int c = 0; c < a[r].size(); ++c) d = std::max(d, std::abs(a[r][c] - b[r][c]));
    return d;
}

} // namespace

class TestRf25Adaptive : public QObject
{
    Q_OBJECT

private slots:
    void aRationalFunctionIsFoundAgain();
    void anAdaptiveSweepSolvesFewAndReadsTheRest();
    void aLineOfManyResonancesIsReadWithinTheTolerance();
    void theCurrentsAreCarriedByTheFit();
    void aShortSweepIsSolvedWhole();
    void theEndsOfTheBandAreChecked();
    void theLowEndIsCheckedByOctaves();
    void aStoppedOrFailedSweepSaysSo();
    void aCalibrationIsReadBetweenItsFrequencies();
    void reciprocityAndPassivityAreTakenOverEveryFrequency();
    void aSweepFromNoughtSolvesItAlone();
    void aValueConvergingIsExtrapolated();
    void theModelsOwnMeshIsSaidAgainstTheLimit();
    void aValueNotConvergingIsSaid();
    void aMeshIsRefinedAsAWhole();
};

void TestRf25Adaptive::aRationalFunctionIsFoundAgain()
{
    // Thirty samples of the resonator's Z: its terms are a rational function
    // of low degree, found again to rounding between the samples.
    QList<double> f = sweepOf(1e9, 40e9, 30);
    QList<QList<cd>> v;
    for (const double x : f) {
        const QList<QList<cd>> z = resonatorZ(x);
        v << QList<cd>{z[0][0], z[0][1], z[1][0], z[1][1]};
    }
    const rf::Rational fit = rf::fitRational(f, v);
    QVERIFY(fit.ok());
    QVERIFY2(fit.support.size() <= 8, qPrintable(QString::number(fit.support.size())));
    double worst = 0;
    for (const double x : sweepOf(1.1e9, 39.9e9, 97)) {
        const QList<cd> r = rf::rationalAt(fit, v, x);
        const QList<QList<cd>> z = resonatorZ(x);
        const QList<cd> want{z[0][0], z[0][1], z[1][0], z[1][1]};
        for (int q = 0; q < 4; ++q) worst = std::max(worst, std::abs(r[q] - want[q]) / std::abs(want[q]));
    }
    QVERIFY2(worst < 1e-6, qPrintable(QString::number(worst)));
    // At a support frequency, the sample itself.
    const QList<cd> c = fit.coefficients(fit.at.first());
    QCOMPARE(c.at(0), cd(1, 0));
}

void TestRf25Adaptive::anAdaptiveSweepSolvesFewAndReadsTheRest()
{
    Solver solver{resonatorZ};
    const QList<double> sweep = sweepOf(1e9, 40e9, 201);
    const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
    QVERIFY(a.wave.ok());
    QVERIFY(a.converged);
    QVERIFY(!a.whole);
    QVERIFY2(a.solved.size() <= 20, qPrintable(QString::number(a.solved.size())));
    QCOMPARE(solver.asked, int(a.solved.size()));
    QCOMPARE(solver.rounds, a.rounds);
    // The ends are solved; the answer has every frequency of the sweep, and
    // says which were solved.
    QCOMPARE(a.solved.first(), sweep.first());
    QCOMPARE(a.solved.last(), sweep.last());
    QCOMPARE(a.wave.frequencies, sweep);
    QCOMPARE(a.wave.solvedFrequencies, a.solved);
    QCOMPARE(a.wave.z.size(), sweep.size());
    QCOMPARE(a.wave.s.size(), sweep.size());
    double worst = 0;
    for (int k = 0; k < sweep.size(); ++k)
        worst = std::max(worst, largest(a.wave.s[k], rf::scatteringOf(resonatorZ(sweep[k]), {50, 50})));
    QVERIFY2(worst <= 2e-3, qPrintable(QString::number(worst)));
    QVERIFY(a.error <= 2e-3);
    qInfo("The resonator: %d of 201 solved in %d rounds, S within %.2g everywhere", int(a.solved.size()), a.rounds, worst);
    QVERIFY2(a.wave.lines.first().startsWith(QStringLiteral("Adding points where the answer changes: %1 of the study's 201 frequencies solved").arg(a.solved.size())),
             qPrintable(a.wave.lines.first()));
    // (Then the ends' checks, where a gap there was wide - D4 - or the first
    //  spanned an octave, and where it solved.)
    int solvedAt = -1;
    for (int k = 1; k <= 3 && k < a.wave.lines.size(); ++k)
        if (a.wave.lines.at(k).startsWith(QStringLiteral("Solved at 1, "))) solvedAt = k;
    QVERIFY2(solvedAt > 0, qPrintable(a.wave.lines.join(" | ")));
    // The solve's own lines after it.
    QVERIFY(a.wave.lines.contains(QStringLiteral("solved 5")));
}

void TestRf25Adaptive::aLineOfManyResonancesIsReadWithinTheTolerance()
{
    // Sixteen resonances over the sweep: more points, still under half of
    // it, and every frequency within a little of the tolerance.
    Solver solver{lineZ};
    const QList<double> sweep = sweepOf(0.5e9, 40e9, 301);
    rf::AdaptiveSettings how;
    how.tolerance = 1e-3;
    const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver), how);
    QVERIFY(a.wave.ok());
    QVERIFY(a.converged);
    QVERIFY2(a.solved.size() < 150, qPrintable(QString::number(a.solved.size())));
    double worst = 0;
    for (int k = 0; k < sweep.size(); ++k)
        worst = std::max(worst, largest(a.wave.s[k], rf::scatteringOf(lineZ(sweep[k]), {50, 50})));
    QVERIFY2(worst <= 3e-3, qPrintable(QString::number(worst)));
    qInfo("The line: %d of 301 solved in %d rounds, S within %.2g everywhere", int(a.solved.size()), a.rounds, worst);
    // At most four a round, and no two in one gap.
    QVERIFY(a.rounds >= 3);
    QVERIFY(a.solved.size() <= 9 + 4 * (a.rounds - 2));
}

void TestRf25Adaptive::theCurrentsAreCarriedByTheFit()
{
    Solver solver{resonatorZ};
    const QList<double> sweep = sweepOf(1e9, 40e9, 101);
    const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
    QCOMPARE(a.wave.currents.size(), sweep.size());
    double worst = 0;
    for (int k = 0; k < sweep.size(); ++k) {
        const QList<QList<cd>> want = currentsOf(resonatorZ(sweep[k]));
        QCOMPARE(a.wave.currents[k].size(), 2);
        for (int p = 0; p < 2; ++p) {
            QCOMPARE(a.wave.currents[k][p].size(), 3);
            for (int r = 0; r < 3; ++r)
                worst = std::max(worst, std::abs(a.wave.currents[k][p][r] - want[p][r]) / std::abs(want[p][r]));
        }
    }
    QVERIFY2(worst < 1e-4, qPrintable(QString::number(worst)));
}

// The ends of the band (a spiral's last gap, 87 to
// 100 GHz, the widest, missed by three times the tolerance at 99 GHz, the
// test met in the middle): a lossy line 8 mm long, its loss as the root of
// f - read with the sweep stopping where the middle met it, 0.011 off at
// 37.5 GHz, 5.5 times the tolerance; a gap at either end wider than the
// median gap has its middle solved and held to the fit before the sweep
// stops, and it is read within the tolerance.
void TestRf25Adaptive::theEndsOfTheBandAreChecked()
{
    const auto zOf = [](double f) {
        const double c0 = 299792458.0, len = 0.008;
        const cd gamma(2 * std::sqrt(f / 1e9), 2 * M_PI * f * 2 / c0);
        const cd zc(50, 0);
        const cd z11 = zc / std::tanh(gamma * len), z12 = zc / std::sinh(gamma * len);
        return QList<QList<cd>>{{z11, z12}, {z12, z11}};
    };
    Solver solver{zOf};
    const QList<double> sweep = sweepOf(1e9, 40e9, 157);
    const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
    QVERIFY(a.wave.ok() && a.converged);
    double worst = 0;
    for (int k = 0; k < sweep.size(); ++k) worst = std::max(worst, largest(a.wave.s[k], rf::scatteringOf(zOf(sweep[k]), {50, 50})));
    QVERIFY2(worst <= 2e-3, qPrintable(QStringLiteral("%1 | %2").arg(worst).arg(a.wave.lines.join(" | "))));
    QVERIFY2(a.wave.lines.join(' ').contains(QStringLiteral("its middle was solved and held to the fit before stopping")),
             qPrintable(a.wave.lines.join(" | ")));
}

// The low end of the band: a line 4 um thick, its metal's own impedance
// turning from DC to the skin effect over the first few GHz, 0.5 and 1 mm
// long, over 1 to 150 GHz in 150 points. Its first gap, 1 to 7 or 1 to 19
// GHz, no wider than the rest, was never split, and S was read 0.0035 and
// 0.0029 off at 3 GHz (a coplanar line 1 mm long read eps_eff 17 % high at
// 2 GHz so); a first gap spanning more than an octave has the frequency
// nearest its geometric middle solved and held to the fit, and it is read
// within the tolerance.
void TestRf25Adaptive::theLowEndIsCheckedByOctaves()
{
    // A strip 4 um thick: lossy, 10 um wide, over 1 to 150 GHz; and nearly
    // lossless, 50 um wide and 3 mm long, over 0.01 to 150 GHz, its first
    // gap both wider than the median and more than an octave - checked at
    // its geometric middle alone, the fit stopped one support point short,
    // S 0.025 off at 65 GHz beside the line's second resonance. The same
    // 1 mm long stopped with S 7.8e-3 off at 97.65 GHz, beside its half-wave
    // resonance at 97.8, its third round met.
    struct Line { double sigma, width, len, low; bool wide; };
    for (const Line line : {Line{4.1e7, 10e-6, 0.5e-3, 1e9, false}, Line{4.1e7, 10e-6, 1e-3, 1e9, false},
                            Line{1e12, 50e-6, 3e-3, 1e7, true}, Line{1e12, 50e-6, 1e-3, 1e7, false}}) {
        const double len = line.len;
        const auto zOf = [line, len](double f) {
            const double c0 = 299792458.0, w = 2 * M_PI * f, sigma = line.sigma, t = 4e-6, width = line.width;
            const double delta = 1 / std::sqrt(M_PI * f * 4e-7 * M_PI * sigma);
            const cd k(1, 1);
            const cd zi = k / (2 * sigma * delta * width) / std::tanh(k * t / (2 * delta));
            const double l = 69.0 * std::sqrt(2.35) / c0, c = std::sqrt(2.35) / (c0 * 69.0);
            const cd zs = zi + cd(0, w * l), yp(0, w * c);
            const cd gamma = std::sqrt(zs * yp), zc = std::sqrt(zs / yp);
            const cd z11 = zc / std::tanh(gamma * len), z12 = zc / std::sinh(gamma * len);
            return QList<QList<cd>>{{z11, z12}, {z12, z11}};
        };
        Solver solver{zOf};
        const QList<double> sweep = sweepOf(line.low, 150e9, 150);
        const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
        QVERIFY(a.wave.ok() && a.converged);
        double worst = 0, at = 0;
        for (int k = 0; k < sweep.size(); ++k) {
            const double e = largest(a.wave.s[k], rf::scatteringOf(zOf(sweep[k]), {50, 50}));
            if (e > worst) {
                worst = e;
                at = sweep[k];
            }
        }
        QVERIFY2(worst <= 2e-3, qPrintable(QStringLiteral("%1 mm: %2 at %3 GHz | %4").arg(len * 1e3).arg(worst).arg(at / 1e9).arg(a.wave.lines.join(" | "))));
        QVERIFY2(a.wave.lines.join(' ').contains(QStringLiteral("the frequency nearest its geometric middle was solved and held to the fit")),
                 qPrintable(a.wave.lines.join(" | ")));
        if (line.wide)
            QVERIFY2(a.wave.lines.join(' ').contains(QStringLiteral("At an end of the band where the gap was wider than the median")),
                     qPrintable(a.wave.lines.join(" | ")));
        // (Not every frequency below the first octave: the check stops where it is met.)
        QVERIFY2(a.solved.size() < 30, qPrintable(QString::number(a.solved.size())));
        qInfo("The line %g mm long: %d of 150 solved, S within %.2g everywhere", len * 1e3, int(a.solved.size()), worst);
    }
}

void TestRf25Adaptive::aShortSweepIsSolvedWhole()
{
    Solver solver{resonatorZ};
    const QList<double> sweep = sweepOf(1e9, 40e9, 11);
    const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
    QVERIFY(a.whole);
    QCOMPARE(solver.rounds, 1);
    QCOMPARE(a.solved, sweep);
    QVERIFY(a.wave.solvedFrequencies.isEmpty());
    QCOMPARE(a.lines.first(),
             QStringLiteral("The study's 11 frequencies are too few for adding points to save anything: every one is solved."));
}

void TestRf25Adaptive::aStoppedOrFailedSweepSaysSo()
{
    const QList<double> sweep = sweepOf(1e9, 40e9, 101);
    {
        Solver solver{resonatorZ};
        int asked = 0;
        const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver), {}, [&asked] { return ++asked > 1; });
        QVERIFY(!a.wave.ok());
        QVERIFY2(a.wave.problems.join(' ').startsWith(QStringLiteral("Stopped, ")), qPrintable(a.wave.problems.join(' ')));
        QVERIFY(solver.rounds <= 2);
    }
    {
        Solver solver{resonatorZ};
        solver.failOn = 2;
        const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
        QVERIFY(!a.wave.ok());
        QCOMPARE(a.wave.problems, QStringList{QStringLiteral("It failed.")});
    }
}

void TestRf25Adaptive::aCalibrationIsReadBetweenItsFrequencies()
{
    // A feed's line and discontinuity, smooth in frequency, solved at every
    // fourth of the sweep's frequencies.
    const QList<double> sweep = sweepOf(1e9, 41e9, 41);
    const auto at = [](double f) {
        const double w = 2 * M_PI * f;
        const cd gamma(0.4 * std::sqrt(f / 1e9), w * std::sqrt(4.1) / 299792458.0);
        const cd z0(48 + 2e-11 * f, -3 / std::sqrt(f / 1e9));
        const std::array<cd, 4> e{cd(1, 0), cd(0, w * 20e-12), cd(0, w * 10e-15), cd(1, 0)};
        return std::make_tuple(gamma, z0, e);
    };
    rf::Calibration c;
    for (int k = 0; k < sweep.size(); k += 4) {
        const auto [g, z0, e] = at(sweep[k]);
        c.frequencies << sweep[k];
        c.gamma << g;
        c.impedance << z0;
        c.discontinuity << e;
        c.residual << 0.001 * k;
        c.stripAt << 600;
    }
    QVERIFY(c.ok());
    const rf::Calibration all = rf::calibrationAt(c, sweep);
    QCOMPARE(all.frequencies, sweep);
    QCOMPARE(all.gamma.size(), sweep.size());
    double worst = 0;
    for (int k = 0; k < sweep.size(); ++k) {
        const auto [g, z0, e] = at(sweep[k]);
        worst = std::max({worst, std::abs(all.gamma[k] - g) / std::abs(g), std::abs(all.impedance[k] - z0) / std::abs(z0),
                          std::abs(all.discontinuity[k][1] - e[1]) / std::abs(e[1]),
                          std::abs(all.discontinuity[k][2] - e[2]) / std::abs(e[2])});
        QCOMPARE(all.indexOf(sweep[k]), k);
    }
    QVERIFY2(worst < 1e-4, qPrintable(QString::number(worst)));
    // Its strips' residual where not solved: the nearest solved one's.
    QCOMPARE(all.residual.at(1), 0.0);
    QCOMPARE(all.residual.at(3), 0.004);
    // A calibration of every frequency already: as it is.
    const rf::Calibration again = rf::calibrationAt(all, sweep);
    QCOMPARE(again.gamma, all.gamma);
    // Solved at 0 Hz too, as calibrate() solves it - the line's impedance
    // infinite there, its resistance a metre in series -: 0 Hz kept as it
    // was, out of the fit, which reads the rest as before.
    rf::Calibration dc;
    dc.frequencies << 0;
    dc.gamma << cd(0, 0);
    dc.impedance << cd(std::numeric_limits<double>::infinity(), 0);
    dc.discontinuity << std::array<cd, 4>{cd(1, 0), cd(0.01, 0), cd(0, 0), cd(1, 0)};
    dc.series << 57.5;
    dc.residual << 0.5;
    dc.stripAt << 999;
    for (int k = 0; k < c.frequencies.size(); ++k) {
        dc.frequencies << c.frequencies[k];
        dc.gamma << c.gamma[k];
        dc.impedance << c.impedance[k];
        dc.discontinuity << c.discontinuity[k];
        dc.series << 0.0;
        dc.residual << c.residual[k];
        dc.stripAt << c.stripAt[k];
    }
    const rf::Calibration withDc = rf::calibrationAt(dc, QList<double>{0} + sweep);
    QCOMPARE(withDc.series.size(), sweep.size() + 1);
    QCOMPARE(withDc.series.first(), 57.5);
    QVERIFY(std::isinf(withDc.impedance.first().real()));
    QCOMPARE(withDc.discontinuity.first()[1], cd(0.01, 0));
    for (int k = 0; k < sweep.size(); ++k) {
        QCOMPARE(withDc.series.at(k + 1), 0.0);
        QVERIFY2(std::abs(withDc.gamma.at(k + 1) - all.gamma.at(k)) <= 1e-9 * std::abs(all.gamma.at(k)), qPrintable(QString::number(k)));
    }
    QCOMPARE(withDc.residual.first(), 0.5);
    QCOMPARE(withDc.stripAt.first(), 999.0);
    // (Read just above 0 Hz, nearer it than the first solved above it: the
    //  residual and strip of that one, which the fit is of, not 0 Hz's.)
    const rf::Calibration low = rf::calibrationAt(dc, QList<double>{0, 0.2e9} + sweep);
    QCOMPARE(low.residual.at(1), c.residual.first());
    QCOMPARE(low.stripAt.at(1), c.stripAt.first());
    QCOMPARE(low.series.at(1), 0.0);
    // (Solved at 0 Hz alone: nothing to fit, kept as it is.)
    rf::Calibration lone;
    lone.frequencies << 0;
    lone.gamma << dc.gamma.first();
    lone.impedance << dc.impedance.first();
    lone.discontinuity << dc.discontinuity.first();
    lone.series << 57.5;
    lone.residual << 0.5;
    lone.stripAt << 999;
    QVERIFY(lone.ok());
    const rf::Calibration still = rf::calibrationAt(lone, QList<double>{0, 1e9, 2e9});
    QCOMPARE(still.frequencies, QList<double>{0});
    QCOMPARE(still.series, QList<double>{57.5});
}

void TestRf25Adaptive::reciprocityAndPassivityAreTakenOverEveryFrequency()
{
    rf::FullWave w;
    w.references = {50, 50};
    for (const double f : {1e9, 2e9}) {
        QList<QList<cd>> z = resonatorZ(f);
        if (f > 1.5e9) z[0][1] *= 1.1;   // not reciprocal at the second
        w.frequencies << f;
        w.z << z;
        w.s << rf::scatteringOf(z, w.references);
    }
    w.s[0][0][0] = 1.2;   // gives back at the first
    rf::checkReciprocityAndPassivity(w);
    QVERIFY(w.asymmetry > 0.01);
    QVERIFY(w.gain > 0.1);
    QCOMPARE(w.gainAt, 1e9);
    QCOMPARE(w.solvedGain, w.gain);
}

// A sweep from 0 Hz: its Z infinite there, as a thru's at DC, which no
// rational fit goes through - 0 Hz solved alone, in a round of its own,
// the rest adapted as before and 0 Hz put in front; its asymmetry S's
// there, finite.
void TestRf25Adaptive::aSweepFromNoughtSolvesItAlone()
{
    Solver solver{resonatorZ};
    const QList<double> sweep = sweepOf(0, 40e9, 201);
    const rf::Adapted a = rf::adaptiveSweep(sweep, std::ref(solver));
    QVERIFY2(a.wave.ok(), qPrintable(a.wave.problems.join(" | ")));
    QVERIFY(a.converged);
    QCOMPARE(a.wave.frequencies, sweep);
    QCOMPARE(a.solved.first(), 0.0);
    QCOMPARE(a.solved.at(1), sweep.at(1));
    QCOMPARE(a.wave.solvedFrequencies, a.solved);
    QCOMPARE(solver.asked, int(a.solved.size()));
    QCOMPARE(solver.rounds, a.rounds);
    QCOMPARE(a.wave.s.first(), (QList<QList<cd>>{{0, 1}, {1, 0}}));
    QVERIFY(std::isinf(a.wave.z.first().at(0).at(0).real()));
    QCOMPARE(a.wave.currents.first().at(0).at(0), cd(1, 0));
    QVERIFY2(std::isfinite(a.wave.asymmetry) && a.wave.asymmetry < 1e-9, qPrintable(QString::number(a.wave.asymmetry)));
    QVERIFY2(a.wave.lines.first().startsWith(QStringLiteral("At 0 Hz (DC)")), qPrintable(a.wave.lines.join(" | ")));
    // (Said with 0 Hz counted: of the sweep's 201, in every round, and
    //  among the frequencies solved.)
    const QString said = a.wave.lines.join(QStringLiteral(" | "));
    QVERIFY2(said.contains(QStringLiteral("%1 of the study's 201 frequencies solved, in %2 rounds; the other %3")
                               .arg(a.solved.size()).arg(a.rounds).arg(201 - a.solved.size())),
             qPrintable(said));
    QVERIFY2(said.contains(QStringLiteral("Solved at 0, ")), qPrintable(said));
    // (Every frequency's currents kept, 0 Hz's among them: no line says
    //  fewer were.)
    QCOMPARE(int(a.wave.currents.size()), 201);
    for (const auto& c : a.wave.currents) QVERIFY(!c.isEmpty());
    QVERIFY2(!said.contains(QStringLiteral("current kept at")), qPrintable(said));
    // (Stopped before anything: nothing solved, 0 Hz neither; stopped
    //  after 0 Hz - seen once the first round of the rest is solved too -
    //  0 Hz counted among those solved.)
    {
        Solver none{resonatorZ};
        const rf::Adapted stopped = rf::adaptiveSweep(sweep, std::ref(none), {}, [] { return true; });
        QVERIFY(!stopped.wave.ok());
        QVERIFY2(stopped.wave.problems.contains(QStringLiteral("Stopped, 0 frequencies solved.")),
                 qPrintable(stopped.wave.problems.join(" | ")));
        QCOMPARE(none.asked, 0);
        Solver one{resonatorZ};
        int asked = 0;
        const rf::Adapted after = rf::adaptiveSweep(sweep, std::ref(one), {}, [&asked] { return ++asked > 1; });
        QVERIFY(one.asked > 1 && one.rounds == 2);
        const QString stoppedAfter = after.wave.problems.join(" | ");
        QVERIFY2(stoppedAfter.contains(QStringLiteral("Stopped, %1 frequencies solved.").arg(one.asked)), qPrintable(stoppedAfter));
    }
    // (The rest as a sweep from its first frequency above nought.)
    Solver rest{resonatorZ};
    const rf::Adapted b = rf::adaptiveSweep(sweep.mid(1), std::ref(rest));
    QCOMPARE(a.solved.mid(1), b.solved);
    for (int k = 1; k < sweep.size(); ++k) QVERIFY(largest(a.wave.s.at(k), b.wave.s.at(k - 1)) == 0);
    // (Z's asymmetry at an infinite term is NaN, which a running largest
    //  drops unsaid: S's, there, is what is taken - a tenth here.)
    rf::FullWave dc;
    dc.references = {50, 50};
    const double open = std::numeric_limits<double>::infinity();
    dc.frequencies << 0;
    dc.z << QList<QList<cd>>{{open, open}, {open, open}};
    dc.s << QList<QList<cd>>{{0, 1}, {0.9, 0}};
    rf::checkReciprocityAndPassivity(dc);
    QVERIFY2(std::abs(dc.asymmetry - 0.1) < 1e-12, qPrintable(QString::number(dc.asymmetry)));
}

void TestRf25Adaptive::aValueConvergingIsExtrapolated()
{
    // 2 + 0.3 h^2 on cells halving: order 2, the limit found.
    {
        const QList<double> h{4, 2, 1};
        QList<cd> v;
        for (const double x : h) v << cd(2 + 0.3 * x * x, 0);
        const rf::Convergence c = rf::convergenceOf(h, v);
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::Converging));
        QVERIFY(std::abs(c.order - 2) < 1e-6);
        QVERIFY(std::abs(c.limit - cd(2, 0)) < 1e-9);
        QVERIFY(std::abs(c.error - 0.3) < 1e-9);
        QVERIFY(std::abs(c.ratio - 0.25) < 1e-12);
        QVERIFY(!c.fast);
    }
    // Sizes not halving, a complex value, order 1.5: found as it is.
    {
        const QList<double> h{3, 1.7, 1};
        QList<cd> v;
        for (const double x : h) v << cd(0.5, -0.2) + cd(0.01, 0.02) * std::pow(x, 1.5);
        const rf::Convergence c = rf::convergenceOf(h, v);
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::Converging));
        QVERIFY2(std::abs(c.order - 1.5) < 1e-6, qPrintable(QString::number(c.order)));
        QVERIFY(std::abs(c.limit - cd(0.5, -0.2)) < 1e-9);
    }
    // Four meshes: the last three.
    {
        const QList<double> h{8, 4, 2, 1};
        const QList<cd> v{cd(9, 0), cd(2.64, 0), cd(2.16, 0), cd(2.04, 0)};
        const rf::Convergence c = rf::convergenceOf(h, v);
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::Converging));
        QVERIFY(std::abs(c.limit - cd(2, 0)) < 1e-9);
    }
    // Converging as h^4, faster than a method of moments can: three
    // readings on a steep curve - its error taken at
    // first order, not Richardson's at h^4.
    {
        const QList<double> h{4, 2, 1};
        QList<cd> v;
        for (const double x : h) v << cd(2 + 0.01 * std::pow(x, 4), 0);
        const rf::Convergence c = rf::convergenceOf(h, v);
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::Converging));
        QVERIFY(std::abs(c.order - 4) < 1e-6 && c.fast);
        QVERIFY(std::abs(c.limit - cd(2, 0)) < 1e-9);
        QVERIFY2(std::abs(c.error - 0.15) < 1e-9, qPrintable(QString::number(c.error)));   // (0.15 over 1 to 2, where h^4 says 0.01)
    }
    // Not moving at all.
    {
        const rf::Convergence c = rf::convergenceOf({4, 2, 1}, {cd(7, 0), cd(7, 0), cd(7, 0)});
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::Settled));
        QCOMPARE(c.limit, cd(7, 0));
    }
}

// The check's report: where the model's own mesh is not the finest (a mesh
// twice as fine besides), how far it is from the
// limits; each mesh as the Mesh node makes it (D2); a value converging too
// fast said.
void TestRf25Adaptive::theModelsOwnMeshIsSaidAgainstTheLimit()
{
    rf::MeshConvergence check;
    check.fullWave = false;
    for (const double factor : {0.5, 1.0, 2.0}) {
        rf::MeshLevel l;
        l.factor = factor;
        l.asked = l.across = int(4 * factor);
        l.perWavelength = int(20 * factor);
        l.gapShare = 0.25 / factor;
        check.levels << l;
    }
    rf::Watched c;
    c.name = QStringLiteral("C of a");
    c.unit = QStringLiteral("fF");
    for (const double h : {2.0, 1.0, 0.5}) c.values << cd(100 + 2 * h, 0);   // (first order, toward 100: the own mesh 2 off, and the limit within 1)
    rf::Watched steep;
    steep.name = QStringLiteral("C of b");
    steep.unit = QStringLiteral("fF");
    for (const double h : {2.0, 1.0, 0.5}) steep.values << cd(50 + 0.1 * std::pow(h, 4), 0);
    check.values << c << steep;
    rf::judge(check);
    const QString head = check.lines.value(0);
    QVERIFY2(head.contains(QStringLiteral("The model's own mesh (4 across) has the rest within 3 % of them.")), qPrintable(head));
    QVERIFY2(head.contains(QStringLiteral("1 value(s) converge faster than as h^2.5")), qPrintable(head));
    QVERIFY2(check.lines.value(3).contains(QStringLiteral("As the Mesh node: Cells across a conductor 8, Cells per wavelength 40, Largest cell none, Gap share 0.125.")),
             qPrintable(check.lines.value(3)));
    QVERIFY2(check.lines.value(5).contains(QStringLiteral("not to be trusted until a finer mesh agrees")), qPrintable(check.lines.value(5)));
}

void TestRf25Adaptive::aValueNotConvergingIsSaid()
{
    // Changes that grow.
    {
        const rf::Convergence c = rf::convergenceOf({4, 2, 1}, {cd(1, 0), cd(1.1, 0), cd(1.3, 0)});
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::NotYet));
        QVERIFY(std::abs(c.ratio - 2) < 1e-9);
        QVERIFY(std::abs(c.slowest - std::sqrt(0.5)) < 1e-9);
        QVERIFY(std::abs(c.error - 0.2) < 1e-9);
        QCOMPARE(c.limit, cd(1.3, 0));
    }
    // Changes that shrink too slowly: under the root of the cells'.
    {
        const rf::Convergence c = rf::convergenceOf({4, 2, 1}, {cd(1, 0), cd(1.1, 0), cd(1.18, 0)});
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::NotYet));
    }
    // Shrinking, but turning back: bounded by the last change.
    {
        const rf::Convergence c = rf::convergenceOf({4, 2, 1}, {cd(1, 0), cd(1.1, 0), cd(1.05, 0)});
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::Oscillating));
        QVERIFY(std::abs(c.error - 0.05) < 1e-9);
    }
    // Two meshes: a change, nothing more.
    {
        const rf::Convergence c = rf::convergenceOf({2, 1}, {cd(1, 0), cd(1.1, 0)});
        QCOMPARE(int(c.kind), int(rf::Convergence::Kind::TwoMeshes));
        QVERIFY(std::abs(c.error - 0.1) < 1e-9);
    }
}

void TestRf25Adaptive::aMeshIsRefinedAsAWhole()
{
    // Every size the settings set divided alike: the cells across and per
    // wavelength, the largest cell and the gaps' share; the rest as it was.
    rf::MeshSettings how;
    how.cellsAcross = 3;
    how.perWavelength = 20;
    how.maximum = 20e-6;
    how.stretch = 4;
    const rf::MeshSettings finer = rf::refinedBy(how, 2);
    QCOMPARE(finer.cellsAcross, 6);
    QCOMPARE(finer.perWavelength, 40);
    QCOMPARE(finer.maximum, 10e-6);
    QCOMPARE(finer.gapShare, 0.125);
    QCOMPARE(finer.stretch, 4.0);
    QCOMPARE(finer.edges, how.edges);
    const rf::MeshSettings coarser = rf::refinedBy(how, 0.25);
    QCOMPARE(coarser.cellsAcross, 1);
    QCOMPARE(coarser.perWavelength, 5);
    QCOMPARE(coarser.maximum, 80e-6);
    QCOMPARE(coarser.gapShare, 1.0);
    // No largest cell, no cells across: none made.
    how.maximum = 0;
    how.cellsAcross = 0;
    QCOMPARE(rf::refinedBy(how, 2).maximum, 0.0);
    QCOMPARE(rf::refinedBy(how, 2).cellsAcross, 0);
}

QTEST_GUILESS_MAIN(TestRf25Adaptive)
#include "test_rf25_adaptive.moc"
