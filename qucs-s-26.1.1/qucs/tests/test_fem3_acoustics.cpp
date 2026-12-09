/*
 * test_fem3_acoustics.cpp - pressure acoustics solved in 3D (multiphysics/
 *                           fem3_acoustics.cpp): a duct's plane waves against
 *                           their exact pressure, velocity, level and power
 *                           for each end the plane's test takes; a duct's
 *                           cross mode, travelling and evanescent; a
 *                           monopole's field through spherical waves going
 *                           out; cylindrical waves against the plane's own
 *                           solve; a rigid box's modes; a resonance refused
 *                           with no loss and with too small a one, each part
 *                           of the fluid judged by itself; a pressure and
 *                           a soft wall held on a face inside the fluid,
 *                           and a part behind it judged by itself;
 *                           its estimate; a solid's face pushing the
 *                           fluid and pushed by it (an Acoustic-Structure
 *                           Boundary), solved as one - a slab under water
 *                           and a layer closing a duct against their 1D
 *                           answers, each way round, the coupled system's
 *                           resonance judged by its parts, and the plane's
 *                           coupled solve; and what is refused
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_estimate.h"
#include "fem3_fe.h"
#include "fem3_problem.h"
#include "fem3_results.h"
#include "fem3_solver.h"
#include "fem_results.h"
#include "fem_solver.h"

#include <QJsonDocument>
#include <QLocale>
#include <QtTest>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <functional>
#include <set>
#include <tuple>

using namespace qucs_s::fem;

namespace {

using cd = std::complex<double>;

const double Rho = 1.204, C0 = 343.2;

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject rule(const char* json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

QJsonObject ofSide(const QString& object, const QString& side)
{
    return QJsonObject{{QStringLiteral("of"), QJsonArray{object}}, {QStringLiteral("side"), side}};
}

QJsonObject objects(const QString& object)
{
    return QJsonObject{{QStringLiteral("objects"), QJsonArray{object}}};
}

Model model3d(double hmax)
{
    Model m = Model::blank3d();
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QString::number(hmax, 'g', 17));
    return m;
}

void addBox(Model& m, const QString& label, double x, double y, double z, double w, double d, double h)
{
    Node n = m.make(QStringLiteral("box"));
    n.label = label;
    n.props.insert(QStringLiteral("position"), pairOf(x, y));
    n.props.insert(QStringLiteral("size"), pairOf(w, d));
    n.props.insert(QStringLiteral("z"), QString::number(z, 'g', 17));
    n.props.insert(QStringLiteral("height"), QString::number(h, 'g', 17));
    m.add(m.geometry().tag, n);
}

/// Divisions along z of an object's layers.
void zDivisions(Model& m, const QString& object, int count)
{
    Node z = m.make(QStringLiteral("mesh/zdistribution"));
    z.props.insert(QStringLiteral("selection"), objects(object));
    z.props.insert(QStringLiteral("count"), count);
    m.add(m.mesh().tag, z);
}

/// A pressure acoustics of \a order on \a selection (empty: everywhere),
/// its default Pressure Acoustics Model the user's air (ρ 1.204 kg/m³, c
/// 343.2 m/s) and its loss factor \a eta - or its material's, \a user false.
QString addAcoustics(Model& m, int order, const QString& eta = QStringLiteral("0"), const QJsonObject& selection = {}, bool user = true)
{
    Node p = m.make(QStringLiteral("acoustics"));
    p.props.insert(QStringLiteral("order"), QString::number(order));
    if (!selection.isEmpty()) p.props.insert(QStringLiteral("selection"), selection);
    const QString tag = p.tag;
    QString why;
    if (!m.add(m.component().tag, p, -1, &why)) return QString();
    for (Node& c : m.find(tag)->children)
        if (c.type == QLatin1String("acoustics/model")) {
            if (user) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                c.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
            }
            c.props.insert(QStringLiteral("eta"), eta);
        }
    return tag;
}

void addFeature(Model& m, const QString& physics, const QString& type, const QJsonObject& selection, const QJsonObject& props = {})
{
    Node f = m.make(type);
    f.props.insert(QStringLiteral("selection"), selection);
    for (auto it = props.begin(); it != props.end(); ++it) f.props.insert(it.key(), it.value());
    QString why;
    QVERIFY2(m.add(physics, f, -1, &why) != nullptr, qPrintable(why));
}

void addMaterial(Model& m, const QString& label, const QJsonObject& props, const QJsonObject& selection)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    for (auto it = props.begin(); it != props.end(); ++it) mat.props.insert(it.key(), it.value());
    mat.props.insert(QStringLiteral("selection"), selection);
    m.add(m.materials().tag, mat);
}

QJsonObject only(const QStringList& labels)
{
    return QJsonObject{{QStringLiteral("only"), QJsonArray::fromStringList(labels)}};
}

/// A solid mechanics of \a order on \a selection, its default Linear Elastic
/// Material the user's E, ν and ρ.
QString addSolid(Model& m, int order, const QJsonObject& selection, const QString& E, const QString& nu, const QString& rho)
{
    Node p = m.make(QStringLiteral("solid"));
    p.props.insert(QStringLiteral("order"), QString::number(order));
    p.props.insert(QStringLiteral("selection"), selection);
    const QString tag = p.tag;
    QString why;
    if (!m.add(m.component().tag, p, -1, &why)) return QString();
    for (Node& c : m.find(tag)->children)
        if (c.type == QLatin1String("solid/elastic")) {
            c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            c.props.insert(QStringLiteral("E"), E);
            c.props.insert(QStringLiteral("nu"), nu);
            c.props.insert(QStringLiteral("rho"), rho);
        }
    return tag;
}

/// Its default Pressure Acoustics Model's ρ and c.
void setFluid(Model& m, const QString& physics, const QString& rho, const QString& cs)
{
    for (Node& c : m.find(physics)->children)
        if (c.type == QLatin1String("acoustics/model")) {
            c.props.insert(QStringLiteral("rho"), rho);
            c.props.insert(QStringLiteral("cs"), cs);
        }
}

/// x of the 3 x 3 system a x = b (Cramer's).
std::array<cd, 3> solve3(const cd a[3][3], const cd b[3])
{
    const auto det = [](const cd m[3][3]) {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
               + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    };
    const cd d = det(a);
    std::array<cd, 3> x;
    for (int k = 0; k < 3; ++k) {
        cd m[3][3];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) m[i][j] = j == k ? b[i] : a[i][j];
        x[std::size_t(k)] = det(m) / d;
    }
    return x;
}

/// x of the n x n system a x = b (Gaussian elimination, partial pivoting).
std::vector<cd> solveN(std::vector<std::vector<cd>> a, std::vector<cd> b)
{
    const std::size_t n = b.size();
    for (std::size_t c = 0; c < n; ++c) {
        std::size_t best = c;
        for (std::size_t r = c + 1; r < n; ++r)
            if (std::abs(a[r][c]) > std::abs(a[best][c])) best = r;
        std::swap(a[c], a[best]);
        std::swap(b[c], b[best]);
        for (std::size_t r = c + 1; r < n; ++r) {
            const cd f = a[r][c] / a[c][c];
            for (std::size_t k = c; k < n; ++k) a[r][k] -= f * a[c][k];
            b[r] -= f * b[c];
        }
    }
    std::vector<cd> x(n);
    for (std::size_t r = n; r-- > 0;) {
        cd sum = b[r];
        for (std::size_t k = r + 1; k < n; ++k) sum -= a[r][k] * x[k];
        x[r] = sum / a[r][r];
    }
    return x;
}

/// Its study's one step: a Frequency Domain step at \a frequencies, or an
/// Eigenfrequency step of \a modes (frequencies empty).
void onlyStep(Model& m, const QString& frequencies, int modes = 0, const QString& about = {})
{
    for (Node& st : m.root.children)
        if (st.type == QLatin1String("study")) {
            for (Node& c : st.children) c.enabled = false;
            Node e = m.make(frequencies.isEmpty() ? QStringLiteral("eigenfrequency") : QStringLiteral("frequency"));
            if (frequencies.isEmpty()) {
                e.props.insert(QStringLiteral("count"), modes);
                if (!about.isEmpty()) e.props.insert(QStringLiteral("fshift"), about);
            } else {
                e.props.insert(QStringLiteral("frequencies"), frequencies);
            }
            st.children.push_back(e);
        }
}

struct Solved {
    std::shared_ptr<const Mesh3> mesh;
    StudyResult3 r;
    QString error;
    Solution3& s() const { return *r.solution; }
};

Solved solve(const Model& m)
{
    Solved out;
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *ps);
    if (!g.ok()) {
        out.error = QStringLiteral("geometry: ") + g.errors.value(g.failedAt);
        return out;
    }
    const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
    if (!mb.mesh) {
        out.error = QStringLiteral("mesh: ") + mb.error;
        return out;
    }
    out.mesh = mb.mesh;
    out.r = solveStudy3(m, ps, mb.mesh);
    out.error = out.r.error;
    return out;
}

/// \a text's value at point \a x (mm) of a solution.
double valueAt(const Solution3& s, const QString& text, double x, double y, double z)
{
    PointEvaluator3 ev(s);
    const double k = s.mesh().unitScale;
    if (!ev.at(Vec3{x * k, y * k, z * k})) return std::nan("");
    return ev.eval(Expression::compile(text, s.pointScope()));
}

/// The complex pressure at a point (mm).
cd pressureAt(const Solution3& s, const QString& tag, double x, double y, double z)
{
    return cd(valueAt(s, tag + QStringLiteral(".p"), x, y, z), valueAt(s, tag + QStringLiteral(".p_im"), x, y, z));
}

double global(const Solution3& s, const QString& name)
{
    return s.global(name).value_or(std::nan(""));
}

QString why(const Solved& sv)
{
    return sv.error + QLatin1Char('\n') + sv.r.log.join(QLatin1Char('\n'));
}

/// A real system's costs as fem3_estimate's counts make them: \a n
/// unknowns, \a nnz nonzeros, its elements' \a entries, \a c unknowns a
/// node - its factor c x c blocks on the nodes' pattern, its work the
/// scalar fit's at its unknowns with the nodes' nonzeros a row.
struct Costs {
    double directBytes = 0, directSeconds = 0;
};
Costs costsOf(double n, double nnz, double entries, double c)
{
    const double matrix = 12 * nnz + 4 * n;
    Costs out;
    out.directBytes = std::max(16 * entries + 2 * matrix, matrix + c * c * directSolverBytes(n / c, nnz / (c * c))) + 48 * n;
    out.directSeconds = assemblySeconds(entries) + directSolverSeconds(n, nnz / c);
    return out;
}

/// A complex LDLᵀ's work over a real one's at \a n unknowns (once at the
/// least, four times at most).
double complexTimes(double n)
{
    return std::clamp(2.2 * std::pow(n / 1.5e5, 0.33), 1.0, 4.0);
}

QString complexText(cd z)
{
    return QStringLiteral("%1%2j").arg(z.real(), 0, 'g', 7).arg(QString::asprintf("%+.7g", z.imag()));
}

} // namespace

class TestFem3Acoustics : public QObject
{
    Q_OBJECT

private slots:
    // A duct 500 x 20 x 20 mm, plane waves along it at 1 kHz: driven at its
    // left by a velocity, a pressure or a plane wave coming in at its right,
    // ended by a radiation, an impedance (lossy fluid too), a hard or a soft
    // wall - p = a e^{-jkx} + b e^{jkx}, the plane's test's own cases: its
    // pressure, velocity, level, its power out and its largest |p|; its air
    // its material's.
    void ductsAsThePlanesAre()
    {
        const double L = 0.5, f = 1000, w = 2 * M_PI * f, v0 = 1e-3, area = 0.02 * 0.02;
        struct Case {
            const char* name;
            int leftKind;    // 0 a velocity v0 in, 1 a pressure of 1 Pa, 2 hard
            int rightKind;   // 0 radiation, 1 impedance, 2 hard, 3 soft
            cd Z;
            double pin, eta;
        };
        const Case cases[] = {
            {"radiation", 0, 0, 0, 0, 0},       {"impedance", 0, 1, cd(826.4, 413.2), 0, 0}, {"lossy impedance", 0, 1, cd(826.4, 413.2), 0, 0.05},
            {"lossy radiation", 0, 0, 0, 0, 0.05}, {"hard end", 0, 2, 0, 0, 0},              {"soft end", 1, 3, 0, 0, 0},
            {"incident", 2, 0, 0, 1, 0},
        };
        for (const Case& k : cases) {
            const QString name = QString::fromLatin1(k.name);
            Model m = model3d(10);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 500, 20, 20);
            zDivisions(m, QStringLiteral("duct"), 2);
            addMaterial(m, QStringLiteral("air"), {{QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]")}, {QStringLiteral("cs"), QStringLiteral("343.2[m/s]")}},
                        objects(QStringLiteral("duct")));
            // (A lossless duct's η left empty: none given, nought.)
            const QString ac = addAcoustics(m, 2, k.eta > 0 ? QString::number(k.eta) : QString(), {}, false);
            QVERIFY2(!ac.isEmpty(), "pressure acoustics not added to a 3D model");
            const QJsonObject left = ofSide(QStringLiteral("duct"), QStringLiteral("left")), right = ofSide(QStringLiteral("duct"), QStringLiteral("right"));
            if (k.leftKind == 0) addFeature(m, ac, QStringLiteral("acoustics/velocity"), left, {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            if (k.leftKind == 1) addFeature(m, ac, QStringLiteral("acoustics/pressure"), left, {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
            if (k.rightKind == 0)
                addFeature(m, ac, QStringLiteral("acoustics/radiation"), right, {{QStringLiteral("pin"), QStringLiteral("%1[Pa]").arg(k.pin)}});
            if (k.rightKind == 1)
                addFeature(m, ac, QStringLiteral("acoustics/impedance"), right,
                           {{QStringLiteral("Z"), QStringLiteral("%1[Pa*s/m]").arg(k.Z.real())}, {QStringLiteral("Zim"), QStringLiteral("%1[Pa*s/m]").arg(k.Z.imag())}});
            if (k.rightKind == 3) addFeature(m, ac, QStringLiteral("acoustics/soft"), right);
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            // Its air's ρ and c its material's, its η as given (none: 0).
            QCOMPARE(valueAt(s, ac + QStringLiteral(".rho"), 250, 10, 10), Rho);
            QCOMPARE(valueAt(s, ac + QStringLiteral(".c"), 250, 10, 10), C0);
            QCOMPARE(valueAt(s, ac + QStringLiteral(".eta"), 250, 10, 10), k.eta);
            const cd kw = w / (C0 * std::sqrt(cd(1, k.eta))), j(0, 1);
            // p = a e^{-jkx} + b e^{jkx}: [row0; row1] [a; b] = [r0; r1].
            cd mm[2][2], rhs[2];
            if (k.leftKind == 0) {   // -(1/ρ) p'(0) = jω v0
                mm[0][0] = j * kw / Rho;
                mm[0][1] = -j * kw / Rho;
                rhs[0] = j * w * v0;
            } else if (k.leftKind == 1) {
                mm[0][0] = mm[0][1] = 1;
                rhs[0] = 1;
            } else {
                mm[0][0] = 1;
                mm[0][1] = -1;
                rhs[0] = 0;
            }
            const cd ea = std::exp(-j * kw * L), eb = std::exp(j * kw * L);
            if (k.rightKind == 3) {
                mm[1][0] = ea;
                mm[1][1] = eb;
                rhs[1] = 0;
            } else {
                const cd alpha = k.rightKind == 0 ? j * kw / Rho : k.rightKind == 1 ? j * w / k.Z : cd(0);
                const cd beta = k.rightKind == 0 ? 2.0 * j * kw / Rho : cd(0);
                mm[1][0] = (-j * kw / Rho + alpha) * ea;
                mm[1][1] = (j * kw / Rho + alpha) * eb;
                rhs[1] = beta * k.pin;
            }
            const cd det = mm[0][0] * mm[1][1] - mm[0][1] * mm[1][0];
            const cd a = (rhs[0] * mm[1][1] - mm[0][1] * rhs[1]) / det, b = (mm[0][0] * rhs[1] - mm[1][0] * rhs[0]) / det;
            double scale = 0;
            for (double x = 0; x <= L + 1e-9; x += L / 50) scale = std::max(scale, std::abs(a * std::exp(-j * kw * x) + b * std::exp(j * kw * x)));
            for (const double x : {0.002, 0.1, 0.25, 0.4, 0.498})
                for (const auto& [y, z] : {std::pair{10.0, 10.0}, std::pair{3.0, 17.0}}) {
                    const cd exact = a * std::exp(-j * kw * x) + b * std::exp(j * kw * x);
                    const cd got = pressureAt(s, ac, x * 1e3, y, z);
                    QVERIFY2(std::abs(got - exact) < 1e-4 * scale,
                             qPrintable(QStringLiteral("%1 at %2 m: p %3, exactly %4").arg(name).arg(x).arg(complexText(got), complexText(exact))));
                    // Its velocity -p'/(jωρ), across it nought; its level.
                    const cd vex = -(-j * kw * a * std::exp(-j * kw * x) + j * kw * b * std::exp(j * kw * x)) / (j * w * Rho);
                    const cd vx(valueAt(s, ac + QStringLiteral(".vx"), x * 1e3, y, z), valueAt(s, ac + QStringLiteral(".vx_im"), x * 1e3, y, z));
                    QVERIFY2(std::abs(vx - vex) < 1e-3 * scale / (Rho * C0),
                             qPrintable(QStringLiteral("%1 at %2 m: vx %3, exactly %4").arg(name).arg(x).arg(complexText(vx), complexText(vex))));
                    for (const char* across : {".vy", ".vy_im", ".vz", ".vz_im"})
                        QVERIFY2(std::abs(valueAt(s, ac + QString::fromLatin1(across), x * 1e3, y, z)) < 1e-3 * scale / (Rho * C0),
                                 qPrintable(QStringLiteral("%1 at %2 m: %3 not nought").arg(name).arg(x).arg(QString::fromLatin1(across))));
                    // Its intensity ½ Re(p v*), along it alone.
                    const double Iex = 0.5 * (exact * std::conj(vex)).real(), Imost = 0.5 * scale * scale / (Rho * C0);
                    QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".Ix"), x * 1e3, y, z) - Iex) < 2e-3 * Imost,
                             qPrintable(QStringLiteral("%1 at %2 m: Ix %3, exactly %4").arg(name).arg(x).arg(valueAt(s, ac + QStringLiteral(".Ix"), x * 1e3, y, z)).arg(Iex)));
                    QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".normI"), x * 1e3, y, z) - std::abs(Iex)) < 2e-3 * Imost,
                             qPrintable(QStringLiteral("%1 at %2 m: normI %3, exactly %4").arg(name).arg(x).arg(valueAt(s, ac + QStringLiteral(".normI"), x * 1e3, y, z)).arg(std::abs(Iex))));
                    if (std::abs(exact) > 0.1 * scale) {
                        const double Lp = 20 * std::log10(std::abs(exact) / std::sqrt(2.0) / 20e-6);
                        QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".Lp"), x * 1e3, y, z) - Lp) < 1e-3,
                                 qPrintable(QStringLiteral("%1 at %2 m: Lp %3, exactly %4").arg(name).arg(x).arg(valueAt(s, ac + QStringLiteral(".Lp"), x * 1e3, y, z)).arg(Lp)));
                    }
                }
            // What goes out of its end: ½ Re(p v*) across it.
            const cd pL = a * ea + b * eb, vL = -(-j * kw * a * ea + j * kw * b * eb) / (j * w * Rho);
            const double Pout = k.rightKind <= 1 ? 0.5 * (pL * std::conj(vL)).real() * area : 0.0;
            const double Pgot = global(s, ac + QStringLiteral(".Pout"));
            QVERIFY2(std::abs(Pgot - Pout) < 1e-4 * std::max(std::abs(Pout), 0.5 * scale * scale / (Rho * C0) * area),
                     qPrintable(QStringLiteral("%1: Pout %2 W, exactly %3").arg(name).arg(Pgot).arg(Pout)));
            QVERIFY2(std::abs(global(s, ac + QStringLiteral(".pmax")) / scale - 1) < 1e-2,
                     qPrintable(QStringLiteral("%1: pmax %2, exactly %3").arg(name).arg(global(s, ac + QStringLiteral(".pmax"))).arg(scale)));
            QCOMPARE(global(s, QStringLiteral("freq")), f);
        }
    }

    // A duct 500 x 20 x 20 mm against a block outside its fluid, its end
    // there radiating plane waves and its other end driven by a velocity:
    // p = ρ c v0 e^{-jk s}, s from the driven end - its radiation on its
    // fluid's side of the face they share (its ρ, c and normal), the block
    // on its right and on its left alike.
    void anEndAgainstAnotherDomain()
    {
        const double f = 1000, k = 2 * M_PI * f / C0, v0 = 1e-3, area = 0.02 * 0.02;
        for (const bool right : {true, false}) {
            const QString name = right ? QStringLiteral("the block on its right") : QStringLiteral("the block on its left");
            Model m = model3d(10);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 500, 20, 20);
            addBox(m, QStringLiteral("block"), right ? 500 : -100, 0, 0, 100, 20, 20);
            zDivisions(m, QStringLiteral("duct"), 2);
            const QString ac = addAcoustics(m, 2, QString(), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("duct")}}});
            const QJsonObject left = ofSide(QStringLiteral("duct"), QStringLiteral("left")), rightSide = ofSide(QStringLiteral("duct"), QStringLiteral("right"));
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), right ? left : rightSide, {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), right ? rightSide : left);
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            const double scale = Rho * C0 * v0;
            for (const double x : {0.002, 0.1, 0.25, 0.4, 0.498}) {
                const cd exact = scale * std::exp(cd(0, -k * (right ? x : 0.5 - x))), got = pressureAt(s, ac, x * 1e3, 10, 10);
                QVERIFY2(std::abs(got - exact) < 1e-4 * scale,
                         qPrintable(QStringLiteral("%1 at %2 m: p %3, exactly %4").arg(name).arg(x).arg(complexText(got), complexText(exact))));
            }
            const double Pout = 0.5 * scale * v0 * area, Pgot = global(s, ac + QStringLiteral(".Pout"));
            QVERIFY2(std::abs(Pgot / Pout - 1) < 1e-4, qPrintable(QStringLiteral("%1: Pout %2 W, exactly %3").arg(name).arg(Pgot).arg(Pout)));
        }
    }

    // A duct 300 x 100 x 20 mm driven at its left by vn = v0 cos(πy/W), hard
    // elsewhere: its first cross mode alone, p = A cos(πy/W) cos(kx (L - x)),
    // kx² = k² - (π/W)² - travelling at 2.5 kHz, evanescent at 1 kHz,
    // lossless and lossy, each loss's two frequencies one sweep (each
    // solved at its own, not the first's); its velocity across, vy, too.
    void aCrossModeOfADuct()
    {
        const double L = 0.3, W = 0.1, v0 = 1e-3, ky = M_PI / W;
        for (const double eta : {0.0, 0.02}) {
            Model m = model3d(10);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 300, 100, 20);
            zDivisions(m, QStringLiteral("duct"), 2);
            const QString ac = addAcoustics(m, 2, QString::number(eta));
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("left")),
                       {{QStringLiteral("vn"), QStringLiteral("1[mm/s]*cos(pi*y/100[mm])")}});
            onlyStep(m, QStringLiteral("2500[Hz], 1000[Hz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(QStringLiteral("η %1: ").arg(eta) + why(sv)));
            Solution3& s = sv.s();
            QCOMPARE(s.snapshotCount(), 2);
            for (int i = 0; i < 2; ++i) {
                const double f = i == 0 ? 2500 : 1000;
                const QString name = QStringLiteral("at %1 Hz, η %2").arg(f).arg(eta);
                s.select(i);
                QCOMPARE(global(s, QStringLiteral("freq")), f);
                const double w = 2 * M_PI * f;
                const cd j(0, 1), k = w / (C0 * std::sqrt(cd(1, eta))), kx = std::sqrt(k * k - ky * ky);
                const cd A = -j * w * Rho * v0 / (kx * std::sin(kx * L));
                const auto exact = [&](double x, double y) { return A * std::cos(ky * y) * std::cos(kx * (L - x)); };
                double scale = 0;
                for (double x = 0; x <= L + 1e-9; x += L / 30) scale = std::max(scale, std::abs(exact(x, 0)));
                for (const auto& [x, y, z] : {std::tuple{20.0, 25.0, 10.0}, std::tuple{150.0, 60.0, 5.0}, std::tuple{280.0, 90.0, 15.0},
                                              std::tuple{75.0, 0.0, 10.0}, std::tuple{230.0, 50.0, 10.0}, std::tuple{2.0, 97.0, 3.0}}) {
                    const cd want = exact(x * 1e-3, y * 1e-3), got = pressureAt(s, ac, x, y, z);
                    QVERIFY2(std::abs(got - want) < 1e-3 * scale,
                             qPrintable(QStringLiteral("%1 at (%2, %3, %4): p %5, exactly %6").arg(name).arg(x).arg(y).arg(z).arg(complexText(got), complexText(want))));
                    // vy = -(1/jωρ) ∂p/∂y.
                    const cd vy = -(-A * ky * std::sin(ky * y * 1e-3) * std::cos(kx * (L - x * 1e-3))) / (j * w * Rho);
                    const cd vgot(valueAt(s, ac + QStringLiteral(".vy"), x, y, z), valueAt(s, ac + QStringLiteral(".vy_im"), x, y, z));
                    QVERIFY2(std::abs(vgot - vy) < 1e-2 * scale * ky / (w * Rho),
                             qPrintable(QStringLiteral("%1 at (%2, %3, %4): vy %5, exactly %6").arg(name).arg(x).arg(y).arg(z).arg(complexText(vgot), complexText(vy))));
                    QVERIFY2(std::abs(valueAt(s, ac + QStringLiteral(".vz"), x, y, z)) < 1e-2 * scale * ky / (w * Rho), qPrintable(name));
                }
            }
        }
    }

    // A monopole, p = A e^{-jkr}/r about (30, -20, 50) mm - off the origin,
    // its centre's x, y and z each read: a cube of air 160 mm across round a
    // core 40 mm across, the core's faces held at the monopole's pressure
    // (its real part and its imaginary part solved apart and put together -
    // a pressure given is real), its outer faces' waves spherical from its
    // centre going out: the monopole's field, its outer condition exact for
    // it (within 0.07 %, the mesh's error). Plane waves going out instead
    // reflect from the cube's faces: some 40 % off. (12,643 unknowns: some
    // 190 MB by Accelerate's LDLT, 390 MB by Eigen's LU.)
    void aMonopoleThroughSphericalWaves()
    {
        const double f = 1000, k = 2 * M_PI * f / C0, Cx = 30, Cy = -20, Cz = 50;
        const auto model = [&](const QString& wave, const QString& p0) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("outer"), Cx - 80, Cy - 80, Cz - 80, 160, 160, 160);
            addBox(m, QStringLiteral("inner"), Cx - 20, Cy - 20, Cz - 20, 40, 40, 40);
            zDivisions(m, QStringLiteral("outer"), 8);
            const QString ac = addAcoustics(m, 2, QStringLiteral("0"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("outer")}}});
            addFeature(m, ac, QStringLiteral("acoustics/pressure"), QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("inner")}}},
                       {{QStringLiteral("p0"), p0}});
            QJsonObject rad{{QStringLiteral("wave"), wave}};
            if (wave != QLatin1String("plane")) {
                rad.insert(QStringLiteral("center"), pairOf(Cx, Cy));
                rad.insert(QStringLiteral("cz"), QString::number(Cz));
            }
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), rule(R"({"exterior": true})"), rad);
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
            return std::pair{m, ac};
        };
        const QString r = QStringLiteral("sqrt((x-(%1[mm]))^2+(y-(%2[mm]))^2+(z-(%3[mm]))^2)").arg(Cx).arg(Cy).arg(Cz), kk = QString::number(k, 'g', 17);
        const QString re = QStringLiteral("1[Pa*m]*cos(%1[1/m]*%2)/%2").arg(kk, r), im = QStringLiteral("-1[Pa*m]*sin(%1[1/m]*%2)/%2").arg(kk, r);
        const std::tuple<double, double, double> points[] = {{60, 0, 0}, {0, 70, 0}, {50, 50, 50}, {30, -60, 20}, {70, 10, -40}, {-45, -45, 65}};
        double worst[2] = {0, 0};
        QString said;
        for (int spherical : {1, 0}) {
            const QString wave = spherical ? QStringLiteral("spherical") : QStringLiteral("plane");
            const auto [mre, ac] = model(wave, re);
            const auto [mim, ac2] = model(wave, im);
            const Solved a = solve(mre), b = solve(mim);
            QVERIFY2(a.error.isEmpty() && b.error.isEmpty(), qPrintable(wave + QStringLiteral(": ") + why(a) + why(b)));
            a.s().select(0);
            b.s().select(0);
            for (const auto& [dx, dy, dz] : points) {
                const double x = Cx + dx, y = Cy + dy, z = Cz + dz, rr = std::sqrt(dx * dx + dy * dy + dz * dz) * 1e-3;
                const cd exact = std::exp(cd(0, -k * rr)) / rr;
                const cd got = pressureAt(a.s(), ac, x, y, z) + cd(0, 1) * pressureAt(b.s(), ac2, x, y, z);
                const double off = std::abs(got - exact) / std::abs(exact);
                worst[spherical] = std::max(worst[spherical], off);
                said += QStringLiteral(" %1 at r %2 mm: %3, exactly %4 (off %5);").arg(wave).arg(rr * 1e3, 0, 'g', 4).arg(complexText(got), complexText(exact)).arg(off, 0, 'g', 3);
            }
        }
        QVERIFY2(worst[1] < 2e-3, qPrintable(said));
        QVERIFY2(worst[0] > 0.1, qPrintable(said));
    }

    // Cylindrical waves from a vertical axis: a square of air 200 mm across
    // round a core 40 mm across held at 1 Pa, its outer walls' waves
    // cylindrical from the axis, its floor and ceiling hard - the plane's
    // own solve of that square, at each point alike.
    void cylindricalWavesAsThePlanesAre()
    {
        const double f = 1000;
        const Run2 plane = solvePlane(f);
        QVERIFY2(plane.error.isEmpty(), qPrintable(plane.error));
        Model m = model3d(8);
        addBox(m, QStringLiteral("outer"), -100, -100, 0, 200, 200, 20);
        addBox(m, QStringLiteral("inner"), -20, -20, 0, 40, 40, 20);
        zDivisions(m, QStringLiteral("outer"), 2);
        const QString ac = addAcoustics(m, 2, QStringLiteral("0"), QJsonObject{{QStringLiteral("only"), QJsonArray{QStringLiteral("outer")}}});
        addFeature(m, ac, QStringLiteral("acoustics/pressure"), QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("inner")}}},
                   {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
        addFeature(m, ac, QStringLiteral("acoustics/radiation"),
                   QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("outer")}},
                               {QStringLiteral("side"), QJsonArray{QStringLiteral("left"), QStringLiteral("right"), QStringLiteral("front"), QStringLiteral("back")}},
                               {QStringLiteral("own"), true}},
                   {{QStringLiteral("wave"), QStringLiteral("cylindrical")}, {QStringLiteral("center"), pairOf(0, 0)}});
        onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        sv.s().select(0);
        QString said;
        double worst = 0;
        for (const auto& [x, y] : {std::pair{60.0, 0.0}, std::pair{50.0, 50.0}, std::pair{-30.0, 70.0}, std::pair{85.0, -85.0}, std::pair{0.0, -40.0}})
            for (double z : {3.0, 10.0, 17.0}) {
                const cd want(plane.at(QStringLiteral("acpr.p"), x, y), plane.at(QStringLiteral("acpr.p_im"), x, y));
                const cd got = pressureAt(sv.s(), ac, x, y, z);
                const double off = std::abs(got - want);
                worst = std::max(worst, off);
                said += QStringLiteral(" (%1, %2, %3): %4, the plane's %5;").arg(x).arg(y).arg(z).arg(complexText(got), complexText(want));
            }
        QVERIFY2(worst < 3e-3, qPrintable(said));
        // Its power out the same per metre of height as the plane's (its
        // thickness 1 m): 20 mm of it.
        const double P3 = global(sv.s(), ac + QStringLiteral(".Pout")), P2 = plane.global(QStringLiteral("acpr.Pout"));
        QVERIFY2(std::abs(P3 / (0.02 * P2) - 1) < 5e-3, qPrintable(QStringLiteral("Pout %1 W, the plane's %2 W/m").arg(P3).arg(P2)));
    }

    // A rigid box 310 x 230 x 130 mm: its modes c/2 √((l/a)² + (m/b)² +
    // (n/c)²), the uniform pressure's at 0 Hz first; its floor soft
    // instead, its modes' n odd halves (n + ½ in its place); each mode a
    // snapshot, scaled to a largest |p| of 1.
    void cavityModes()
    {
        const double a = 0.31, b = 0.23, c = 0.13;
        for (bool soft : {false, true}) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("box"), 0, 0, 0, 310, 230, 130);
            zDivisions(m, QStringLiteral("box"), 7);
            const QString ac = addAcoustics(m, 2, QStringLiteral("0.01"));
            if (soft) addFeature(m, ac, QStringLiteral("acoustics/soft"), ofSide(QStringLiteral("box"), QStringLiteral("bottom")));
            const int count = 8;
            onlyStep(m, QString(), count);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
            std::vector<double> exact;
            for (int l = 0; l < 6; ++l)
                for (int mm = 0; mm < 6; ++mm)
                    for (int n = 0; n < 6; ++n) {
                        const double nz = soft ? n + 0.5 : n;
                        exact.push_back(C0 / 2 * std::sqrt(std::pow(l / a, 2) + std::pow(mm / b, 2) + std::pow(nz / c, 2)));
                    }
            std::sort(exact.begin(), exact.end());
            QCOMPARE(sv.s().snapshotCount(), count);
            QString said;
            for (int i = 0; i < count; ++i) said += QStringLiteral(" %1 (%2)").arg(sv.s().snapshotFrequency(i), 0, 'g', 8).arg(exact[std::size_t(i)], 0, 'g', 8);
            for (int i = 0; i < count; ++i) {
                const double got = sv.s().snapshotFrequency(i), want = exact[std::size_t(i)];
                QVERIFY2(want == 0 ? std::abs(got) < 1e-3 : std::abs(got / want - 1) < 1e-4, qPrintable(QStringLiteral("soft %1:%2").arg(soft).arg(said)));
                QVERIFY(sv.s().snapshotMode(i));
                sv.s().select(i);
                QVERIFY2(std::abs(global(sv.s(), ac + QStringLiteral(".pmax")) - 1) < 1e-12, qPrintable(said));
                QCOMPARE(global(sv.s(), ac + QStringLiteral(".freq")), std::max(got, 0.0));
                QCOMPARE(valueAt(sv.s(), ac + QStringLiteral(".p_im"), 150, 100, 50), 0.0);
            }
            QVERIFY2(sv.r.log.join(QLatin1Char('\n')).contains(QStringLiteral("its loss factor is the frequency domain's")), qPrintable(why(sv)));
        }
    }

    // Driven at its discrete resonance - a hard-walled duct 100 x 20 x 20 mm
    // pushed at its left, its second mode found by an Eigenfrequency step
    // first: with no loss refused, and just off it accepted (ω² 5e-8 off)
    // or refused (3e-9 off) as its residual's limit, 1e-6 of its load, has
    // it; with a loss its pressure times η the
    // same down to a small loss, and a loss too small to bound it refused;
    // two ducts apart, one lossy and driven hard, the other lossless at its
    // own resonance, refused - each part judged by itself. By the default
    // solver and by Eigen's LU (Linux's, without Accelerate) alike, the
    // lossy part's residual against its load some 1.3e-14/η: a loss of 1e-11
    // within 0.1° of its answer; 3e-13 (some 0.04, under half the 10 %
    // limit) accepted, within 5°; 5e-14 (0.22-0.27, over twice it) refused -
    // the limit pinned from both sides.
    void aResonanceRefusedWithoutLoss()
    {
        // (QUCS_FEM_SOLVER as it was, however the function ends.)
        struct Restore {
            QByteArray before = qgetenv("QUCS_FEM_SOLVER");
            bool had = qEnvironmentVariableIsSet("QUCS_FEM_SOLVER");
            ~Restore()
            {
                if (had) qputenv("QUCS_FEM_SOLVER", before);
                else qunsetenv("QUCS_FEM_SOLVER");
            }
        } restore;
        struct Duct {
            QString label;
            double y, length;
            QString vn, eta;   // (eta empty: lossless)
        };
        const auto model = [](const std::vector<Duct>& ducts, const QString& frequencies, int modes) {
            Model m = model3d(5);
            for (const Duct& d : ducts) {
                addBox(m, d.label, 0, d.y, 0, d.length, 20, 20);
                zDivisions(m, d.label, 2);
            }
            const QString ac = addAcoustics(m, 2, QStringLiteral("0"));
            for (const Duct& d : ducts) {
                addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(d.label, QStringLiteral("left")), {{QStringLiteral("vn"), d.vn}});
                if (!d.eta.isEmpty()) {
                    Node own = m.make(QStringLiteral("acoustics/model"));
                    own.props.insert(QStringLiteral("selection"), objects(d.label));
                    own.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                    own.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                    own.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
                    own.props.insert(QStringLiteral("eta"), d.eta);
                    m.add(ac, own);
                }
            }
            onlyStep(m, frequencies, modes);
            return std::pair{m, ac};
        };
        // (Each case: its ducts with η where the one judged is lossy, where its
        // pressure is read, its mode nearest c/L of that length among how
        // many, the losses accepted - right within 'right' of η 1e-6's p η -
        // and those refused.)
        struct Case {
            QString what;
            std::function<std::vector<Duct>(const QString& eta)> ducts;
            double x, y, length;
            int modes;
            std::vector<std::pair<double, double>> accepted;
            std::vector<double> refused;
        };
        const QString v = QStringLiteral("1[mm/s]");
        const std::vector<Case> cases{
            {QStringLiteral("the duct"), [&](const QString& eta) { return std::vector<Duct>{{QStringLiteral("duct"), 0, 100, v, eta}}; }, 100, 10, 0.1, 4,
             {{1e-10, 1e-3}, {1e-11, 1e-2}, {3e-13, 0.12}}, {5e-14, 1e-15}},
            {QStringLiteral("a duct beside one driven harder"),
             [&](const QString& eta) {
                 return std::vector<Duct>{{QStringLiteral("a"), 0, 100, QStringLiteral("1[m/s]"), QStringLiteral("0.01")}, {QStringLiteral("b"), 40, 90, v, eta}};
             },
             89, 50, 0.09, 8, {{1e-10, 1e-3}, {1e-11, 1e-2}, {3e-13, 0.12}}, {5e-14, 1e-15}}};
        for (const char* solver : {"", "eigen"})
        for (const Case& c0 : cases) {
            if (*solver) qputenv("QUCS_FEM_SOLVER", solver);
            else if (restore.had) qputenv("QUCS_FEM_SOLVER", restore.before);
            else qunsetenv("QUCS_FEM_SOLVER");
            Case c = c0;
            c.what += *solver ? QStringLiteral(" by Eigen's LU") : QStringLiteral(" by the default solver");
            const double fa = C0 / c.length;
            const auto [mm, ac] = model(c.ducts(QString()), QString(), c.modes);
            const Solved modes = solve(mm);
            QVERIFY2(modes.error.isEmpty(), qPrintable(c.what + QStringLiteral(": ") + why(modes)));
            double f = 0;
            for (int k = 0; k < modes.s().snapshotCount(); ++k)
                if (std::abs(modes.s().snapshotFrequency(k) - fa) < std::abs(f - fa)) f = modes.s().snapshotFrequency(k);
            QVERIFY2(std::abs(f / fa - 1) < 1e-3, qPrintable(QStringLiteral("%1: its mode %2 Hz, c/L %3").arg(c.what).arg(f).arg(fa)));
            QString at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
            auto pTimes = [&](double eta, QString* error) {
                const auto [m1, a1] = model(c.ducts(QString::number(eta, 'g', 17)), at, 0);
                const Solved sv = solve(m1);
                *error = sv.error;
                if (!sv.error.isEmpty()) return cd(0, 0);
                sv.s().select(0);
                return eta * pressureAt(sv.s(), a1, c.x, c.y, 10);
            };
            QString error;
            // (Its frequency made the discrete resonance's to rounding: the
            // eigensolve's leaves ω² some 2e-10 off, and a loss under that
            // is not at the resonance. Near it p ∝ 1/(δ + jη), δ = (ωr² -
            // ω²)/ω²: p η at η 1e-9 over its own at 1e-6 is 1/(1 - jδ/1e-9).)
            for (int pass = 0; pass < 2; ++pass) {
                const cd big = pTimes(1e-6, &error), small = pTimes(1e-9, &error);
                QVERIFY2(error.isEmpty() && std::abs(big) > 0, qPrintable(c.what + QStringLiteral(": ") + error));
                const double delta = -(big / small).imag() * 1e-9;
                f *= std::sqrt(1 + delta);
                at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
            }
            QString said = QStringLiteral("%1 at %2 Hz:").arg(c.what).arg(f, 0, 'g', 15);
            // Lossless: refused.
            {
                const auto [m0, a0] = model(c.ducts(QString()), at, 0);
                const Solved sv = solve(m0);
                QVERIFY2(sv.error.contains(QStringLiteral("a resonance of a cavity with no losses")), qPrintable(said + QStringLiteral(" lossless: ") + why(sv)));
            }
            const cd ref = pTimes(1e-6, &error);
            QVERIFY2(error.isEmpty() && std::abs(ref) > 0, qPrintable(said + QStringLiteral(" η 1e-6: ") + error));
            said += QStringLiteral(" p η at 1e-6 %1;").arg(complexText(ref));
            // Lossless just off it, ω² (1 + d): its residual against its
            // load some 1.25e-14/d - at d 5e-8 a quarter of the limit,
            // accepted, p = j (p η at 1e-6)/(-d) as p ∝ 1/(δ + jη) has it; at
            // 3e-9 four times the limit, refused.
            for (const double d : {5e-8, 3e-9}) {
                const auto [m0, a0] = model(c.ducts(QString()), QStringLiteral("%1[Hz]").arg(f * std::sqrt(1 + d), 0, 'g', 17), 0);
                const Solved sv = solve(m0);
                if (d > 1e-8) {
                    QVERIFY2(sv.error.isEmpty(), qPrintable(said + QStringLiteral(" lossless, %1 off: ").arg(d) + why(sv)));
                    sv.s().select(0);
                    const cd ratio = pressureAt(sv.s(), a0, c.x, c.y, 10) * (-d) / (cd(0, 1) * ref);
                    QVERIFY2(std::abs(ratio - 1.0) < 1e-3, qPrintable(said + QStringLiteral(" lossless, %1 off: p off by %2").arg(d).arg(complexText(ratio - 1.0))));
                } else {
                    QVERIFY2(sv.error.contains(QStringLiteral("a resonance of a cavity with no losses")),
                             qPrintable(said + QStringLiteral(" lossless, %1 off: ").arg(d) + why(sv)));
                }
            }
            for (const auto& [eta, right] : c.accepted) {
                const cd got = pTimes(eta, &error);
                const cd ratio = error.isEmpty() ? got / ref : cd(0, 0);
                said += QStringLiteral(" at %1 |p| η off by %2, its phase by %3°;").arg(eta).arg(std::abs(ratio) - 1, 0, 'g', 3).arg(std::arg(ratio) * 180 / M_PI, 0, 'g', 3);
                QVERIFY2(error.isEmpty(), qPrintable(said + error));
                QVERIFY2(std::abs(ratio - 1.0) < right, qPrintable(said));
            }
            for (double eta : c.refused) {
                (void)pTimes(eta, &error);
                said += QStringLiteral(" η %1: %2;").arg(eta).arg(error.isEmpty() ? QStringLiteral("(solved)") : error.left(90));
                QVERIFY2(error.contains(QStringLiteral("a resonance its losses are too small to bound")), qPrintable(said));
            }
        }
    }

    // A Pressure and a Sound Soft Boundary held on a face inside the fluid,
    // between two boxes of it (a 0-60 mm, b 60-100 mm along x, 20 x 20 mm),
    // as on its outer faces. Held at 1 Pa there, b's right end soft and a's
    // left hard: p = cos(kx)/cos(ka) in a, sin(k(L - x))/sin(k(L - a)) in b.
    // Held soft there, a's left pushed by v0 and b's right hard: p = j ρ c v0
    // sin(k(a - x))/cos(ka) in a, and b - not driven - silent.
    void aPressureInsideTheFluid()
    {
        const double f = 1000, k = 2 * M_PI * f / C0, a = 0.06, L = 0.1, v0 = 1e-3;
        for (int soft = 0; soft < 2; ++soft) {
            Model m = model3d(5);
            addBox(m, QStringLiteral("a"), 0, 0, 0, 60, 20, 20);
            addBox(m, QStringLiteral("b"), 60, 0, 0, 40, 20, 20);
            zDivisions(m, QStringLiteral("a"), 2);
            zDivisions(m, QStringLiteral("b"), 2);
            const QString ac = addAcoustics(m, 2);
            if (soft) {
                addFeature(m, ac, QStringLiteral("acoustics/soft"), ofSide(QStringLiteral("a"), QStringLiteral("right")));
                addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("a"), QStringLiteral("left")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            } else {
                addFeature(m, ac, QStringLiteral("acoustics/pressure"), ofSide(QStringLiteral("a"), QStringLiteral("right")), {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
                addFeature(m, ac, QStringLiteral("acoustics/soft"), ofSide(QStringLiteral("b"), QStringLiteral("right")));
            }
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f));
            const Solved sv = solve(m);
            const QString name = soft ? QStringLiteral("soft inside") : QStringLiteral("a pressure inside");
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            sv.s().select(0);
            const double scale = soft ? Rho * C0 * v0 / std::abs(std::cos(k * a)) : 1 / std::abs(std::sin(k * (L - a)));
            for (double x : {5.0, 25.0, 50.0, 59.0, 61.0, 75.0, 95.0}) {
                const double s = x * 1e-3;
                cd want;
                if (soft) want = s < a ? cd(0, Rho * C0 * v0) * std::sin(k * (a - s)) / std::cos(k * a) : cd(0);
                else want = s < a ? std::cos(k * s) / std::cos(k * a) : std::sin(k * (L - s)) / std::sin(k * (L - a));
                const cd got = pressureAt(sv.s(), ac, x, 10, 10);
                QVERIFY2(std::abs(got - want) < 1e-3 * scale,
                         qPrintable(QStringLiteral("%1 at x %2 mm: p %3, exactly %4").arg(name).arg(x).arg(complexText(got), complexText(want))));
            }
        }
    }

    // Two fluids meeting only at a face held at 1 Pa share no rows, each a
    // part of its own: a (0-60 mm, η 0.01, pushed at its left) and b (60-100
    // mm, lossless, hard at its right), at b's quarter-wave resonance (found
    // by an Eigenfrequency step, then made the discrete one's to rounding
    // with a small loss in b, as aResonanceRefusedWithoutLoss does). b is
    // refused as a cavity with no losses whether a is pushed hard or
    // faintly - judged with a, as one lossy part, it was solved, |p| at b's
    // far end some 1e14 Pa, or refused as a loss too small to bound -, and
    // solved with a loss of 1e-6 in b.
    void aPartBehindAHeldFace()
    {
        const auto model = [](const QString& vA, const QString& etaB, const QString& frequencies, int modes) {
            Model m = model3d(5);
            addBox(m, QStringLiteral("a"), 0, 0, 0, 60, 20, 20);
            addBox(m, QStringLiteral("b"), 60, 0, 0, 40, 20, 20);
            zDivisions(m, QStringLiteral("a"), 2);
            zDivisions(m, QStringLiteral("b"), 2);
            const QString ac = addAcoustics(m, 2);
            const auto lossOf = [&m, &ac](const QString& label, const QString& eta) {
                Node own = m.make(QStringLiteral("acoustics/model"));
                own.props.insert(QStringLiteral("selection"), objects(label));
                own.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                own.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                own.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
                own.props.insert(QStringLiteral("eta"), eta);
                m.add(ac, own);
            };
            lossOf(QStringLiteral("a"), QStringLiteral("0.01"));
            if (!etaB.isEmpty()) lossOf(QStringLiteral("b"), etaB);
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("a"), QStringLiteral("left")), {{QStringLiteral("vn"), vA}});
            addFeature(m, ac, QStringLiteral("acoustics/pressure"), ofSide(QStringLiteral("b"), QStringLiteral("left")), {{QStringLiteral("p0"), QStringLiteral("1[Pa]")}});
            onlyStep(m, frequencies, modes);
            return std::pair{m, ac};
        };
        const QString hard = QStringLiteral("1[m/s]"), faint = QStringLiteral("1[mm/s]");
        const double fq = C0 / (4 * 0.04);
        const auto [mm, acm] = model(hard, QString(), QString(), 4);
        (void)acm;
        const Solved modes = solve(mm);
        QVERIFY2(modes.error.isEmpty(), qPrintable(why(modes)));
        double f = 0;
        for (int k = 0; k < modes.s().snapshotCount(); ++k)
            if (std::abs(modes.s().snapshotFrequency(k) - fq) < std::abs(f - fq)) f = modes.s().snapshotFrequency(k);
        QVERIFY2(std::abs(f / fq - 1) < 1e-3, qPrintable(QStringLiteral("b's mode %1 Hz, c/4L %2").arg(f).arg(fq)));
        const auto pTimes = [&](double eta, double at, QString* error) {
            const auto [m1, a1] = model(hard, QString::number(eta, 'g', 17), QStringLiteral("%1[Hz]").arg(at, 0, 'g', 17), 0);
            const Solved sv = solve(m1);
            *error = sv.error;
            if (!sv.error.isEmpty()) return cd(0, 0);
            sv.s().select(0);
            return eta * pressureAt(sv.s(), a1, 99, 10, 10);
        };
        QString error;
        for (int pass = 0; pass < 2; ++pass) {
            const cd big = pTimes(1e-6, f, &error), small = pTimes(1e-9, f, &error);
            QVERIFY2(error.isEmpty() && std::abs(big) > 0, qPrintable(error));
            f *= std::sqrt(1 - (big / small).imag() * 1e-9);
        }
        const QString at = QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17);
        for (const QString& v : {hard, faint}) {
            const auto [m0, a0] = model(v, QString(), at, 0);
            const Solved sv = solve(m0);
            QString said = sv.error;
            if (sv.error.isEmpty()) {
                sv.s().select(0);
                said = QStringLiteral("solved, |p| at b's far end %1 Pa").arg(std::abs(pressureAt(sv.s(), a0, 99, 10, 10)), 0, 'g', 3);
            }
            QVERIFY2(sv.error.contains(QStringLiteral("a resonance of a cavity with no losses")),
                     qPrintable(QStringLiteral("a pushed at %1, b lossless, at %2: %3").arg(v, at, said)));
        }
        (void)pTimes(1e-6, f, &error);
        QVERIFY2(error.isEmpty(), qPrintable(QStringLiteral("b's loss 1e-6 at %1: %2").arg(at, error)));
    }

    // A steel slab 10 mm thick, its base shaken 1 nm along the column, under
    // water 30 mm deep whose far end lets the waves out; held across
    // (rollers on the slab's sides, the water's hard): one dimension, the
    // plane's own test's case. u = u0 cos ks s + B sin ks s in the steel (M
    // = E (1 - ν)/((1 + ν)(1 - 2ν)), ks = ω √(ρs/M)); at its face M u' = -p,
    // p = jω Zf u (Zf = ρf cf), the wave going on. The column along z and
    // along x (the face a floor's and a wall's), the water beyond the slab
    // and before it (the normal out of the solid each way); the solid of
    // order 2 with the fluid's 2, and of order 1 with it. Its face's
    // displacement, the water's p, the steel's stress at its face -p (of
    // order 2) and the power out; the fluid solved alone, its boundary a hard wall, said.
    void aSlabUnderWater()
    {
        const double E = 200e9, nu = 0.3, rhos = 7850, rhof = 998, cf = 1481, t = 0.01, u0 = 1e-9, f = 50e3, w = 2 * M_PI * f;
        const double M = E * (1 - nu) / ((1 + nu) * (1 - 2 * nu)), ks = w * std::sqrt(rhos / M), kf = w / cf, Zf = rhof * cf;
        const cd j(0, 1);
        const cd B = u0 * (M * ks * std::sin(ks * t) - j * w * Zf * std::cos(ks * t)) / (M * ks * std::cos(ks * t) + j * w * Zf * std::sin(ks * t));
        const cd face = u0 * std::cos(ks * t) + B * std::sin(ks * t), pface = j * w * Zf * face;
        struct Case {
            const char* name;
            int axis;          // 0 x, 2 z
            int sign;          // +1 the water beyond the slab (along the axis), -1 before it
            int solidOrder;
        };
        for (const Case& c : {Case{"up z", 2, 1, 2}, Case{"down z", 2, -1, 1}, Case{"along x", 0, 1, 1}, Case{"back along x", 0, -1, 2}}) {
            const QString name = QString::fromLatin1(c.name);
            // (Along the axis a: the slab 0-10 and the water 10-40 mm, or
            // the water 0-30 and the slab 30-40.)
            const double slab0 = c.sign > 0 ? 0 : 30, water0 = c.sign > 0 ? 10 : 0;
            const auto point = [&](double a, double u, double v) { return c.axis == 2 ? Vec3{u, v, a} : Vec3{a, u, v}; };
            const auto box = [&](Model& m, const QString& label, double a0, double len) {
                if (c.axis == 2) addBox(m, label, 0, 0, a0, 2, 2, len);
                else addBox(m, label, a0, 0, 0, len, 2, 2);
            };
            // Its sides by the axis: where the slab is shaken, its face to
            // the water, the water's far end, and the slab's sides.
            const QString lo = c.axis == 2 ? QStringLiteral("bottom") : QStringLiteral("left"), hi = c.axis == 2 ? QStringLiteral("top") : QStringLiteral("right");
            const QString base = c.sign > 0 ? lo : hi, toWater = c.sign > 0 ? hi : lo, far = c.sign > 0 ? hi : lo;
            const QStringList across = c.axis == 2 ? QStringList{QStringLiteral("left"), QStringLiteral("right"), QStringLiteral("front"), QStringLiteral("back")}
                                                   : QStringList{QStringLiteral("front"), QStringLiteral("back"), QStringLiteral("bottom"), QStringLiteral("top")};
            const auto model = [&](bool alone) {
                Model m = model3d(1);
                box(m, QStringLiteral("slab"), slab0, 10);
                box(m, QStringLiteral("water"), water0, 30);
                if (c.axis == 2) {
                    zDivisions(m, QStringLiteral("slab"), 10);
                    zDivisions(m, QStringLiteral("water"), 30);
                }
                const QString solid = addSolid(m, c.solidOrder, only({QStringLiteral("slab")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"),
                                               QStringLiteral("7850[kg/m^3]"));
                // (Shaken 1 nm along the column, from the slab to the water.)
                const QString shake = QStringLiteral("%1[nm]").arg(c.sign);
                addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("slab"), base),
                           c.axis == 2 ? QJsonObject{{QStringLiteral("x"), false}, {QStringLiteral("y"), false}, {QStringLiteral("z"), true}, {QStringLiteral("w0"), shake}}
                                       : QJsonObject{{QStringLiteral("x"), true}, {QStringLiteral("u0"), shake}, {QStringLiteral("y"), false}, {QStringLiteral("z"), false}});
                for (const QString& side : across) addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("slab"), side));
                const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("water")}));
                setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
                addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("slab"), toWater), {{QStringLiteral("solid"), solid}});
                addFeature(m, ac, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("water"), far));
                onlyStep(m, QStringLiteral("50[kHz]"));
                if (alone)
                    for (Node& st : m.root.children)
                        if (st.type == QLatin1String("study"))
                            for (Node& step : st.children)
                                if (step.enabled) step.props.insert(QStringLiteral("physics"), QJsonArray{ac});
                return std::tuple{m, solid, ac};
            };
            const auto [m, solid, ac] = model(false);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            QVERIFY2(sv.r.log.join(QLatin1Char('\n')).contains(QStringLiteral("with %1").arg(ac)), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            const auto at = [&](const QString& text, const Vec3& x) { return valueAt(s, text, x.x, x.y, x.z); };
            // Its face's displacement along the column, from just inside the
            // slab.
            const QString along = solid + (c.axis == 2 ? QStringLiteral(".w") : QStringLiteral(".u"));
            const double faceAt = c.sign > 0 ? 9.99 : 30.01;
            const cd uf = double(c.sign) * cd(at(along, point(faceAt, 1, 1)), at(along + QStringLiteral("_im"), point(faceAt, 1, 1)));
            QVERIFY2(std::abs(uf - face) < 1e-3 * std::abs(face),
                     qPrintable(QStringLiteral("%1: its face %2 m, exactly %3").arg(name, complexText(uf), complexText(face))));
            // The water's p, the wave going on from the face, uniform across.
            for (const double d : {0.01, 5.0, 15.0, 29.99})
                for (const auto& [u, v] : {std::pair{1.0, 1.0}, std::pair{0.3, 1.7}}) {
                    const double a = c.sign > 0 ? 10 + d : 30 - d;
                    const cd exact = pface * std::exp(-j * kf * d * 1e-3);
                    const Vec3 x = point(a, u, v);
                    const cd got = pressureAt(s, ac, x.x, x.y, x.z);
                    QVERIFY2(std::abs(got - exact) < 1e-3 * std::abs(pface),
                             qPrintable(QStringLiteral("%1, %2 mm into the water: p %3, exactly %4").arg(name).arg(d).arg(complexText(got), complexText(exact))));
                }
            // The steel's stress along the column at its face, -p (its scale
            // inside M ks u0, thirty times p's) - of order 2: a linear
            // prism's stress is its middle's, M ks² u0 h/2 off it at its
            // face, near |p| itself. Its power out.
            if (c.solidOrder == 2) {
                const double sa = at(solid + (c.axis == 2 ? QStringLiteral(".sz") : QStringLiteral(".sx")), point(faceAt, 1, 1));
                QVERIFY2(std::abs(sa + pface.real()) < 1e-2 * M * ks * u0,
                         qPrintable(QStringLiteral("%1: its stress %2, -p %3").arg(name).arg(sa).arg(-pface.real())));
            }
            const double P = 0.5 * std::norm(pface) / Zf * 4e-6;
            QVERIFY2(std::abs(global(s, ac + QStringLiteral(".Pout")) / P - 1) < 1e-3,
                     qPrintable(QStringLiteral("%1: Pout %2 W, exactly %3").arg(name).arg(global(s, ac + QStringLiteral(".Pout"))).arg(P)));
            // The fluid alone, the solid not solved: its Acoustic-Structure
            // Boundary a hard wall, said.
            if (c.sign < 0 || c.axis != 2) continue;
            const auto [ma, sa2, aa] = model(true);
            (void)sa2;
            (void)aa;
            const Solved a = solve(ma);
            QVERIFY2(a.error.isEmpty(), qPrintable(why(a)));
            QVERIFY2(a.r.log.join(QLatin1Char('\n')).contains(QStringLiteral("is not solved with it here - its Acoustic-Structure Boundary a sound hard wall")),
                     qPrintable(why(a)));
        }
    }

    // A duct of water 30 mm long, pushed at 1 mm/s at one end, closed at the
    // other by a plastic layer 6 mm thick (E 3 GPa, ν 0.35, ρ 1200 kg/m³ -
    // its impedance near the water's) held behind: driven through the fluid
    // alone. p = a e^{-jks} + b e^{jks} in the water, u = B sin(ks (L + t -
    // s)) in the layer; at the face p' = ρ ω² u, M u' = -p. Along y - the
    // face a wall's facing y. And a block held on its face to a duct's air:
    // its reaction the air's push - with its boundary disabled, the two
    // solved apart and nothing said, the block unloaded.
    void aLayerClosingADuct()
    {
        const double E = 3e9, nu = 0.35, rhos = 1200, rhof = 998, cf = 1481, L = 0.03, t = 0.006, v0 = 1e-3, f = 50e3, w = 2 * M_PI * f;
        const double M = E * (1 - nu) / ((1 + nu) * (1 - 2 * nu)), ks = w * std::sqrt(rhos / M), k = w / cf;
        const cd j(0, 1);
        const cd A[3][3] = {{j * k / rhof, -j * k / rhof, 0},
                            {-j * k * std::exp(-j * k * L), j * k * std::exp(j * k * L), -rhof * w * w * std::sin(ks * t)},
                            {std::exp(-j * k * L), std::exp(j * k * L), -M * ks * std::cos(ks * t)}};
        const cd rhs[3] = {j * w * v0, 0, 0};
        const std::array<cd, 3> x = solve3(A, rhs);
        const cd a = x[0], b = x[1], Bs = x[2];
        Model m = model3d(1);
        addBox(m, QStringLiteral("duct"), 0, 0, 0, 2, 30, 2);
        addBox(m, QStringLiteral("layer"), 0, 30, 0, 2, 6, 2);
        const QString solid = addSolid(m, 2, only({QStringLiteral("layer")}), QStringLiteral("3[GPa]"), QStringLiteral("0.35"), QStringLiteral("1200[kg/m^3]"));
        addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("layer"), QStringLiteral("back")));
        for (const char* side : {"left", "right", "bottom", "top"})
            addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("layer"), QString::fromLatin1(side)));
        const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("duct")}));
        setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
        addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("front")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
        addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("layer"), QStringLiteral("front")), {{QStringLiteral("solid"), solid}});
        onlyStep(m, QStringLiteral("50[kHz]"));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        s.select(0);
        double scale = 0;
        for (double y = 0; y <= L + 1e-9; y += L / 60) scale = std::max(scale, std::abs(a * std::exp(-j * k * y) + b * std::exp(j * k * y)));
        for (const double y : {0.5, 10.0, 20.0, 29.9}) {
            const cd exact = a * std::exp(-j * k * y * 1e-3) + b * std::exp(j * k * y * 1e-3), got = pressureAt(s, ac, 1, y, 1);
            QVERIFY2(std::abs(got - exact) < 1e-3 * scale, qPrintable(QStringLiteral("at y %1 mm: p %2, exactly %3").arg(y).arg(complexText(got), complexText(exact))));
        }
        const double umax = std::abs(Bs);
        for (const double y : {30.1, 33.0, 35.5}) {
            const cd exact = Bs * std::sin(ks * (L + t - y * 1e-3));
            const cd got(valueAt(s, solid + QStringLiteral(".v"), 1, y, 1), valueAt(s, solid + QStringLiteral(".v_im"), 1, y, 1));
            QVERIFY2(std::abs(got - exact) < 1e-3 * umax, qPrintable(QStringLiteral("at y %1 mm: v %2, exactly %3").arg(y).arg(complexText(got), complexText(exact))));
        }
        // A block held on its face to the air of a duct 100 x 20 x 20 mm
        // pushed at 1 mm/s at 1 kHz: the duct's end hard, p = A cos(k (L -
        // x)), A = -jωρ v0/(k sin kL); the block's reaction there what the
        // air pushes it with, held back, -A times the face's area.
        {
            const double Ld = 0.1, area = 4e-4, wd = 2 * M_PI * 1000, kd = wd / C0;
            const cd Ad = -j * wd * Rho * v0 / (kd * std::sin(kd * Ld));
            Model md = model3d(5);
            addBox(md, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
            addBox(md, QStringLiteral("block"), 100, 0, 0, 20, 20, 20);
            zDivisions(md, QStringLiteral("duct"), 2);
            const QString block = addSolid(md, 2, only({QStringLiteral("block")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"), QStringLiteral("7850[kg/m^3]"));
            addFeature(md, block, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("block"), QStringLiteral("left")));
            const QString air = addAcoustics(md, 2, QString(), only({QStringLiteral("duct")}));
            addFeature(md, air, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("left")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            addFeature(md, air, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("block"), QStringLiteral("left")), {{QStringLiteral("solid"), block}});
            onlyStep(md, QStringLiteral("1[kHz]"));
            const Solved sd = solve(md);
            QVERIFY2(sd.error.isEmpty(), qPrintable(why(sd)));
            sd.s().select(0);
            const cd pEnd = pressureAt(sd.s(), air, 99.9, 10, 10);
            QVERIFY2(std::abs(pEnd - Ad) < 1e-3 * std::abs(Ad), qPrintable(QStringLiteral("p at the block %1, exactly %2").arg(complexText(pEnd), complexText(Ad))));
            const cd R(global(sd.s(), block + QStringLiteral(".Rx")), global(sd.s(), block + QStringLiteral(".Rx_im")));
            QVERIFY2(std::abs(R + Ad * area) < 1e-3 * std::abs(Ad) * area,
                     qPrintable(QStringLiteral("its reaction %1 N, exactly %2").arg(complexText(R), complexText(-Ad * area))));
            for (Node& c : md.find(air)->children)
                if (c.type == QLatin1String("acoustics/structure")) c.enabled = false;
            const Solved off = solve(md);
            const QString log = off.r.log.join(QLatin1Char('\n'));
            QVERIFY2(off.error.isEmpty() && !log.contains(QStringLiteral("with %1").arg(air)) && !log.contains(QStringLiteral("Acoustic-Structure Boundary")),
                     qPrintable(why(off)));
            off.s().select(0);
            const cd pOff = pressureAt(off.s(), air, 99.9, 10, 10);
            QVERIFY2(std::abs(pOff - Ad) < 1e-3 * std::abs(Ad), qPrintable(QStringLiteral("disabled: p at the block %1, exactly %2").arg(complexText(pOff), complexText(Ad))));
            const cd Roff(global(off.s(), block + QStringLiteral(".Rx")), global(off.s(), block + QStringLiteral(".Rx_im")));
            QVERIFY2(std::abs(Roff) < 1e-9 * std::abs(Ad) * area, qPrintable(QStringLiteral("disabled: its reaction %1 N").arg(complexText(Roff))));
        }
    }

    // A steel slab 10 mm thick, free at its base, its face to the water
    // held moving 1 nm along the column, under water 30 mm deep whose far
    // end lets the waves out; held across (rollers on its sides): the held
    // face pushes the water, p = jω Zf u0 e^{-jkd}; u = u0 cos(ks z)/cos(ks
    // t) in the steel, the face's reaction its area times (M u' + p) = -M ks
    // u0 tan(ks t) + p0 (the water's push held back too). Its power out.
    // The solid of orders 2 and 1.
    void aFaceHeldMovingUnderWater()
    {
        const double E = 200e9, nu = 0.3, rhos = 7850, rhof = 998, cf = 1481, t = 0.01, u0 = 1e-9, f = 50e3, w = 2 * M_PI * f, area = 4e-6;
        const double M = E * (1 - nu) / ((1 + nu) * (1 - 2 * nu)), ks = w * std::sqrt(rhos / M), kf = w / cf, Zf = rhof * cf;
        const cd j(0, 1);
        const cd p0 = j * w * Zf * u0, R = area * (-M * ks * u0 * std::tan(ks * t) + p0);
        for (const int order : {2, 1}) {
            const QString name = QStringLiteral("order %1").arg(order);
            Model m = model3d(1);
            addBox(m, QStringLiteral("slab"), 0, 0, 0, 2, 2, 10);
            addBox(m, QStringLiteral("water"), 0, 0, 10, 2, 2, 30);
            zDivisions(m, QStringLiteral("slab"), 10);
            zDivisions(m, QStringLiteral("water"), 30);
            const QString solid = addSolid(m, order, only({QStringLiteral("slab")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"), QStringLiteral("7850[kg/m^3]"));
            addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("slab"), QStringLiteral("top")),
                       {{QStringLiteral("x"), false}, {QStringLiteral("y"), false}, {QStringLiteral("z"), true}, {QStringLiteral("w0"), QStringLiteral("1[nm]")}});
            for (const char* side : {"left", "right", "front", "back"})
                addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("slab"), QString::fromLatin1(side)));
            const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("water")}));
            setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("slab"), QStringLiteral("top")), {{QStringLiteral("solid"), solid}});
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("water"), QStringLiteral("top")));
            onlyStep(m, QStringLiteral("50[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            for (const double d : {0.01, 15.0, 29.99})
                for (const auto& [x, y] : {std::pair{1.0, 1.0}, std::pair{0.3, 1.7}}) {
                    const cd exact = p0 * std::exp(-j * kf * d * 1e-3), got = pressureAt(s, ac, x, y, 10 + d);
                    QVERIFY2(std::abs(got - exact) < 1e-4 * std::abs(p0),
                             qPrintable(QStringLiteral("%1, %2 mm into the water: p %3, exactly %4").arg(name).arg(d).arg(complexText(got), complexText(exact))));
                }
            const cd Rz(global(s, solid + QStringLiteral(".Rz")), global(s, solid + QStringLiteral(".Rz_im")));
            QVERIFY2(std::abs(Rz - R) < (order == 2 ? 1e-6 : 1e-3) * std::abs(R),
                     qPrintable(QStringLiteral("%1: its face's reaction %2 N, exactly %3").arg(name, complexText(Rz), complexText(R))));
            const double P = 0.5 * std::norm(p0) / Zf * area;
            QVERIFY2(std::abs(global(s, ac + QStringLiteral(".Pout")) / P - 1) < 1e-4,
                     qPrintable(QStringLiteral("%1: Pout %2 W, exactly %3").arg(name).arg(global(s, ac + QStringLiteral(".Pout"))).arg(P)));
        }
    }

    // A plastic plate 6 mm thick (rollers on its sides) between two ducts
    // of water 30 mm long, the first pushed at 1 mm/s at its far end, the
    // second letting the waves out at its: p = a e^{-jky} + b e^{jky} in
    // the first, u = C cos(ks s) + D sin(ks s) in the plate, p = c
    // e^{-jks'} in the second; at each face p' = ρ ω² u, M u' = -p. The
    // ducts one acoustics, its boundary on both faces, and each its own,
    // the two the same and the 1D answer's.
    void aPlateBetweenTwoDucts()
    {
        const double E = 3e9, nu = 0.35, rhos = 1200, rhof = 998, cf = 1481, L = 0.03, t = 0.006, v0 = 1e-3, f = 50e3, w = 2 * M_PI * f;
        const double M = E * (1 - nu) / ((1 + nu) * (1 - 2 * nu)), ks = w * std::sqrt(rhos / M), k = w / cf;
        const cd j(0, 1), eL = std::exp(-j * k * L);
        const double cs = std::cos(ks * t), sn = std::sin(ks * t);
        // (a, b, C, D, c.)
        const std::vector<cd> x = solveN({{j * k / rhof, -j * k / rhof, 0, 0, 0},
                                          {-j * k * eL, j * k / eL, -rhof * w * w, 0, 0},
                                          {eL, 1.0 / eL, 0, M * ks, 0},
                                          {0, 0, rhof * w * w * cs, rhof * w * w * sn, j * k},
                                          {0, 0, -M * ks * sn, M * ks * cs, 1}},
                                         {j * w * v0, 0, 0, 0, 0});
        const cd a = x[0], b = x[1], C = x[2], D = x[3], c = x[4];
        const auto exactP = [&](double y) {
            return y <= 30 ? a * std::exp(-j * k * y * 1e-3) + b * std::exp(j * k * y * 1e-3) : c * std::exp(-j * k * (y - 36) * 1e-3);
        };
        const auto exactV = [&](double y) { return C * std::cos(ks * (y - 30) * 1e-3) + D * std::sin(ks * (y - 30) * 1e-3); };
        double pscale = std::abs(c);
        for (double y = 0; y <= 30; y += 0.5) pscale = std::max(pscale, std::abs(exactP(y)));
        const double vscale = std::hypot(std::abs(C), std::abs(D));
        std::vector<cd> first;
        for (const bool two : {false, true}) {
            const QString name = two ? QStringLiteral("two acoustics") : QStringLiteral("one acoustics");
            Model m = model3d(1);
            addBox(m, QStringLiteral("near"), 0, 0, 0, 2, 30, 2);
            addBox(m, QStringLiteral("plate"), 0, 30, 0, 2, 6, 2);
            addBox(m, QStringLiteral("far"), 0, 36, 0, 2, 30, 2);
            const QString solid = addSolid(m, 2, only({QStringLiteral("plate")}), QStringLiteral("3[GPa]"), QStringLiteral("0.35"), QStringLiteral("1200[kg/m^3]"));
            for (const char* side : {"left", "right", "bottom", "top"})
                addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("plate"), QString::fromLatin1(side)));
            const QString near = addAcoustics(m, 2, QString(), only(two ? QStringList{QStringLiteral("near")} : QStringList{QStringLiteral("near"), QStringLiteral("far")}));
            const QString far = two ? addAcoustics(m, 2, QString(), only({QStringLiteral("far")})) : near;
            for (const QString& ac : {near, far}) setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
            addFeature(m, near, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("near"), QStringLiteral("front")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            addFeature(m, near, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("plate"), QStringLiteral("front")), {{QStringLiteral("solid"), solid}});
            addFeature(m, far, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("plate"), QStringLiteral("back")), {{QStringLiteral("solid"), solid}});
            addFeature(m, far, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("far"), QStringLiteral("back")));
            onlyStep(m, QStringLiteral("50[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            std::vector<cd> got;
            QString all;
            double worst = 0;
            for (const double y : {0.5, 15.0, 29.9, 36.1, 50.0, 65.5}) {
                const cd p = pressureAt(s, y <= 30 ? near : far, 1, y, 1);
                got.push_back(p);
                worst = std::max(worst, std::abs(p - exactP(y)) / pscale);
                all += QStringLiteral(" y %1: p %2, exactly %3;").arg(y).arg(complexText(p), complexText(exactP(y)));
            }
            QVERIFY2(worst < 5e-4, qPrintable(name + all));
            all.clear();
            worst = 0;
            for (const double y : {30.1, 33.0, 35.9}) {
                const cd v(valueAt(s, solid + QStringLiteral(".v"), 1, y, 1), valueAt(s, solid + QStringLiteral(".v_im"), 1, y, 1));
                got.push_back(v);
                worst = std::max(worst, std::abs(v - exactV(y)) / vscale);
                all += QStringLiteral(" y %1: v %2, exactly %3;").arg(y).arg(complexText(v), complexText(exactV(y)));
            }
            QVERIFY2(worst < 5e-4, qPrintable(name + all));
            if (!two) {
                first = got;
                continue;
            }
            for (std::size_t i = 0; i < got.size(); ++i)
                QVERIFY2(std::abs(got[i] - first[i]) < 1e-9 * std::abs(first[i]),
                         qPrintable(QStringLiteral("%1: %2, one acoustics' %3").arg(i).arg(complexText(got[i]), complexText(first[i]))));
        }
    }

    // A plastic slab 6 mm thick, its base held, under a column of water 30
    // mm deep pushed at its top at 1 mm/s - nothing lets the sound out (the
    // water's load its own: a base shaken loads the slab's rows with its
    // stiffness, under which the resonance's residual hides): at the coupled
    // system's resonance (its 1D formula's near 22.5 kHz, then the discrete
    // one's by the secant method on 1/p in ω², to rounding by a small loss
    // as aResonanceRefusedWithoutLoss does), judged as one part of the
    // whole system. With no damping and no loss: refused, the
    // solid's damping named. A loss factor in the slab of 1e-3 or 1e-6, the
    // water lossless, or in the water of 1e-3, the slab undamped: solved,
    // the loss reaching the mode - p η the same at each loss of the slab's
    // down to 3e-11. A loss of 2e-13 or 1e-15 in the slab: too small to
    // bound it, the water's losses named with its damping. Then a duct of
    // water beside them, not touching the slab, pushed at its own
    // resonance, the slab damped: refused as a part of its own with no
    // loss, the fluid named; solved with a loss of 1e-6 in the duct.
    void aResonanceOfTheCoupledSystem()
    {
        const double E = 3e9, nu = 0.35, rhos = 1200, rhof = 998, cf = 1481, t = 0.006, L = 0.03;
        const double M = E * (1 - nu) / ((1 + nu) * (1 - 2 * nu));
        // (The 1D column's resonance: M ks cos(ks t) + Zc sin(ks t) = 0, Zc
        // = ρ ω² cot(kL)/k the water's p over the face's displacement - times
        // sin(kL), free of Zc's poles.)
        const auto D = [&](double f) {
            const double w = 2 * M_PI * f, ks = w * std::sqrt(rhos / M), k = w / cf;
            return M * ks * std::cos(ks * t) * std::sin(k * L) + rhof * w * w * std::cos(k * L) * std::sin(ks * t) / k;
        };
        double lo = 1000, hi = 1000;
        while (hi < 60000 && (D(lo) > 0) == (D(hi + 100) > 0)) hi += 100;
        hi += 100;
        lo = hi - 100;
        for (int i = 0; i < 60; ++i) ((D(0.5 * (lo + hi)) > 0) == (D(lo) > 0) ? lo : hi) = 0.5 * (lo + hi);
        const double f1d = lo;
        QVERIFY2(f1d > 2000 && f1d < 30000, qPrintable(QStringLiteral("the column's resonance %1 Hz").arg(f1d)));
        struct Losses {
            QString slab, water, duct;   // empty: none
            bool withDuct = false;
        };
        const auto model = [](const Losses& l, double f) {
            Model m = model3d(1);
            addBox(m, QStringLiteral("slab"), 0, 0, 0, 2, 2, 6);
            addBox(m, QStringLiteral("water"), 0, 0, 6, 2, 2, 30);
            zDivisions(m, QStringLiteral("slab"), 6);
            zDivisions(m, QStringLiteral("water"), 30);
            QStringList fluid{QStringLiteral("water")};
            if (l.withDuct) {
                addBox(m, QStringLiteral("duct"), 10, 0, 0, 2, 2, 36);
                zDivisions(m, QStringLiteral("duct"), 36);
                fluid << QStringLiteral("duct");
            }
            const QString solid = addSolid(m, 2, only({QStringLiteral("slab")}), QStringLiteral("3[GPa]"), QStringLiteral("0.35"), QStringLiteral("1200[kg/m^3]"));
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("slab"), QStringLiteral("bottom")));
            for (const char* side : {"left", "right", "front", "back"})
                addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("slab"), QString::fromLatin1(side)));
            if (!l.slab.isEmpty())
                addFeature(m, solid, QStringLiteral("solid/damping"), objects(QStringLiteral("slab")), {{QStringLiteral("kind"), QStringLiteral("loss")}, {QStringLiteral("eta"), l.slab}});
            const QString ac = addAcoustics(m, 2, l.water, only(fluid));
            setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("slab"), QStringLiteral("top")), {{QStringLiteral("solid"), solid}});
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("water"), QStringLiteral("top")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            if (l.withDuct) {
                Node own = m.make(QStringLiteral("acoustics/model"));
                own.props.insert(QStringLiteral("selection"), objects(QStringLiteral("duct")));
                own.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                own.props.insert(QStringLiteral("rho"), QStringLiteral("998[kg/m^3]"));
                own.props.insert(QStringLiteral("cs"), QStringLiteral("1481[m/s]"));
                own.props.insert(QStringLiteral("eta"), l.duct);
                m.add(ac, own);
                addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("bottom")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            }
            onlyStep(m, QStringLiteral("%1[Hz]").arg(f, 0, 'g', 17));
            return std::pair{m, ac};
        };
        // p at a point (mm), and why not.
        const auto pAt = [&](const Losses& l, double f, double x, double y, double z, QString* error) {
            const auto [m, ac] = model(l, f);
            const Solved sv = solve(m);
            *error = sv.error;
            if (!sv.error.isEmpty()) return cd(0, 0);
            sv.s().select(0);
            return pressureAt(sv.s(), ac, x, y, z);
        };
        // The resonance near f0: 1/p's zero in ω², its losses (\a of η)
        // tiny; then made the discrete resonance's to rounding - a loss
        // factor η that multiplies the whole stiffness by 1 + jη (the same
        // in the slab and the water, or the duct's alone: its mode the
        // fluid's) makes it the lossless system at ω²/(1 + jη), p ∝ 1/(δ +
        // jη), δ = (ωr² - ω²)/ω²: p η at 1e-9 over its own at 1e-6 is 1/(1 -
        // jδ/1e-9).
        const auto resonance = [&](const std::function<Losses(const QString&)>& of, double f0, double x, double y, double z, QString* error) {
            const Losses l = of(QStringLiteral("1e-9"));
            double z0 = std::pow(2 * M_PI * f0, 2), z1 = z0 * (1 + 1e-3);
            cd h0 = 1.0 / pAt(l, std::sqrt(z0) / (2 * M_PI), x, y, z, error);
            if (!error->isEmpty()) return 0.0;
            cd h1 = 1.0 / pAt(l, std::sqrt(z1) / (2 * M_PI), x, y, z, error);
            for (int i = 0; i < 12 && error->isEmpty(); ++i) {
                const double z2 = z1 - (h1 * (z1 - z0) / (h1 - h0)).real();
                if (std::abs(z2 - z1) < 1e-14 * z1) {
                    z1 = z2;
                    break;
                }
                z0 = z1;
                h0 = h1;
                z1 = z2;
                h1 = 1.0 / pAt(l, std::sqrt(z1) / (2 * M_PI), x, y, z, error);
            }
            double f = std::sqrt(z1) / (2 * M_PI);
            for (int pass = 0; pass < 2 && error->isEmpty(); ++pass) {
                const cd big = 1e-6 * pAt(of(QStringLiteral("1e-6")), f, x, y, z, error);
                if (!error->isEmpty()) break;
                const cd small = 1e-9 * pAt(of(QStringLiteral("1e-9")), f, x, y, z, error);
                f *= std::sqrt(1 - (big / small).imag() * 1e-9);
            }
            return f;
        };
        const auto singular = [](const QString& error) {
            return error.contains(QStringLiteral("singular to rounding")) || error.contains(QStringLiteral("could not be factorized"));
        };
        QString error;
        const double fr = resonance([](const QString& eta) { return Losses{eta, eta, QString(), false}; }, f1d, 1, 1, 7, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(std::abs(fr / f1d - 1) < 1e-3, qPrintable(QStringLiteral("its resonance %1 Hz, the 1D formula's %2").arg(fr, 0, 'g', 15).arg(f1d)));
        QString said = QStringLiteral("at %1 Hz:").arg(fr, 0, 'g', 17);
        (void)pAt(Losses{}, fr, 1, 1, 7, &error);
        QVERIFY2(singular(error) && error.contains(QStringLiteral("no damping")), qPrintable(said + QStringLiteral(" no loss: ") + error));
        const cd big = 1e-3 * pAt(Losses{QStringLiteral("1e-3"), QString(), QString(), false}, fr, 1, 1, 7, &error);
        QVERIFY2(error.isEmpty(), qPrintable(said + QStringLiteral(" the slab's η 1e-3: ") + error));
        const cd small = 1e-6 * pAt(Losses{QStringLiteral("1e-6"), QString(), QString(), false}, fr, 1, 1, 7, &error);
        QVERIFY2(error.isEmpty(), qPrintable(said + QStringLiteral(" the slab's η 1e-6: ") + error));
        QVERIFY2(std::abs(big / small - 1.0) < 2e-2, qPrintable(said + QStringLiteral(" p η %1 at 1e-3, %2 at 1e-6").arg(complexText(big), complexText(small))));
        (void)pAt(Losses{QString(), QStringLiteral("1e-3"), QString(), false}, fr, 1, 1, 7, &error);
        QVERIFY2(error.isEmpty(), qPrintable(said + QStringLiteral(" the water's η 1e-3: ") + error));
        // (The slab's loss its share of the mode's, some tenth: p η at 1e-11
        // within some 0.3 % of the 1e-6's, refused from some 6e-12 down - its
        // residual against the water's load growing as the loss falls -, so
        // 3e-11 is asked, some five times clear of it, and within 1 %. Their
        // sizes are compared: fr is the resonance to some 1e-13 in ω², which
        // run to run turns p η at 1e-9 by a thousandth or so of a right
        // angle.)
        for (const auto& [eta, right] : {std::pair{1e-9, 1e-3}, std::pair{3e-11, 1e-2}}) {
            const cd pe = eta * pAt(Losses{QString::number(eta, 'g', 17), QString(), QString(), false}, fr, 1, 1, 7, &error);
            QVERIFY2(error.isEmpty() && std::abs(std::abs(pe) / std::abs(small) - 1.0) < right,
                     qPrintable(said + QStringLiteral(" the slab's η %1: p η %2, at 1e-6 %3 %4").arg(eta).arg(complexText(pe), complexText(small), error)));
        }
        for (const char* eta : {"2e-13", "1e-15"}) {
            (void)pAt(Losses{QString::fromLatin1(eta), QString(), QString(), false}, fr, 1, 1, 7, &error);
            QVERIFY2(error.contains(QStringLiteral("its damping, or the losses of acpr, too small to bound")),
                     qPrintable(said + QStringLiteral(" the slab's η %1: ").arg(QLatin1String(eta)) + error));
        }
        // The duct beside them, at its own resonance (near c/2L, 20.6 kHz).
        const double fd = resonance([](const QString& eta) { return Losses{QStringLiteral("0.01"), QString(), eta, true}; }, cf / (2 * 0.036), 11, 1, 35, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(std::abs(fd / (cf / (2 * 0.036)) - 1) < 1e-3, qPrintable(QStringLiteral("the duct's resonance %1 Hz").arg(fd, 0, 'g', 15)));
        said = QStringLiteral("the duct at %1 Hz:").arg(fd, 0, 'g', 17);
        (void)pAt(Losses{QStringLiteral("0.01"), QString(), QString(), true}, fd, 11, 1, 35, &error);
        QVERIFY2(singular(error) && error.contains(QStringLiteral("no loss in acpr")), qPrintable(said + QStringLiteral(" lossless: ") + error));
        (void)pAt(Losses{QStringLiteral("0.01"), QString(), QStringLiteral("1e-6"), true}, fd, 11, 1, 35, &error);
        QVERIFY2(error.isEmpty(), qPrintable(said + QStringLiteral(" its η 1e-6: ") + error));
    }

    // The plane's coupled solve against 3D's: a plastic slab 20 x 10 mm,
    // its base shaken across by 1 nm (1 + x/20 mm) and held along it, its
    // sides free, under water 30 mm deep whose top lets the waves out - in
    // the plane (plane strain), and 3D's 4 mm thick, rollers on the slab's
    // floor and top: the water's p, the slab's displacement and the power
    // out (3D's 4 mm of the plane's per metre) alike.
    void asThePlanesCoupledSolveIs()
    {
        const Run2 plane = solvePlaneCoupled();
        QVERIFY2(plane.error.isEmpty(), qPrintable(plane.error));
        Model m = model3d(1);
        addBox(m, QStringLiteral("slab"), 0, 0, 0, 20, 10, 4);
        addBox(m, QStringLiteral("water"), 0, 10, 0, 20, 30, 4);
        const QString solid = addSolid(m, 2, only({QStringLiteral("slab")}), QStringLiteral("3[GPa]"), QStringLiteral("0.35"), QStringLiteral("1200[kg/m^3]"));
        addFeature(m, solid, QStringLiteral("solid/displacement"), ofSide(QStringLiteral("slab"), QStringLiteral("front")),
                   {{QStringLiteral("x"), true}, {QStringLiteral("u0"), QStringLiteral("0[m]")}, {QStringLiteral("y"), true},
                    {QStringLiteral("v0"), QStringLiteral("1[nm]*(1+x/20[mm])")}, {QStringLiteral("z"), false}});
        for (const char* side : {"bottom", "top"}) addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("slab"), QString::fromLatin1(side)));
        const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("water")}));
        setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
        addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("slab"), QStringLiteral("back")), {{QStringLiteral("solid"), solid}});
        addFeature(m, ac, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("water"), QStringLiteral("back")));
        onlyStep(m, QStringLiteral("50[kHz]"));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        Solution3& s = sv.s();
        s.select(0);
        const double pmax = plane.global(QStringLiteral("acpr.pmax"));
        QVERIFY2(pmax > 0, qPrintable(QString::number(pmax)));
        QString all;
        double worst = 0;
        for (const auto& [x, y] : {std::pair{2.0, 12.0}, std::pair{10.0, 20.0}, std::pair{17.0, 35.0}, std::pair{5.0, 39.5}, std::pair{19.5, 10.5}})
            for (const double z : {1.0, 3.0}) {
                const cd want(plane.at(QStringLiteral("acpr.p"), x, y), plane.at(QStringLiteral("acpr.p_im"), x, y));
                const cd got = pressureAt(s, ac, x, y, z);
                worst = std::max(worst, std::abs(got - want) / pmax);
                all += QStringLiteral(" (%1, %2, %3): p %4, the plane's %5;").arg(x).arg(y).arg(z).arg(complexText(got), complexText(want));
            }
        QVERIFY2(worst < 2e-3, qPrintable(all));
        // (Against its largest displacement among them: its free sides
        // swing some seven times its base.)
        all.clear();
        worst = 0;
        double umax = 0;
        std::vector<std::pair<cd, cd>> pairs;
        for (const auto& [x, y] : {std::pair{3.0, 5.0}, std::pair{15.0, 9.9}, std::pair{0.5, 8.0}, std::pair{19.5, 2.0}})
            for (const char* c : {"u", "v"}) {
                const QString part = QString::fromLatin1(c);
                const cd want(plane.at(QStringLiteral("solid.") + part, x, y), plane.at(QStringLiteral("solid.") + part + QStringLiteral("_im"), x, y));
                const cd got(valueAt(s, solid + QLatin1Char('.') + part, x, y, 2), valueAt(s, solid + QLatin1Char('.') + part + QStringLiteral("_im"), x, y, 2));
                pairs.emplace_back(got, want);
                umax = std::max(umax, std::abs(want));
                all += QStringLiteral(" (%1, %2) %3: %4, the plane's %5;").arg(x).arg(y).arg(part, complexText(got), complexText(want));
            }
        for (const auto& [got, want] : pairs) worst = std::max(worst, std::abs(got - want) / umax);
        QVERIFY2(umax > 2e-9 && worst < 1e-3, qPrintable(all));
        const double P3 = global(s, ac + QStringLiteral(".Pout")), P2 = plane.global(QStringLiteral("acpr.Pout"));
        QVERIFY2(std::abs(P3 / (0.004 * P2) - 1) < 3e-3, qPrintable(QStringLiteral("Pout %1 W, the plane's %2 W/m").arg(P3).arg(P2)));
    }

    // Pressures held on the coupled fluid: a plastic slab 2 x 6 mm held at
    // its base under water 30 mm deep - 100 Pa held on both its sides and
    // its top pushed at 1 mm/s, or 100 Pa on its left alone and its top
    // letting the waves out - in the plane and 3D's copy of it (2 mm thick,
    // rollers on the slab's floor and top): the held pressures given back
    // and pushing the slab where they meet it, p and the slab's
    // displacement the plane's.
    void heldPressuresAsThePlanesAre()
    {
        for (const bool both : {true, false}) {
            const QString name = both ? QStringLiteral("held on both sides") : QStringLiteral("held on its left");
            const QString held2 = both ? QStringLiteral(R"({"type": "pressure", "p0": "100[Pa]", "selection": {"of": ["water"], "side": "right"}},)") : QString();
            const QString top2 = both ? QStringLiteral(R"({"type": "velocity", "vn": "1[mm/s]", "selection": {"of": ["water"], "side": "top"}})")
                                      : QStringLiteral(R"({"type": "radiation", "selection": {"of": ["water"], "side": "top"}})");
            const Run2 plane = solvePlaneJson(QStringLiteral(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
                {"type": "rectangle", "name": "slab", "size": ["2", "6"]},
                {"type": "rectangle", "name": "water", "position": ["0", "6"], "size": ["2", "30"]}],
                "materials": [{"label": "plastic", "E": "3[GPa]", "nu": "0.35", "rho": "1200[kg/m^3]", "selection": {"only": ["slab"]}}],
                "physics": [{"type": "solid", "tag": "solid", "order": "2", "selection": {"only": ["slab"]}, "features": [
                    {"type": "displacement", "u0": "0[m]", "v0": "0[m]", "selection": {"of": ["slab"], "side": "bottom"}}]},
                  {"type": "acoustics", "tag": "acpr", "order": "2", "selection": {"only": ["water"]}, "features": [
                    {"type": "model", "source": "user", "rho": "998[kg/m^3]", "cs": "1481[m/s]", "selection": {"all": true}},
                    {"type": "structure", "solid": "solid", "selection": {"between": [["slab"], ["water"]]}},
                    {"type": "pressure", "p0": "100[Pa]", "selection": {"of": ["water"], "side": "left"}}, %1
                    %2]}],
                "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "1"}]}}],
              "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "50[kHz]"}]}]})json")
                                                    .arg(held2, top2)
                                                    .toUtf8());
            QVERIFY2(plane.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + plane.error));
            Model m = model3d(1);
            addBox(m, QStringLiteral("slab"), 0, 0, 0, 2, 6, 2);
            addBox(m, QStringLiteral("water"), 0, 6, 0, 2, 30, 2);
            zDivisions(m, QStringLiteral("slab"), 4);
            zDivisions(m, QStringLiteral("water"), 4);
            const QString solid = addSolid(m, 2, only({QStringLiteral("slab")}), QStringLiteral("3[GPa]"), QStringLiteral("0.35"), QStringLiteral("1200[kg/m^3]"));
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("slab"), QStringLiteral("front")));
            for (const char* side : {"bottom", "top"}) addFeature(m, solid, QStringLiteral("solid/roller"), ofSide(QStringLiteral("slab"), QString::fromLatin1(side)));
            const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("water")}));
            setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("slab"), QStringLiteral("back")), {{QStringLiteral("solid"), solid}});
            addFeature(m, ac, QStringLiteral("acoustics/pressure"), ofSide(QStringLiteral("water"), QStringLiteral("left")), {{QStringLiteral("p0"), QStringLiteral("100[Pa]")}});
            if (both) {
                addFeature(m, ac, QStringLiteral("acoustics/pressure"), ofSide(QStringLiteral("water"), QStringLiteral("right")), {{QStringLiteral("p0"), QStringLiteral("100[Pa]")}});
                addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("water"), QStringLiteral("back")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            } else {
                addFeature(m, ac, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("water"), QStringLiteral("back")));
            }
            onlyStep(m, QStringLiteral("50[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(name + QStringLiteral(": ") + why(sv)));
            Solution3& s = sv.s();
            s.select(0);
            QString all;
            double worst = 0, pmax = 0;
            std::vector<std::pair<cd, cd>> pairs;
            for (const auto& [x, y] : {std::pair{0.0, 6.0}, std::pair{0.02, 6.5}, std::pair{1.0, 6.02}, std::pair{1.98, 20.0}, std::pair{0.7, 30.0}, std::pair{1.3, 35.9}})
                for (const double z : {0.5, 1.5}) {
                    const cd want(plane.at(QStringLiteral("acpr.p"), x, y), plane.at(QStringLiteral("acpr.p_im"), x, y));
                    const cd got = pressureAt(s, ac, x, y, z);
                    pairs.emplace_back(got, want);
                    pmax = std::max(pmax, std::abs(want));
                    all += QStringLiteral(" (%1, %2, %3): p %4, the plane's %5;").arg(x).arg(y).arg(z).arg(complexText(got), complexText(want));
                }
            for (const auto& [got, want] : pairs) worst = std::max(worst, std::abs(got - want) / pmax);
            QVERIFY2(pmax > 50 && worst < 1e-6, qPrintable(name + all));
            all.clear();
            worst = 0;
            double umax = 0;
            pairs.clear();
            for (const auto& [x, y] : {std::pair{0.0, 6.0}, std::pair{1.0, 6.0}, std::pair{2.0, 5.0}, std::pair{0.5, 3.0}})
                for (const char* c : {"u", "v"}) {
                    const QString part = QString::fromLatin1(c);
                    const cd want(plane.at(QStringLiteral("solid.") + part, x, y), plane.at(QStringLiteral("solid.") + part + QStringLiteral("_im"), x, y));
                    const cd got(valueAt(s, solid + QLatin1Char('.') + part, x, y, 1), valueAt(s, solid + QLatin1Char('.') + part + QStringLiteral("_im"), x, y, 1));
                    pairs.emplace_back(got, want);
                    umax = std::max(umax, std::abs(want));
                    all += QStringLiteral(" (%1, %2) %3: %4, the plane's %5;").arg(x).arg(y).arg(part, complexText(got), complexText(want));
                }
            for (const auto& [got, want] : pairs) worst = std::max(worst, std::abs(got - want) / umax);
            QVERIFY2(umax > 0 && worst < 1e-6, qPrintable(name + all));
        }
    }

    // Its estimate before a solve and the solver's as a harmonic solid's: by
    // LDLᵀ, 1.75 times a real system's memory (complex), 2.2 (n /
    // 150,000)^0.33 times its time (once at the least, four times at most)
    // at each frequency of its sweep.
    void anEstimateAsAHarmonicSolidsIs()
    {
        Model m = model3d(10);
        addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
        const QString ac = addAcoustics(m, 1);
        addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("left")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
        onlyStep(m, QStringLiteral("500[Hz], 700[Hz]"));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        const Space3 space(sv.mesh, 1);
        const Estimate3 real = estimateOn(space, patternNonzeros(space), QString());
        const auto check = [&](const std::vector<Estimate3>& estimates, const char* which) {
            const Estimate3* e = nullptr;
            for (const Estimate3& x : estimates)
                if (x.physics == ac) e = &x;
            QVERIFY2(e, which);
            QVERIFY2(e->method == QLatin1String("direct"), qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(which), e->method)));
            QCOMPARE(e->unknowns, real.unknowns);
            // (Said solved by a direct solve alone: no solver asked.)
            QVERIFY2(estimateText(*e).endsWith(QStringLiteral(" (by a direct solve alone)")), qPrintable(estimateText(*e)));
            const double times = complexTimes(double(real.unknowns));
            QVERIFY2(std::abs(e->directBytes / (1.75 * real.directBytes) - 1) < 1e-12 && std::abs(e->directSeconds / (2 * times * real.directSeconds) - 1) < 1e-12,
                     qPrintable(QStringLiteral("%1: %2 bytes, %3 s; a real system's %4, %5").arg(QLatin1String(which)).arg(e->directBytes).arg(e->directSeconds).arg(real.directBytes).arg(real.directSeconds)));
        };
        check(sv.r.estimates, "the solver's");
        check(estimate3(m, sv.mesh, QString()), "before a solve");
        // Its work's factor at any size: once a real solve's at the least
        // (small systems, below some 14,000 unknowns), four times at most
        // (past some 920,000) - three frequencies here.
        for (const auto& [unknowns, times] : {std::pair{qint64(5000), 1.0}, std::pair{qint64(150000), 2.2}, std::pair{qint64(2000000), 4.0}}) {
            Estimate3 e;
            e.unknowns = unknowns;
            e.directBytes = e.iterativeBytes = 1;
            e.directSeconds = e.iterativeSeconds = 1;
            solidHarmonic(e, 3);
            QVERIFY2(std::abs(e.directSeconds / (3 * times) - 1) < 1e-12 && std::abs(e.directBytes / 1.75 - 1) < 1e-12 && e.method == QLatin1String("direct"),
                     qPrintable(QStringLiteral("%1 unknowns: %2 s, %3 bytes").arg(unknowns).arg(e.directSeconds).arg(e.directBytes)));
        }
    }

    // A solid and the water of its Acoustic-Structure Boundary: each one's
    // estimate on its own domains' unknowns alone, and their one system's
    // after them - its unknowns theirs together, its nonzeros theirs and
    // the coupling's, both triangles, by a complex LDLᵀ at each frequency -,
    // the study's peak; the same before a solve and in the solver's, said
    // in its log. With no frequency above nought, or the boundary off, no
    // such system.
    void anEstimateOfTheCoupledSystem()
    {
        const auto model = [](const QString& frequencies, bool coupled) {
            Model m = model3d(1);
            addBox(m, QStringLiteral("slab"), 0, 0, 0, 3, 2, 2);
            addBox(m, QStringLiteral("water"), 0, 0, 2, 3, 2, 6);
            zDivisions(m, QStringLiteral("slab"), 2);
            zDivisions(m, QStringLiteral("water"), 6);
            const QString solid = addSolid(m, 2, only({QStringLiteral("slab")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"), QStringLiteral("7850[kg/m^3]"));
            addFeature(m, solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("slab"), QStringLiteral("bottom")));
            // (Both of order 2: each counted on its own domains, not on the
            // other's of the same space.)
            const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("water")}));
            setFluid(m, ac, QStringLiteral("998[kg/m^3]"), QStringLiteral("1481[m/s]"));
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("slab"), QStringLiteral("top")), {{QStringLiteral("solid"), solid}});
            addFeature(m, ac, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("water"), QStringLiteral("top")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            onlyStep(m, frequencies);
            if (!coupled)
                for (Node& f : m.find(ac)->children)
                    if (f.type == QLatin1String("acoustics/structure")) f.enabled = false;
            return std::tuple{m, solid, ac};
        };
        const auto [m, solid, ac] = model(QStringLiteral("5[kHz], 7[kHz]"), true);
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(why(sv)));
        QVERIFY2(sv.r.log.join(QLatin1Char('\n')).contains(QStringLiteral("with %1").arg(ac)), qPrintable(why(sv)));
        const Mesh3& mesh = *sv.mesh;
        // Each one's own: the degrees of freedom of its domains' prisms (its
        // solution's domains), and the pairs of them sharing one.
        struct Own {
            qint64 dofs = 0, pairs = 0, prisms = 0;
            const Space3* space = nullptr;
            std::vector<char> domains;
        };
        const auto own = [&](const QString& tag) {
            Own o;
            for (const Field3& f : sv.s().fields())
                if (f.tag == tag) {
                    o.space = f.space.get();
                    o.domains = f.domains;
                }
            if (!o.space) return o;
            std::set<int> dofs;
            std::set<std::pair<int, int>> pairs;
            for (int e = 0; e < o.space->elements(); ++e) {
                const int d = mesh.domain[std::size_t(e)];
                if (d < 0 || !o.domains[std::size_t(d)]) continue;
                ++o.prisms;
                const int* q = o.space->dofs(e);
                for (int i = 0; i < o.space->perElement(); ++i) {
                    dofs.insert(q[i]);
                    for (int j = 0; j < o.space->perElement(); ++j) pairs.insert({q[i], q[j]});
                }
            }
            o.dofs = qint64(dofs.size());
            o.pairs = qint64(pairs.size());
            return o;
        };
        const Own os = own(solid), of = own(ac);
        QVERIFY(os.space && of.space && os.dofs > 0 && of.dofs > 0);
        // (Neither the whole mesh's: each a share of it.)
        QVERIFY2(os.dofs < os.space->size() && of.dofs < of.space->size(),
                 qPrintable(QStringLiteral("%1 of %2, %3 of %4").arg(os.dofs).arg(os.space->size()).arg(of.dofs).arg(of.space->size())));
        // The coupling: each of the solid's degrees of freedom on the face
        // between them with each of the water's, along z alone (the face's
        // normal).
        std::set<std::pair<int, int>> coupling;
        for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
            const Topology3::Face& tf = mesh.topology->faces[std::size_t(mesh.faces[std::size_t(fi)].face)];
            const auto in = [](const std::vector<char>& v, int d) { return d >= 0 && v[std::size_t(d)]; };
            if (!((in(os.domains, tf.back) && in(of.domains, tf.front)) || (in(os.domains, tf.front) && in(of.domains, tf.back)))) continue;
            for (int i : os.space->faceDofs(fi))
                for (int j : of.space->faceDofs(fi)) coupling.insert({i, j});
        }
        QVERIFY(!coupling.empty());
        const auto check = [&](const std::vector<Estimate3>& estimates, const char* which) {
            const QString where = QString::fromLatin1(which);
            QVERIFY2(estimates.size() == 3, qPrintable(QStringLiteral("%1: %2 estimates").arg(where).arg(estimates.size())));
            const Estimate3 &es = estimates[0], &ef = estimates[1], &ec = estimates[2];
            QCOMPARE(es.physics, solid);
            QCOMPARE(ef.physics, ac);
            QCOMPARE(es.unknowns, 3 * os.dofs);
            QCOMPARE(es.nonzeros, 9 * os.pairs);
            QCOMPARE(es.elements, os.prisms);
            QCOMPARE(ef.unknowns, of.dofs);
            QCOMPARE(ef.nonzeros, of.pairs);
            QCOMPARE(ef.elements, of.prisms);
            QCOMPARE(ec.physics, QStringLiteral("%1 + %2").arg(solid, ac));
            QCOMPARE(ec.order, 2);
            QCOMPARE(ec.unknowns, es.unknowns + ef.unknowns);
            QCOMPARE(ec.nonzeros, es.nonzeros + ef.nonzeros + 2 * qint64(coupling.size()));
            QCOMPARE(ec.method, QStringLiteral("direct"));
            // (Each a complex LDLᵀ's at each of the two frequencies, over a
            // real one's: the solid's of three unknowns a node, the system's
            // of its unknowns over its nodes - its assembly the elements' of
            // both.)
            const auto harmonic = [&](const Estimate3& e, double entries, double c, const char* what) {
                const Costs real = costsOf(double(e.unknowns), double(e.nonzeros), entries, c);
                QVERIFY2(std::abs(e.directBytes / (1.75 * real.directBytes) - 1) < 1e-12
                             && std::abs(e.directSeconds / (2 * complexTimes(double(e.unknowns)) * real.directSeconds) - 1) < 1e-12,
                         qPrintable(QStringLiteral("%1, %2: %3 bytes, %4 s; a real system's %5, %6")
                                        .arg(where, QLatin1String(what))
                                        .arg(e.directBytes)
                                        .arg(e.directSeconds)
                                        .arg(real.directBytes)
                                        .arg(real.directSeconds)));
            };
            harmonic(es, double(os.prisms) * 54 * 54, 3, "the solid");
            harmonic(ec, double(os.prisms) * 54 * 54 + double(of.prisms) * 18 * 18, double(ec.unknowns) / double(os.dofs + of.dofs), "the system");
            QVERIFY2(ec.bytes() > es.bytes() && ec.bytes() > ef.bytes(),
                     qPrintable(QStringLiteral("%1: %2, %3 and %4 bytes").arg(where).arg(ec.bytes()).arg(es.bytes()).arg(ef.bytes())));
            QCOMPARE(peakBytes(estimates), ec.bytes());
            // (Each said solved by a direct solve alone - the system's built
            // as a direct one, then complex.)
            for (const Estimate3* e : {&es, &ef, &ec})
                QVERIFY2(estimateText(*e).endsWith(QStringLiteral(" (by a direct solve alone)")), qPrintable(estimateText(*e)));
        };
        check(sv.r.estimates, "the solver's");
        check(estimate3(m, sv.mesh, QString()), "before a solve");
        const QString said = QStringLiteral("Estimated: %1 + %2 (order 2): %3 unknowns").arg(solid, ac, QLocale().toString(sv.r.estimates.back().unknowns));
        QVERIFY2(sv.r.log.join(QLatin1Char('\n')).contains(said), qPrintable(said + QStringLiteral("\n") + sv.r.log.join(QLatin1Char('\n'))));
        // At rest, or the boundary off: each on its own.
        for (const auto& [frequencies, coupled] : {std::pair{QStringLiteral("0[Hz]"), true}, std::pair{QStringLiteral("5[kHz]"), false}}) {
            const auto [m2, s2, a2] = model(frequencies, coupled);
            const std::vector<Estimate3> e = estimate3(m2, sv.mesh, QString());
            QVERIFY2(e.size() == 2 && e[0].physics == s2 && e[1].physics == a2, qPrintable(frequencies));
            // (Sound complex all the same - at rest its one solve, the
            // solid real.)
            const bool rest = frequencies == QLatin1String("0[Hz]");
            const Costs fluid = costsOf(double(e[1].unknowns), double(e[1].nonzeros), double(of.prisms) * 18 * 18, 1);
            const Costs steel = costsOf(double(e[0].unknowns), double(e[0].nonzeros), double(os.prisms) * 54 * 54, 3);
            QVERIFY2(std::abs(e[1].directBytes / (1.75 * fluid.directBytes) - 1) < 1e-12
                         && std::abs(e[1].directSeconds / (complexTimes(double(e[1].unknowns)) * fluid.directSeconds) - 1) < 1e-12
                         && std::abs(e[0].directBytes / ((rest ? 1.0 : 1.75) * steel.directBytes) - 1) < 1e-12,
                     qPrintable(QStringLiteral("%1: %2 and %3 bytes").arg(frequencies).arg(e[1].directBytes).arg(e[0].directBytes)));
        }
        // A hard wall after it on its face: that face the wall's (a later
        // condition over an earlier), no coupling counted.
        {
            Model m3 = m;
            addFeature(m3, ac, QStringLiteral("acoustics/hard"), ofSide(QStringLiteral("slab"), QStringLiteral("top")));
            const std::vector<Estimate3> e = estimate3(m3, sv.mesh, QString());
            QVERIFY(e.size() == 3);
            QCOMPARE(e[2].nonzeros, e[0].nonzeros + e[1].nonzeros);
        }
    }

    // The coupling counted on either side of its face - the water in front
    // of the steel, then behind it -, across a plane wall, the water beside
    // the steel, and on a curved wall, a cylinder of steel standing in the
    // water: each component of the face's normal the solver integrates
    // (outwardNormal3()'s at the face's points: a floor's z alone, a wall's
    // x and y, z nought), as a brute count of them has it.
    void theCouplingOnEitherSideAndOnACurvedWall()
    {
        struct Case {
            const char* name;
            int shape;   // 0 the steel under the water, 1 over it, 2 a cylinder in it, 3 beside it
        };
        bool fluidInFront = false, solidInFront = false, curved = false, plane = false;
        for (const Case& cs : {Case{"under", 0}, Case{"over", 1}, Case{"cylinder", 2}, Case{"beside", 3}}) {
            Model m = model3d(1);
            QJsonObject face;
            if (cs.shape == 2) {
                addBox(m, QStringLiteral("water"), 0, 0, 0, 6, 6, 3);
                Node c = m.make(QStringLiteral("cylinder"));
                c.label = QStringLiteral("slab");
                c.props.insert(QStringLiteral("center"), pairOf(3, 3));
                c.props.insert(QStringLiteral("radius"), QStringLiteral("1.5"));
                c.props.insert(QStringLiteral("z"), QStringLiteral("0"));
                c.props.insert(QStringLiteral("height"), QStringLiteral("3"));
                m.add(m.geometry().tag, c);
                zDivisions(m, QStringLiteral("water"), 3);
                face = QJsonObject{{QStringLiteral("between"), QJsonArray{QStringLiteral("slab"), QStringLiteral("water")}}};
            } else if (cs.shape == 3) {
                addBox(m, QStringLiteral("slab"), 0, 0, 0, 3, 2, 2);
                addBox(m, QStringLiteral("water"), 3, 0, 0, 4, 2, 2);
                zDivisions(m, QStringLiteral("slab"), 2);
                zDivisions(m, QStringLiteral("water"), 2);
                face = ofSide(QStringLiteral("slab"), QStringLiteral("right"));
            } else {
                const double slab = cs.shape == 0 ? 0 : 4, water = cs.shape == 0 ? 2 : 0;
                addBox(m, QStringLiteral("slab"), 0, 0, slab, 3, 2, 2);
                addBox(m, QStringLiteral("water"), 0, 0, water, 3, 2, 4);
                zDivisions(m, QStringLiteral("slab"), 2);
                zDivisions(m, QStringLiteral("water"), 4);
                face = ofSide(QStringLiteral("slab"), cs.shape == 0 ? QStringLiteral("top") : QStringLiteral("bottom"));
            }
            const QString solid = addSolid(m, 2, only({QStringLiteral("slab")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"), QStringLiteral("7850[kg/m^3]"));
            const QString ac = addAcoustics(m, 2, QString(), only({QStringLiteral("water")}));
            addFeature(m, ac, QStringLiteral("acoustics/structure"), face, {{QStringLiteral("solid"), solid}});
            onlyStep(m, QStringLiteral("5[kHz]"));
            const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY2(g.ok(), cs.name);
            const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
            QVERIFY2(mb.mesh, cs.name);
            const Mesh3& mesh = *mb.mesh;
            const Topology3& topo = *mesh.topology;
            const std::vector<char> sd = domainsOf(m, mesh, *m.find(solid)), fd = domainsOf(m, mesh, *m.find(ac));
            const Space3 sp(mb.mesh, 2);
            const auto in = [](const std::vector<char>& v, int d) { return d >= 0 && d < int(v.size()) && v[std::size_t(d)]; };
            std::set<std::tuple<int, int, int>> pairs;
            int components[3] = {0, 0, 0};
            for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
                const Mesh3::Face& mf = mesh.faces[std::size_t(fi)];
                const Topology3::Face& tf = topo.faces[std::size_t(mf.face)];
                const int water = in(fd, tf.front) && in(sd, tf.back) ? tf.front : in(fd, tf.back) && in(sd, tf.front) ? tf.back : -1;
                if (water < 0) continue;
                (water == tf.front ? fluidInFront : solidInFront) = true;
                curved = curved || (mf.quad && !tf.planar);
                plane = plane || (mf.quad && tf.planar);
                bool has[3] = {false, false, false};
                for (const Space3::FacePoint& p : sp.facePoints(fi, 5, water)) {
                    const Vec3 n = detail3::outwardNormal3(sp, mf, p);
                    has[0] = has[0] || n.x != 0;
                    has[1] = has[1] || n.y != 0;
                    has[2] = has[2] || n.z != 0;
                }
                const std::vector<int> dofs = sp.faceDofs(fi);
                for (int a = 0; a < 3; ++a) {
                    if (!has[a]) continue;
                    ++components[a];
                    for (int i : dofs)
                        for (int j : dofs) pairs.insert({a, i, j});
                }
            }
            QVERIFY2(!pairs.empty(), cs.name);
            // (A floor's z alone; a wall's x and y, never z - a plane wall
            // facing x, x alone.)
            const bool want = cs.shape == 2   ? components[0] > 0 && components[1] > 0 && components[2] == 0
                              : cs.shape == 3 ? components[0] > 0 && components[1] == 0 && components[2] == 0
                                              : components[0] == 0 && components[1] == 0 && components[2] > 0;
            QVERIFY2(want,
                     qPrintable(QStringLiteral("%1: %2 %3 %4").arg(QLatin1String(cs.name)).arg(components[0]).arg(components[1]).arg(components[2])));
            const std::vector<Estimate3> e = estimate3(m, mb.mesh, QString());
            QVERIFY2(e.size() == 3, cs.name);
            QVERIFY2(e[2].nonzeros == e[0].nonzeros + e[1].nonzeros + 2 * qint64(pairs.size()),
                     qPrintable(QStringLiteral("%1: %2 coupling nonzeros, %3 counted").arg(QLatin1String(cs.name)).arg(e[2].nonzeros - e[0].nonzeros - e[1].nonzeros).arg(2 * pairs.size())));
        }
        // (Both sides of a face, a plane wall and a curved one, seen.)
        QVERIFY(fluidInFront && solidInFront && curved && plane);
    }

    // What is refused: a Stationary step; an Acoustic-Structure Boundary
    // whose solid is no Solid Mechanics, two naming two solids, one between
    // the fluid and no domain of its solid; waves coming in through a
    // spherical radiation; a cavity's modes with an impedance; a domain with
    // no density. And a cavity's modes with an Acoustic-Structure Boundary:
    // a hard wall, said.
    void refusals()
    {
        const auto base = [](QString* tag) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
            *tag = addAcoustics(m, 1);
            return m;
        };
        QString ac;
        {
            Model m = base(&ac);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("solved in a Frequency Domain step")), qPrintable(why(sv)));
        }
        // (A duct of air against a steel block, the block's own solid.)
        const auto onBlock = [](QString* tag, QString* solid) {
            Model m = model3d(20);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
            addBox(m, QStringLiteral("block"), 100, 0, 0, 20, 20, 20);
            *solid = addSolid(m, 1, only({QStringLiteral("block")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"), QStringLiteral("7850[kg/m^3]"));
            addFeature(m, *solid, QStringLiteral("solid/fixed"), ofSide(QStringLiteral("block"), QStringLiteral("right")));
            *tag = addAcoustics(m, 1, QStringLiteral("0"), only({QStringLiteral("duct")}));
            addFeature(m, *tag, QStringLiteral("acoustics/velocity"), ofSide(QStringLiteral("duct"), QStringLiteral("left")), {{QStringLiteral("vn"), QStringLiteral("1[mm/s]")}});
            onlyStep(m, QStringLiteral("1[kHz]"));
            return m;
        };
        QString solid;
        {
            Model m = onBlock(&ac, &solid);
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("block"), QStringLiteral("left")), {{QStringLiteral("solid"), ac}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("its solid %1 is not a Solid Mechanics of the model").arg(ac)), qPrintable(why(sv)));
        }
        {
            Model m = onBlock(&ac, &solid);
            const QString other = addSolid(m, 1, only({QStringLiteral("block")}), QStringLiteral("200[GPa]"), QStringLiteral("0.3"), QStringLiteral("7850[kg/m^3]"));
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("block"), QStringLiteral("left")), {{QStringLiteral("solid"), solid}});
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("duct"), QStringLiteral("front")), {{QStringLiteral("solid"), other}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("one solid takes its boundaries")), qPrintable(why(sv)));
        }
        {
            Model m = onBlock(&ac, &solid);
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("duct"), QStringLiteral("front")), {{QStringLiteral("solid"), solid}});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("its Acoustic-Structure Boundary lies between none of its domains and %1's").arg(solid)), qPrintable(why(sv)));
        }
        {
            Model m = onBlock(&ac, &solid);
            addFeature(m, ac, QStringLiteral("acoustics/structure"), ofSide(QStringLiteral("block"), QStringLiteral("left")), {{QStringLiteral("solid"), solid}});
            onlyStep(m, QString(), 2);
            for (Node& st : m.root.children)
                if (st.type == QLatin1String("study"))
                    for (Node& step : st.children)
                        if (step.enabled) step.props.insert(QStringLiteral("physics"), QJsonArray{ac});
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty() && sv.r.log.join(QLatin1Char('\n')).contains(QStringLiteral("its Acoustic-Structure Boundary a hard wall in its modes")),
                     qPrintable(why(sv)));
        }
        {
            Model m = base(&ac);
            addFeature(m, ac, QStringLiteral("acoustics/radiation"), ofSide(QStringLiteral("duct"), QStringLiteral("right")),
                       {{QStringLiteral("wave"), QStringLiteral("spherical")}, {QStringLiteral("pin"), QStringLiteral("1[Pa]")}});
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("a wave comes in only through a plane wave's radiation")), qPrintable(why(sv)));
        }
        {
            Model m = base(&ac);
            addFeature(m, ac, QStringLiteral("acoustics/impedance"), ofSide(QStringLiteral("duct"), QStringLiteral("right")));
            onlyStep(m, QString(), 3);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("its modes are a closed cavity's")), qPrintable(why(sv)));
        }
        {
            Model m = model3d(20);
            addBox(m, QStringLiteral("duct"), 0, 0, 0, 100, 20, 20);
            ac = addAcoustics(m, 1, QStringLiteral("0"), {}, false);
            onlyStep(m, QStringLiteral("1[kHz]"));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.contains(QStringLiteral("its density ρ and speed of sound c are needed")), qPrintable(why(sv)));
        }
    }

private:
    /// The plane's square of air round its core, solved at \a f.
    struct Run2 {
        std::shared_ptr<Solution> solution;
        QString error;
        double at(const QString& text, double x, double y) const
        {
            const Locator locator(*solution->meshPtr());
            QString why;
            const std::optional<double> v = evaluateAt(*solution, locator, text, QPointF(x, y), &why);
            return v ? *v : std::nan("");
        }
        double global(const QString& name) const { return solution->global(name).value_or(std::nan("")); }
    };
    /// The plane's plastic slab under water, solved with it at 50 kHz.
    static Run2 solvePlaneCoupled()
    {
        return solvePlaneJson(QByteArray(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
            {"type": "rectangle", "name": "slab", "size": ["20", "10"]},
            {"type": "rectangle", "name": "water", "position": ["0", "10"], "size": ["20", "30"]}],
            "materials": [{"label": "plastic", "E": "3[GPa]", "nu": "0.35", "rho": "1200[kg/m^3]", "selection": {"only": ["slab"]}}],
            "physics": [{"type": "solid", "tag": "solid", "order": "2", "selection": {"only": ["slab"]}, "features": [
                {"type": "displacement", "u0": "0[m]", "v0": "1[nm]*(1+x/20[mm])", "selection": {"of": ["slab"], "side": "bottom"}}]},
              {"type": "acoustics", "tag": "acpr", "order": "2", "selection": {"only": ["water"]}, "features": [
                {"type": "model", "source": "user", "rho": "998[kg/m^3]", "cs": "1481[m/s]", "selection": {"all": true}},
                {"type": "structure", "solid": "solid", "selection": {"between": [["slab"], ["water"]]}},
                {"type": "radiation", "selection": {"of": ["water"], "side": "top"}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "0.5"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "50[kHz]"}]}]})json"));
    }
    /// A plane's model with its fluid and solid solved as one.
    static Run2 solvePlaneJson(const QByteArray& json)
    {
        Run2 out;
        QString why;
        const std::optional<Model> m = Model::fromJson(json, &why);
        if (!m) {
            out.error = why;
            return out;
        }
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(*m);
        const GeometryBuild g = buildGeometry(*m, *ps);
        if (!g.ok()) {
            out.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
            return out;
        }
        const StudyRun r = runStudy(*m, ps, g.topology, nullptr, QString());
        if (!r.ok()) {
            out.error = r.error;
            return out;
        }
        out.solution = r.solutions.back();
        if (!out.solution->log.join(QLatin1Char('\n')).contains(QLatin1String("with acpr"))) out.error = QStringLiteral("the plane's not solved as one");
        return out;
    }
    static Run2 solvePlane(double f)
    {
        Run2 out;
        QString why;
        const std::optional<Model> m = Model::fromJson(QString::fromUtf8(R"json({"format": "qucs-s multiphysics 1", "components": [{"unit": "mm", "geometry": [
            {"type": "rectangle", "name": "outer", "position": ["-100", "-100"], "size": ["200", "200"]},
            {"type": "rectangle", "name": "inner", "position": ["-20", "-20"], "size": ["40", "40"]},
            {"type": "difference", "name": "air", "input": ["outer"], "tools": ["inner"], "keep": true}],
            "physics": [{"type": "acoustics", "tag": "acpr", "selection": {"only": ["air"]}, "features": [
              {"type": "model", "source": "user", "rho": "1.204[kg/m^3]", "cs": "343.2[m/s]", "selection": {"all": true}},
              {"type": "pressure", "p0": "1[Pa]", "selection": {"between": [["air"], ["inner"]]}},
              {"type": "radiation", "wave": "cylindrical", "center": ["0", "0"], "selection": {"of": ["outer"]}}]}],
            "mesh": {"size": "normal", "features": [{"type": "size", "level": "domain", "selection": {"all": true}, "hmax": "4"}]}}],
          "studies": [{"type": "study", "steps": [{"type": "frequency", "frequencies": "%1[Hz]"}]}]})json")
                                                                .arg(f, 0, 'g', 17)
                                                                .toUtf8(),
                                                            &why);
        if (!m) {
            out.error = why;
            return out;
        }
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(*m);
        const GeometryBuild g = buildGeometry(*m, *ps);
        if (!g.ok()) {
            out.error = QStringLiteral("geometry: ") + QStringList(g.errors.values()).join(QLatin1String("; "));
            return out;
        }
        const StudyRun r = runStudy(*m, ps, g.topology, nullptr, QString());
        if (!r.ok()) {
            out.error = r.error;
            return out;
        }
        out.solution = r.solutions.back();
        return out;
    }
};

QTEST_GUILESS_MAIN(TestFem3Acoustics)
#include "test_fem3_acoustics.moc"
