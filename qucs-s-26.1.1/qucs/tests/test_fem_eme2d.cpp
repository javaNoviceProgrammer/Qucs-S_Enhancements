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

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <limits>
#include <optional>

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
    return [=](int, QPointF at, QPointF, EmeMedium* out, QString*) {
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

/// A 90° bend of radius \a R (µm) of a guide \a w wide, of n \a core in
/// oxide: in along +x at y = 0, the arc about (0, R), out along +y at x = R
/// - or, \a right, its mirror image, the arc about (0, -R), out along -y.
/// The frequency domain's (with \a waves) in a box from x = -1 and to
/// y = R + 1, its ports there, PMLs 1.5 µm deep all round it; the expansion
/// along a path through (-1, 0), (R, 0) and (R, R + 1), its window ±\a half
/// and PMLs \a layer deep beyond, \a emeProps more of it. The guide's
/// three pieces its three domains - or, \a merged, one.
QByteArray bendModel(double R, double w, const QString& core, double half, double layer, bool waves, const QString& pol, double hmax,
                     const QString& emeProps, const QString& step, bool right = false, bool merged = false)
{
    const double x0 = -1, x1 = R + half + 1, y0 = -half - 1, y1 = R + 1, d = 1.5;
    auto n = [](double v) { return QString::number(v, 'g', 17); };
    // (y mirrored for a right turn.)
    auto y = [&](double v) { return right ? -v : v; };
    auto rect = [&](const char* name, double x, double yy, double sx, double sy) {
        return QStringLiteral(R"({"type": "rectangle", "name": "%1", "position": ["%2", "%3"], "size": ["%4", "%5"]})")
            .arg(QLatin1String(name), n(x), n(right ? -(yy + sy) : yy), n(sx), n(sy));
    };
    auto quarter = [&](const char* name, double radius) {
        return QStringLiteral(R"({"type": "circle", "name": "%1", "center": ["0", "%2"], "radius": "%3", "sector": "90", "rotation": "%4"})")
            .arg(QLatin1String(name), n(y(R)), n(radius), right ? QStringLiteral("0") : QStringLiteral("-90"));
    };
    QStringList geometry{rect("frame", x0 - d, y0 - d, x1 - x0 + 2 * d, y1 - y0 + 2 * d),
                         rect("box", x0, y0, x1 - x0, y1 - y0),
                         rect("in", x0 - d, -w / 2, -(x0 - d), w),
                         quarter("outer", R + w / 2),
                         quarter("inner", R - w / 2),
                         QStringLiteral(R"({"type": "difference", "name": "arc", "input": ["outer"], "tools": ["inner"]})"),
                         rect("out", R - w / 2, R, w, y1 + d - R)};
    if (merged) geometry << QStringLiteral(R"({"type": "union", "name": "guide", "input": ["in", "arc", "out"]})");
    // (The box's corners, y ascending.)
    const double b0 = std::min(y(y0), y(y1)), b1 = std::max(y(y0), y(y1));
    const QString fd = QStringLiteral(R"({"type": "waves", "tag": "ewfd", "enabled": %1, "polarization": "%2", "order": "2", "features": [
                      {"type": "pml", "selection": {"all": true, "except": {"box": [%3, %4, %5, %6]}}},
                      {"type": "port", "name": "1", "selection": {"box": [%3, %4, %3, %6]}},
                      {"type": "port", "name": "2", "selection": {"box": [%3, %7, %5, %7]}}]})")
                           .arg(waves ? QStringLiteral("true") : QStringLiteral("false"), pol, n(x0), n(b0), n(x1), n(b1), n(y(y1)));
    const QString eme = QStringLiteral(R"({"type": "eme", "tag": "eme", "polarization": "%1", "axis": "path",
                      "points": [["%2", "0"], ["%3", "0"], ["%3", "%4"]], "radius": "%3", "window": "box", "across": ["-%5", "%5"],
                      "sides": "pml", "absorberthickness": "%6", %7,
                      "features": [{"type": "port", "name": "1", "end": "start", "modes": "%8"},
                                   {"type": "port", "name": "2", "end": "end", "modes": "%8"}]})")
                            .arg(pol, n(x0), n(R), n(y(y1)), n(half), n(layer), emeProps,
                                 pol == QLatin1String("hz") ? QStringLiteral("TM0") : QStringLiteral("TE0"));
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [%1, {"type": "form union"}],
        "materials": [{"label": "oxide", "n": "1.444", "selection": {"all": true}},
                      {"label": "core", "n": "%2", "selection": {"only": [%7]}}],
        "physics": [%3, %4],
        "mesh": {"size": "fine", "custom": true, "hmax": "%5"}}],
      "studies": [{"type": "study", "steps": [%6]}]})json")
        .arg(geometry.join(QLatin1String(",\n                     ")), core, fd, eme, n(hmax), step,
             merged ? QStringLiteral(R"("guide")") : QStringLiteral(R"("in", "arc", "out")"))
        .toUtf8();
}

/// A Bragg grating: a guide 0.8 µm wide of n 1.8 in oxide between metal
/// walls ±2 µm, \a drawn periods of \a period µm drawn in it from x = 1 µm
/// (n 1.81 their first half, the guide's own the rest), 1 µm of plain guide
/// after them; the expansion's \a periodic section, with \a periods, over
/// the first of them (none: 0). With \a waves, the frequency domain's too,
/// its ports at the ends, PMLs beyond.
QByteArray gratingModel(int drawn, double period, long long periods, bool waves, const QString& emeProps, const QString& step, double hmax = 0.06)
{
    auto n = [](double v) { return QString::number(v, 'g', 17); };
    const double L = 2 + drawn * period;
    const QString geometry = QStringLiteral(R"({"type": "rectangle", "name": "frame", "position": ["-2", "-2"], "size": ["%1", "4"]},
                     {"type": "rectangle", "name": "box", "position": ["0", "-2"], "size": ["%2", "4"]},
                     {"type": "rectangle", "name": "guide", "position": ["-2", "-0.4"], "size": ["%1", "0.8"]},
                     {"type": "rectangle", "name": "tooth", "position": ["1", "-0.4"], "size": ["%3", "0.8"]},
                     {"type": "array", "name": "teeth", "input": ["tooth"], "count": ["%4", "1"], "displacement": ["%5", "0"]})")
                                 .arg(n(L + 4), n(L), n(period / 2))
                                 .arg(drawn)
                                 .arg(n(period));
    const QString fd = QStringLiteral(R"({"type": "waves", "tag": "ewfd", "enabled": %1, "polarization": "ez", "order": "2", "features": [
                      {"type": "pml", "selection": {"all": true, "except": {"box": [0, -2, %2, 2]}}},
                      {"type": "port", "name": "1", "selection": {"box": [0, -2, 0, 2]}},
                      {"type": "port", "name": "2", "selection": {"box": [%2, -2, %2, 2]}}]})")
                           .arg(waves ? QStringLiteral("true") : QStringLiteral("false"), n(L));
    const QString section = periods > 0 ? QStringLiteral(R"(, {"type": "periodic", "label": "grating", "from": "1", "to": "%1", "periods": "%2"})")
                                              .arg(n(1 + period))
                                              .arg(periods)
                                        : QString();
    const QString eme = QStringLiteral(R"({"type": "eme", "tag": "eme", "polarization": "ez", "from": "0", "to": "%1", "window": "box", "across": ["-2", "2"], %2,
                      "features": [{"type": "port", "name": "1", "end": "start", "modes": "TE0"},
                                   {"type": "port", "name": "2", "end": "end", "modes": "TE0"}%3]})")
                            .arg(n(L), emeProps, section);
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [%1, {"type": "form union"}],
        "materials": [{"label": "oxide", "n": "1.444", "selection": {"all": true}},
                      {"label": "core", "n": "1.8", "selection": {"only": ["guide"]}},
                      {"label": "tooth", "n": "1.81", "selection": {"only": ["teeth"]}}],
        "physics": [%2, %3],
        "mesh": {"size": "fine", "custom": true, "hmax": "%4"}}],
      "studies": [{"type": "study", "steps": [%5]}]})json")
        .arg(geometry, fd, eme, n(hmax), step)
        .toUtf8();
}

/// Two fields out of the plane compared at \a points: the expansion's
/// (eme.<v>) against the frequency domain's (ewfd.<v>) - their correlation
/// |Σ e w*| / √(Σ|e|² Σ|w|²), the ratio Σ e w* / Σ |w|², and the worst
/// |e - ratio w| over the largest |w|.
struct FieldMatch {
    double correlation = 0, worst = 0;
    cd ratio;
    int points = 0;
};
FieldMatch compareFields(const Solution& s, const QString& v, const std::vector<QPointF>& points)
{
    const Locator locator(s.mesh());
    auto at = [&](const QString& tag, QPointF p) {
        const QString name = tag + QLatin1Char('.') + v;
        const std::optional<double> re = evaluateAt(s, locator, name, p), im = evaluateAt(s, locator, name + QStringLiteral("_im"), p);
        return re && im ? cd(*re, *im) : cd(NAN, NAN);
    };
    std::vector<std::pair<cd, cd>> pairs;
    cd ew = 0;
    double ee = 0, ww = 0;
    for (QPointF p : points) {
        const cd e = at(QStringLiteral("eme"), p), w = at(QStringLiteral("ewfd"), p);
        if (!std::isfinite(e.real()) || !std::isfinite(w.real())) continue;
        pairs.push_back({e, w});
        ew += e * std::conj(w);
        ee += std::norm(e);
        ww += std::norm(w);
    }
    FieldMatch m;
    m.points = int(pairs.size());
    if (!(ee > 0 && ww > 0)) return m;
    m.correlation = std::abs(ew) / std::sqrt(ee * ww);
    m.ratio = ew / ww;
    double peak = 0;
    for (const auto& [e, w] : pairs) {
        m.worst = std::max(m.worst, std::abs(e - m.ratio * w));
        peak = std::max(peak, std::abs(w));
    }
    m.worst /= peak;
    return m;
}

/// A field \a name (its _im too) of \a s at \a p: NaN outside the mesh.
cd fieldAt(const Solution& s, const Locator& locator, const QString& name, QPointF p)
{
    const std::optional<double> re = evaluateAt(s, locator, name, p), im = evaluateAt(s, locator, name + QStringLiteral("_im"), p);
    return re && im ? cd(*re, *im) : cd(NAN, NAN);
}

/// Of a spectrum \a r at wavelengths \a lambda (ascending), its main lobe:
/// its peak, and its edges where it falls to half of it (linearly between
/// samples); false if it does not fall to half both sides.
bool stopBand(const std::vector<double>& lambda, const std::vector<double>& r, double* peak, double* lo, double* hi)
{
    const std::size_t p = std::size_t(std::max_element(r.begin(), r.end()) - r.begin());
    *peak = r[p];
    const double half = r[p] / 2;
    std::size_t i = p, j = p;
    while (i > 0 && r[i - 1] > half) --i;
    while (j + 1 < r.size() && r[j + 1] > half) ++j;
    if (i == 0 || j + 1 == r.size()) return false;
    *lo = lambda[i - 1] + (half - r[i - 1]) / (r[i] - r[i - 1]) * (lambda[i] - lambda[i - 1]);
    *hi = lambda[j] + (half - r[j]) / (r[j + 1] - r[j]) * (lambda[j + 1] - lambda[j]);
    return true;
}

/// A transfer matrix's reflectance of \a periods periods of \a period, the
/// first half of each of index \a nb, the rest and the media before and
/// after of \a na, at \a lambda (in \a period's unit): at normal
/// incidence, the layers' characteristic matrices multiplied.
double transferMatrixR(double na, double nb, double period, long long periods, double lambda)
{
    using M2 = std::array<cd, 4>;
    const cd j(0, 1);
    auto layer = [&](double n, double d) {
        const double delta = 2 * M_PI / lambda * n * d;
        return M2{std::cos(delta), j * std::sin(delta) / n, j * n * std::sin(delta), std::cos(delta)};
    };
    auto times = [](const M2& a, const M2& b) {
        return M2{a[0] * b[0] + a[1] * b[2], a[0] * b[1] + a[1] * b[3], a[2] * b[0] + a[3] * b[2], a[2] * b[1] + a[3] * b[3]};
    };
    const M2 one = times(layer(nb, period / 2), layer(na, period / 2));
    M2 m{1, 0, 0, 1};
    for (long long k = 0; k < periods; ++k) m = times(m, one);
    const cd num = na * m[0] + na * na * m[1] - m[2] - na * m[3], den = na * m[0] + na * na * m[1] + m[2] + na * m[3];
    return std::norm(num / den);
}

/// A guide 0.8 µm wide of n 2 in oxide, 2 µm long, then two of 0.8 µm (its
/// centre 0.5 µm off the axis) and 0.4 µm (1.3 µm off, the other side),
/// 2 µm long, between metal walls ±2 µm: along +x, or (\a alongY) the same
/// turned a quarter turn about the origin, along +y - its cross-section's
/// u (+y along x) -x there. Its ports: the whole start, the end's upper
/// half (u from 0 to 2) and its lower - their intervals given in the
/// model's coordinate across the axis (y along x, x along y).
QByteArray junctionModel(bool alongY)
{
    // (x, y, width, height) along x; turned, (-y - height, x, height, width).
    struct R {
        const char* name;
        double x, y, w, h;
    };
    const R rects[] = {{"clad", 0, -2, 4, 4}, {"in", 0, -0.4, 2, 0.8}, {"upper", 2, 0.1, 2, 0.8}, {"lower", 2, -1.5, 2, 0.4}};
    QStringList items;
    for (const R& r : rects) {
        const double px = alongY ? -r.y - r.h : r.x, py = alongY ? r.x : r.y, w = alongY ? r.h : r.w, h = alongY ? r.w : r.h;
        items << QStringLiteral(R"({"type": "rectangle", "name": "%1", "position": ["%2", "%3"], "size": ["%4", "%5"]})")
                     .arg(QLatin1String(r.name))
                     .arg(px, 0, 'g', 17)
                     .arg(py, 0, 'g', 17)
                     .arg(w, 0, 'g', 17)
                     .arg(h, 0, 'g', 17);
    }
    return QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [%1, {"type": "form union"}],
        "materials": [{"label": "oxide", "n": "1.444", "selection": {"all": true}},
                      {"label": "core", "n": "2", "selection": {"only": ["in", "upper", "lower"]}}],
        "physics": [{"type": "eme", "tag": "eme", "axis": "%2", "modes": 20, "resolution": "30", "features": [
                      {"type": "port", "name": "1", "end": "start", "modes": "TE0"},
                      {"type": "port", "name": "2", "end": "end", "window": "box", "across": [%3], "modes": "TE0"},
                      {"type": "port", "name": "3", "end": "end", "window": "box", "across": [%4], "modes": "TE0"}]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "wavelength", "wavelengths": "1550[nm]"}]}]})json")
        .arg(items.join(QLatin1String(", ")), alongY ? QStringLiteral("y") : QStringLiteral("x"),
             alongY ? QStringLiteral(R"("-2", "0")") : QStringLiteral(R"("0", "2")"), alongY ? QStringLiteral(R"("0", "2")") : QStringLiteral(R"("-2", "0")"))
        .toUtf8();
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
        // (their modes a basis of what radiates) or absorbing layers, 1.5 µm
        // deep; the frequency domain's PMLs 1.5 µm beyond its window; what
        // radiates gone from both. |S21|² within 1e-4 (Ez) and 4e-4 (Hz),
        // |S11|² within 2 %; Rall + Tall what is not radiated, Rall at least
        // |S11|². (With a PML of R 1e-6 Hz's |S21|² came out 6e-3 under the
        // frequency domain's, its two projections 3 % apart, |S11|² 30 % over
        // it in Ez; R 1e-3 now. With no PML at all - its σ0 nought, a metal
        // wall 1.5 µm further out - Ez's |S21|² is 6.6e-4 off.)
        const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "a", "position": ["-2", "-0.2"], "size": ["4.5", "0.4"]},
                     {"type": "rectangle", "name": "b", "position": ["2.5", "-0.5"], "size": ["4.5", "1"]})");
        for (const char* sides : {"pml", "absorbing"})
            for (const char* pol : {"ez", "hz"}) {
                const bool hz = QByteArray(pol) == "hz";
                const Run r = run(modelOf(guideModel(cores, QStringLiteral("5"), 2, true, QString::fromLatin1(pol), wholePorts(QStringLiteral("5"), 3.5),
                                                     QStringLiteral(R"("modes": 60, "resolution": "30", "sides": "%1", "absorberthickness": "1.5")").arg(QLatin1String(sides)),
                                                     emeWholePorts(hz ? QStringLiteral("TM0") : QStringLiteral("TE0")),
                                                     QStringLiteral(R"({"type": "frequency", "frequencies": "193.414489032[THz]"})"))));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                Solution& s = *r.solution;
                const double fd21 = std::norm(sParameter(s, QStringLiteral("ewfd"), 2, 1)), e21 = std::norm(sParameter(s, QStringLiteral("eme"), 2, 1));
                const double fd11 = std::norm(sParameter(s, QStringLiteral("ewfd"), 1, 1)), e11 = std::norm(sParameter(s, QStringLiteral("eme"), 1, 1));
                const double rall = global(s, QStringLiteral("eme.Rall")), tall = global(s, QStringLiteral("eme.Tall"));
                qInfo("open, %s walls, %s: |S21|² %.6f, the frequency domain's %.6f; |S11|² %.4e (%.4e); Rall %.4e, Tall %.6f", sides, pol, e21, fd21, e11,
                      fd11, rall, tall);
                QVERIFY(std::abs(e21 - fd21) < (hz ? 4e-4 : 1e-4));
                QVERIFY(std::abs(e11 - fd11) < 0.02 * fd11);
                QVERIFY(rall >= e11 - 1e-9);
                QVERIFY(rall + tall > 0.95 && rall + tall < 1);
            }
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
        // header saying how it was solved; its numbers each snapshot's S
        // (S11 S21 S12 S22, real and imaginary). Each snapshot's numbers
        // kept read back: its S, and its power back - Rall - as its globals.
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
        std::vector<std::vector<double>> rows;
        for (const QString& l : text.split(QLatin1Char('\n'))) {
            if (l.isEmpty() || l.startsWith(QLatin1Char('!')) || l.startsWith(QLatin1Char('#'))) continue;
            std::vector<double> row;
            for (const QString& v : l.split(QLatin1Char(' '), Qt::SkipEmptyParts)) row.push_back(v.toDouble());
            QCOMPARE(int(row.size()), 9);
            rows.push_back(row);
        }
        QCOMPARE(int(rows.size()), 2);
        Solution& s = *r.solution;
        int fi = -1;
        for (int f = 0; f < int(s.fields().size()); ++f)
            if (s.fields()[std::size_t(f)].tag == QLatin1String("eme")) fi = f;
        QVERIFY(fi >= 0);
        for (int k = 0; k < s.snapshotCount(); ++k) {
            s.select(k);
            const std::vector<double>* row = nullptr;
            for (const std::vector<double>& rw : rows)
                if (std::abs(rw[0] - s.snapshotFrequency(k)) < 1e-6 * rw[0]) row = &rw;
            QVERIFY(row);
            const int cells[4][2] = {{1, 1}, {2, 1}, {1, 2}, {2, 2}};
            for (int c = 0; c < 4; ++c) {
                const cd v = sParameter(s, QStringLiteral("eme"), cells[c][0], cells[c][1]);
                QVERIFY(std::abs(cd((*row)[std::size_t(1 + 2 * c)], (*row)[std::size_t(2 + 2 * c)]) - v) < 1e-9 + 1e-6 * std::abs(v));
            }
            EmeResult back;
            QVERIFY(emeResultOfNumbers(s.fields()[std::size_t(fi)].extra, &back));
            QCOMPARE(int(back.back.size()), 2);
            QVERIFY(std::abs(back.S(1, 0) - sParameter(s, QStringLiteral("eme"), 2, 1)) < 1e-15);
            QVERIFY(std::abs(back.back[0] - global(s, QStringLiteral("eme.Rall"))) < 1e-15);
            QVERIFY(std::abs(back.balance[0] - back.back[0] - global(s, QStringLiteral("eme.Tall"))) < 1e-15);
            // Kept before the power back was: read, without it; a power back
            // not finite dropped, the rest read.
            const std::vector<double>& kept = s.fields()[std::size_t(fi)].extra;
            EmeResult older, broken;
            QVERIFY(emeResultOfNumbers(std::vector<double>(kept.begin(), kept.end() - 2), &older));
            QVERIFY(older.back.empty());
            QVERIFY(std::abs(older.S(1, 0) - back.S(1, 0)) == 0 && older.balance == back.balance);
            QVERIFY(!emeResultOfNumbers(std::vector<double>(kept.begin(), kept.end() - 1), &older));
            std::vector<double> nan = kept;
            nan[nan.size() - 1] = NAN;
            QVERIFY(emeResultOfNumbers(nan, &broken));
            QVERIFY(broken.back.empty());
            QVERIFY(broken.balance == back.balance);
        }
    }

    void alongYAsAlongX()
    {
        // A guide into two of different widths, either side of the axis: along
        // +x and turned a quarter turn, along +y, the same S - its port on
        // the upper half (u from 0 to 2) taking the wider guide in both, not
        // the other side's (S21 and S31 apart). Its device's ends the
        // geometry's along each.
        Run run1 = run(modelOf(junctionModel(false)));
        clearEme2DCache();
        Run run2 = run(modelOf(junctionModel(true)));
        QVERIFY2(run1.error.isEmpty(), qPrintable(run1.error));
        QVERIFY2(run2.error.isEmpty(), qPrintable(run2.error));
        Solution& x = *run1.solution;
        Solution& y = *run2.solution;
        const double s21 = std::norm(sParameter(x, QStringLiteral("eme"), 2, 1)), s31 = std::norm(sParameter(x, QStringLiteral("eme"), 3, 1));
        qInfo("along x: |S21|² %.6f, |S31|² %.6f; along y: %.6f, %.6f", s21, s31, std::norm(sParameter(y, QStringLiteral("eme"), 2, 1)),
              std::norm(sParameter(y, QStringLiteral("eme"), 3, 1)));
        QVERIFY(s21 > s31 + 0.1);
        for (int i = 1; i <= 3; ++i)
            for (int j = 1; j <= 3; ++j) {
                const cd a = sParameter(x, QStringLiteral("eme"), i, j), b = sParameter(y, QStringLiteral("eme"), i, j);
                QVERIFY2(std::abs(a - b) < 1e-6, qPrintable(QStringLiteral("S%1%2").arg(i).arg(j)));
            }
    }

    void aGradedGuide()
    {
        // A guide 0.8 µm wide whose index grows along it, 1.8 + 0.1 (s/10)²
        // over 10 µm (oxide about it, metal walls ±2 µm): cut in cells 0.1 µm
        // long - the material's signature telling them apart -, it passes
        // all, S21's phase that of ∫ β ds (the slab's TE0 at each s) within
        // 0.01 rad (2e-4, the same in cells of 0.05 µm). Its cells all taken
        // for one cut, the first's, it is 0.32 rad off; two cells, the
        // fewest a graded stretch is cut in, 0.08 rad (a linear grading's
        // 0.0014).
        const QByteArray json = slabModel(0.8, QStringLiteral("1.8 + 0.1*(x/10[um])^2"), QStringLiteral("1.444"), 2, 10,
                                          emePhysics(QStringLiteral(R"("modes": 10, "resolution": "30", "cell": "0.1")")).arg(QStringLiteral("TE0")));
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const cd s21 = sParameter(s, QStringLiteral("eme"), 2, 1);
        const double lambda = 1.55, k0 = 2 * M_PI / lambda;
        double phase = 0;
        const int n = 2000;
        for (int i = 0; i < n; ++i) {
            const double x = 10.0 * (i + 0.5) / n;
            phase += k0 * slabMode(1.8 + 0.1 * (x / 10) * (x / 10), 1.444, 0.8, lambda, false) * 10.0 / n;
        }
        const double off = std::arg(s21 * std::exp(cd(0, phase)));
        qInfo("graded: |S21| %.6f, its phase %.4f rad from ∫ β ds (%.4f rad)", std::abs(s21), off, phase);
        QVERIFY(std::abs(s21) > 0.999);
        QVERIFY(std::abs(off) < 0.01);
    }

    void aLossyGuide()
    {
        // A slab 0.8 µm wide of n 1.8 - jκ in oxide, metal walls ±3 µm, 10
        // µm long: its port mode's loss the slab's, first order in κ -
        // |S21|² e^(-2 k0 κ ∂neff/∂n L) - within 1 % of what it loses, a κ
        // of 1e-6 and of 2e-7 (β's imaginary part 5e-7 and 1e-7 of it,
        // kept).
        const double lambda = 1.55e-6, k0 = 2 * M_PI / lambda, L = 10e-6;
        for (const char* pol : {"ez", "hz"}) {
            const bool hz = QByteArray(pol) == "hz";
            const double dn = (slabMode(1.8 + 1e-4, 1.444, 0.8e-6, lambda, hz) - slabMode(1.8 - 1e-4, 1.444, 0.8e-6, lambda, hz)) / 2e-4;
            for (double kappa : {1e-6, 2e-7}) {
                QByteArray json = slabModel(0.8, QStringLiteral("1.8"), QStringLiteral("1.444"), 3, 10,
                                            emePhysics(QStringLiteral(R"("polarization": "%1", "modes": 10, "resolution": "40")").arg(QLatin1String(pol)))
                                                .arg(hz ? QStringLiteral("TM0") : QStringLiteral("TE0")));
                json.replace("\"label\": \"core\", \"n\": \"1.8\"", "\"label\": \"core\", \"n\": \"1.8\", \"kappa\": \"" + QByteArray::number(kappa) + "\"");
                const Run r = run(modelOf(json));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                Solution& s = *r.solution;
                const double loss = -std::log(std::norm(sParameter(s, QStringLiteral("eme"), 2, 1))), expected = 2 * k0 * kappa * dn * L;
                qInfo("%s, κ %.0e: it loses %.4e of the power, the slab's first order %.4e", pol, kappa, loss, expected);
                QVERIFY(std::abs(loss / expected - 1) < 0.01);
                QVERIFY(!s.log.join(QLatin1Char('\n')).contains(QStringLiteral("below nought")));
            }
        }
        // A κ below nought - a gain - taken as none, and said.
        QByteArray json = slabModel(0.8, QStringLiteral("1.8"), QStringLiteral("1.444"), 3, 10, emePhysics(QStringLiteral(R"("modes": 10)")).arg(QStringLiteral("TE0")));
        json.replace("\"label\": \"core\", \"n\": \"1.8\"", "\"label\": \"core\", \"n\": \"1.8\", \"kappa\": \"-1e-6\"");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY(std::abs(std::norm(sParameter(*r.solution, QStringLiteral("eme"), 2, 1)) - 1) < 1e-9);
        const QString log = r.solution->log.join(QLatin1Char('\n'));
        QVERIFY2(log.contains(QStringLiteral("domain 2: its κ is below nought - a gain, which is not modelled")), qPrintable(log));
    }

    void aModeNearItsCutOffInAPml()
    {
        // A slab 0.8 µm wide of n 1.8 in oxide, PMLs beyond its window ±2
        // µm, 100 µm long, fed in its TM1 (n 1.449, near its cut-off): its
        // tail in the PMLs gives β a growth of 5e-4 of it (1.5e-4 with them
        // 2.5 µm deep), the layers' and not the guide's - taken for none,
        // |S21|² 1. (Kept, it grew 90 % and 20 %.)
        for (const char* T : {"1", "2.5"}) {
            const Run r = run(modelOf(slabModel(0.8, QStringLiteral("1.8"), QStringLiteral("1.444"), 2, 100,
                                                emePhysics(QStringLiteral(R"("polarization": "hz", "modes": 20, "resolution": "30", "sides": "pml", )"
                                                                          R"("absorberthickness": "%1")")
                                                               .arg(QLatin1String(T)))
                                                    .arg(QStringLiteral("TM1")))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            const double s21 = std::norm(sParameter(s, QStringLiteral("eme"), 2, 1));
            qInfo("PMLs %s µm deep: TM1 at %.6f, |S21|² - 1 %.1e", T, global(s, QStringLiteral("eme.neff_1_TM1")), s21 - 1);
            QVERIFY(std::abs(s21 - 1) < 1e-9);
        }
    }

    void tooFewModes()
    {
        // A guide 0.8 µm wide between metal walls ±4 µm, its cut's modes
        // ten, all propagating (some fifteen do): warned of - lossless or
        // its core lossy (a material's loss kept in β, the mode still
        // propagating); not with forty. Nor with ten in a window ±2 µm
        // with PMLs 2.5 µm deep beyond: its last modes the layers'
        // radiation, decaying by 0.06 of β and more - not propagating ones.
        struct Row {
            int modes;
            double kappa;
            bool pml;
        };
        for (const Row& row : {Row{10, 0, false}, Row{10, 1e-8, false}, Row{10, 1e-4, false}, Row{40, 1e-6, false}, Row{10, 0, true}}) {
            const QString props = row.pml ? QStringLiteral(R"("modes": %1, "resolution": "30", "sides": "pml", "absorberthickness": "2.5")")
                                          : QStringLiteral(R"("modes": %1, "resolution": "30")");
            QByteArray json = slabModel(0.8, QStringLiteral("1.8"), QStringLiteral("1.444"), row.pml ? 2 : 4, 5,
                                        emePhysics(props.arg(row.modes)).arg(QStringLiteral("TE0")));
            json.replace("\"label\": \"core\", \"n\": \"1.8\"", "\"label\": \"core\", \"n\": \"1.8\", \"kappa\": \"" + QByteArray::number(row.kappa) + "\"");
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            const bool warned = r.solution->log.join(QLatin1Char('\n')).contains(QStringLiteral("all of them propagating"));
            qInfo("%d modes, κ %g%s: %s", row.modes, row.kappa, row.pml ? ", PMLs" : "", warned ? "warned" : "not warned");
            QCOMPARE(warned, row.modes == 10 && !row.pml);
        }
    }

    void aGainIsSaid()
    {
        // κ below nought - a gain - taken as none and said, once a domain
        // over two wavelengths: the oxide's a constant (its two domains,
        // either side of the core), the core's an expression of x; the
        // expansion's |S21|² 1.
        QByteArray json = slabModel(0.8, QStringLiteral("1.8"), QStringLiteral("1.444"), 3, 10, emePhysics(QStringLiteral(R"("modes": 10)")).arg(QStringLiteral("TE0")),
                                    atWavelengths(QStringLiteral("1550[nm], 1560[nm]")));
        json.replace("\"label\": \"clad\", \"n\": \"1.444\"", "\"label\": \"clad\", \"n\": \"1.444\", \"kappa\": \"-1e-6\"");
        json.replace("\"label\": \"core\", \"n\": \"1.8\"", "\"label\": \"core\", \"n\": \"1.8\", \"kappa\": \"-1e-6*(1 + 0.001*x/1[um])\"");
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY(std::abs(std::norm(sParameter(*r.solution, QStringLiteral("eme"), 2, 1)) - 1) < 1e-9);
        const QString log = r.solution->log.join(QLatin1Char('\n'));
        QCOMPARE(int(log.count(QStringLiteral("below nought"))), 3);
        for (int d = 1; d <= 3; ++d) QVERIFY2(log.contains(QStringLiteral("domain %1: its κ is below nought").arg(d)), qPrintable(log));
        // The frequency domain's guide, its core's κ -1e-3: what it puts
        // through the same as a lossless core's.
        const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "a", "position": ["-2", "-0.2"], "size": ["9", "0.4"]})");
        std::vector<double> through;
        for (const char* kappa : {"0", "-1e-3"}) {
            QByteArray fd = guideModel(cores, QStringLiteral("5"), 2.1, false, QStringLiteral("ez"), wholePorts(QStringLiteral("5"), 2.1),
                                       QStringLiteral(R"("modes": 10)"), emeWholePorts(QStringLiteral("TE0")),
                                       QStringLiteral(R"({"type": "frequency", "frequencies": "193.414489032[THz]"})"), 0.1);
            QVERIFY(fd.contains("\"label\": \"core\", \"n\": \"2\""));
            fd.replace("\"label\": \"core\", \"n\": \"2\"", QByteArray("\"label\": \"core\", \"n\": \"2\", \"kappa\": \"") + kappa + "\"");
            const Run w = run(modelOf(fd));
            QVERIFY2(w.error.isEmpty(), qPrintable(w.error));
            through.push_back(std::norm(sParameter(*w.solution, QStringLiteral("ewfd"), 2, 1)));
            QCOMPARE(w.solution->log.join(QLatin1Char('\n')).contains(QStringLiteral("below nought")), QByteArray(kappa) != "0");
        }
        qInfo("the frequency domain's |S21|²: %.9f lossless, %.9f with κ -1e-3", through[0], through[1]);
        QVERIFY(std::abs(through[1] - through[0]) < 1e-12);
    }

    void portModesByNumber()
    {
        // A straight slab whose ports take its cut's first two modes by number
        // (1, 2): four port modes, each through into its own, none into the
        // other; eme.neff_1_TE0 the slab's.
        const Run r = run(modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5,
                                            emePhysics(QStringLiteral(R"("modes": 10, "resolution": "30")"),
                                                       QStringLiteral(R"({"type": "port", "name": "1", "end": "start", "modes": "1, 2"},
                  {"type": "port", "name": "2", "end": "end", "modes": "1, 2"})")))));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        Solution& s = *r.solution;
        const double neff = global(s, QStringLiteral("eme.neff_1_TE0"));
        qInfo("by number: neff_1_TE0 %.9f (the slab's %.9f); |S31| %.6f |S42| %.6f |S41| %.1e |S21| %.1e", neff, slabMode(2, 1.444, 0.4, 1.55, false),
              std::abs(sParameter(s, QStringLiteral("eme"), 3, 1)), std::abs(sParameter(s, QStringLiteral("eme"), 4, 2)),
              std::abs(sParameter(s, QStringLiteral("eme"), 4, 1)), std::abs(sParameter(s, QStringLiteral("eme"), 2, 1)));
        QVERIFY(std::abs(neff - slabMode(2, 1.444, 0.4, 1.55, false)) < 1e-6);
        QVERIFY(std::abs(std::abs(sParameter(s, QStringLiteral("eme"), 3, 1)) - 1) < 1e-6);
        QVERIFY(std::abs(std::abs(sParameter(s, QStringLiteral("eme"), 4, 2)) - 1) < 1e-6);
        QVERIFY(std::abs(sParameter(s, QStringLiteral("eme"), 4, 1)) < 1e-6);
        QVERIFY(std::abs(sParameter(s, QStringLiteral("eme"), 2, 1)) < 1e-6);
    }

    void theFieldInThePlane()
    {
        // The closed butt joint's field out of the plane, built from its two
        // cells' modes, against the frequency domain's at points 0.25 µm
        // along and 0.1 µm across the device: the same field - the fed
        // port mode normalized as the frequency domain's port is -, within
        // 2 % of its peak at every point; none before the device's start.
        // Fed from the end (its first port not excited, in both) the same,
        // Hz's too - the backward wave's Hz turned. Its norm (normE, normH)
        // its magnitude.
        const QString cores = QStringLiteral(R"({"type": "rectangle", "name": "a", "position": ["-2", "-0.2"], "size": ["4.5", "0.4"]},
                     {"type": "rectangle", "name": "b", "position": ["2.5", "-0.5"], "size": ["4.5", "1"]})");
        std::vector<QPointF> points;
        for (int i = 1; i < 20; ++i)
            for (int k = -20; k <= 20; ++k) points.push_back({0.25 * i, 0.1 * k});
        const QString first = QStringLiteral(R"({"type": "port", "name": "1", )");
        for (const char* pol : {"ez", "hz"})
            for (bool fromEnd : {false, true}) {
                const bool hz = QByteArray(pol) == "hz";
                QString fdPorts = wholePorts(QStringLiteral("5"), 2.1), emePorts = emeWholePorts(hz ? QStringLiteral("TM0") : QStringLiteral("TE0"));
                if (fromEnd) {
                    fdPorts.replace(first, first + QStringLiteral(R"("excite": false, )"));
                    emePorts.replace(first, first + QStringLiteral(R"("excite": false, )"));
                }
                const Run r = run(modelOf(guideModel(cores, QStringLiteral("5"), 2.1, false, QString::fromLatin1(pol), fdPorts,
                                                     QStringLiteral(R"("modes": 40, "resolution": "30")"), emePorts,
                                                     QStringLiteral(R"({"type": "frequency", "frequencies": "193.414489032[THz]"})"))));
                QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
                const Solution& s = *r.solution;
                const QString v = hz ? QStringLiteral("Hz") : QStringLiteral("Ez");
                const FieldMatch m = compareFields(s, v, points);
                qInfo("%s, fed from the %s: the field in the plane at %d points - correlation %.6f, over the frequency domain's %.6f%+.6fi, worst %.2e "
                      "of its peak",
                      pol, fromEnd ? "end" : "start", m.points, m.correlation, m.ratio.real(), m.ratio.imag(), m.worst);
                QCOMPARE(m.points, int(points.size()));
                QVERIFY(m.correlation > 0.9999);
                QVERIFY(std::abs(m.ratio - 1.0) < 1e-3);
                QVERIFY(m.worst < 0.02);
                const Locator locator(s.mesh());
                const std::optional<double> before = evaluateAt(s, locator, QStringLiteral("eme.") + v, {-1, 0});
                QVERIFY(before && *before == 0);
                const QString norm = hz ? QStringLiteral("eme.normH") : QStringLiteral("eme.normE");
                double worst = 0, peak = 0;
                for (QPointF p : points) {
                    const cd f = fieldAt(s, locator, QStringLiteral("eme.") + v, p);
                    const std::optional<double> n = evaluateAt(s, locator, norm, p);
                    QVERIFY(n);
                    worst = std::max(worst, std::abs(*n - std::abs(f)));
                    peak = std::max(peak, std::abs(f));
                }
                qInfo("  %s against |%s|: %.1e of its peak at worst", qPrintable(norm), qPrintable(v), worst / peak);
                QVERIFY(worst < 1e-9 * peak);
            }
    }

    void aBendAgainstTheFrequencyDomain()
    {
        // A 90° bend of radius 5 µm, a guide 0.8 µm wide of n 1.8 in oxide:
        // the expansion along a path - straight, the arc, straight -, its
        // window ±2 µm and PMLs 1.5 µm deep, its cuts in the arc of the
        // bend's frame (r/R its pt and q times, pn over); the frequency
        // domain's in a box, PMLs all round. |S21|² - what the bend
        // radiates, some 2.5 dB (Ez) and 3.5 dB (Hz) - within 0.01 dB, |S11|
        // under 2e-4 (the frequency domain's 8e-5 and 4.5e-5), and the field
        // within 1 µm of the guide's centre line the same. (Hz's |S21|²
        // within 0.001 dB of it with PMLs 1 to 2.5 µm deep - its guide's TM1,
        // near its cut-off, growing by 5e-4 of its β there, taken forward;
        // taken for a backward wave, |S11| was 3e-3 to 5e-2 and |S21|² moved
        // 0.18 dB.)
        std::vector<QPointF> points;
        for (int i = 0; i <= 88; ++i)
            for (int k = 0; k <= 89; ++k) {
                const double x = -0.9 + 0.1 * i, y = -2.9 + 0.1 * k;
                const double d = x < 0 ? std::abs(y) : y > 5 ? std::abs(x - 5) : std::abs(std::hypot(x, y - 5) - 5);
                if (d <= 1) points.push_back({x, y});
            }
        for (const char* pol : {"ez", "hz"}) {
            const bool hz = QByteArray(pol) == "hz";
            const Run r = run(modelOf(bendModel(5, 0.8, QStringLiteral("1.8"), 2, 1.5, true, QString::fromLatin1(pol), 0.06,
                                                QStringLiteral(R"("modes": 60, "resolution": "30", "cell": "0.5")"), atWavelengths(QStringLiteral("1550[nm]")))));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            const double fd = 10 * std::log10(std::norm(sParameter(s, QStringLiteral("ewfd"), 2, 1)));
            const double e = 10 * std::log10(std::norm(sParameter(s, QStringLiteral("eme"), 2, 1)));
            const FieldMatch m = compareFields(s, hz ? QStringLiteral("Hz") : QStringLiteral("Ez"), points);
            qInfo("bend, %s: |S21|² %.4f dB, the frequency domain's %.4f dB; the field at %d points - correlation %.5f, over the frequency domain's %.5f%+.5fi",
                  pol, e, fd, m.points, m.correlation, m.ratio.real(), m.ratio.imag());
            const double s11 = std::abs(sParameter(s, QStringLiteral("eme"), 1, 1));
            qInfo("  |S11| %.2e, the frequency domain's %.2e", s11, std::abs(sParameter(s, QStringLiteral("ewfd"), 1, 1)));
            QVERIFY(e < -2);
            QVERIFY(std::abs(e - fd) < 0.01);
            QVERIFY(s11 < 2e-4);
            QCOMPARE(m.points, int(points.size()));
            QVERIFY(m.correlation > 0.999);
            QVERIFY(std::abs(m.ratio - 1.0) < 0.01);
        }
    }

    void aBendTurnedAndMerged()
    {
        // The bend of 5 µm, its PMLs 1.5 µm deep: turned right, its mirror
        // image, the same S, and its field at each point the left turn's at
        // the point's mirror image (a right turn's frame taken for a left
        // turn's put its field's correlation with it at 0.75, its |S21|² the
        // same); its guide one domain, not three, the same S - the arc's cuts
        // told from the straight ones' by their bend, its ends breaks between
        // cells though no domain's edge.
        std::vector<QPointF> points;
        for (int i = 0; i <= 44; ++i)
            for (int k = 0; k <= 44; ++k) {
                const double x = -0.9 + 0.2 * i, y = -2.9 + 0.2 * k;
                const double d = x < 0 ? std::abs(y) : y > 5 ? std::abs(x - 5) : std::abs(std::hypot(x, y - 5) - 5);
                if (d <= 1) points.push_back({x, y});
            }
        const QString props = QStringLiteral(R"("modes": 40, "resolution": "30", "cell": "0.5")");
        for (const char* pol : {"ez", "hz"}) {
            const QString v = QByteArray(pol) == "hz" ? QStringLiteral("Hz") : QStringLiteral("Ez");
            std::vector<Run> runs;
            for (const auto& [right, merged] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}}) {
                runs.push_back(run(modelOf(bendModel(5, 0.8, QStringLiteral("1.8"), 2, 1.5, false, QString::fromLatin1(pol), 0.1, props,
                                                     atWavelengths(QStringLiteral("1550[nm]")), right, merged))));
                QVERIFY2(runs.back().error.isEmpty(), qPrintable(runs.back().error));
            }
            Solution &left = *runs[0].solution, &right = *runs[1].solution, &merged = *runs[2].solution;
            double turned = 0, joined = 0;
            for (int i = 1; i <= 2; ++i)
                for (int j = 1; j <= 2; ++j) {
                    const cd s = sParameter(left, QStringLiteral("eme"), i, j);
                    turned = std::max(turned, std::abs(sParameter(right, QStringLiteral("eme"), i, j) - s));
                    joined = std::max(joined, std::abs(sParameter(merged, QStringLiteral("eme"), i, j) - s));
                }
            const Locator a(left.mesh()), b(right.mesh());
            cd ab = 0;
            double aa = 0, bb = 0;
            for (QPointF p : points) {
                const cd fa = fieldAt(left, a, QStringLiteral("eme.") + v, p), fb = fieldAt(right, b, QStringLiteral("eme.") + v, {p.x(), -p.y()});
                QVERIFY(std::isfinite(fa.real()) && std::isfinite(fb.real()));
                ab += fb * std::conj(fa);
                aa += std::norm(fa);
                bb += std::norm(fb);
            }
            const double correlation = std::abs(ab) / std::sqrt(aa * bb);
            const cd ratio = ab / aa;
            qInfo("%s: |S21|² %.4f dB; turned right, S within %.1e, its field's correlation with the left turn's %.6f, over it %.5f%+.5fi; one "
                  "domain, S within %.1e",
                  pol, 10 * std::log10(std::norm(sParameter(left, QStringLiteral("eme"), 2, 1))), turned, correlation, ratio.real(), ratio.imag(), joined);
            QVERIFY(turned < 1e-6);
            QVERIFY(correlation > 0.9999);
            QVERIFY(std::abs(std::abs(ratio) - 1) < 1e-3);
            QVERIFY(joined < 1e-6);
        }
    }

    void aPathEndingInItsArc()
    {
        // Between metal walls, the bend's path ending where its arc does - its
        // end cut the arc's: what it puts out in every mode, Rall + Tall, the
        // 1 W fed (its end's power of the bend's frame, r/R in its weight;
        // without it 1.15 W).
        for (const char* pol : {"ez", "hz"}) {
            QByteArray json = bendModel(5, 0.8, QStringLiteral("1.8"), 2, 1.5, false, QString::fromLatin1(pol), 0.2,
                                        QStringLiteral(R"("modes": 30, "resolution": "30", "cell": "0.5")"), atWavelengths(QStringLiteral("1550[nm]")));
            QVERIFY(json.contains("[\"5\", \"6\"]]") && json.contains("\"sides\": \"pml\""));
            json.replace("[\"5\", \"6\"]]", "[\"5\", \"5\"]]").replace("\"sides\": \"pml\"", "\"sides\": \"pec\"");
            const Run r = run(modelOf(json));
            QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
            Solution& s = *r.solution;
            const double rall = global(s, QStringLiteral("eme.Rall")), tall = global(s, QStringLiteral("eme.Tall"));
            qInfo("%s: Rall %.3e, Tall %.9f, |S21|² %.6f", pol, rall, tall, std::norm(sParameter(s, QStringLiteral("eme"), 2, 1)));
            QVERIFY(std::abs(rall + tall - 1) < 1e-9);
            QVERIFY(std::norm(sParameter(s, QStringLiteral("eme"), 2, 1)) <= tall + 1e-12);
        }
    }

    void anArcInAUniformMedium()
    {
        // A path's bend in oxide alone, between metal walls: no geometry's
        // vertex at its arc's ends - they are breaks between cells all the
        // same: three cells (straight, the arc, straight) of two cuts, and
        // its S the same with cells 0.5 µm and 0.3 µm long (the arc's ends
        // within cells of either, the cells' cuts' joins moved, its S
        // 1.4e-2 apart).
        QByteArray json = R"json({"format": "qucs-s multiphysics 1",
      "components": [{"unit": "um",
        "geometry": [{"type": "rectangle", "name": "box", "position": ["-4", "-6"], "size": ["15", "15"]}, {"type": "form union"}],
        "materials": [{"label": "oxide", "n": "1.444", "selection": {"all": true}}],
        "physics": [{"type": "eme", "tag": "eme", "axis": "path", "points": [["-1", "0"], ["5", "0"], ["5", "6"]], "radius": "5",
                     "window": "box", "across": ["-2", "2"], "sides": "pec", "modes": 10, "resolution": "30", "cell": "0.5",
                     "features": [{"type": "port", "name": "1", "end": "start", "modes": "TE0"},
                                  {"type": "port", "name": "2", "end": "end", "modes": "TE0"}]}],
        "mesh": {"size": "coarse"}}],
      "studies": [{"type": "study", "steps": [{"type": "wavelength", "wavelengths": "1550[nm]"}]}]})json";
        const Run r = run(modelOf(json));
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        const QString log = r.solution->log.join(QLatin1Char('\n'));
        QVERIFY2(log.contains(QStringLiteral("Eigenmode expansion in 2D at 1.55 µm: 3 cells, 2 distinct cuts")), qPrintable(log));
        json.replace("\"cell\": \"0.5\"", "\"cell\": \"0.3\"");
        const Run shorter = run(modelOf(json));
        QVERIFY2(shorter.error.isEmpty(), qPrintable(shorter.error));
        double apart = 0;
        for (int i = 1; i <= 2; ++i)
            for (int j = 1; j <= 2; ++j)
                apart = std::max(apart, std::abs(sParameter(*shorter.solution, QStringLiteral("eme"), i, j) - sParameter(*r.solution, QStringLiteral("eme"), i, j)));
        qInfo("|S21| %.6f; with cells 0.3 µm long, S within %.1e", std::abs(sParameter(*r.solution, QStringLiteral("eme"), 2, 1)), apart);
        QVERIFY(apart < 1e-9);
    }

    void itsFeaturesInThePlane()
    {
        // A 2D model's expansion takes ports and Periodic Sections - offered
        // under it, and the model's add command adding them.
        Model m = modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5, emePhysics(QStringLiteral(R"("modes": 4)")).arg(QStringLiteral("TE0"))));
        const Node* eme = m.find(QStringLiteral("eme"));
        QVERIFY(eme);
        const QStringList offered = childKinds(*eme, m.space());
        QVERIFY(offered.contains(QStringLiteral("eme/port")));
        QVERIFY(offered.contains(QStringLiteral("eme/periodic")));
        for (const char* type : {"eme/port", "eme/periodic"}) {
            Node node = m.make(QString::fromLatin1(type));
            QString why;
            QVERIFY2(m.add(QStringLiteral("eme"), node, -1, &why), qPrintable(why));
        }
    }

    void aBraggGrating()
    {
        // 200 periods of 0.455 µm, n 1.81 over their first half in a guide
        // 0.8 µm wide of n 1.8 between metal walls ±2 µm: its stop band
        // about 1548 nm, some 9 nm wide at half its peak reflectance (0.64).
        // The expansion's with a Periodic Section over one period drawn,
        // across 1538 to 1558 nm in steps of 0.1 nm; a transfer matrix of
        // the two slabs' TE0 indices the same within 0.2 nm (its centre and
        // its width); all 200 drawn, the expansion's S the same, and the
        // frequency domain's reflectance at the stop band's edges as the
        // expansion's within 0.1 nm of its slope (at its peak within 2e-3).
        const double period = 0.455;
        const Run scan = run(modelOf(gratingModel(1, period, 200, false, QStringLiteral(R"("modes": 20, "resolution": "30")"),
                                                  atWavelengths(QStringLiteral("linspace(1538[nm], 1558[nm], 201)")))));
        QVERIFY2(scan.error.isEmpty(), qPrintable(scan.error));
        Solution& s = *scan.solution;
        QCOMPARE(s.snapshotCount(), 201);
        // (Its field in the plane not built: the geometry shows one period.)
        QVERIFY(s.log.join(QLatin1Char('\n')).contains(QLatin1String("its field in the plane is not built: a periodic section repeats")));
        std::vector<double> lambda, R, tmm;
        for (int k = 0; k < s.snapshotCount(); ++k) {
            s.select(k);
            lambda.push_back(C0 / s.snapshotFrequency(k) * 1e9);
            R.push_back(std::norm(sParameter(s, QStringLiteral("eme"), 1, 1)));
            QVERIFY(std::abs(R.back() + std::norm(sParameter(s, QStringLiteral("eme"), 2, 1)) - 1) < 1e-3);
            const double l = lambda.back() / 1000;
            tmm.push_back(transferMatrixR(slabMode(1.8, 1.444, 0.8, l, false), slabMode(1.81, 1.444, 0.8, l, false), period, 200, l));
        }
        if (lambda.front() > lambda.back()) {
            std::reverse(lambda.begin(), lambda.end());
            std::reverse(R.begin(), R.end());
            std::reverse(tmm.begin(), tmm.end());
        }
        double peak = 0, lo = 0, hi = 0, tPeak = 0, tLo = 0, tHi = 0;
        QVERIFY(stopBand(lambda, R, &peak, &lo, &hi));
        QVERIFY(stopBand(lambda, tmm, &tPeak, &tLo, &tHi));
        qInfo("stop band: the expansion's %.3f to %.3f nm (centre %.3f, %.3f wide), peak %.5f; the transfer matrix's %.3f to %.3f nm (centre %.3f, "
              "%.3f wide), peak %.5f",
              lo, hi, (lo + hi) / 2, hi - lo, peak, tLo, tHi, (tLo + tHi) / 2, tHi - tLo, tPeak);
        QVERIFY(peak > 0.5 && peak < 0.8);
        QVERIFY(hi - lo > 5 && hi - lo < 15);
        QVERIFY(std::abs((lo + hi) / 2 - (tLo + tHi) / 2) < 0.2);
        QVERIFY(std::abs((hi - lo) - (tHi - tLo)) < 0.2);
        // At its edges and its peak: the expansion's slope there (per nm).
        const double centre = lambda[std::size_t(std::max_element(R.begin(), R.end()) - R.begin())];
        const double at[3] = {lo, centre, hi};
        auto slopeAt = [&](double l) {
            const std::size_t i = std::size_t(std::lower_bound(lambda.begin(), lambda.end(), l) - lambda.begin());
            return (R[i] - R[i - 1]) / (lambda[i] - lambda[i - 1]);
        };
        const QString three = QStringLiteral("%1[nm], %2[nm], %3[nm]").arg(at[0], 0, 'f', 4).arg(at[1], 0, 'f', 4).arg(at[2], 0, 'f', 4);
        const Run section = run(modelOf(gratingModel(1, period, 200, false, QStringLiteral(R"("modes": 20, "resolution": "30")"), atWavelengths(three))));
        QVERIFY2(section.error.isEmpty(), qPrintable(section.error));
        // (The frequency domain's: 1.6 million unknowns, 3.4 GB - not under
        // the sanitizers.)
        const Run drawn = run(modelOf(gratingModel(200, period, 0, !slowBuild(), QStringLiteral(R"("modes": 20, "resolution": "30")"), atWavelengths(three))));
        QVERIFY2(drawn.error.isEmpty(), qPrintable(drawn.error));
        Solution& p = *section.solution;
        Solution& d = *drawn.solution;
        QCOMPARE(p.snapshotCount(), 3);
        QCOMPARE(d.snapshotCount(), 3);
        for (int k = 0; k < 3; ++k) {
            p.select(k);
            d.select(k);
            const double l = C0 / d.snapshotFrequency(k) * 1e9;
            const cd p11 = sParameter(p, QStringLiteral("eme"), 1, 1), p21 = sParameter(p, QStringLiteral("eme"), 2, 1);
            const cd d11 = sParameter(d, QStringLiteral("eme"), 1, 1), d21 = sParameter(d, QStringLiteral("eme"), 2, 1);
            qInfo("  at %.4f nm: S11 %.6f%+.6fi (all drawn %.6f%+.6fi), S21 %.6f%+.6fi (%.6f%+.6fi)", l, p11.real(), p11.imag(), d11.real(), d11.imag(),
                  p21.real(), p21.imag(), d21.real(), d21.imag());
            QVERIFY(std::abs(p11 - d11) < 1e-6);
            QVERIFY(std::abs(p21 - d21) < 1e-6);
            if (slowBuild()) continue;
            const double fd = std::norm(sParameter(d, QStringLiteral("ewfd"), 1, 1)), e = std::norm(d11);
            if (k == 1) {
                qInfo("    peak: |S11|² %.5f, the frequency domain's %.5f", e, fd);
                QVERIFY(std::abs(fd - e) < 2e-3);
            } else {
                const double shift = (fd - e) / slopeAt(at[k]);
                qInfo("    edge: |S11|² %.5f, the frequency domain's %.5f - %.3f nm apart", e, fd, shift);
                QVERIFY(std::abs(shift) < 0.1);
            }
        }
    }

    void whatItRefuses()
    {
        auto refused = [](const QString& physics, const QString& expected) {
            const Run r = run(modelOf(slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5, physics)));
            if (!r.error.contains(expected)) qWarning("%s", qPrintable(r.error));
            return r.error.contains(expected);
        };
        // A path's cross-section not a box of it, a bend its cut reaches
        // the axis of, a Periodic Section's periods not whole and its
        // period outside the device, an Hz mode asked of Ez, no port.
        QVERIFY(refused(emePhysics(QStringLiteral(R"("axis": "path", "points": [["0", "0"], ["5", "0"]], "radius": "1")")).arg(QStringLiteral("TE0")),
                        QStringLiteral("a path's cross-section is a box of it")));
        QVERIFY(refused(emePhysics(QStringLiteral(R"("axis": "path", "points": [["0", "0"], ["3", "0"], ["3", "3"]], "radius": "1",
                  "window": "box", "across": ["-2", "2"])"))
                            .arg(QStringLiteral("TE0")),
                        QStringLiteral("the cut must stay within the bend's radius")));
        QVERIFY(refused(emePhysics(QStringLiteral(R"("modes": 4)"), QStringLiteral(R"({"type": "port", "name": "1", "modes": "TE0"},
                  {"type": "periodic", "label": "grating", "from": "1", "to": "2", "periods": "2.5"})")),
                        QStringLiteral("grating: its periods a whole number from 1, not 2.5")));
        QVERIFY(refused(emePhysics(QStringLiteral(R"("modes": 4)"), QStringLiteral(R"({"type": "port", "name": "1", "modes": "TE0"},
                  {"type": "periodic", "label": "grating", "from": "4", "to": "7", "periods": "3"})")),
                        QStringLiteral("grating: its period, 4 to 7, reaches outside the device")));
        // A whole end's port beside another at that end; more cells than it
        // takes; a medium whose axes are turned in the plane (Hz's ε).
        QVERIFY(refused(emePhysics(QStringLiteral(R"("modes": 4)"), QStringLiteral(R"({"type": "port", "name": "1", "end": "start", "modes": "TE0"},
                  {"type": "port", "name": "2", "end": "end", "modes": "TE0"},
                  {"type": "port", "name": "3", "end": "end", "window": "box", "across": ["0", "2"], "modes": "TE0"})")),
                        QStringLiteral("an end of the expansion has a port over its whole window and another")));
        {
            const Run many = run(modelOf(slabModel(0.4, QStringLiteral("2 + 0.1*x/5[um]"), QStringLiteral("1.444"), 2, 5,
                                                   emePhysics(QStringLiteral(R"("modes": 4, "cell": "1e-5")")).arg(QStringLiteral("TE0")))));
            if (!many.error.contains(QLatin1String("cuts the device into more than 50000 cells"))) qWarning("%s", qPrintable(many.error));
            QVERIFY(many.error.contains(QLatin1String("cuts the device into more than 50000 cells")));
        }
        {
            QByteArray json = slabModel(0.4, QStringLiteral("2"), QStringLiteral("1.444"), 2, 5,
                                        emePhysics(QStringLiteral(R"("polarization": "hz", "modes": 4)")).arg(QStringLiteral("TM0")));
            json.replace("\"label\": \"core\", \"n\": \"2\"",
                         "\"label\": \"core\", \"n\": \"2; 2.2; 2\", \"orientation\": \"euler\", \"euler_phi\": \"30\", \"euler_theta\": \"0\", \"euler_psi\": \"0\"");
            const Run turned = run(modelOf(json));
            if (!turned.error.contains(QLatin1String("its axes turned in the plane"))) qWarning("%s", qPrintable(turned.error));
            QVERIFY(turned.error.contains(QLatin1String("its axes turned in the plane")));
        }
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
