/*
 * test_fem_eme2d.cpp - the eigenmode expansion of a 2D model (fem_eme.h)
 *                      against what is known: a slab's modes against its
 *                      transcendental equation and the 1D slab solver,
 *                      their bi-orthogonality, an empty metal box's, a
 *                      straight guide's S21; and
 *                      against the frequency domain's waves in the plane -
 *                      a butt joint, an MMI over a band, a taper as its
 *                      cells shorten; a sweep's cuts solved once; its
 *                      Touchstone file; what it refuses
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_var.h"
#include "fem_eme.h"
#include "fem_export.h"
#include "fem_results.h"

#include <Eigen/Dense>

#include <QElapsedTimer>
#include <QRegularExpression>
#include <QtTest>

#include <cmath>
#include <limits>
#include <complex>

using namespace qucs_s::fem;

namespace {

constexpr double C0 = 299792458.0;
using cd = std::complex<double>;

bool slowBuild()
{
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
    return false;
}

Model modelOf(const QByteArray& json)
{
    QString why;
    std::optional<Model> m = Model::fromJson(json, &why);
    if (!m) qFatal("not a model: %s", qPrintable(why));
    if (!why.isEmpty()) qWarning("%s", qPrintable(why));
    return *m;
}

struct Run {
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<Solution> solution;
    StudyRun study;
    QString error;
};

Run run(const Model& model)
{
    Run r;
    r.parameters = evaluateParameters(model);
    const GeometryBuild g = buildGeometry(model, *r.parameters);
    if (!g.ok()) {
        r.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
        return r;
    }
    r.study = runStudy(model, r.parameters, g.topology, nullptr, QString(), {});
    if (!r.study.ok()) {
        r.error = r.study.error;
        return r;
    }
    r.solution = r.study.solutions.back();
    return r;
}

double global(Solution& s, const QString& name)
{
    const std::optional<double> v = s.global(name);
    return v ? *v : NAN;
}

cd sParameter(Solution& s, const QString& tag, int i, int j)
{
    const QString base = QStringLiteral("%1.S%2%3").arg(tag).arg(i).arg(j);
    return {global(s, base), global(s, base + QStringLiteral("_im"))};
}

/// A symmetric slab's TE0: tan(κ d/2) = γ/κ; its TM0 with (n1/n2)² γ/κ.
double slabMode(double n1, double n2, double d, double lambda, bool tm)
{
    const double k0 = 2 * M_PI / lambda;
    auto f = [&](double n) {
        const double kappa = k0 * std::sqrt(n1 * n1 - n * n), gamma = k0 * std::sqrt(n * n - n2 * n2);
        return std::tan(kappa * d / 2) - (tm ? (n1 * n1) / (n2 * n2) : 1.0) * gamma / kappa;
    };
    double a = n2 + 1e-12, b = n1 - 1e-12;
    for (int i = 0; i < 200; ++i) {
        const double c = (a + b) / 2;
        (f(c) > 0 ? a : b) = c;
    }
    return (a + b) / 2;
}

/// A slab \a d µm thick of \a core in \a clad across a window \a half µm
/// each side, \a length µm along x: an eigenmode expansion's physics
/// \a physics (its properties, then its ports) and the study's step.
QByteArray slabModel(double d, const QString& core, const QString& clad, double half, double length, const QString& physics,
                     const QString& step = QStringLiteral(R"({"type": "wavelength", "wavelengths": "1550[nm]"})"))
{
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "clad", "position": ["0", "-%1"], "size": ["%2", "%3"]},
                     {"type": "rectangle", "name": "core", "position": ["0", "-%4"], "size": ["%2", "%5"]},
                     {"type": "form union"}],
        "materials": [{"label": "clad", "n": "%6", "selection": {"all": true}},
                      {"label": "core", "n": "%7", "selection": {"only": ["core"]}}],
        "physics": [%8],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [%9]}]})json")
        .arg(half, 0, 'g', 17)
        .arg(length, 0, 'g', 17)
        .arg(2 * half, 0, 'g', 17)
        .arg(d / 2, 0, 'g', 17)
        .arg(d, 0, 'g', 17)
        .arg(clad, core, physics, step)
        .toUtf8();
}

QString emePhysics(const QString& properties, const QString& ports = QStringLiteral(R"({"type": "port", "name": "1", "end": "start", "modes": "%1"},
                  {"type": "port", "name": "2", "end": "end", "modes": "%1"})"))
{
    return QStringLiteral(R"({"type": "eme", "tag": "eme", %1, "features": [%2]})").arg(properties, ports);
}

/// A 2D cut through a built geometry at x, from -half to half: its media
/// by position (\a core within |y| < d/2, else \a clad), Ez's or Hz's.
struct CutRig {
    std::shared_ptr<Topology> topology;
    EmeCut cut;
};
CutRig cutRig(double d, double half)
{
    const Model m = modelOf(slabModel(d, QStringLiteral("2"), QStringLiteral("1.444"), half, 2, emePhysics(QStringLiteral(R"("modes": 4)"))));
    const std::shared_ptr<ParameterScope> params = evaluateParameters(m);
    const GeometryBuild g = buildGeometry(m, *params);
    CutRig r;
    r.topology = g.topology;
    QString why;
    if (g.topology) r.cut = cutAcross2D(*g.topology, QPointF(1, 0), QPointF(0, 1), -half, half, &why);
    if (!why.isEmpty()) qWarning("%s", qPrintable(why));
    return r;
}
EmeMediumAt slabMedium(double d, double core, double clad, bool hz)
{
    return [=](int, QPointF at, EmeMedium* out, QString*) {
        const double n = std::abs(at.y()) < d / 2 ? core : clad;
        const double eps = n * n;
        out->pt = hz ? 1 / eps : 1.0;
        out->pn = hz ? 1 / eps : 1.0;
        out->q = hz ? 1.0 : eps;
        return true;
    };
}

/// A guide of n 2 in oxide (n 1.444) along x - \a cores its JSON geometry
/// between x = 0 and x = \a length (the "core" material's; \a length an
/// expression, of \a parameters' too, the waves then off) - framed
/// by PMLs 2 µm deep at its ends (the cores run on into them, so the
/// frequency domain's ports at x = 0 and x = length absorb their mode
/// alone), y from -\a half to \a half, its walls metal (or, \a open,
/// PMLs above and below too). Two physics: the frequency domain's waves
/// (ewfd, \a ewfdPorts) and the eigenmode expansion (eme, \a emeProps
/// and \a emePorts) over x 0 to length, at \a step.
QByteArray guideModel(const QString& cores, const QString& length, double half, bool open, const QString& pol, const QString& ewfdPorts,
                      const QString& emeProps, const QString& emePorts, const QString& step, double hmax = 0.05, const QString& parameters = QString(),
                      const QString& more = QString())
{
    bool waves = false;
    const double l = length.toDouble(&waves);
    const QString frame = QStringLiteral(R"({"type": "rectangle", "name": "frame", "position": ["-2", "-%1"], "size": ["%2 + 4", "%3"]},
                     {"type": "rectangle", "name": "box", "position": ["0", "-%4"], "size": ["%2", "%5"]})")
                              .arg(half + (open ? 1.5 : 0), 0, 'g', 17)
                              .arg(length)
                              .arg(2 * half + (open ? 3 : 0), 0, 'g', 17)
                              .arg(half, 0, 'g', 17)
                              .arg(2 * half, 0, 'g', 17);
    const QString pml = QStringLiteral(R"({"type": "pml", "selection": {"all": true, "except": {"box": [0, -%1, %2, %1]}}})")
                            .arg(half, 0, 'g', 17)
                            .arg(l, 0, 'g', 17);
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", %1
      "components": [{"unit": "um",
        "geometry": [%2, %3, {"type": "form union"}],
        "materials": [{"label": "oxide", "n": "1.444", "selection": {"all": true}},
                      {"label": "core", "n": "2", "selection": {"only": [%4]}}],
        "physics": [{"type": "waves", "tag": "ewfd", "enabled": %14, "polarization": "%5", "order": "2", "features": [%6%7]},
                    {"type": "eme", "tag": "eme", "polarization": "%5", "from": "0", "to": "%8", "window": "box", "across": ["-%9", "%9"], %10,
                     "features": [%11]}],
        "mesh": {"size": "fine", "custom": true, "hmax": "%12"}}],
      "studies": [{"type": "study", "steps": [%13]}]})json")
        .arg(parameters.isEmpty() ? QString() : parameters + QLatin1Char(','), more.isEmpty() ? frame : frame + QStringLiteral(", ") + more, cores)
        .arg([&] {
            // (The cores' names: the guide's items' "name"s.)
            QStringList names;
            static const QRegularExpression re(QStringLiteral("\"name\": \"([^\"]+)\""));
            for (auto it = re.globalMatch(cores); it.hasNext();) names << QLatin1Char('"') + it.next().captured(1) + QLatin1Char('"');
            return names.join(QLatin1String(", "));
        }())
        .arg(pol, pml, ewfdPorts.isEmpty() ? QString() : QStringLiteral(", ") + ewfdPorts)
        .arg(length)
        .arg(half, 0, 'g', 17)
        .arg(emeProps, emePorts)
        .arg(hmax, 0, 'g', 17)
        .arg(step, waves ? QStringLiteral("true") : QStringLiteral("false"))
        .toUtf8();
}

QString wholePorts(const QString& length, double half)
{
    return QStringLiteral(R"({"type": "port", "name": "1", "selection": {"box": [0, -%1, 0, %1]}},
                  {"type": "port", "name": "2", "selection": {"box": [%2, -%1, %2, %1]}})")
        .arg(half, 0, 'g', 17)
        .arg(length);
}

QString emeWholePorts(const QString& mode)
{
    return QStringLiteral(R"({"type": "port", "name": "1", "end": "start", "modes": "%1"},
                  {"type": "port", "name": "2", "end": "end", "modes": "%1"})")
        .arg(mode);
}

QString atWavelengths(const QString& list)
{
    return QStringLiteral(R"({"type": "wavelength", "wavelengths": "%1"})").arg(list);
}

/// An MMI 1×2 of n 2 in oxide between metal walls ±3 µm: a guide 0.8 µm
/// wide into a section 4 µm wide and \a L long (an expression), two guides
/// out at ±1 µm, 2 µm before and after it; its output ports each over its
/// half (the plane split at y = 0 so that a port's line ends there). With
/// \a waves, the frequency domain's too, its ports before PMLs.
QByteArray mmiModel(const QString& L, bool waves, const QString& step, const QString& parameters = QString())
{
    const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "in", "position": ["-2", "-0.4"], "size": ["4", "0.8"]},
                     {"type": "rectangle", "name": "mmi", "position": ["2", "-2"], "size": ["%1", "4"]},
                     {"type": "rectangle", "name": "up", "position": ["2 + %1", "0.6"], "size": ["4", "0.8"]},
                     {"type": "rectangle", "name": "down", "position": ["2 + %1", "-1.4"], "size": ["4", "0.8"]})")
                              .arg(L);
    bool number = false;
    const double l = L.toDouble(&number);
    const QString length = number ? QString::number(l + 4, 'g', 17) : QStringLiteral("4 + %1").arg(L);
    const QString fdPorts = QStringLiteral(R"({"type": "port", "name": "1", "selection": {"box": [0, -3, 0, 3]}},
                  {"type": "port", "name": "2", "selection": {"box": [%1, 0, %1, 3]}},
                  {"type": "port", "name": "3", "selection": {"box": [%1, -3, %1, 0]}})")
                                .arg(l + 4, 0, 'g', 17);
    const QString emePorts = QStringLiteral(R"({"type": "port", "name": "1", "end": "start", "modes": "TE0"},
                  {"type": "port", "name": "2", "end": "end", "window": "box", "across": ["0", "3"], "modes": "TE0"},
                  {"type": "port", "name": "3", "end": "end", "window": "box", "across": ["-3", "0"], "modes": "TE0"})");
    return guideModel(cores, waves ? length : QStringLiteral("(%1)").arg(length), 3, false, QStringLiteral("ez"), waves ? fdPorts : QString(),
                      QStringLiteral(R"("modes": 40, "resolution": "30")"), emePorts, step, waves ? 0.06 : 1.0, parameters,
                      QStringLiteral(R"({"type": "rectangle", "name": "upper", "position": ["-2", "0"], "size": ["%1 + 4", "3"]})").arg(length));
}

/// Pearson's r of two series.
double correlation(const std::vector<double>& a, const std::vector<double>& b)
{
    const double n = double(a.size());
    double ma = 0, mb = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        ma += a[i] / n;
        mb += b[i] / n;
    }
    double ab = 0, aa = 0, bb = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        ab += (a[i] - ma) * (b[i] - mb);
        aa += (a[i] - ma) * (a[i] - ma);
        bb += (b[i] - mb) * (b[i] - mb);
    }
    return ab / std::sqrt(aa * bb);
}

} // namespace

class TestFemEme2D : public QObject
{
    Q_OBJECT

private slots:
    void slabModes()
    {
        // A slab 0.4 µm of n 2 in oxide: its TE0 (Ez) and TM0 (Hz) against
        // the slab's equation in a window ±4 µm (its walls some e^-24 of the
        // power away); in one ±2 µm, against the 1D slab solver of the 2.5D
        // one on the same walls - its metal ends Ez's metal walls, and Hz's
        // magnetic ones; its modes bi-orthogonal, ⟨e_m, h_n⟩ = δmn.
        const double d = 0.4, lambda = 1.55e-6;
        for (bool hz : {false, true}) {
            Eme2DSettings st;
            st.hz = hz;
            st.modes = 30;
            st.resolution = 60;
            QString why;
            const CutRig wide = cutRig(d, 4);
            QVERIFY(wide.topology);
            QCOMPARE(int(wide.cut.pieces.size()), 3);
            const EmeCutModes m = solveCutModes(wide.cut, C0 / lambda, 1e-6, st, slabMedium(d, 2, 1.444, hz), &why);
            QVERIFY2(why.isEmpty(), qPrintable(why));
            QCOMPARE(m.count(), 30);
            const int k = m.find(hz ? QStringLiteral("TM0") : QStringLiteral("TE0"));
            QCOMPARE(k, 0);
            const double got = m.neff(k).real(), exact = slabMode(2, 1.444, d * 1e-6, lambda, hz);
            st.sides = hz ? QStringLiteral("pmc") : QStringLiteral("pec");
            const CutRig narrow = cutRig(d, 2);
            const EmeCutModes n2 = solveCutModes(narrow.cut, C0 / lambda, 1e-6, st, slabMedium(d, 2, 1.444, hz), &why);
            QVERIFY2(why.isEmpty(), qPrintable(why));
            SlabColumn col;
            col.eps = {1.444 * 1.444, 4.0, 1.444 * 1.444};
            col.solid = {1, 1, 1};
            const SlabMode slab = solveSlabMode({-2e-6, -d / 2 * 1e-6, d / 2 * 1e-6, 2e-6}, col, 2 * M_PI / lambda, hz, 2, 5e-9, &why);
            QVERIFY2(why.isEmpty(), qPrintable(why));
            qInfo("%s0: neff %.9f, the slab's equation %.9f (%.1e); in ±2 µm %.9f, the slab solver %.9f (%.1e)", hz ? "TM" : "TE", got, exact,
                  got - exact, n2.neff(0).real(), slab.neff().real(), n2.neff(0).real() - slab.neff().real());
            QVERIFY(std::abs(got - exact) < 1e-6);
            QVERIFY(std::abs(n2.neff(0).real() - slab.neff().real()) < 1e-7);
            QVERIFY(std::abs(m.neff(k).imag()) < 1e-12);
            // Its labels: the guided ones first, by index.
            QCOMPARE(m.label(1), hz ? QStringLiteral("TM1") : QStringLiteral("TE1"));
            for (const EmeCutModes* c : {&m, &n2}) {
                Eigen::MatrixXcd ab, ba;
                cutOverlaps(*c, *c, &ab, &ba);
                const double off = (ab - Eigen::MatrixXcd::Identity(c->count(), c->count())).cwiseAbs().maxCoeff();
                qInfo("  ⟨e_m, h_n⟩ - δmn at most %.1e over %d modes", off, c->count());
                QVERIFY(off < 1e-9);
                QVERIFY((ab - ba.transpose()).cwiseAbs().maxCoeff() < 1e-12);
            }
            // A propagating mode's power through its window its norm: 1 W.
            const Eigen::MatrixXcd G = cutPowers(m);
            QVERIFY(std::abs(G(0, 0) - 1.0) < 1e-9);
        }
    }

    void anEmptyMetalBox()
    {
        // A cut of air between metal walls 8 µm apart: Ez's first mode the
        // parallel-plate guide's TE1, β/k0 = √(1 - (λ/2W)²); Hz's its TEM
        // mode, β = k0 - the two cuts' media alike, their modes not (each
        // solved for its own field, not one kept for the other).
        const CutRig rig = cutRig(0.4, 4);
        QVERIFY(rig.topology);
        const double lambda = 1.55e-6, W = 8e-6;
        for (bool hz : {false, true}) {
            Eme2DSettings st;
            st.hz = hz;
            st.modes = 10;
            st.resolution = 40;
            QString why;
            const EmeCutModes m = solveCutModes(rig.cut, C0 / lambda, 1e-6, st, slabMedium(0.4, 1, 1, hz), &why);
            QVERIFY2(why.isEmpty(), qPrintable(why));
            const double got = m.neff(0).real(), exact = hz ? 1.0 : std::sqrt(1 - std::pow(lambda / (2 * W), 2));
            qInfo("air between metal walls, %s: neff %.10f (%.10f)", hz ? "Hz" : "Ez", got, exact);
            QVERIFY(std::abs(got - exact) < 1e-8);
        }
    }

    void aStraightGuide()
    {
        // A straight slab 5 µm long: one cell, S21 = e^-jβL, S11 nought,
        // its port modes' indices the slab's; eme.S21dB and its phase, Rall
        // and Tall, as a 3D model's names.
        for (const char* pol : {"ez", "hz"}) {
            const bool hz = QByteArray(pol) == "hz";
            const QString mode = hz ? QStringLiteral("TM0") : QStringLiteral("TE0");
            const Run r = run(modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 4, 5,
                                                emePhysics(QStringLiteral(R"("polarization": "%1", "modes": 10, "resolution": "40")").arg(QLatin1String(pol)))
                                                    .arg(mode))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            const double neff = global(s, QStringLiteral("eme.neff_1_") + mode);
            const cd s21 = sParameter(s, QStringLiteral("eme"), 2, 1), s11 = sParameter(s, QStringLiteral("eme"), 1, 1);
            const double beta = 2 * M_PI * neff / 1.55e-6;
            const cd expected = std::exp(cd(0, -beta * 5e-6));
            qInfo("%s: neff %.9f (the slab's %.9f), |S21| - 1 %.1e, S21 - e^-jβL %.1e, |S11| %.1e, S21dB %.2e, Tall %.12f, Rall %.1e", pol, neff,
                  slabMode(2, 1.444, 0.4e-6, 1.55e-6, hz), std::abs(s21) - 1, std::abs(s21 - expected), std::abs(s11), global(s, QStringLiteral("eme.S21dB")),
                  global(s, QStringLiteral("eme.Tall")), global(s, QStringLiteral("eme.Rall")));
            QVERIFY(std::abs(neff - slabMode(2, 1.444, 0.4e-6, 1.55e-6, hz)) < 1e-6);
            QVERIFY(std::abs(std::abs(s21) - 1) < 1e-9);
            QVERIFY(std::abs(s21 - expected) < 1e-9);
            QVERIFY(std::abs(s11) < 1e-9);
            QVERIFY(std::abs(global(s, QStringLiteral("eme.S21_arg")) - std::arg(expected) * 180 / M_PI) < 1e-6);
            QVERIFY(std::abs(global(s, QStringLiteral("eme.Tall")) - 1) < 1e-9);
            QVERIFY(std::abs(global(s, QStringLiteral("eme.Rall"))) < 1e-9);
            QCOMPARE(global(s, QStringLiteral("eme.TEfraction_1_") + mode), hz ? 0.0 : 1.0);
            QVERIFY(s.log.join(QLatin1Char('\n')).contains(QStringLiteral("Eigenmode expansion in 2D at 1.55 µm: 1 cells, 1 distinct cuts")));
        }
    }

    void aButtJointAgainstTheFrequencyDomain()
    {
        // A guide 0.4 µm wide meeting one 1 µm wide at x = 2.5 µm, metal
        // walls ±2.1 µm: the frequency domain's |S21|² and |S11|² (its ports
        // before PMLs, so what is scattered into other modes passes on)
        // against the expansion's - the same closed problem - within 1e-3,
        // its own steps shrinking as its modes grow (10, 20, 40); what it
        // puts out in every mode, Rall + Tall, the 1 W fed. (Walls ±2 µm
        // put one of the box's Hz modes at its cutoff: the frequency
        // domain's end PMLs, of its β, did not take it - its |S21|² 0.9941,
        // 0.9912 and 0.9911 with PMLs 2, 4 and 8 µm deep, the expansion's
        // 0.9889; at ±2.1 µm within 2e-5 of each other.)
        const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "a", "position": ["-2", "-0.2"], "size": ["4.5", "0.4"]},
                     {"type": "rectangle", "name": "b", "position": ["2.5", "-0.5"], "size": ["4.5", "1"]})");
        for (const char* pol : {"ez", "hz"}) {
            const bool hz = QByteArray(pol) == "hz";
            const QString mode = hz ? QStringLiteral("TM0") : QStringLiteral("TE0");
            std::vector<cd> s21;
            for (int modes : {10, 20, 40}) {
                const Run r = run(modelOf(guideModel(cores, QStringLiteral("5"), 2.1, false, QString::fromLatin1(pol), wholePorts(QStringLiteral("5"), 2.1),
                                                     QStringLiteral(R"("modes": %1, "resolution": "30")").arg(modes), emeWholePorts(mode),
                                                     QStringLiteral(R"({"type": "frequency", "frequencies": "193.414489032[THz]"})"))));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                Solution& s = *r.solution;
                const double fd21 = std::norm(sParameter(s, QStringLiteral("ewfd"), 2, 1)), fd11 = std::norm(sParameter(s, QStringLiteral("ewfd"), 1, 1));
                s21.push_back(sParameter(s, QStringLiteral("eme"), 2, 1));
                const double e21 = std::norm(s21.back()), e11 = std::norm(sParameter(s, QStringLiteral("eme"), 1, 1));
                const double all = global(s, QStringLiteral("eme.Rall")) + global(s, QStringLiteral("eme.Tall"));
                qInfo("%s, %d modes: |S21|² %.6f (the frequency domain's %.6f), |S11|² %.3e (%.3e); Rall + Tall %.6f", pol, modes, e21, fd21, e11, fd11,
                      all);
                if (modes == 40) {
                    QVERIFY(std::abs(e21 - fd21) < 1e-3);
                    QVERIFY(std::abs(e11 - fd11) < 1e-3);
                    QVERIFY(std::abs(all - 1) < 1e-3);
                }
            }
            QVERIFY(std::abs(s21[2] - s21[1]) < std::abs(s21[1] - s21[0]));
        }
    }

    void anOpenButtJoint()
    {
        // The same joint, open above and below: the expansion's walls PMLs
        // (their modes a basis of what radiates), the frequency domain's
        // PMLs 1.5 µm beyond its window; what radiates gone from both.
        const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "a", "position": ["-2", "-0.2"], "size": ["4.5", "0.4"]},
                     {"type": "rectangle", "name": "b", "position": ["2.5", "-0.5"], "size": ["4.5", "1"]})");
        const Run r = run(modelOf(guideModel(cores, QStringLiteral("5"), 2, true, QStringLiteral("ez"), wholePorts(QStringLiteral("5"), 3.5),
                                             QStringLiteral(R"("modes": 60, "resolution": "30", "sides": "pml", "absorberthickness": "1.5")"),
                                             emeWholePorts(QStringLiteral("TE0")),
                                             QStringLiteral(R"({"type": "frequency", "frequencies": "193.414489032[THz]"})"))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const double fd21 = std::norm(sParameter(s, QStringLiteral("ewfd"), 2, 1)), e21 = std::norm(sParameter(s, QStringLiteral("eme"), 2, 1));
        qInfo("open: |S21|² %.6f, the frequency domain's %.6f; Rall + Tall %.6f", e21, fd21,
              global(s, QStringLiteral("eme.Rall")) + global(s, QStringLiteral("eme.Tall")));
        QVERIFY(std::abs(e21 - fd21) < 1e-3);
    }

    void anMmiOverABand()
    {
        // An MMI 1×2: a guide 0.8 µm wide into a section 4 µm wide and
        // 9.8 µm long, two out at ±1 µm; metal walls ±3 µm. Its S21 and S31
        // in dB from 1500 to 1600 nm against the frequency domain's (its
        // output ports each over its half), within 0.02 dB, their spectra
        // correlated (r over 0.98); its power kept, Rall + Tall 1 within
        // 1e-3 (a closed problem), the ports' share no more.
        const Run r = run(modelOf(mmiModel(QStringLiteral("9.8"), true, atWavelengths(QStringLiteral("linspace(1500[nm], 1600[nm], 11)")))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        QCOMPARE(s.snapshotCount(), 11);
        std::vector<double> fd, eme;
        for (int k = 0; k < 11; ++k) {
            s.select(k);
            const double fd21 = 10 * std::log10(std::norm(sParameter(s, QStringLiteral("ewfd"), 2, 1)));
            const double fd31 = 10 * std::log10(std::norm(sParameter(s, QStringLiteral("ewfd"), 3, 1)));
            const double e21 = global(s, QStringLiteral("eme.S21dB")), e31 = global(s, QStringLiteral("eme.S31dB"));
            const double kept = std::norm(sParameter(s, QStringLiteral("eme"), 1, 1)) + std::norm(sParameter(s, QStringLiteral("eme"), 2, 1))
                                + std::norm(sParameter(s, QStringLiteral("eme"), 3, 1));
            const double all = global(s, QStringLiteral("eme.Tall")) + global(s, QStringLiteral("eme.Rall"));
            qInfo("MMI at %.0f nm: S21 %.4f dB (the frequency domain's %.4f), S31 %.4f dB (%.4f); the ports' %.6f, all %.6f",
                  C0 / s.snapshotFrequency(k) * 1e9, e21, fd21, e31, fd31, kept, all);
            QVERIFY(std::abs(e21 - fd21) < 0.02);
            QVERIFY(std::abs(e31 - fd31) < 0.02);
            QVERIFY(kept <= all + 1e-9);
            QVERIFY(std::abs(all - 1) < 1e-3);
            fd.push_back(fd21);
            eme.push_back(e21);
        }
        const double r21 = correlation(eme, fd);
        qInfo("  S21's spectra correlated: r %.5f", r21);
        QVERIFY(r21 > 0.98);
    }

    void aSweepOfLengths()
    {
        // The MMI's length swept over 50 lengths, 8 to 12.9 µm: its cuts the
        // same at each, solved at the first and kept after - each point after
        // it solves none, though the geometry's union leaves a vertex's y a
        // few 1e-16 apart from one length to the next -, the 50 together
        // sooner than one frequency domain's solve at one length; at three
        // of them, S21 within 0.02 dB of the frequency domain's.
        clearEme2DCache();
        QStringList lengths;
        for (int i = 0; i < 50; ++i) lengths << QString::number(8 + 0.1 * i, 'f', 1);
        QElapsedTimer t;
        t.start();
        const Run r = run(modelOf(mmiModel(QStringLiteral("L"), false,
                                           QStringLiteral(R"({"type": "sweep", "parameters": [["L", "%1", ""]]},
                                                       {"type": "wavelength", "wavelengths": "1550[nm]"})")
                                               .arg(lengths.join(QLatin1String(", "))),
                                           QStringLiteral(R"("parameters": [{"name": "L", "expression": "9.8"}])"))));
        const qint64 sweepMs = t.elapsed();
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QCOMPARE(int(r.study.solutions.size()), 50);
        int solvedLater = 0;
        std::vector<double> s21;
        static const QRegularExpression re(QStringLiteral(R"((\d+) distinct cuts \((\d+) of them solved before\))"));
        for (std::size_t i = 0; i < r.study.solutions.size(); ++i) {
            Solution& s = *r.study.solutions[i];
            s21.push_back(global(s, QStringLiteral("eme.S21dB")));
            for (const QString& l : s.log) {
                const QRegularExpressionMatch m = re.match(l);
                if (m.hasMatch() && i > 0) solvedLater += m.captured(1).toInt() - m.captured(2).toInt();
            }
        }
        qint64 fdMs = std::numeric_limits<qint64>::max();
        for (int i : {0, 25, 49}) {
            t.restart();
            const Run one = run(modelOf(mmiModel(lengths[i], true, atWavelengths(QStringLiteral("1550[nm]")))));
            fdMs = std::min(fdMs, t.elapsed());
            QVERIFY2(one.error.isEmpty(), qPrintable(one.error));
            const double fd21 = 10 * std::log10(std::norm(sParameter(*one.solution, QStringLiteral("ewfd"), 2, 1)));
            qInfo("MMI %s µm long: S21 %.4f dB swept, %.4f dB alone, the frequency domain's %.4f dB", qPrintable(lengths[i]), s21[std::size_t(i)],
                  global(*one.solution, QStringLiteral("eme.S21dB")), fd21);
            QVERIFY(std::abs(s21[std::size_t(i)] - fd21) < 0.02);
        }
        qInfo("50 lengths: %.2f s in all, the cuts solved after the first point %d; one frequency domain's solve %.2f s", sweepMs / 1000.0, solvedLater,
              fdMs / 1000.0);
        QCOMPARE(solvedLater, 0);
        // (A sanitized build's times are not its own: its checks, not the
        // solve.)
        if (!slowBuild()) QVERIFY(sweepMs < fdMs);
    }

    void aTaperConverges()
    {
        // Linear tapers from 0.4 to 1.2 µm over 10 and 30 µm: their cells
        // halved from 0.4 µm, S21 moving less each time (a staircase's first
        // order), the finest's |S21|² within 0.01 dB of the frequency
        // domain's.
        for (double len : {10.0, 30.0}) {
            const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "a", "position": ["-2", "-0.2"], "size": ["3", "0.4"]},
                     {"type": "polygon", "name": "taper", "points": [["1", "-0.2"], ["%1", "-0.6"], ["%1", "0.6"], ["1", "0.2"]]},
                     {"type": "rectangle", "name": "b", "position": ["%1", "-0.6"], "size": ["3", "1.2"]})")
                                      .arg(1 + len, 0, 'g', 17);
            const QString length = QString::number(len + 2, 'g', 17);
            std::vector<cd> s21;
            double fd = 0;
            for (const char* cell : {"0.4", "0.2", "0.1", "0.05"}) {
                const Run r = run(modelOf(guideModel(cores, length, 2, false, QStringLiteral("ez"), wholePorts(length, 2),
                                                     QStringLiteral(R"("modes": 20, "resolution": "30", "cell": "%1")").arg(QLatin1String(cell)),
                                                     emeWholePorts(QStringLiteral("TE0")),
                                                     QStringLiteral(R"({"type": "frequency", "frequencies": "193.414489032[THz]"})"))));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                Solution& s = *r.solution;
                s21.push_back(sParameter(s, QStringLiteral("eme"), 2, 1));
                fd = 10 * std::log10(std::norm(sParameter(s, QStringLiteral("ewfd"), 2, 1)));
                qInfo("taper %.0f µm, cells %s µm: S21 %.5f dB, arg %.5f (the frequency domain's %.5f dB)", len, cell, 10 * std::log10(std::norm(s21.back())),
                      std::arg(s21.back()), fd);
            }
            for (std::size_t i = 2; i < s21.size(); ++i) QVERIFY(std::abs(s21[i] - s21[i - 1]) < std::abs(s21[i - 1] - s21[i - 2]));
            QVERIFY(std::abs(10 * std::log10(std::norm(s21.back())) - fd) < 0.01);
        }
    }

    void itsTouchstoneFile()
    {
        // Two wavelengths: a Touchstone file of two ports, a line each, its
        // header saying how it was solved.
        const Run r = run(modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5,
                                            emePhysics(QStringLiteral(R"("modes": 10)")).arg(QStringLiteral("TE0")),
                                            atWavelengths(QStringLiteral("1500[nm], 1600[nm]")))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        SolutionSet set;
        set.solutions = r.study.solutions;
        int ports = 0;
        QString why;
        const QString text = touchstonePorts(set, QStringLiteral("eme"), 0, {}, &ports, &why);
        QVERIFY2(why.isEmpty(), qPrintable(why));
        QCOMPARE(ports, 2);
        QVERIFY2(text.contains(QLatin1String("eigenmode expansion in 2D (the 2D problem as drawn")), qPrintable(text));
        int lines = 0;
        for (const QString& l : text.split(QLatin1Char('\n')))
            if (!l.isEmpty() && !l.startsWith(QLatin1Char('!')) && !l.startsWith(QLatin1Char('#'))) ++lines;
        QCOMPARE(lines, 2);
    }

    void whatItRefuses()
    {
        auto refused = [](const QString& physics, const QString& expected) {
            const Run r = run(modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5, physics)));
            if (!r.error.contains(expected)) qWarning("%s", qPrintable(r.error));
            return r.error.contains(expected);
        };
        // A path, a Periodic Section, an Hz mode asked of Ez, no port.
        QVERIFY(refused(emePhysics(QStringLiteral(R"("axis": "path")")).arg(QStringLiteral("TE0")), QStringLiteral("a path is not offered in a 2D model")));
        QVERIFY(refused(emePhysics(QStringLiteral(R"("modes": 4)"), QStringLiteral(R"({"type": "port", "name": "1", "modes": "TE0"},
                  {"type": "periodic", "from": "1", "to": "2"})")),
                        QStringLiteral("a Periodic Section is not offered in a 2D model yet")));
        QVERIFY(refused(emePhysics(QStringLiteral(R"("modes": 4)")).arg(QStringLiteral("TM0")), QStringLiteral("its mode TM0 is not one of this physics'")));
        QVERIFY(refused(emePhysics(QStringLiteral(R"("modes": 4)"), QString()), QStringLiteral("has no Optical Port")));
        // A step that is not at a frequency.
        const Run st = run(modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5, emePhysics(QStringLiteral(R"("modes": 4)")).arg(QStringLiteral("TE0")),
                                             QStringLiteral(R"({"type": "stationary"})"))));
        QVERIFY2(!st.error.isEmpty(), "a stationary step solved an eigenmode expansion");
    }
};

QTEST_GUILESS_MAIN(TestFemEme2D)
#include "test_fem_eme2d.moc"
