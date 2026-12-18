/*
 * test_rf25_fullwave.cpp - the full-wave solve (rf25/rf25_fullwave.h): at
 * low frequency the quasi-static extraction of phase B, a line's wave at
 * its own per-metre values and its dispersion against Kirschning and
 * Jansen, the losses of its substrate and its metal, reciprocity and
 * passivity, the current it returns, and what it will not solve.
 *
 * The full-wave MPIE: the dense fill and solve, the currents.
 *
 * The lines are long beside the substrate - twenty heights and more. A
 * port's near field reaches the other port directly, not along the line,
 * and on a line a few heights long that is not small: 635 µm alumina with
 * lines of 2 to 6 mm gave an effective permittivity at 10 GHz twice as
 * dispersed as Kirschning and Jansen, varying with the pair of lengths
 * taken, where on 100 µm with lines of 2 and 3 mm it agrees with them to
 * a part in a thousand.
 */
#include <QtTest>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QScopeGuard>

#include "rf25/rf25_dense.h"
#include "rf25/rf25_fast.h"
#include "rf25/rf25_adaptive.h"
#include "rf25/rf25_deembed.h"
#include "rf25/rf25_fullwave.h"
#include "rf25/rf25_currents.h"
#include "rf25/rf25_kept.h"
#include "rf25/rf25_inductance.h"
#include "rf25/rf25_sparams.h"
#include "rf25/rf25_edge.h"
#include "rf25/rf25_layout.h"
#include "rf25/rf25_static.h"
#include "rf25/rf25_solve.h"
#include "rf25/rf25_bondwire.h"
#include "rf25/rf25_hfss.h"
#include "rf25/rf25_stackfile.h"
#include "layout.h"
#include "multiphysics/fem_sparse.h"

#include <Eigen/Dense>

#include <atomic>
#include <cmath>
#include <limits>
#include <functional>
#include <tuple>
#include <complex>
#include <thread>

namespace rf = qucs_s::rf25;
using Complex = std::complex<double>;

namespace {

constexpr double kMu0 = 4e-7 * M_PI;
/// The speed of light as the solver has it, 1/sqrt(mu0 eps0): CODATA's
/// eps0 with mu0 = 4 pi 1e-7 puts c0 a part in 1e10 off 299792458.
const double kC0 = 1.0 / std::sqrt(kMu0 * rf::kEps0);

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

/// A stack of a substrate of \a epsr and \a height (m) on a ground plane,
/// with one metal on top of it and air above.
rf::Stack grounded(double epsr, double height, double tand = 0, double thickness = 0, double sigma = 0)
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
    metal.thickness = thickness;
    metal.sigma = sigma;
    s.layers << ground << sub << metal;
    return s;
}

/// A conductor on M1: a rectangle in micrometres.
rf::Conductor strip(double x, double y, double w, double h)
{
    rf::Conductor c;
    c.layer = QStringLiteral("M1");
    c.outline = QPolygonF(QRectF(x, y, w, h));
    return c;
}

/// Those conductors meshed \a across cells across, \a stretch times as
/// long along a straight run, none longer than \a largest (m).
rf::Mesh meshed(const QList<rf::Conductor>& conductors, int across, double largest, double stretch = 4)
{
    rf::MeshSettings how;
    how.maximum = largest;
    how.cellsAcross = across;
    how.stretch = stretch;
    return rf::meshOf(conductors, how, rf::Stack(), 0);
}

using Matrix2 = Eigen::Matrix2cd;

/// Frequency \a k of a two-port's solve as a matrix.
Matrix2 zOf(const rf::FullWave& fw, int k)
{
    Matrix2 z;
    z << fw.z[k][0][0], fw.z[k][0][1], fw.z[k][1][0], fw.z[k][1][1];
    return z;
}

/// Its chain (ABCD) matrix.
Matrix2 chainOf(const Matrix2& z)
{
    Matrix2 t;
    t << z(0, 0) / z(1, 0), z.determinant() / z(1, 0), 1.0 / z(1, 0), z(1, 1) / z(1, 0);
    return t;
}

/*!
 * The two-line method: a line \a l1 long and one \a l2 long (m), the same
 * ends on both, their chain matrices \a t1 and \a t2. The ends cancel in
 * t2 t1^-1, which is the line of the difference in length seen through
 * them, so its trace is 2 cosh(gamma dl) whatever they are: gamma, its
 * phase taken nearest \a beta (1/m) where a turn of 2 pi would do as well.
 *
 * And Z0, taking each end as a series impedance and a shunt admittance
 * (the port's feed and the open end's fringe): the chain matrix's C is
 * then 2 Ys cosh + (1/Z0 + Ys^2 Z0) sinh and its B 2 Zs a cosh + (Zs^2/Z0
 * + a^2 Z0) sinh, a = 1 + Zs Ys - each linear in two unknowns across the
 * two lengths - and the ratio of the two sinh terms is Z0^2 to the second
 * order of the ends.
 */
struct TwoLine {
    Complex gamma, z0;
};
TwoLine twoLine(const Matrix2& t1, const Matrix2& t2, double l1, double l2, double beta)
{
    const double dl = l2 - l1;
    const Complex a = std::acosh((t2 * t1.inverse()).trace() / 2.0);
    Complex g = a / dl;
    double best = -1;
    for (const double sign : {1.0, -1.0})
        for (int n = -8; n <= 8; ++n) {
            const Complex c = (sign * a + Complex(0, 2 * M_PI * n)) / dl;
            if (best < 0 || std::abs(c.imag() - beta) < best) {
                best = std::abs(c.imag() - beta);
                g = c;
            }
        }
    const Complex c1 = std::cosh(g * l1), s1 = std::sinh(g * l1), c2 = std::cosh(g * l2), s2 = std::sinh(g * l2);
    const Complex det = c1 * s2 - c2 * s1;
    const Complex u = (c1 * t2(1, 0) - c2 * t1(1, 0)) / det;   // the sinh term of C
    const Complex v = (c1 * t2(0, 1) - c2 * t1(0, 1)) / det;   // and of B
    return {g, std::sqrt(v / u)};
}

/// Kirschning and Jansen's dispersion of a microstrip (Electron. Lett.
/// 1982): its effective permittivity at \a ghz on a substrate \a mm thick
/// of \a epsr, for a strip \a u = W/h wide whose quasi-static value is
/// \a eps0. They give it as good to 0.6 % for 0.1 <= u <= 100, epsr to 20
/// and f h to 25 GHz mm.
double kirschningJansen(double eps0, double epsr, double u, double ghz, double mm)
{
    const double fn = ghz * mm;
    const double p1 = 0.27488 + (0.6315 + 0.525 / std::pow(1 + 0.0157 * fn, 20)) * u - 0.065683 * std::exp(-8.7513 * u);
    const double p2 = 0.33622 * (1 - std::exp(-0.03442 * epsr));
    const double p3 = 0.0363 * std::exp(-4.6 * u) * (1 - std::exp(-std::pow(fn / 38.7, 4.97)));
    const double p4 = 1 + 2.751 * (1 - std::exp(-std::pow(epsr / 15.916, 8)));
    const double p = p1 * p2 * std::pow((0.1844 + p3 * p4) * fn, 1.5763);
    return epsr - (epsr - eps0) / (1 + p);
}

/// Hammerstad and Jensen's microstrip in vacuum: Z01 of a strip of width
/// \a w over a ground \a h below, good to 0.01 %. L per metre is Z01/c0.
double hammerstadJensenAir(double w, double h)
{
    const double u = w / h;
    const double f = 6 + (2 * M_PI - 6) * std::exp(-std::pow(30.666 / u, 0.7528));
    return kMu0 * kC0 / (2 * M_PI) * std::log(f / u + std::sqrt(1 + 4 / (u * u)));
}

/// A line \a length µm long and \a width wide, meshed as meshed() says,
/// ported at both ends and solved at each of \a frequencies; and, given
/// \a quasiStatic, phase B's extraction of the same mesh.
rf::FullWave line(const rf::Stack& stack, double length, double width, int across, double largest, double stretch,
                  const QList<double>& frequencies, rf::Extraction* quasiStatic = nullptr)
{
    const QList<rf::Conductor> conductors{strip(0, 0, length, width)};
    const rf::Mesh mesh = meshed(conductors, across, largest, stretch);
    if (quasiStatic != nullptr) *quasiStatic = rf::extract(mesh, conductors, stack);
    return rf::fullWaveOf(mesh, conductors, stack, {QPointF(0, width / 2), QPointF(length, width / 2)}, frequencies);
}

/// What a line's two lengths say at a low frequency \a k: the shunt
/// capacitance of all of it (Im sum Y / w) and the series inductance and
/// resistance from one port to the other (-1/Y12), of each; and per metre,
/// by their difference, where the ends cancel.
struct LowFrequency {
    double c1 = 0, c2 = 0, cPer = 0, lPer = 0, rPer = 0;
};
LowFrequency lowFrequency(const rf::FullWave& a, const rf::FullWave& b, int k, double l1, double l2)
{
    const double w = 2 * M_PI * a.frequencies.at(k);
    const Matrix2 ya = zOf(a, k).inverse(), yb = zOf(b, k).inverse();
    LowFrequency out;
    out.c1 = ya.sum().imag() / w;
    out.c2 = yb.sum().imag() / w;
    out.cPer = (out.c2 - out.c1) / (l2 - l1);
    out.lPer = ((-1.0 / yb(0, 1)).imag() - (-1.0 / ya(0, 1)).imag()) / w / (l2 - l1);
    out.rPer = ((-1.0 / yb(0, 1)).real() - (-1.0 / ya(0, 1)).real()) / (l2 - l1);
    return out;
}

/*!
 * The capacitance of a mesh's cells on a stack of one metal, every pair of
 * cells in closed form: the static Green's function's sixteen strongest
 * images each integrated over the charged cell's rectangle, the rest -
 * three millimetres and more away - at its centre. Phase B's rule for near
 * cells taken to every distance, where phase B itself takes a cell four of
 * its longest sides away as a point charge.
 */
double exactCapacitance(const rf::Mesh& mesh, const rf::Stack& stack)
{
    const rf::Layers layers = rf::layersOf(stack);
    const rf::Green g(layers, layers.height());
    const QList<rf::Green::Image> terms = g.strongestTerms(16);
    const int n = int(mesh.cells.size());
    Eigen::MatrixXd p(n, n);
    for (int i = 0; i < n; ++i) {
        const QPointF at = mesh.cells.at(i).centre * 1e-6;
        for (int j = 0; j < n; ++j) {
            const QRectF b = mesh.cells.at(j).outline.boundingRect();
            const QRectF rect(b.left() * 1e-6, b.top() * 1e-6, b.width() * 1e-6, b.height() * 1e-6);
            double sum = 0;
            for (const rf::Green::Image& t : terms) sum += t.a * rf::rectanglePotential(rect, at, t.z);
            const double rho = std::hypot(at.x() - rect.center().x(), at.y() - rect.center().y());
            p(i, j) = sum / (4 * M_PI * g.epsilon()) + g.beyondStrongest(rho, int(terms.size()));
        }
    }
    // Made symmetric, as the solve makes its own: a potential at a centre
    // of a charge over a cell is not quite the other way round where two
    // cells differ in size, and here that alone is 1.2e-4 of the answer.
    const Eigen::MatrixXd symmetric = 0.5 * (p + p.transpose());
    return symmetric.partialPivLu().solve(Eigen::VectorXd::Ones(n)).sum();
}

bool says(const QStringList& lines, const char* words)
{
    for (const QString& l : lines)
        if (l.contains(QLatin1String(words), Qt::CaseInsensitive)) return true;
    return false;
}

/// The dense LU's overrides (rf25/rf25_dense.h: QUCS_RF25_LU, and
/// QUCS_FEM_SOLVER=eigen) away while a test chooses its LU, and back after.
struct LuOverridesAway {
    const bool hadLu = qEnvironmentVariableIsSet("QUCS_RF25_LU"), hadFem = qEnvironmentVariableIsSet("QUCS_FEM_SOLVER");
    const QByteArray lu = qgetenv("QUCS_RF25_LU"), fem = qgetenv("QUCS_FEM_SOLVER");
    LuOverridesAway()
    {
        qunsetenv("QUCS_RF25_LU");
        qunsetenv("QUCS_FEM_SOLVER");
    }
    ~LuOverridesAway()
    {
        rf::setDenseLu(rf::DenseLu::Automatic);
        if (hadLu) qputenv("QUCS_RF25_LU", lu);
        if (hadFem) qputenv("QUCS_FEM_SOLVER", fem);
    }
};

QString why(const rf::FullWave& fw)
{
    return fw.problems.join(QStringLiteral(" | "));
}

/// How far one solve's Z, S or currents (\a x) are from another's (\a y):
/// the largest difference over the largest value - rounding's some 1e-15,
/// a term made from what was not there far more -, said where two solves
/// are not the same to the last digit.
double gapOf(const QList<QList<QList<Complex>>>& x, const QList<QList<QList<Complex>>>& y)
{
    if (x.size() != y.size()) return std::numeric_limits<double>::infinity();
    double most = 0, gap = 0;
    for (int k = 0; k < x.size(); ++k) {
        if (x.at(k).size() != y.at(k).size()) return std::numeric_limits<double>::infinity();
        for (int i = 0; i < x.at(k).size(); ++i) {
            if (x.at(k).at(i).size() != y.at(k).at(i).size()) return std::numeric_limits<double>::infinity();
            for (int j = 0; j < x.at(k).at(i).size(); ++j) {
                most = std::max(most, std::abs(y.at(k).at(i).at(j)));
                gap = std::max(gap, std::abs(x.at(k).at(i).at(j) - y.at(k).at(i).at(j)));
            }
        }
    }
    return most > 0 ? gap / most : gap;
}

/// The same of two solves' Z, S and currents, said.
QString howFarApart(const rf::FullWave& a, const rf::FullWave& b)
{
    return QStringLiteral("Z %1, S %2, currents %3 apart")
        .arg(gapOf(a.z, b.z), 0, 'g', 3)
        .arg(gapOf(a.s, b.s), 0, 'g', 3)
        .arg(gapOf(a.currents, b.currents), 0, 'g', 3);
}

/// For the tests of the fill on any number of threads: Eigen's LU, whose
/// arithmetic is the same on any number (theStaticPartsAreTheSame...()),
/// and the threads' work dealt in turn (rf::setSharesDealt()), so that the
/// others have some however late a loaded machine starts them - both put
/// back as they were when what this returns goes.
auto fillAloneChecked()
{
    const rf::DenseLu lu = rf::denseLu();
    rf::setDenseLu(rf::DenseLu::Eigen);
    rf::setSharesDealt(true);
    return qScopeGuard([lu] {
        rf::setDenseLu(lu);
        rf::setSharesDealt(false);
    });
}

/// A ground plane, 100 µm of 9.8 with M1 on it, and 10 µm of 4 with M2 on
/// that: two metals with no via between them.
rf::Stack twoMetals()
{
    rf::Stack two;
    const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
        rf::Layer l;
        l.kind = kind;
        l.name = name;
        l.tag = name.toLower();
        l.thickness = thickness;
        l.epsr = er;
        return l;
    };
    two.layers << layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1) << layer(rf::Layer::Substrate, QStringLiteral("SUB"), 100e-6, 9.8)
               << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1) << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), 10e-6, 4)
               << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
    return two;
}

/// How many cells a port said it drives along its face: "drives the N cell(s)".
int cellsDriven(const QString& said)
{
    const QRegularExpressionMatch m = QRegularExpression(QStringLiteral("drives the (\\d+) cell")).match(said);
    return m.hasMatch() ? m.captured(1).toInt() : -1;
}

/// A port of the model's kinds.
rf::FullWavePort edgePort(QPointF at, const QString& metal = QString(), QPointF facing = QPointF(), double impedance = 50)
{
    rf::FullWavePort p;
    p.at = at;
    p.metal = metal;
    p.facing = facing;
    p.impedance = impedance;
    return p;
}

rf::FullWavePort internalPort(QPointF at, const QString& metal, const QString& from = QString())
{
    rf::FullWavePort p;
    p.internal = true;
    p.at = at;
    p.metal = metal;
    p.from = from;
    return p;
}

/// \a stack with a via \a name from \a from to \a to, perfect.
rf::Stack withVia(rf::Stack stack, const QString& name, const QString& from, const QString& to)
{
    rf::Layer via;
    via.kind = rf::Layer::Via;
    via.name = name;
    via.tag = name.toLower();
    via.from = from;
    via.to = to;
    stack.layers << via;
    return stack;
}

/// A rectangle in micrometres on \a layer.
rf::Conductor on(const QString& layer, double x, double y, double w, double h)
{
    rf::Conductor c = strip(x, y, w, h);
    c.layer = layer;
    return c;
}

/// Those conductors meshed \a across cells across with the edges not
/// refined, cells \a stretch times as long along a strip, none longer than
/// \a largest (m): cells that land where a test puts them.
rf::Mesh evenly(const QList<rf::Conductor>& conductors, int across, double largest, double stretch = 4)
{
    rf::MeshSettings how;
    how.maximum = largest;
    how.cellsAcross = across;
    how.stretch = stretch;
    how.edges = false;
    return rf::meshOf(conductors, how, rf::Stack(), 0);
}

/// The admittance matrix of frequency \a k of a solve with its ports past
/// the first \a kept shorted: those ports' block of Z inverted.
Eigen::MatrixXcd keptAdmittance(const rf::FullWave& fw, int k, int kept)
{
    const int n = int(fw.z.at(k).size());
    Eigen::MatrixXcd z(n, n);
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) z(i, j) = fw.z.at(k).at(i).at(j);
    return Eigen::MatrixXcd(z.inverse()).topLeftCorner(kept, kept);
}

/// The rf_benchmark's GSSG, \a l µm long along x: signals of 50 µm 50 µm
/// apart, gaps of 35 µm and grounds of 300 - S1 above x's axis, S2 below.
QList<rf::Conductor> gssg(double l)
{
    return {strip(0, 25, l, 50), strip(0, -75, l, 50), strip(0, 110, l, 300), strip(0, -410, l, 300)};
}

/// Its four coplanar ports, S1's and S2's at each end, P1 and P2 at x = 0
/// - each pair a differential one, where \a paired.
QList<rf::FullWavePort> gssgPorts(double l, bool paired = true)
{
    const QString m1 = QStringLiteral("M1");
    QList<rf::FullWavePort> p = {edgePort(QPointF(0, 50), m1, QPointF(-1, 0)), edgePort(QPointF(0, -50), m1, QPointF(-1, 0)),
                                 edgePort(QPointF(l, 50), m1, QPointF(1, 0)), edgePort(QPointF(l, -50), m1, QPointF(1, 0))};
    for (int i = 0; i < p.size(); ++i) {
        p[i].name = QStringLiteral("P%1").arg(i + 1);
        p[i].coplanar = true;
    }
    if (paired) {
        p[0].pair = QStringLiteral("P2");
        p[2].pair = QStringLiteral("P4");
    }
    return p;
}

/// The two-port of modes \a i and \a j of frequency \a k of a solve's
/// mixed-mode S (mixedModeOf()'s order), as a chain matrix: its S into
/// \a reference, the modes', made Z.
Matrix2 modeChain(const rf::FullWave& fw, int k, int i, int j, double reference)
{
    const QList<QList<Complex>> m = rf::mixedModeOf(fw, k);
    Matrix2 s;
    s << m[i][i], m[i][j], m[j][i], m[j][j];
    const Matrix2 one = Matrix2::Identity();
    return chainOf(reference * (one + s) * (one - s).inverse());
}

/// Int_a0^a1 Int_b0^b1 dz dz' / sqrt(rho^2 + (z - z')^2): two lines along z,
/// in closed form - a via's partial inductance over mu0/(4 pi).
double linePair(double a0, double a1, double b0, double b1, double rho)
{
    const auto f = [rho](double s) { return s * std::asinh(s / rho) - std::sqrt(s * s + rho * rho); };
    return f(a1 - b0) - f(a1 - b1) - f(a0 - b0) + f(a0 - b1);
}

/// The MOM comb of theSideWallsChargeIsInAThickCombsCapacitance and the two
/// after it: 12 fingers of 1 µm in 1 µm gaps between two bars, in oxide 4 µm
/// over the ground; its metal \a t thick, solved as its two faces or as a
/// sheet.
rf::Stack combStack(double t, bool faces)
{
    rf::Stack s;
    rf::Layer ground;
    ground.kind = rf::Layer::Ground;
    ground.name = QStringLiteral("GND");
    ground.tag = QStringLiteral("gnd");
    rf::Layer oxide;
    oxide.kind = rf::Layer::Substrate;
    oxide.name = QStringLiteral("OX");
    oxide.tag = QStringLiteral("ox");
    oxide.thickness = 4e-6;
    oxide.epsr = 4.1;
    rf::Layer metal;
    metal.kind = rf::Layer::Metal;
    metal.name = QStringLiteral("M1");
    metal.tag = QStringLiteral("m1");
    metal.thickness = t;
    metal.sigma = 1e12;
    metal.twoSheets = faces;
    rf::Layer above = oxide;
    above.kind = rf::Layer::Dielectric;
    above.name = QStringLiteral("OX2");
    above.tag = QStringLiteral("ox2");
    above.thickness = 4e-6 - t;
    s.layers << ground << oxide << metal << above;
    return s;
}

QList<rf::Conductor> momComb()
{
    QList<rf::Conductor> c = {strip(0, -3, 23, 3), strip(0, 42, 23, 3)};
    for (int i = 0; i < 12; ++i) c << (i % 2 == 0 ? strip(2 * i, 0, 1, 41) : strip(2 * i, 1, 1, 41));
    return c;
}

QList<rf::FullWavePort> combPorts()
{
    return {edgePort(QPointF(11.5, -3), QString(), QPointF(0, -1)), edgePort(QPointF(11.5, 45), QString(), QPointF(0, 1))};
}

/// The comb's capacitance at frequency \a k of \a w, \a f.
double combCapacitance(const rf::FullWave& w, int k, double f)
{
    const Matrix2 y = zOf(w, k).inverse();
    return -y(0, 1).imag() / (2 * M_PI * f);
}

} // namespace

class TestRf25Fullwave : public QObject
{
    Q_OBJECT

private slots:
    // Its functions in three ctest entries - each its own time limit, the
    // three at once: QUCS_TEST_PART 1 those before
    // aCorrectionHeldAsItsFactorsIsTheCorrection, 2 it and those before
    // aBoxIsInTheFullWave, 3 it and those after, unset all. Under the
    // sanitizers some 940, 870 and 860 processor-seconds here (18 November;
    // the two parts there were till then, split at
    // aViaBetweenTwoMetalsJoinsThem, 2,640 and 22, the first 2,686 s of its
    // 2,700 on CI's runner).
    void init()
    {
        const QByteArray part = qgetenv("QUCS_TEST_PART");
        if (part.isEmpty()) return;
        const QMetaObject* mo = metaObject();
        int second = -1, third = -1, here = -1;
        for (int k = mo->methodOffset(); k < mo->methodCount(); ++k) {
            const QByteArray name = mo->method(k).name();
            if (name == "aCorrectionHeldAsItsFactorsIsTheCorrection") second = k;
            if (name == "aBoxIsInTheFullWave") third = k;
            if (name == QTest::currentTestFunction()) here = k;
        }
        if (second < 0 || third < 0 || here < 0) return;
        const int in = here >= third ? 3 : here >= second ? 2 : 1;
        if (part != QByteArray::number(in)) QSKIP("in the test's other part (QUCS_TEST_PART)");
    }

    // The sheet impedance between its two limits, and S from Z where both
    // are known in closed form.
    void theSheetAndTheScatteringMatrixAreTheirClosedForms()
    {
        const double sigma = 5.8e7, t = 2e-6;
        // At direct current, the whole thickness: 1/(sigma t).
        const Complex dc = rf::sheetImpedance(sigma, t, 1e3);
        QVERIFY2(std::abs(dc.real() * sigma * t - 1) < 1e-6 && std::abs(dc.imag()) < 1e-6 * dc.real(),
                 qPrintable(QStringLiteral("%1 %2j against %3").arg(dc.real()).arg(dc.imag()).arg(1 / (sigma * t))));
        // Many skin depths thick, each face carrying half: (1 + j)/(2 sigma delta).
        const double f = 1e12, delta = 1 / std::sqrt(M_PI * f * kMu0 * sigma);
        const Complex thick = rf::sheetImpedance(sigma, 100 * delta, f);
        const Complex want = Complex(1, 1) / (2 * sigma * delta);
        QVERIFY2(std::abs(thick - want) < 1e-9 * std::abs(want),
                 qPrintable(QStringLiteral("%1 %2j against %3 %4j").arg(thick.real()).arg(thick.imag()).arg(want.real()).arg(want.imag())));
        // Perfect where it says no conductivity or no thickness.
        QCOMPARE(rf::sheetImpedance(0, t, 1e9), Complex(0, 0));
        QCOMPARE(rf::sheetImpedance(sigma, 0, 1e9), Complex(0, 0));

        // One port: (Z - Z0)/(Z + Z0).
        const Complex z(30, 40);
        const QList<QList<Complex>> one = rf::scatteringOf({{z}}, 50);
        QVERIFY(std::abs(one[0][0] - (z - 50.0) / (z + 50.0)) < 1e-15);
        // A shunt resistor R across a line: S11 = -Z0/(2R + Z0), S21 = 2R/(2R + Z0).
        const double r = 50;
        const QList<QList<Complex>> shunt = rf::scatteringOf({{r, r}, {r, r}}, 50);
        QVERIFY(std::abs(shunt[0][0] + 1.0 / 3) < 1e-15 && std::abs(shunt[1][1] + 1.0 / 3) < 1e-15);
        QVERIFY(std::abs(shunt[0][1] - 2.0 / 3) < 1e-15 && std::abs(shunt[1][0] - 2.0 / 3) < 1e-15);
    }

    // At low frequency the full-wave solve is the quasi-static one: the
    // charge it leaves on a line is phase B's capacitance, and the current
    // between its ports the inductance of its partial inductances.
    void atLowFrequencyItIsTheQuasiStaticExtraction()
    {
        // (Each cell's charge and each run's current even across it, as the
        //  closed form below has them: what this holds is the full wave's
        //  kernels at a low frequency, not the edge's profile, whose limit
        //  the quasi-static solve's comparisons hold.)
        rf::setEdgeProfiles(false);
        const auto profiled = qScopeGuard([] { rf::setEdgeProfiles(true); });
        const double h = 100e-6, w = 100;
        const rf::Stack stack = grounded(9.8, h);
        rf::Extraction e1, e2;
        const rf::FullWave a = line(stack, 2000, w, 4, 100e-6, 4, {1e8}, &e1);
        const rf::FullWave b = line(stack, 3000, w, 4, 100e-6, 4, {1e8}, &e2);
        QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
        QVERIFY2(e1.ok() && e2.ok(), qPrintable((e1.problems + e2.problems).join(" | ")));
        QCOMPARE(a.frequencies, QList<double>{1e8});
        const LowFrequency lf = lowFrequency(a, b, 0, 2000e-6, 3000e-6);
        const rf::LineParameters lp = rf::lineParameters(e2, 0, 3000e-6);
        const double lHj = hammerstadJensenAir(w * 1e-6, h) / kC0;
        qWarning("C %.6g pF vs %.6g (%.2e), %.6g vs %.6g (%.2e); C' %.6g pF/m vs %.6g (%.2e); L' %.6g nH/m vs %.6g (%.2e), "
                 "H&J %.6g (%.2e)",
                 lf.c1 * 1e12, e1.selfCapacitance(0) * 1e12, lf.c1 / e1.selfCapacitance(0) - 1, lf.c2 * 1e12,
                 e2.selfCapacitance(0) * 1e12, lf.c2 / e2.selfCapacitance(0) - 1, lf.cPer * 1e12, lp.c * 1e12, lf.cPer / lp.c - 1,
                 lf.lPer * 1e9, lp.l * 1e9, lf.lPer / lp.l - 1, lHj * 1e9, lf.lPer / lHj - 1);
        // The charge: that of the same cells with every pair in closed
        // form, to 2e-4 - the retarded kernels' static limit, integrated as
        // this integrates them. (Measured 7.6e-5, of which some 4e-5 is
        // the line's own inductance at 100 MHz, w^2 L C / 3.)
        const double exact = exactCapacitance(meshed({strip(0, 0, 2000, w)}, 4, 100e-6), stack);
        qWarning("C %.6g pF, every pair in closed form %.6g (%.2e)", lf.c1 * 1e12, exact * 1e12, lf.c1 / exact - 1);
        QVERIFY2(std::abs(lf.c1 / exact - 1) < 2e-4,
                 qPrintable(QStringLiteral("C %1 pF, every pair in closed form %2").arg(lf.c1 * 1e12).arg(exact * 1e12)));
        // And phase B's to 5e-4, which takes a cell four of its longest
        // sides away as a point charge (measured 1.6e-5 and 4.4e-5).
        QVERIFY2(std::abs(lf.c1 / e1.selfCapacitance(0) - 1) < 5e-4 && std::abs(lf.c2 / e2.selfCapacitance(0) - 1) < 5e-4,
                 qPrintable(QStringLiteral("C %1 and %2 pF, phase B %3 and %4")
                                .arg(lf.c1 * 1e12).arg(lf.c2 * 1e12).arg(e1.selfCapacitance(0) * 1e12).arg(e2.selfCapacitance(0) * 1e12)));
        // And per metre phase B's of its cross-section as if the line ran
        // on for ever (measured 6e-5).
        QVERIFY2(std::abs(lf.cPer / lp.c - 1) < 5e-4,
                 qPrintable(QStringLiteral("C' %1 pF/m, phase B %2").arg(lf.cPer * 1e12).arg(lp.c * 1e12)));
        // The inductance per metre, of partial inductances where phase B
        // has 1/(c0^2 C0) of the charge: the true value (Hammerstad and
        // Jensen's, good to 0.01 %) and phase B's each within 1.5 % - the
        // two discretizations differ, and on four cells across neither is
        // nearer than a per cent.
        QVERIFY2(std::abs(lf.lPer / lHj - 1) < 0.015,
                 qPrintable(QStringLiteral("L' %1 nH/m, Hammerstad and Jensen %2").arg(lf.lPer * 1e9).arg(lHj * 1e9)));
        QVERIFY2(std::abs(lf.lPer / lp.l - 1) < 0.015,
                 qPrintable(QStringLiteral("L' %1 nH/m, phase B %2").arg(lf.lPer * 1e9).arg(lp.l * 1e9)));
        // Reciprocal, to rounding: P and L are symmetric by construction.
        const Matrix2 z = zOf(b, 0);
        QVERIFY2(std::abs(z(0, 1) - z(1, 0)) < 1e-12 * std::abs(z(0, 1)),
                 qPrintable(QStringLiteral("Z12 %1, Z21 %2").arg(z(0, 1).imag()).arg(z(1, 0).imag())));
        // Lossless and below any radiation worth the name: capacitive, its
        // real part a part in 1e9 of its reactance.
        QVERIFY2(z(0, 0).imag() < 0 && std::abs(z(0, 0).real()) < 1e-9 * std::abs(z(0, 0).imag()),
                 qPrintable(QStringLiteral("Z11 %1 %2j").arg(z(0, 0).real()).arg(z(0, 0).imag())));
        QVERIFY(says(a.lines, "perfect"));
        QCOMPARE(a.portsSaid.size(), 2);
    }

    // Above it, the line's wave: at 10 GHz its effective permittivity is
    // its own quasi-static one as Kirschning and Jansen disperse it, its
    // Z0 its own sqrt(L/C), and by 40 GHz it has dispersed as they say.
    void aLinesWaveIsItsOwnLineDispersed()
    {
        const double h = 100e-6, w = 100, epsr = 9.8;
        const rf::Stack stack = grounded(epsr, h);
        const QList<double> fs{1e8, 10e9, 40e9};
        const rf::FullWave a = line(stack, 2000, w, 4, 150e-6, 6, fs);
        const rf::FullWave b = line(stack, 3000, w, 4, 150e-6, 6, fs);
        QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
        const LowFrequency lf = lowFrequency(a, b, 0, 2000e-6, 3000e-6);
        const double eps0 = kC0 * kC0 * lf.lPer * lf.cPer, z0 = std::sqrt(lf.lPer / lf.cPer);
        for (int k = 1; k < fs.size(); ++k) {
            const double k0 = 2 * M_PI * fs.at(k) / kC0;
            const double kj = kirschningJansen(eps0, epsr, w * 1e-6 / h, fs.at(k) / 1e9, h * 1e3);
            const TwoLine wave = twoLine(chainOf(zOf(a, k)), chainOf(zOf(b, k)), 2000e-6, 3000e-6, k0 * std::sqrt(kj));
            const double eps = std::pow(wave.gamma.imag() / k0, 2);
            qWarning("%g GHz: eps_eff %.5f (quasi-static %.5f), Kirschning and Jansen %.5f; rise %.4f vs %.4f; alpha %.3g Np/m "
                     "(beta %.4g); Z0 %.3f %+.3fj vs %.3f",
                     fs.at(k) / 1e9, eps, eps0, kj, eps - eps0, kj - eps0, wave.gamma.real(), wave.gamma.imag(),
                     wave.z0.real(), wave.z0.imag(), z0);
            if (k == 1) {
                // 10 GHz: what is left is the two ports' own coupling, a
                // part in a thousand of the phase.
                QVERIFY2(std::abs(eps / kj - 1) < 2e-3, qPrintable(QStringLiteral("eps_eff %1, K&J %2").arg(eps).arg(kj)));
                QVERIFY2(std::abs(wave.gamma.real()) < 1e-3 * wave.gamma.imag(),
                         qPrintable(QStringLiteral("alpha %1 of a lossless line").arg(wave.gamma.real())));
                QVERIFY2(std::abs(wave.z0 - z0) < 0.01 * z0,
                         qPrintable(QStringLiteral("Z0 %1 %2j, sqrt(L'/C') %3").arg(wave.z0.real()).arg(wave.z0.imag()).arg(z0)));
            } else {
                // 40 GHz: within their 0.6 % and a little more, and risen
                // by as much as they say within a third - a quasi-static
                // solve would not have risen at all.
                QVERIFY2(std::abs(eps / kj - 1) < 0.01, qPrintable(QStringLiteral("eps_eff %1, K&J %2").arg(eps).arg(kj)));
                QVERIFY2(eps - eps0 > 0.7 * (kj - eps0) && eps - eps0 < 1.35 * (kj - eps0),
                         qPrintable(QStringLiteral("risen %1, K&J %2").arg(eps - eps0).arg(kj - eps0)));
            }
        }
    }

    // The losses: a metal's resistance at low frequency is its sheet's,
    // and at 2 GHz a lossy substrate and a lossy metal attenuate the line
    // as phase B's G and the sheet's resistance where the charge crowds say.
    // A copper coplanar line lost about
    // half of what QFEM's thick copper does (39-45 against 77 dB/m at 60
    // GHz), and more as the mesh was refined - the sheet's edge cells carry
    // the current crowding to the edge as their average, and lose as that
    // average. Those cells lose as the crowding the metal's thickness stops
    // (Holloway and Kuester's stopping distance): a copper microstrip three
    // micrometres thick at 10 GHz, five skin depths, loses as phase B's
    // Wheeler R of its thick cross-section says, at four cells across and
    // at eight alike; and near what a 2D solve of the current through the
    // metal's own cross-section gives, 219.0 Ohm/m. (Measured +12 % and +7
    // % of Wheeler's, +16 % and +10 % of the 2D solve's; the sheet as it
    // was, 33 % under.)
    void aMetalsLossIsItsThickEdgesWhereTheCurrentCrowds()
    {
        const double h = 100e-6, w = 100;
        const rf::Stack copper = grounded(9.8, h, 0, 3e-6, 5.8e7);
        rf::Extraction e;
        const double f = 10e9;
        QList<double> alpha;
        for (const int across : {4, 8}) {
            const rf::FullWave a = line(copper, 1000, w, across, 100e-6, 4, {f}, across == 4 ? &e : nullptr);
            const rf::FullWave b = line(copper, 2000, w, across, 100e-6, 4, {f});
            QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
            // The runs along the strip's edges alone, said: its two outer
            // rows and the rows across its ends - some a quarter of them at
            // four across, neither none nor all.
            const QRegularExpressionMatch edges =
                QRegularExpression(QStringLiteral("where the current crowds as close as the thickness lets it \\((\\d+) run\\(s\\) along an edge\\)"))
                    .match(a.lines.join(' '));
            QVERIFY2(edges.hasMatch(), qPrintable(a.lines.join(" | ")));
            const double share = edges.captured(1).toDouble() / a.runs;
            QVERIFY2(share > 0.1 && share < 0.4, qPrintable(QStringLiteral("%1 of %2 runs along an edge").arg(edges.captured(1)).arg(a.runs)));
            const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, f);
            const TwoLine wave = twoLine(chainOf(zOf(a, 0)), chainOf(zOf(b, 0)), 1000e-6, 2000e-6,
                                         2 * M_PI * f / kC0 * std::sqrt(lp.epsilonEff));
            alpha << wave.gamma.real();
        }
        const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, f);
        QVERIFY2(lp.problems.isEmpty() && lp.rDc > 0, qPrintable(lp.problems.join(" | ")));
        const double wheeler = lp.r / (2 * lp.z0), eddy = 219.0 / (2 * lp.z0);
        qWarning("10 GHz, 3 um of copper: alpha %.4g Np/m at 4 across, %.4g at 8; Wheeler's R %.4g Ohm/m, alpha %.4g (%.3f, %.3f); "
                 "the 2D solve's 219 Ohm/m (%.3f, %.3f)",
                 alpha.at(0), alpha.at(1), lp.r, wheeler, alpha.at(0) / wheeler - 1, alpha.at(1) / wheeler - 1,
                 alpha.at(0) / eddy - 1, alpha.at(1) / eddy - 1);
        for (const double a : std::as_const(alpha))
            QVERIFY2(std::abs(a / wheeler - 1) < 0.15 && std::abs(a / eddy - 1) < 0.2,
                     qPrintable(QStringLiteral("alpha %1 Np/m, Wheeler %2, the 2D solve %3").arg(a).arg(wheeler).arg(eddy)));
        QVERIFY2(std::abs(alpha.at(1) / alpha.at(0) - 1) < 0.07,
                 qPrintable(QStringLiteral("%1 at four across, %2 at eight").arg(alpha.at(0)).arg(alpha.at(1))));
    }

    void aSubstratesAndAMetalsLossesAreTheirs()
    {
        const double h = 100e-6, w = 100, sigma = 5.8e7, t = 1e-6;
        const rf::Stack lossy = grounded(9.8, h, 0.01, t, sigma);
        rf::Extraction e;
        const QList<double> fs{1e7, 2e9};
        const rf::FullWave a = line(lossy, 1000, w, 4, 100e-6, 4, fs, &e);
        const rf::FullWave b = line(lossy, 2000, w, 4, 100e-6, 4, fs);
        QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
        const LowFrequency lf = lowFrequency(a, b, 0, 1000e-6, 2000e-6);
        const double rDc = 1 / (sigma * w * 1e-6 * t);
        qWarning("R' at 10 MHz %.5g Ohm/m vs 1/(sigma W t) %.5g (%.2e)", lf.rPer, rDc, lf.rPer / rDc - 1);
        // 10 MHz, where the resistance still divides the current: 1/(sigma W t).
        QVERIFY2(std::abs(lf.rPer / rDc - 1) < 5e-3, qPrintable(QStringLiteral("R' %1 Ohm/m, %2").arg(lf.rPer).arg(rDc)));

        const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, 2e9);
        const double k0 = 2 * M_PI * 2e9 / kC0;
        const TwoLine wave = twoLine(chainOf(zOf(a, 1)), chainOf(zOf(b, 1)), 1000e-6, 2000e-6, k0 * std::sqrt(lp.epsilonEff));
        const double alphaD = lp.g * lp.z0 / 2;
        // The metal's own: a 2D solve of the current through this cross-
        // section's metal - a micrometre of copper, two thirds of a skin
        // depth at 2 GHz, its current through all of it and crowding to its
        // edges as far as its own resistance lets it - gives 241.3 Ohm/m,
        // 1.40 times its direct current's. (The same solve gives QFEM's
        // copper coplanar line to 2 %.) The
        // sheet's crowding as phase B takes it, 204 Ohm/m, was what the
        // full wave was held to, and both were the edge cells' average.
        constexpr double eddy = 241.3;
        const double alphaC = eddy / (2 * lp.z0);
        qWarning("2 GHz: alpha %.5g Np/m; phase B's G %.4g S/m, alpha_d %.5g; the metal's 241.3 Ohm/m of a 2D eddy-current "
                 "solve, alpha_c %.5g; together %.5g (%.3f)",
                 wave.gamma.real(), lp.g, alphaD, alphaC, alphaD + alphaC, wave.gamma.real() / (alphaD + alphaC) - 1);
        // (Measured +5 %.)
        QVERIFY2(std::abs(wave.gamma.real() / (alphaD + alphaC) - 1) < 0.1,
                 qPrintable(QStringLiteral("alpha %1, %2 + %3").arg(wave.gamma.real()).arg(alphaD).arg(alphaC)));

        // The substrate's loss alone: phase B's G.
        const rf::Stack dielectric = grounded(9.8, h, 0.01);
        rf::Extraction ed;
        const rf::FullWave c = line(dielectric, 1000, w, 4, 100e-6, 4, {2e9}, &ed);
        const rf::FullWave d = line(dielectric, 2000, w, 4, 100e-6, 4, {2e9});
        QVERIFY2(c.ok() && d.ok(), qPrintable(why(c) + why(d)));
        const rf::LineParameters lpd = rf::lineParameters(ed, 0, 1000e-6, 2e9);
        const TwoLine dwave = twoLine(chainOf(zOf(c, 0)), chainOf(zOf(d, 0)), 1000e-6, 2000e-6, k0 * std::sqrt(lpd.epsilonEff));
        qWarning("tan delta alone at 2 GHz: alpha %.5g Np/m, phase B %.5g (%.3f)", dwave.gamma.real(), lpd.gamma.real(),
                 dwave.gamma.real() / lpd.gamma.real() - 1);
        QVERIFY2(std::abs(dwave.gamma.real() / lpd.gamma.real() - 1) < 0.02,
                 qPrintable(QStringLiteral("alpha %1, phase B %2").arg(dwave.gamma.real()).arg(lpd.gamma.real())));
    }

    // A metal's roughness in the full wave's loss, which had none: every term of a run's own surface
    // impedance times its metal's factor, Hammerstad's or Huray's. Both
    // factors against an independent computation (Python's math); and on a
    // copper microstrip of 5 µm, eight skin depths at 10 GHz, over a lossless
    // substrate - its loss all the metal's -, the quasi-static extraction's R
    // rough over smooth is the factor exactly, and the full wave's
    // attenuation a little under it and never over: the current, solved, is
    // spread the more evenly across the strip the more resistive its surface,
    // its edges' crowding the less (measured x1.865 for Huray's 1.939, x1.748
    // for Hammerstad's 1.807; a perfect metal's 0.02 Np/m against 2.24).
    // A dielectric conducts as a substrate does (a
    // stack had one conducting layer at most, the substrate - no epi on bulk,
    // no SOI device layer, no trap-rich layer): 200 µm of silicon at 2 S/m
    // solved whole, and as 150 µm of substrate and 50 µm of a dielectric of
    // the same, the same Z to the tables' rounding; the dielectric at 20 S/m,
    // an epi on bulk, the line's loss the more. And the model reads it.
    // A MIM's full-wave C at 1 GHz is its quasi-static one
    // (4-6.5 % under it, and slow to converge - its plates' cells under
    // each other misaligned): a 10 µm square over an 11.2 µm
    // one, 40 nm of 6.892 between, driven between them, within 2 % at cells
    // of 2.5, 1.25 and 0.625 µm (+0.3, +0.3 and +0.2 %; +8.6, +1.2 and +1.0 %
    // before each cell's own remainder was taken on rectangles graded to its
    // centre). And with a thin slab between them, below.
    void aMimsFullWaveCapacitanceIsItsQuasiStaticOne()
    {
        rf::Stack st = grounded(4.1, 5e-6);
        rf::Layer gap;
        gap.kind = rf::Layer::Dielectric;
        gap.name = QStringLiteral("MIM");
        gap.tag = QStringLiteral("mim");
        gap.thickness = 40e-9;
        gap.epsr = 6.892;
        rf::Layer top = st.layers.at(2);
        top.name = QStringLiteral("M2");
        top.tag = QStringLiteral("m2");
        rf::Layer over;
        over.kind = rf::Layer::Dielectric;
        over.name = QStringLiteral("OX");
        over.tag = QStringLiteral("ox");
        over.thickness = 2e-6;
        over.epsr = 4.1;
        st.layers << gap << top << over;
        rf::Conductor plate = strip(0, 0, 10, 10);
        plate.layer = QStringLiteral("M2");
        const QList<rf::Conductor> both{strip(-0.6, -0.6, 11.2, 11.2), plate};
        for (const double cell : {2.5, 1.25, 0.625}) {
            rf::MeshSettings how;
            how.maximum = cell * 1e-6;
            how.cellsAcross = 0;
            const rf::Mesh mesh = rf::meshOf(both, how, st, 1e9);
            const rf::Extraction e = rf::extract(mesh, both, st);
            const rf::FullWave w = rf::fullWaveOf(mesh, both, st, {internalPort(QPointF(5, 5), QStringLiteral("M2"), QStringLiteral("M1"))}, {1e9});
            QVERIFY2(w.ok() && e.ok(), qPrintable(why(w) + e.problems.join(" | ")));
            const Complex z = w.z.at(0).at(0).at(0);
            const double full = -1.0 / (2 * M_PI * 1e9 * z.imag()), quasi = -e.maxwell.at(0).at(1);
            qWarning("a MIM at %g µm cells: quasi-static %.2f fF, full wave %.2f fF", cell, quasi * 1e15, full * 1e15);
            QVERIFY2(std::abs(full / quasi - 1) < 0.02, qPrintable(QStringLiteral("%1 against %2 fF").arg(full * 1e15).arg(quasi * 1e15)));
        }
        // With 1 nm of oxide under the 39 nm of its dielectric, on the lower
        // plate (11 % low, 136.5 fF where
        // the quasi-static solve has 153.0): the lower plate's charge 1 nm
        // under a face leaves the remainder of its kernel changing over
        // nanometres at its own cells' centres, where eight Gauss points a
        // side on 0.625 µm cells took a third too little of it. Within 2 %,
        // the plates' own cells' remainders taken on rectangles graded to
        // their centres.
        {
            rf::Stack thin = st;
            rf::Layer oxide = gap;
            oxide.name = QStringLiteral("THIN");
            oxide.tag = QStringLiteral("thin");
            oxide.thickness = 1e-9;
            oxide.epsr = 4.1;
            for (int i = 0; i < thin.layers.size(); ++i)
                if (thin.layers.at(i).name == QLatin1String("MIM")) {
                    thin.layers[i].thickness = 39e-9;
                    thin.layers.insert(i, oxide);
                    break;
                }
            rf::MeshSettings how;
            how.maximum = 0.625e-6;
            how.cellsAcross = 0;
            const rf::Mesh mesh = rf::meshOf(both, how, thin, 1e9);
            const rf::Extraction e = rf::extract(mesh, both, thin);
            const rf::FullWave w = rf::fullWaveOf(mesh, both, thin, {internalPort(QPointF(5, 5), QStringLiteral("M2"), QStringLiteral("M1"))}, {1e9});
            QVERIFY2(w.ok() && e.ok(), qPrintable(why(w) + e.problems.join(" | ")));
            const Complex z = w.z.at(0).at(0).at(0);
            const double full = -1.0 / (2 * M_PI * 1e9 * z.imag()), quasi = -e.maxwell.at(0).at(1);
            qWarning("a MIM 1 nm over its lower plate: quasi-static %.2f fF, full wave %.2f fF", quasi * 1e15, full * 1e15);
            QVERIFY2(std::abs(full / quasi - 1) < 0.02, qPrintable(QStringLiteral("%1 against %2 fF").arg(full * 1e15).arg(quasi * 1e15)));
        }
    }

    // A square turned 45 degrees is the square. Found a strip of one
    // segment, as the processing finds it,
    // it is cut along its centreline in cells of its own frame - the
    // square's cells, turned -, each solver taking a point into that frame
    // and its edge cells' profile across their own sides: within 0.02 % of
    // the square, quasi-static and full wave. Meshed as any polygon, its
    // slanted sides clip the cells, each spreading its charge over a
    // rectangle of its own area at its own centroid: 2.05 % over at cells of
    // a twentieth of its side - the clipped edge's own error, which halves
    // as the cells do -; spread over their boxes, 2.23 and 2.25 %.
    void aSquareTurnedIsTheSquare()
    {
        const rf::Stack st = grounded(4, 300e-6);
        const double a = 100, h = a / std::sqrt(2.0);
        const rf::Conductor square = strip(-a / 2, -a / 2, a, a);
        rf::Conductor clipped = square;
        clipped.outline = QPolygonF({QPointF(0, -h), QPointF(h, 0), QPointF(0, h), QPointF(-h, 0)});
        rf::Conductor diamond = clipped;
        QVERIFY(rf::stripOf(diamond.outline, 1e-9, &diamond.spine, &diamond.spineWidth));
        QCOMPARE(diamond.spineWidth, a);
        QList<double> quasi, full;
        for (const rf::Conductor& c : {square, diamond, clipped}) {
            rf::MeshSettings how;
            how.maximum = 5e-6;
            how.cellsAcross = 0;
            const rf::Mesh mesh = rf::meshOf({c}, how, st, 1e9);
            const rf::Extraction e = rf::extract(mesh, {c}, st);
            const rf::FullWave w = rf::fullWaveOf(mesh, {c}, st, {internalPort(QPointF(0, 0), QStringLiteral("M1"))}, {1e9});
            QVERIFY2(e.ok() && w.ok(), qPrintable(e.problems.join(" | ") + why(w)));
            quasi << e.maxwell.at(0).at(0);
            full << -1.0 / (2 * M_PI * 1e9 * w.z.at(0).at(0).at(0).imag());
        }
        qWarning("turned as a strip: quasi-static %+.3f %%, full wave %+.3f %%; clipped %+.3f %%, %+.3f %% (square %.4f / %.4f fF)",
                 100 * (quasi.at(1) / quasi.at(0) - 1), 100 * (full.at(1) / full.at(0) - 1), 100 * (quasi.at(2) / quasi.at(0) - 1),
                 100 * (full.at(2) / full.at(0) - 1), quasi.at(0) * 1e15, full.at(0) * 1e15);
        // (Within 0.05 %: each piece of its frame left out - the point not
        //  turned into it, its edges probed along x and y, its parts in the
        //  layout's axes, its ends not graded - moves it 0.07 to 0.21 %.)
        QVERIFY2(std::abs(quasi.at(1) / quasi.at(0) - 1) < 5e-4, qPrintable(QStringLiteral("quasi-static %1 against %2").arg(quasi.at(1)).arg(quasi.at(0))));
        QVERIFY2(std::abs(full.at(1) / full.at(0) - 1) < 5e-4, qPrintable(QStringLiteral("full wave %1 against %2").arg(full.at(1)).arg(full.at(0))));
        QVERIFY2(quasi.at(2) / quasi.at(0) - 1 < 0.0215 && full.at(2) / full.at(0) - 1 < 0.0215,
                 qPrintable(QStringLiteral("clipped: %1, %2 against %3, %4").arg(quasi.at(2)).arg(full.at(2)).arg(quasi.at(0)).arg(full.at(0))));
    }

    // A line at an angle is the line: a microstrip of
    // copper turned 30 degrees, found a strip of one segment, is cut along
    // its centreline into the line's own cells, turned - its runs at the
    // angle, its ports on its slanted ends -, and its S is the line's along
    // x: every term within 1e-3, lossy as it is (3e-8 here). (Meshed as any
    // polygon, its slanted sides cut it into parts between its corners - 2,878
    // cells of 1 µm where the line's are 132 -, and its S was 0.038 apart.)
    void aLineAtAnAngleIsTheLine()
    {
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        const double length = 1000, width = 50, a = M_PI / 6;
        const auto turned = [a](QPointF p) { return QPointF(std::cos(a) * p.x() - std::sin(a) * p.y(), std::sin(a) * p.x() + std::cos(a) * p.y()); };
        const rf::Conductor along = strip(0, 0, length, width);
        rf::Conductor slanted = along;
        slanted.outline.clear();
        for (const QPointF& p : {QPointF(0, 0), QPointF(length, 0), QPointF(length, width), QPointF(0, width)}) slanted.outline << turned(p);
        QVERIFY(rf::stripOf(slanted.outline, 1e-9, &slanted.spine, &slanted.spineWidth));
        const QList<double> fs{5e9, 20e9};
        QList<rf::FullWave> solved;
        for (const bool angled : {false, true}) {
            const rf::Conductor& c = angled ? slanted : along;
            const rf::Mesh mesh = meshed({c}, 4, 100e-6);
            const QPointF in(0, width / 2), out(length, width / 2), back = angled ? turned(QPointF(-1, 0)) : QPointF(-1, 0);
            solved << rf::fullWaveOf(mesh, {c}, st,
                                     {edgePort(angled ? turned(in) : in, QString(), back), edgePort(angled ? turned(out) : out, QString(), -back)}, fs);
            QVERIFY2(solved.last().ok(), qPrintable(why(solved.last())));
        }
        QCOMPARE(int(solved.at(0).s.size()), int(fs.size()));
        for (int k = 0; k < fs.size(); ++k) {
            double most = 0;
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) most = std::max(most, std::abs(solved.at(1).s.at(k).at(i).at(j) - solved.at(0).s.at(k).at(i).at(j)));
            qWarning("%g GHz: S21 %.5f%+.5fi along x, %.5f%+.5fi at 30 degrees; S apart by %.2g at most", fs.at(k) / 1e9,
                     solved.at(0).s.at(k).at(1).at(0).real(), solved.at(0).s.at(k).at(1).at(0).imag(), solved.at(1).s.at(k).at(1).at(0).real(),
                     solved.at(1).s.at(k).at(1).at(0).imag(), most);
            QVERIFY2(most < 1e-3, qPrintable(QStringLiteral("%1 GHz: %2 apart").arg(fs.at(k) / 1e9).arg(most)));
        }
    }

    // A compressed solve that does not converge at a low frequency says what
    // can be done: the loop inductance
    // for L and R at direct current, the charges' term so far over the
    // currents' - and "solve it dense" only where a dense solve is not past
    // its limit, where it was said of 11,800 runs that dense then refused;
    // past it, where a frequency fits in the memory a solve may take, as the
    // study's Matrix sets it up there (denseBeyondLimit), with what it takes.
    void aSolveThatDoesNotConvergeSaysWhatCanBeDone()
    {
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        const QList<rf::Conductor> cs{strip(0, 0, 2000, 100)};
        const rf::Mesh mesh = meshed(cs, 4, 100e-6, 4);
        for (const bool small : {false, true}) {
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.mostIterations = 2;
            if (small) control.mostUnknowns = 10;
            const rf::FullWave w = rf::fullWaveOf(mesh, cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, {1.0}, 1e-6, &control);
            const QString said = w.problems.join(QLatin1Char(' '));
            QVERIFY2(said.contains(QStringLiteral("did not converge")) && said.contains(QStringLiteral("rf25_inductance gives L and R at direct current")),
                     qPrintable(said));
            QVERIFY2(said.contains(QRegularExpression(QStringLiteral("after 2 iterations, on \\d+ unknowns"))) && !said.contains(QStringLiteral("finest cells")),
                     qPrintable(said));
            QVERIFY2(said.contains(QStringLiteral("solve it dense")) && said.contains(QStringLiteral("past the dense limit of 10 - some")) == small,
                     qPrintable(said));
        }
    }

    // GMRES's restart as large as its memory allows. Restarted, it can make
    // no progress at all: on a cyclic shift of 300 unknowns it gains nothing
    // till its basis holds all 300, so restarted every 100 it stays at a
    // residual of one, and every 400 it converges - as a two-chip assembly
    // of 48,000 runs stalled at 46 GHz restarted every 100 (7.7e-4 after
    // 2700 iterations) and met 1e-10 in some 600 with room for them. The
    // restart: 1 GB of the basis, or the room left, 100 at least and 3000 at
    // most; a compressed solve says it, and a test's sets it.
    void gmresRestartsAsItsMemoryAllows()
    {
        const int n = 300;
        const rf::Operator shift = [n](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) {
            y.resize(n);
            for (int i = 0; i < n; ++i) y(i) = x((i + 1) % n);
        };
        Eigen::VectorXcd b = Eigen::VectorXcd::Zero(n);
        b(0) = 1;
        Eigen::VectorXcd x;
        const rf::Gmres short_ = rf::gmres(shift, {}, b, x, 1e-10, 100, 3000);
        QVERIFY2(!short_.converged && short_.residual > 0.99, qPrintable(QString::number(short_.residual)));
        x.resize(0);
        const rf::Gmres whole = rf::gmres(shift, {}, b, x, 1e-10, 400, 3000);
        QVERIFY2(whole.converged && whole.iterations == n, qPrintable(QStringLiteral("%1 after %2").arg(whole.residual).arg(whole.iterations)));
        QCOMPARE(rf::gmresRestartFor(48000, 1e12), 1301);
        QCOMPARE(rf::gmresRestartFor(48000, 2e8), 259);
        QCOMPARE(rf::gmresRestartFor(1000, 1e12), 3000);
        QCOMPARE(rf::gmresRestartFor(10000000, 1e12), 100);
        QCOMPARE(rf::gmresRestartFor(48000, -1), 100);
        // Said by the solve, and taken by its GMRES: a test's own of 3, which
        // a strip the near field preconditions to some 12 iterations takes
        // more than.
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        const QList<rf::Conductor> cs{strip(0, 0, 2000, 100)};
        const rf::Mesh mesh = meshed(cs, 4, 100e-6, 4);
        QList<int> iterations;
        for (const int restart : {0, 3}) {
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.restart = restart;
            const rf::FullWave w = rf::fullWaveOf(mesh, cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, {5e9}, 1e-6, &control);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QVERIFY2(says(w.lines, restart > 0 ? "restarted every 3 (a basis of" : "restarted every 3000 (a basis of"), qPrintable(w.lines.join(" | ")));
            iterations << w.iterations;
        }
        QVERIFY2(iterations.at(1) > iterations.at(0), qPrintable(QStringLiteral("%1 then %2").arg(iterations.at(0)).arg(iterations.at(1))));
    }

    // ... and where the frequency is high for the model - it some
    // wavelengths across - and its finest cells are what put the charges'
    // term over the currents', says so: not that the frequency is low, nor
    // the loop inductance at direct current. (A balun at 200 GHz was told
    // both.) Each says how many unknowns GMRES ran on.
    void aSolveThatDoesNotConvergeHighUpNamesItsCells()
    {
        // (A line half a micron wide between two pads, 2.2 mm long: some 7
        //  radians across at 50 GHz, its cells a quarter micron.)
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        rf::Conductor bell;
        bell.layer = QStringLiteral("M1");
        bell.outline = QPolygonF({QPointF(0, 0), QPointF(100, 0), QPointF(100, 49.75), QPointF(2100, 49.75), QPointF(2100, 0), QPointF(2200, 0),
                                  QPointF(2200, 100), QPointF(2100, 100), QPointF(2100, 50.25), QPointF(100, 50.25), QPointF(100, 100), QPointF(0, 100)});
        const QList<rf::Conductor> cs{bell};
        const rf::Mesh mesh = meshed(cs, 1, 100e-6, 4);
        rf::FullWaveControl control;
        control.matrix = rf::FullWaveControl::Matrix::Compressed;
        control.mostIterations = 2;
        const rf::FullWave w = rf::fullWaveOf(mesh, cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2200, 50))}, {50e9}, 1e-6, &control);
        const QString said = w.problems.join(QLatin1Char(' '));
        QVERIFY2(said.contains(QStringLiteral("did not converge")) && said.contains(QRegularExpression(QStringLiteral("after 2 iterations, on \\d+ unknowns"))),
                 qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("Its finest cells, 0.25 µm across, are so small against the wavelength (1915 µm")), qPrintable(said));
        QVERIFY2(!said.contains(QStringLiteral("frequency this low")) && !said.contains(QStringLiteral("rf25_inductance")), qPrintable(said));
    }

    // What the mesh's warning says fewer cells across a conductor cost: a
    // microstrip 10 µm wide, 2 mm long, at 10 GHz, read its loss a third
    // high at one across and an eighth at two, against sixteen (0.0359,
    // 0.0307, 0.0271; 50 µm wide alike: 0.0159, 0.0141, 0.0119).
    void fewerAcrossCostsWhatTheMeshSays()
    {
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        const QList<rf::Conductor> cs{strip(0, 0, 2000, 10)};
        QList<double> losses;
        for (const int across : {1, 2, 16}) {
            const rf::FullWave w = rf::fullWaveOf(meshed(cs, across, 100e-6, 4), cs, st, {edgePort(QPointF(0, 5)), edgePort(QPointF(2000, 5))}, {10e9}, 1e-6);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            losses << 1 - std::norm(w.s.at(0).at(1).at(0)) - std::norm(w.s.at(0).at(0).at(0));
        }
        const double one = losses.at(0) / losses.at(2) - 1, two = losses.at(1) / losses.at(2) - 1;
        QVERIFY2(one > 0.25 && one < 0.42 && two > 0.08 && two < 0.18, qPrintable(QStringLiteral("%1 %2").arg(one).arg(two)));
    }

    // A wire as thick as it is wide, solved as its two faces, holds its own
    // inside at a low frequency, not a wide slab's:
    // a square loop of 0.5 by 0.5 mm wire read 24.7, 25.9 and
    // 26.7 nH at 2, 4 and 8 cells across, heading for 27.8, where a Neumann
    // sum over 16 by 16 filaments of each side gives 24.17 - the faces'
    // surface impedance held mu0 t/12 a square, 4.17 nH over the loop, where
    // the section's own beyond the faces' field is 0.17 of it. Now 22.8,
    // 23.4 and 23.8, heading for 24.4; a wide metal's near what it was. (At 100 kHz
    // and 6e5 S/m, the metal a quarter of its skin depth thick: at 10 kHz
    // the charges' term outweighs the currents' some 1e14 times, and the
    // solve keeps only a few digits of L.)
    void aWireAsThickAsItIsWideHoldsItsOwnInsideAsItsFaces()
    {
        QVERIFY(std::abs(rf::facesInside(1, 1) - 0.1728) < 1e-3);
        QVERIFY(std::abs(rf::facesInside(4, 1) - 0.586) < 1e-3);
        QVERIFY(std::abs(rf::facesInside(10e-6, 1e-6) - 0.7764) < 1e-3);
        QVERIFY(rf::facesInside(1000, 1) > 0.99 && rf::facesInside(1000, 1) <= 1);
        QCOMPARE(rf::facesInside(0.25, 1), 0.0);
        rf::Stack st = grounded(1, 5e-3, 0, 0.5e-3, 6e5);
        st.layers[0].variant = QStringLiteral("open");
        st.layers[2].twoSheets = true;
        rf::Conductor loop;
        loop.layer = QStringLiteral("M1");
        loop.outline = QPolygonF(QList<QPointF>{{-5250, -100}, {-5250, -5250}, {5250, -5250}, {5250, 5250}, {-5250, 5250}, {-5250, 100},
                                                {-4750, 100}, {-4750, 4750}, {4750, 4750}, {4750, -4750}, {-4750, -4750}, {-4750, -100}});
        rf::FullWavePort p = edgePort(QPointF(-5000, -100), QString(), QPointF(0, 1));
        p.terminals = true;
        rf::PortTerminal t;
        t.name = QStringLiteral("T1");
        t.at = QPointF(-5000, 100);
        t.face = true;
        t.facing = QPointF(0, -1);
        p.returns = {t};
        QList<double> nh, skin;
        for (const int across : {2, 4}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf({loop}, how, st, 1e8);
            const rf::FullWave w = rf::fullWaveOf(mesh, {loop}, st, {p}, {1e5, 1e8});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            nh << w.z.at(0).at(0).at(0).imag() / (2 * M_PI * 1e5) * 1e9;
            skin << w.z.at(1).at(0).at(0).imag() / (2 * M_PI * 1e8) * 1e9;
        }
        qWarning("A square loop of wire as its two faces: %.3f and %.3f nH at 2 and 4 across, against 24.17; at 100 MHz %.3f and %.3f",
                 nh.at(0), nh.at(1), skin.at(0), skin.at(1));
        QVERIFY2(nh.at(1) > nh.at(0) && nh.at(1) < 24.17 * 1.005 && nh.at(1) > 24.17 * 0.95,
                 qPrintable(QStringLiteral("%1 %2").arg(nh.at(0)).arg(nh.at(1))));
        // (At 100 MHz, the skin a seventh of its thickness, the loop's L at
        //  4 across a share of its L at 100 kHz that the 2D eddy solve of
        //  its section has as 0.9488 - the wire's L' 760.164 nH/m at a low
        //  frequency and 729.228 at that thickness against its skin, over
        //  the loop's 40 mm -: 0.9470 now; 0.9565 with the share faded as
        //  1/(1 + (t/2 delta)^4).)
        QVERIFY2(std::abs(skin.at(1) / nh.at(1) / 0.9488 - 1) < 0.005, qPrintable(QStringLiteral("%1 %2").arg(skin.at(1)).arg(nh.at(1))));
    }

    // An edge port's reference plane for its resistance is its face: the
    // stubs from the face to its cells' centres, their sheet's impedance, are
    // in its own (addPortStubs()). Without them it was at the centres, half an
    // end cell in at each port: a strip 200 by 20 µm of 1 µm copper over a
    // ground, ten squares, read 9.00 at 2 across, 9.80 at 10 and 9.90 at 20,
    // its loop's R exact on the same mesh; ten squares at each now. And the
    // strip of 3 µm copper solved as its two faces, each face's stub its
    // face's own impedance and its twin's through the metal: with the whole
    // sheet's on each, 9.75 and 9.90 squares at 4 and 10 across; ten now.
    // (Its reactance's plane is still at the centres: the stubs have no
    // field of their own - addPortStubs().)
    void anEdgePortsReferencePlaneIsItsFace()
    {
        const rf::Stack st = grounded(1, 100e-6, 0, 1e-6, 5.8e7);
        const rf::Conductor line = strip(0, 0, 200, 20);
        const double square = 1 / (5.8e7 * 1e-6);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 10), QString(), QPointF(-1, 0)),
                                            edgePort(QPointF(200, 10), QString(), QPointF(1, 0))};
        const auto series = [](const rf::FullWave& w) {
            const auto& z = w.z.at(0);
            return (z.at(0).at(0) * z.at(1).at(1) - z.at(0).at(1) * z.at(1).at(0)) / z.at(0).at(1);   // (-1/Y12)
        };
        for (const int across : {2, 10, 20}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf({line}, how, st, 1e6);
            const rf::FullWave w = rf::fullWaveOf(mesh, {line}, st, ports, {1e6});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            const double squares = series(w).real() / square;
            const rf::Inductance loop = rf::inductanceOf(mesh, {line}, st, QPointF(0, 10), QPointF(200, 10));
            QVERIFY2(loop.ok(), qPrintable(loop.problems.join(" | ")));
            QVERIFY2(std::abs(squares / 10 - 1) < 2e-4 && std::abs(squares * square / loop.rDc - 1) < 2e-4,
                     qPrintable(QStringLiteral("%1 across: %2 squares, the loop's %3").arg(across).arg(squares).arg(loop.rDc / square)));
        }
        rf::Stack faces = grounded(1, 100e-6, 0, 3e-6, 5.8e7);
        faces.layers.last().twoSheets = true;
        const double thick = 1 / (5.8e7 * 3e-6);
        for (const int across : {4, 10}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf({line}, how, faces, 1e6);
            const rf::FullWave w = rf::fullWaveOf(mesh, {line}, faces, ports, {1e6});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QVERIFY2(std::abs(series(w).real() / thick / 10 - 1) < 2e-4,
                     qPrintable(QStringLiteral("as its two faces, %1 across: %2 squares").arg(across).arg(series(w).real() / thick)));
        }
    }

    // A metal solved as its two faces converges as its cells narrow past
    // its skin depth: the strip 200 by 20 µm of 3 µm copper 100 µm over a
    // ground, at 10 and 30 GHz (skin depths 0.66 and 0.38 µm), against its
    // cross-section solved at each (29.21 and 50.11 squares of its direct
    // current's: rectangles graded to an eighth of a skin depth, their
    // image in the ground). Its edge run carries all its half wall's
    // current however narrow it is, and its loss was its band's of the
    // edge's strip alone (rf25_edge.h's edgeRunOf()), its wall as deep as
    // the cell was wide: 33.2 and 37.1 squares at 20 and 30 across at 10
    // GHz, still rising, and 55.9 at 30 across at 30 GHz.
    void aMetalAsItsTwoFacesConvergesPastItsSkinDepth()
    {
        rf::Stack faces = grounded(1, 100e-6, 0, 3e-6, 5.8e7);
        faces.layers.last().twoSheets = true;
        const rf::Conductor line = strip(0, 0, 200, 20);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 10), QString(), QPointF(-1, 0)),
                                            edgePort(QPointF(200, 10), QString(), QPointF(1, 0))};
        const double thick = 1 / (5.8e7 * 3e-6);
        const QList<double> fs{10e9, 30e9}, solved{29.21, 50.11};
        QList<QList<double>> squares;
        for (const int across : {20, 30}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf({line}, how, faces, fs.last());
            const rf::FullWave w = rf::fullWaveOf(mesh, {line}, faces, ports, fs);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QList<double> at;
            for (int k = 0; k < fs.size(); ++k) {
                const auto& z = w.z.at(k);
                at << ((z.at(0).at(0) * z.at(1).at(1) - z.at(0).at(1) * z.at(1).at(0)) / z.at(0).at(1)).real() / thick;   // (-1/Y12)
            }
            squares << at;
        }
        for (int k = 0; k < fs.size(); ++k) {
            const QString said = QStringLiteral("%1 GHz: %2 and %3 squares at 20 and 30 across, its section's %4")
                                     .arg(fs.at(k) / 1e9).arg(squares.at(0).at(k)).arg(squares.at(1).at(k)).arg(solved.at(k));
            QVERIFY2(std::abs(squares.at(1).at(k) / squares.at(0).at(k) - 1) < 0.015, qPrintable(said));
            for (int m = 0; m < 2; ++m) QVERIFY2(std::abs(squares.at(m).at(k) / solved.at(k) - 1) < 0.02, qPrintable(said));
        }
    }

    // At 0 Hz (DC) the full wave is solved as the metals' resistance alone,
    // each port ended by its reference: a microstrip 1000 by 20 µm of 3 µm
    // copper, as one sheet and as its two faces, is 50 squares of
    // 1/(sigma t) - S21 = 100 / (100 + R), R to 5e-9 (the runs' own part
    // in 1e9 added; coth and csch as exp(-gamma t) lost 2e-8 at the
    // nanohertz the metal is taken at) -; its series
    // resistance at 1 kHz within 1e-4 of that, so that a sweep carries on
    // from it; its Z infinite, a thru's, no current back but through the
    // other port; reciprocal and passive; its currents real.
    void aSolveAtNoughtIsTheMetalsResistance()
    {
        const double sigma = 5.8e7, t = 3e-6, want = 50 / (sigma * t);
        for (const bool two : {false, true}) {
            rf::Stack stack = grounded(4.1, 100e-6, 0, t, sigma);
            stack.layers.last().twoSheets = two;
            const rf::Conductor line = strip(0, 0, 1000, 20);
            const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 10), QString(), QPointF(-1, 0)),
                                                edgePort(QPointF(1000, 10), QString(), QPointF(1, 0))};
            rf::MeshSettings how;
            how.cellsAcross = 6;
            const rf::Mesh mesh = rf::meshOf({line}, how, stack, 1e9);
            const rf::FullWave w = rf::fullWaveOf(mesh, {line}, stack, ports, {0, 1e3});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QCOMPARE(w.frequencies, (QList<double>{0, 1e3}));
            QVERIFY2(says(w.lines, "At 0 Hz (DC) solved as the metals' resistance alone"), qPrintable(w.lines.join(" | ")));
            const auto& s = w.s.at(0);
            const double r = 100 * (1 - s[1][0].real()) / s[1][0].real();
            const auto& z = w.z.at(1);
            const Complex series = (z[0][0] * z[1][1] - z[0][1] * z[1][0]) / z[0][1];
            const QString said = QStringLiteral("%1: R %2 at 0 Hz, %3 at 1 kHz; 50/(sigma t) %4")
                                     .arg(two ? QStringLiteral("two faces") : QStringLiteral("a sheet"))
                                     .arg(r, 0, 'g', 9)
                                     .arg(series.real(), 0, 'g', 9)
                                     .arg(want, 0, 'g', 9);
            QVERIFY2(std::abs(r / want - 1) < 5e-9, qPrintable(said));
            QVERIFY2(std::abs(series.real() / r - 1) < 1e-4, qPrintable(said));
            QVERIFY2(std::abs(s[0][0] - s[1][1]) < 1e-9 && std::abs(s[0][1] - s[1][0]) < 1e-12, qPrintable(said));
            for (const auto& row : s)
                for (const Complex& v : row) QVERIFY2(std::abs(v.imag()) < 1e-15, qPrintable(said));
            for (const auto& row : w.z.at(0))
                for (const Complex& v : row) QVERIFY2(std::isinf(v.real()), qPrintable(said));
            QVERIFY2(w.gain <= 1e-9 && w.asymmetry < 1e-9, qPrintable(QStringLiteral("%1 %2").arg(w.gain).arg(w.asymmetry)));
            // (Its currents a wave's of a watt: 2 50^1/2 / (100 + R) along
            //  the line, none larger, every one real.)
            const double along = 2 * std::sqrt(50.0) / (100 + r);
            double most = 0;
            for (const Complex& i : w.currents.at(0).at(0)) {
                QVERIFY(std::abs(i.imag()) < 1e-15);
                most = std::max(most, std::abs(i));
            }
            QVERIFY2(most > 0 && most < along * (1 + 1e-9), qPrintable(QStringLiteral("%1 %2").arg(most).arg(along)));
            QVERIFY(!rf::currentDensity(w, 0, 0).isEmpty());
            // (Its Touchstone file in another reference: S renormalized, Z
            //  having none - every number finite.)
            const QString file = rf::touchstoneOf(w, 25);
            QVERIFY2(!file.isEmpty() && !file.contains(QStringLiteral("nan"), Qt::CaseInsensitive)
                         && !file.contains(QStringLiteral("inf"), Qt::CaseInsensitive),
                     qPrintable(file.left(400)));
        }
    }

    // S renormalized from one set of references to another, with no Z
    // between: what S of the same Z in the new references is, to rounding;
    // and Z of S again, the opens' terms infinite where 1 - S has no
    // inverse.
    void sIsRenormalizedWithoutZ()
    {
        const QList<QList<Complex>> z{{Complex(30, 5), Complex(12, -3), Complex(4, 1)},
                                      {Complex(12, -3), Complex(80, 20), Complex(-6, 2)},
                                      {Complex(4, 1), Complex(-6, 2), Complex(55, -10)}};
        const QList<double> from{50, 25, 75}, to{10, 50, 100};
        const QList<QList<Complex>> want = rf::scatteringOf(z, to);
        const QList<QList<Complex>> got = rf::scatteringRenormalized(rf::scatteringOf(z, from), from, to);
        const QList<QList<Complex>> back = rf::impedanceOfScattering(rf::scatteringOf(z, from), from);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) {
                QVERIFY2(std::abs(got.at(i).at(j) - want.at(i).at(j)) < 1e-12, qPrintable(QStringLiteral("S%1%2").arg(i + 1).arg(j + 1)));
                QVERIFY2(std::abs(back.at(i).at(j) - z.at(i).at(j)) < 1e-9, qPrintable(QStringLiteral("Z%1%2").arg(i + 1).arg(j + 1)));
            }
        const QList<QList<Complex>> thru = rf::impedanceOfScattering({{0, 1}, {1, 0}}, {50, 50});
        for (const auto& row : thru)
            for (const Complex& v : row) QVERIFY(std::isinf(v.real()));
    }

    // A line ended by a via to the ground has a Z at 0 Hz: its resistance,
    // real, what 1 kHz's tends to; its S of that Z.
    void aLineShortedToTheGroundHasItsResistanceAtNought()
    {
        const rf::Stack stack = withVia(grounded(4.1, 100e-6, 0, 3e-6, 5.8e7), QStringLiteral("V0"), QStringLiteral("GND"),
                                        QStringLiteral("M1"));
        const QList<rf::Conductor> parts{strip(0, 0, 1000, 20), on(QStringLiteral("V0"), 980, 0, 20, 20)};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        const rf::Mesh mesh = rf::meshOf(parts, how, stack, 1e9);
        const rf::FullWave w = rf::fullWaveOf(mesh, parts, stack, {edgePort(QPointF(0, 10), QString(), QPointF(-1, 0))}, {0, 1e3});
        QVERIFY2(w.ok(), qPrintable(why(w)));
        const Complex z0 = w.z.at(0).at(0).at(0), z1 = w.z.at(1).at(0).at(0);
        const QString said = QStringLiteral("Z %1%2j at 0 Hz, %3%4j at 1 kHz")
                                 .arg(z0.real(), 0, 'g', 9).arg(z0.imag(), 0, 'g', 3).arg(z1.real(), 0, 'g', 9).arg(z1.imag(), 0, 'g', 3);
        QVERIFY2(std::isfinite(z0.real()) && z0.imag() == 0, qPrintable(said));
        // (49 squares of the line to the via, 0.28 Ohm, and the port's own.)
        QVERIFY2(z0.real() > 0.2 && z0.real() < 0.4, qPrintable(said));
        QVERIFY2(std::abs(z1.real() / z0.real() - 1) < 1e-3, qPrintable(said));
        QVERIFY2(std::abs(w.s.at(0).at(0).at(0) - (z0 - 50.0) / (z0 + 50.0)) < 1e-12, qPrintable(said));
    }

    // Lumped elements at 0 Hz, folded in as their DC is: a series L and C
    // open, a parallel L and C a short, a parallel R itself - a line loaded
    // at its middle through each, S21 through, nought and 2/3.
    void lumpedElementsAtNoughtAreOpensShortsAndResistances()
    {
        const rf::Stack st = grounded(9.8, 100e-6);
        const QList<rf::Conductor> line{strip(0, 0, 1000, 100)};
        const rf::FullWavePort p1 = edgePort(QPointF(0, 50), QStringLiteral("M1"), QPointF(-1, 0));
        const rf::FullWavePort p2 = edgePort(QPointF(1000, 50), QStringLiteral("M1"), QPointF(1, 0));
        const auto element = [](double r, double l, double c, bool parallel) {
            rf::FullWavePort p = internalPort(QPointF(500, 50), QStringLiteral("M1"));
            p.name = QStringLiteral("E1");
            p.size = QSizeF(20, 100);
            p.lumped.on = true;
            p.lumped.r = r;
            p.lumped.l = l;
            p.lumped.c = c;
            p.lumped.parallel = parallel;
            return p;
        };
        const rf::Mesh mesh = meshed(line, 4, 50e-6);
        const struct {
            rf::FullWavePort e;
            double s21, within;
        } cases[] = {{element(0, 2e-9, 1e-12, false), 1, 1e-6},
                     {element(0, 2e-9, 1e-12, true), 0, 1e-3},
                     {element(50, 0, 0, true), 2.0 / 3, 1e-3},
                     {element(0, 0, 1e-12, true), 1, 1e-6},
                     {element(50, 0, 0, false), 2.0 / 3, 1e-3}};
        for (const auto& [e, s21, within] : cases) {
            const rf::FullWave w = rf::fullWaveOf(mesh, line, st, {p1, p2, e}, {0, 1e8});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QCOMPARE(w.portNames.size(), 2);
            const double got = std::abs(w.s.at(0).at(1).at(0));
            QVERIFY2(std::abs(got - s21) < within,
                     qPrintable(QStringLiteral("R %1, L %2, C %3%4: |S21| %5 at 0 Hz, want %6")
                                    .arg(e.lumped.r).arg(e.lumped.l).arg(e.lumped.c)
                                    .arg(e.lumped.parallel ? QStringLiteral(" in parallel") : QString())
                                    .arg(got, 0, 'g', 9).arg(s21)));
            QVERIFY(w.gain < 1e-9);
            for (const auto& row : w.s.at(0))
                for (const Complex& v : row) QVERIFY(std::isfinite(std::abs(v)));
        }
        // The currents with the element's share: a 25 Ohm shunt, G = -1/3 in
        // its port's reference; a wave into P1 sends a = G S31 / (1 - G
        // S33) back into it, and the runs carry P1's own and a times its.
        rf::FullWavePort plain = element(25, 0, 0, true);
        plain.lumped.on = false;
        const rf::FullWave raw = rf::fullWaveOf(mesh, line, st, {p1, p2, plain}, {0});
        const rf::FullWave folded = rf::fullWaveOf(mesh, line, st, {p1, p2, element(25, 0, 0, true)}, {0});
        QVERIFY2(raw.ok() && folded.ok(), qPrintable(why(raw) + why(folded)));
        const double r3 = raw.references.at(2), g = (25 - r3) / (25 + r3);
        const auto& sr = raw.s.at(0);
        const Complex a = g * sr[2][0] / (1.0 - g * sr[2][2]);
        QVERIFY2(std::abs(folded.s.at(0).at(1).at(0) - (sr[1][0] + sr[1][2] * a)) < 1e-12, "S21 folded");
        double worst = 0, scale = 0;
        for (int q = 0; q < folded.currents.at(0).at(0).size(); ++q) {
            const Complex want = raw.currents.at(0).at(0).at(q) + a * raw.currents.at(0).at(2).at(q);
            worst = std::max(worst, std::abs(folded.currents.at(0).at(0).at(q) - want));
            scale = std::max(scale, std::abs(want));
        }
        QVERIFY2(scale > 0 && worst < 1e-9 * scale, qPrintable(QStringLiteral("%1 of %2").arg(worst).arg(scale)));
        QVERIFY2(std::abs(a) > 0.01, qPrintable(QString::number(std::abs(a))));
    }

    // At 0 Hz a port with a metal path back - a strip to a via to the ground
    // - has its Z beside ports without one, a thru's, whose terms are
    // infinite: its own the strip's alone, to 1e-9; and a conductor that
    // reaches neither the ground nor a port, a strip beside the line, is
    // tied to the ground where nothing flows, the line's S as without it.
    void aPortWithAPathBackHasItsZAtNoughtBesideOpens()
    {
        const rf::Stack stack = withVia(grounded(4.1, 100e-6, 0, 3e-6, 5.8e7), QStringLiteral("V0"), QStringLiteral("GND"),
                                        QStringLiteral("M1"));
        const QList<rf::Conductor> shorted{strip(0, 300, 500, 20), on(QStringLiteral("V0"), 480, 300, 20, 20)};
        const QList<rf::Conductor> both = QList<rf::Conductor>{strip(0, 0, 1000, 20)} + shorted;
        const rf::FullWavePort p1 = edgePort(QPointF(0, 10), QString(), QPointF(-1, 0)),
                               p2 = edgePort(QPointF(1000, 10), QString(), QPointF(1, 0)),
                               p3 = edgePort(QPointF(0, 310), QString(), QPointF(-1, 0));
        rf::MeshSettings how;
        how.cellsAcross = 4;
        const rf::FullWave w = rf::fullWaveOf(rf::meshOf(both, how, stack, 1e9), both, stack, {p1, p2, p3}, {0});
        const rf::FullWave alone = rf::fullWaveOf(rf::meshOf(shorted, how, stack, 1e9), shorted, stack, {p3}, {0});
        QVERIFY2(w.ok() && alone.ok(), qPrintable(why(w) + why(alone)));
        const auto& z = w.z.at(0);
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) QVERIFY2(std::isinf(z[i][j].real()), qPrintable(QStringLiteral("Z%1%2").arg(i + 1).arg(j + 1)));
        const Complex own = alone.z.at(0).at(0).at(0);
        QVERIFY2(std::isfinite(z[2][2].real()) && std::abs(z[2][2] - own) < 1e-9 * std::abs(own),
                 qPrintable(QStringLiteral("Z33 %1, alone %2").arg(z[2][2].real(), 0, 'g', 12).arg(own.real(), 0, 'g', 12)));
        // A floating strip beside the line.
        const QList<rf::Conductor> line{strip(0, 0, 1000, 20)}, beside{strip(0, 0, 1000, 20), strip(0, 200, 1000, 20)};
        const rf::Stack plain = grounded(4.1, 100e-6, 0, 3e-6, 5.8e7);
        const rf::FullWave lone = rf::fullWaveOf(rf::meshOf(line, how, plain, 1e9), line, plain, {p1, p2}, {0});
        const rf::FullWave floating = rf::fullWaveOf(rf::meshOf(beside, how, plain, 1e9), beside, plain, {p1, p2}, {0});
        QVERIFY2(lone.ok() && floating.ok(), qPrintable(why(lone) + why(floating)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                QVERIFY2(std::abs(floating.s.at(0).at(i).at(j) - lone.s.at(0).at(i).at(j)) < 1e-9,
                         qPrintable(QStringLiteral("S%1%2 %3 beside a floating strip, %4 alone").arg(i + 1).arg(j + 1)
                                        .arg(std::abs(floating.s.at(0).at(i).at(j)), 0, 'g', 12).arg(std::abs(lone.s.at(0).at(i).at(j)), 0, 'g', 12)));
    }

    // A sweep of 0 Hz alone is solved as the metals' resistance whatever the
    // mesh's size: past the dense limit it is neither refused nor
    // compressed; a symmetric half, on a magnetic wall, solves to the
    // whole's S; and held compressed, a sweep's 0 Hz is the dense one's.
    void aSolveAtNoughtAloneIsTakenAtAnySize()
    {
        const auto automatic = qScopeGuard([] { rf::setDenseLimit(0); });
        const rf::Stack stack = grounded(4.1, 100e-6, 0, 3e-6, 5.8e7);
        const QList<rf::Conductor> whole{strip(0, -10, 2000, 20)}, half{strip(0, 0, 2000, 10)};
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 0), QString(), QPointF(-1, 0)),
                                            edgePort(QPointF(2000, 0), QString(), QPointF(1, 0))};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        const rf::Mesh a = rf::meshOf(whole, how, stack, 1e9);
        how.symmetryAxis = 2;
        how.symmetryAt = 0;
        const rf::Mesh b = rf::meshOf(half, how, stack, 1e9);
        const rf::FullWave dense = rf::fullWaveOf(a, whole, stack, ports, {0, 1e9});
        QVERIFY2(dense.ok(), qPrintable(why(dense)));
        rf::setDenseLimit(50);
        const rf::FullWave alone = rf::fullWaveOf(a, whole, stack, ports, {0});
        QVERIFY2(alone.ok(), qPrintable(why(alone)));
        QVERIFY2(!alone.compressed, qPrintable(alone.lines.join(" | ")));
        rf::FullWaveControl compress;
        compress.matrix = rf::FullWaveControl::Matrix::Compressed;
        const rf::FullWave held = rf::fullWaveOf(a, whole, stack, ports, {0, 1e9}, 1e-6, &compress);
        rf::setDenseLimit(0);
        QVERIFY2(held.ok() && held.compressed, qPrintable(why(held)));
        rf::FullWaveControl wall;
        wall.symmetry.axis = 2;
        wall.symmetry.at = 0;
        wall.symmetry.magnetic = true;
        const rf::FullWave halved = rf::fullWaveOf(b, half, stack, ports, {0}, 1e-6, &wall);
        QVERIFY2(halved.ok(), qPrintable(why(halved)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                const Complex want = dense.s.at(0).at(i).at(j);
                QVERIFY2(std::abs(alone.s.at(0).at(i).at(j) - want) < 1e-12, qPrintable(QStringLiteral("S%1%2 alone").arg(i + 1).arg(j + 1)));
                QVERIFY2(std::abs(held.s.at(0).at(i).at(j) - want) < 1e-12, qPrintable(QStringLiteral("S%1%2 held compressed").arg(i + 1).arg(j + 1)));
                QVERIFY2(std::abs(halved.s.at(0).at(i).at(j) - want) < 1e-9,
                         qPrintable(QStringLiteral("S%1%2 of the half %3, of the whole %4")
                                        .arg(i + 1).arg(j + 1).arg(std::abs(halved.s.at(0).at(i).at(j)), 0, 'g', 12).arg(std::abs(want), 0, 'g', 12)));
            }
    }

    // A frequency below nought is refused, nought is not.
    void aFrequencyBelowNoughtIsRefused()
    {
        const rf::Stack stack = grounded(4.1, 100e-6);
        const QList<rf::Conductor> line{strip(0, 0, 500, 20)};
        const rf::Mesh mesh = meshed(line, 2, 100e-6);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 10), QString(), QPointF(-1, 0))};
        const rf::FullWave below = rf::fullWaveOf(mesh, line, stack, ports, {-1, 1e9});
        QVERIFY(!below.ok());
        QVERIFY2(below.problems.join(' ').contains(QStringLiteral("nought or above")), qPrintable(why(below)));
        QVERIFY2(rf::fullWaveOf(mesh, line, stack, ports, {0}).ok(), "0 Hz alone");
    }

    // A metal solved as its two faces, fed from below, rises with frequency
    // as its cross-section does: what an internal port drives into its
    // bottom face reaches the top through the walls, which were bars a tenth
    // of their cells deep - half an ohm each at direct current - where the
    // side face's surface impedance is nothing while the metal is thin
    // beside its skin depth. A strip 500 by 10 µm of 3 µm metal on 10 µm,
    // an internal port up from the ground at each end, read R 0.67, 1.09
    // and 1.79 % higher at 0.2 GHz than at 10 MHz at 4, 10 and 20 across,
    // and its L at 10 MHz 0.221, 0.241 and 0.263 nH; its section solved
    // (rectangles graded to an eighth of a skin depth, their image in the
    // ground) rises 0.15 %. Now within 0.3 % of that at each, its R at 10
    // MHz the same at each to 0.1 % and its L to 2 %.
    void aMetalFedFromBelowRisesAsItsSection()
    {
        rf::Stack faces = grounded(4.1, 10e-6, 0, 3e-6, 3.03e7);
        faces.layers.last().twoSheets = true;
        const rf::Conductor line = strip(0, 0, 500, 10);
        QList<rf::FullWavePort> ports{internalPort(QPointF(2, 5), QStringLiteral("M1")), internalPort(QPointF(498, 5), QStringLiteral("M1"))};
        for (rf::FullWavePort& p : ports) p.size = QSizeF(4, 10);
        const QList<double> fs{10e6, 200e6};
        QList<double> low, lows;
        QStringList said;
        for (const int across : {4, 10, 20}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf({line}, how, faces, fs.last());
            const rf::FullWave w = rf::fullWaveOf(mesh, {line}, faces, ports, fs);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QList<std::complex<double>> series;   // (-1/Y12)
            for (int k = 0; k < fs.size(); ++k) {
                const auto& z = w.z.at(k);
                series << (z.at(0).at(0) * z.at(1).at(1) - z.at(0).at(1) * z.at(1).at(0)) / z.at(0).at(1);
            }
            const double rise = series.at(1).real() / series.at(0).real() - 1;
            low << series.at(0).real();
            lows << series.at(0).imag() / (2 * M_PI * fs.first());
            said << QStringLiteral("%1 across: R %2 Ohm at 10 MHz, %3 % higher at 0.2 GHz, L %4 nH at 10 MHz")
                        .arg(across).arg(series.at(0).real(), 0, 'f', 5).arg(100 * rise, 0, 'f', 2).arg(lows.last() * 1e9, 0, 'f', 4);
            QVERIFY2(std::abs(rise - 0.0015) < 0.003, qPrintable(said.join(QStringLiteral("; "))));
        }
        for (int m = 1; m < low.size(); ++m) {
            QVERIFY2(std::abs(low.at(m) / low.first() - 1) < 0.001, qPrintable(said.join(QStringLiteral("; "))));
            QVERIFY2(std::abs(lows.at(m) / lows.first() - 1) < 0.02, qPrintable(said.join(QStringLiteral("; "))));
        }
    }

    // With the charges eliminated, Z's terms come out up to some four
    // epsilons of the largest charges' term off, in Ohm: a loop whose
    // resistance far outweighs its reactance has that reactance in its
    // rounding at a low frequency, and is said to - its L from Im Z may read
    // wrong by its whole value (a meander of 34.9 Ohm and 9.23 nH read 4.1
    // to 10.9 nH at 10 kHz from one solve to the next, nothing said: the
    // review's P67). A strip 300 by 10 µm of 1 µm copper in free space, one
    // port returning through a terminal at its far end, 0.51 Ohm and some
    // 0.27 nH: the charges eliminated, said at 1 kHz and 100 kHz, not at 1
    // MHz, where its L is as with them unknowns of their own; and with them
    // unknowns of their own (the dense solve's own choice there), not said
    // at 1 kHz. Compressed, the charges unknowns of their own falling short
    // and eliminated - the meander's way -, said alike. And of 35 µm copper,
    // its whole Z under ten of its floors at 1 kHz, said: no term clear of
    // them was no frequency at all.
    void aReactanceInTheChargesRoundingIsSaid()
    {
        rf::Stack st = grounded(1, 10e-3, 0, 1e-6, 5.8e7);
        st.layers[0].variant = QStringLiteral("open");
        const rf::Conductor line = strip(0, -5, 300, 10);
        rf::FullWavePort p = edgePort(QPointF(0, 0), QString(), QPointF(-1, 0));
        p.terminals = true;
        rf::PortTerminal t;
        t.name = QStringLiteral("T1");
        t.at = QPointF(300, 0);
        t.face = true;
        t.facing = QPointF(1, 0);
        p.returns = {t};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        const rf::Mesh mesh = rf::meshOf({line}, how, st, 1e6);
        const auto said = [](const rf::FullWave& w) { return w.warnings.join(' ').contains(QStringLiteral("where the solve's rounding leaves it")); };
        const rf::FullWave kept = rf::fullWaveOf(mesh, {line}, st, {p}, {1e3, 1e6});
        QVERIFY2(kept.ok() && !said(kept), qPrintable(why(kept)));
        const double l = kept.z.at(1).at(0).at(0).imag() / (2 * M_PI * 1e6);
        QVERIFY2(std::abs(kept.z.at(0).at(0).at(0).imag() / (2 * M_PI * 1e3) / l - 1) < 1e-3, qPrintable(why(kept)));
        rf::FullWaveControl control;
        control.augmentedFrom = 1e300;
        const rf::FullWave eliminated = rf::fullWaveOf(mesh, {line}, st, {p}, {1e3, 1e5, 1e6}, 1e-6, &control);
        QVERIFY2(eliminated.ok() && said(eliminated), qPrintable(why(eliminated)));
        const QString w = eliminated.warnings.join(' ');
        // (At 100 kHz its reactance some six of its floors, under
        //  kReactanceDigits of them; at 1 kHz under one.)
        QVERIFY2(w.contains(QStringLiteral("At 1e+05 Hz and 1 frequency(ies) below a term")) && w.contains(QStringLiteral("the loop inductance")),
                 qPrintable(w));
        // (Above some 5.6e5 Hz: where its 1.7e-3 Ohm at 1 MHz, as the
        //  frequency, is kReactanceDigits times its floor there, as one
        //  over it.)
        QVERIFY2(w.contains(QStringLiteral("above some 5.6e+05 Hz")), qPrintable(w));
        QVERIFY2(std::abs(eliminated.z.at(2).at(0).at(0).imag() / (2 * M_PI * 1e6) / l - 1) < 5e-3, qPrintable(why(eliminated)));
        // Compressed, the charges as unknowns of their own falling short (in
        // two iterations) and eliminated: as the meander was solved.
        rf::FullWaveControl shortOf;
        shortOf.matrix = rf::FullWaveControl::Matrix::Compressed;
        shortOf.augmentedMost = 2;
        const rf::FullWave compressed = rf::fullWaveOf(mesh, {line}, st, {p}, {1e3, 1e6}, 1e-6, &shortOf);
        QVERIFY2(compressed.ok() && said(compressed) && compressed.warnings.join(' ').contains(QStringLiteral("At 1000 Hz a term")),
                 qPrintable(why(compressed)));
        // And a strip of 35 µm copper, its 0.015 Ohm itself under ten of its
        // floors at 1 kHz: no term of Z clear of them, said alike.
        const rf::Stack thick = grounded(1, 10e-3, 0, 35e-6, 5.8e7);
        rf::Stack open = thick;
        open.layers[0].variant = QStringLiteral("open");
        const rf::Mesh thickMesh = rf::meshOf({line}, how, open, 1e6);
        const rf::FullWave whole = rf::fullWaveOf(thickMesh, {line}, open, {p}, {1e3}, 1e-6, &control);
        QVERIFY2(whole.ok() && said(whole), qPrintable(why(whole) + whole.warnings.join(' ')));
        const rf::FullWave high = rf::fullWaveOf(mesh, {line}, st, {p}, {1e6}, 1e-6, &control);
        QVERIFY2(high.ok() && !said(high), qPrintable(why(high)));
    }

    // A thick loop's L falls as its frequency rises, as every conductor's
    // does - its current redistributing toward less magnetic energy -, as
    // its two faces too: the square
    // copper loop, 0.5 by 0.5 mm, read 23.44 nH at 1 kHz and 24.37 at 74
    // kHz on 4 cells across, 25.43 at 100 kHz on 10, the section's own
    // inside, held at its share of the slab's at a low frequency, faded
    // out faster than the slab's own fell. Each L now no more than the
    // one before it, and its fall from 1 kHz the 2D eddy solve's of the
    // wire's section over the loop's 40 mm within 0.6 nH, 0.47 at most
    // (the wire 5 mm over a perfect ground, its image the return).
    void aThickLoopsInductanceFallsWithFrequency()
    {
        rf::Stack st = grounded(1, 5e-3, 0, 0.5e-3, 6e7);
        st.layers[0].variant = QStringLiteral("open");
        st.layers[2].twoSheets = true;
        rf::Conductor loop;
        loop.layer = QStringLiteral("M1");
        loop.outline = QPolygonF(QList<QPointF>{{-5250, -100}, {-5250, -5250}, {5250, -5250}, {5250, 5250}, {-5250, 5250}, {-5250, 100},
                                                {-4750, 100}, {-4750, 4750}, {4750, 4750}, {4750, -4750}, {-4750, -4750}, {-4750, -100}});
        rf::FullWavePort p = edgePort(QPointF(-5000, -100), QString(), QPointF(0, 1));
        p.terminals = true;
        rf::PortTerminal t;
        t.name = QStringLiteral("T1");
        t.at = QPointF(-5000, 100);
        t.face = true;
        t.facing = QPointF(0, -1);
        p.returns = {t};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        const rf::Mesh mesh = rf::meshOf({loop}, how, st, 1e8);
        // (t/delta 0.24 to 77; the wire's L' by the eddy solve, nH/m.)
        const QList<double> fs{1e3, 1e4, 3.8e4, 7.4e4, 1e5, 1.41e5, 2.71e5, 5.21e5, 1e6, 1e7, 1e8};
        const QList<double> wire{760.1636, 760.1410, 759.8375, 758.9626, 758.0387, 756.2039, 749.1613, 738.4818, 729.2277, 712.4585, 707.0195};
        const rf::FullWave w = rf::fullWaveOf(mesh, {loop}, st, {p}, fs);
        QVERIFY2(w.ok(), qPrintable(why(w)));
        QList<double> nh;
        QStringList said;
        for (int k = 0; k < fs.size(); ++k) {
            nh << w.z.at(k).at(0).at(0).imag() / (2 * M_PI * fs.at(k)) * 1e9;
            said << QStringLiteral("%1 kHz %2 nH (eddy %3)").arg(fs.at(k) / 1e3).arg(nh.last(), 0, 'f', 3).arg(nh.first() + 0.04 * (wire.at(k) - wire.first()), 0, 'f', 3);
        }
        qInfo("%s", qPrintable(said.join(QStringLiteral("; "))));
        for (int k = 1; k < fs.size(); ++k) {
            QVERIFY2(nh.at(k) <= nh.at(k - 1) * (1 + 1e-5), qPrintable(said.join(QStringLiteral("; "))));
            QVERIFY2(std::abs(nh.at(k) - nh.first() - 0.04 * (wire.at(k) - wire.first())) < 0.6, qPrintable(said.join(QStringLiteral("; "))));
        }
    }

    // At a low frequency the dense solve keeps the cells' charges as unknowns
    // of their own
    // (the breakdown, of which only the hint had been mended). The square
    // copper loop as its two faces at 1 kHz is the 6e5 S/m one's at 100 kHz -
    // the same thickness against the skin, the field quasi-static at both -:
    // it read 25.95 and 21.40 nH at 2 and 4 across, the currents lost in the
    // charges' rounding, where 22.80 and 23.43 are its own.
    void aLoopAtAKilohertzIsTheLoopAtAHundred()
    {
        // (Its loops' dense solves, the loop inductance's and the switch's:
        //  the suite near its limit under the sanitizers; CI's macOS job runs
        //  it in Release, 0.9 s.)
        if (slowBuild()) QSKIP("its dense solves, augmented and both ways: the suite near its time limit under the sanitizers");
        rf::Stack st = grounded(1, 5e-3, 0, 0.5e-3, 6e7);
        st.layers[0].variant = QStringLiteral("open");
        st.layers[2].twoSheets = true;
        rf::Conductor loop;
        loop.layer = QStringLiteral("M1");
        loop.outline = QPolygonF(QList<QPointF>{{-5250, -100}, {-5250, -5250}, {5250, -5250}, {5250, 5250}, {-5250, 5250}, {-5250, 100},
                                                {-4750, 100}, {-4750, 4750}, {4750, 4750}, {4750, -4750}, {-4750, -4750}, {-4750, -100}});
        rf::FullWavePort p = edgePort(QPointF(-5000, -100), QString(), QPointF(0, 1));
        p.terminals = true;
        rf::PortTerminal t;
        t.name = QStringLiteral("T1");
        t.at = QPointF(-5000, 100);
        t.face = true;
        t.facing = QPointF(0, -1);
        p.returns = {t};
        // (At 1 kHz 22.805 and 23.443 nH, at 10 Hz 22.804 and 23.442: the
        //  100 kHz values' own within 0.05 %, down to where the eliminated
        //  system had nothing left - 23.37 and 22.71 at 1 and 10 kHz on 2
        //  across. Passive and reciprocal there.)
        for (const auto& [across, own] : {std::pair(2, 22.802), std::pair(4, 23.431)}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf({loop}, how, st, 1e8);
            const rf::FullWave w = rf::fullWaveOf(mesh, {loop}, st, {p}, {10.0, 1e3});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QVERIFY2(says(w.lines, "solved with the cells' charges as unknowns of their own"), qPrintable(w.lines.join(" | ")));
            QVERIFY2(!says(w.warnings, "past its low-frequency limit"), qPrintable(w.warnings.join(" | ")));
            QVERIFY2(w.gain <= 1e-9 && w.asymmetry < 1e-9, qPrintable(QStringLiteral("%1 %2").arg(w.gain).arg(w.asymmetry)));
            for (int k = 0; k < 2; ++k) {
                const double nh = w.z.at(k).at(0).at(0).imag() / (2 * M_PI * w.frequencies.at(k)) * 1e9;
                QVERIFY2(w.z.at(k).at(0).at(0).real() > 0, "a resistance below nought");
                QVERIFY2(std::abs(nh / own - 1) < 0.002,
                         qPrintable(QStringLiteral("%1 across at %2 Hz: %3 nH against %4").arg(across).arg(w.frequencies.at(k)).arg(nh).arg(own)));
            }
            // (The loop inductance's L at direct current, its runs bars - 24.13
            //  nH, the filament sum's 24.17 within 0.2 % -: the faces' coming in
            //  from below as the cells get finer, 5.5 and 2.9 % under it.)
            if (across == 4) {
                const rf::Inductance dc = rf::inductanceOf(mesh, {loop}, st, QPointF(-5000, -100), QPointF(-5000, 100), 1e-6, 1e4);
                QVERIFY2(dc.ok(), qPrintable(dc.problems.join(" | ")));
                const double nh = w.z.at(0).at(0).at(0).imag() / (2 * M_PI * 10.0) * 1e9;
                QVERIFY2(nh < dc.lDc * 1e9 && nh > 0.96 * dc.lDc * 1e9, qPrintable(QStringLiteral("%1 nH against %2 at DC").arg(nh).arg(dc.lDc * 1e9)));
            }
        }
        // (Both ways where the charges' term is 3.6e9 times the currents',
        //  inside the switch, at 10 MHz: the same to a part in a million, so a
        //  sweep that crosses it does not jump.)
        {
            rf::MeshSettings how;
            how.cellsAcross = 2;
            const rf::Mesh mesh = rf::meshOf({loop}, how, st, 1e8);
            QList<Complex> z;
            for (const double from : {1e-300, 1e300}) {
                rf::FullWaveControl control;
                control.augmentedFrom = from;
                const rf::FullWave w = rf::fullWaveOf(mesh, {loop}, st, {p}, {1e7}, 1e-6, &control);
                QVERIFY2(w.ok(), qPrintable(why(w)));
                z << w.z.at(0).at(0).at(0);
            }
            QVERIFY2(std::abs(z.at(0) - z.at(1)) < 1e-6 * std::abs(z.at(1)),
                     qPrintable(QStringLiteral("%1 %2 against %3 %4").arg(z.at(0).real()).arg(z.at(0).imag()).arg(z.at(1).real()).arg(z.at(1).imag())));
            // (Compressed, at 1 kHz and at 10 Hz: the charges unknowns of
            //  their own there too, the loop its own - where it was said
            //  past its limit and pointed to the loop inductance; and both
            //  ways at 10 MHz, as dense.)
            rf::FullWaveControl squeezed;
            squeezed.matrix = rf::FullWaveControl::Matrix::Compressed;
            const rf::FullWave w = rf::fullWaveOf(mesh, {loop}, st, {p}, {10.0, 1e3}, 1e-6, &squeezed);
            QVERIFY2(w.ok() && says(w.lines, "The system held compressed"), qPrintable(why(w) + w.lines.join(" | ")));
            QVERIFY2(says(w.lines, "solved with the cells' charges as unknowns of their own"), qPrintable(w.lines.join(" | ")));
            QVERIFY2(!says(w.warnings, "past its low-frequency limit") && !says(w.warnings, "GMRES"), qPrintable(w.warnings.join(" | ")));
            for (int k = 0; k < 2; ++k) {
                const double nh = w.z.at(k).at(0).at(0).imag() / (2 * M_PI * w.frequencies.at(k)) * 1e9;
                QVERIFY2(w.z.at(k).at(0).at(0).real() > 0 && std::abs(nh / 22.802 - 1) < 0.002,
                         qPrintable(QStringLiteral("compressed at %1 Hz: %2 nH, %3 ohm").arg(w.frequencies.at(k)).arg(nh).arg(w.z.at(k).at(0).at(0).real())));
            }
            qWarning().noquote() << w.lines.filter(QStringLiteral("GMRES")).join(' ');
            z.clear();
            for (const double from : {1e-300, 1e300}) {
                rf::FullWaveControl control = squeezed;
                control.augmentedFrom = from;
                const rf::FullWave both = rf::fullWaveOf(mesh, {loop}, st, {p}, {1e7}, 1e-6, &control);
                QVERIFY2(both.ok(), qPrintable(why(both)));
                z << both.z.at(0).at(0).at(0);
            }
            QVERIFY2(std::abs(z.at(0) - z.at(1)) < 1e-6 * std::abs(z.at(1)),
                     qPrintable(QStringLiteral("compressed %1 %2 against %3 %4").arg(z.at(0).real()).arg(z.at(0).imag()).arg(z.at(1).real()).arg(z.at(1).imag())));
        }
    }

    // One model for the loop inductance and the full wave (the production):
    // a loop's one port that returns
    // through a terminal at its other end - as the full wave takes a loop -
    // makes the loop's two ends, the port's and the terminal's, on the
    // terminal's metal; where it named none, one port is no loop, as before.
    void aPortReturningThroughATerminalMakesTheLoop()
    {
        rf::Model m = rf::Model::blank();
        rf::Node* ports = nullptr;
        for (rf::Node& n : m.root.children)
            if (n.type == QStringLiteral("rf_ports")) ports = &n;
        QVERIFY(ports != nullptr);
        ports->children.clear();
        rf::Node p1 = m.make(QStringLiteral("rf_edge_port"));
        p1.label = QStringLiteral("P1");
        p1.props.insert(QStringLiteral("conductor"), QStringLiteral("M1"));
        p1.props.insert(QStringLiteral("x"), QStringLiteral("10[um]"));
        p1.props.insert(QStringLiteral("return"), QStringLiteral("terminals"));
        p1.props.insert(QStringLiteral("returns"), QStringLiteral("T1"));
        rf::Node t1 = m.make(QStringLiteral("rf_terminal"));
        t1.label = QStringLiteral("T1");
        t1.props.insert(QStringLiteral("metal"), QStringLiteral("M1"));
        t1.props.insert(QStringLiteral("x"), QStringLiteral("90[um]"));
        t1.props.insert(QStringLiteral("y"), QStringLiteral("5[um]"));
        ports->children.push_back(p1);
        ports->children.push_back(t1);
        rf::Processed processed;
        processed.conductors << strip(0, 0, 100, 10);
        rf::SolveRequest quasi;
        quasi.solver = QStringLiteral("quasi_static");
        rf::SolveJob job;
        rf::setUpSolve(job, m, processed, rf::Mesh(), quasi, QString());
        QVERIFY(job.loop);
        QCOMPARE(job.in, QPointF(10, 0));
        QCOMPARE(job.out, QPointF(90, 5));
        QCOMPARE(job.outLayer, QStringLiteral("M1"));
        QVERIFY2(job.portsSaid.contains(QStringLiteral("returning through T1")), qPrintable(job.portsSaid));
        // (Its returns naming no terminal: no loop.)
        ports->children.front().props.insert(QStringLiteral("returns"), QStringLiteral("T9"));
        rf::SolveJob none;
        rf::setUpSolve(none, m, processed, rf::Mesh(), quasi, QString());
        QVERIFY(!none.loop);
        QVERIFY2(none.portsSaid.contains(QStringLiteral("One port")), qPrintable(none.portsSaid));
    }

    // Two internal ports up from the ground to one metal - a bond wire's
    // pads, each fed from below - end the loop on that metal. Taken for two
    // ports from that metal's plate, each end was put on the ground, no
    // layer, and the loop went in at whatever cell was nearest: the wire's
    // own run over its pad, its legs up from the pads out of its R.
    void internalPortsUpFromTheGroundEndTheLoopOnTheirMetal()
    {
        rf::Model m = rf::Model::blank();
        rf::Node* ports = nullptr;
        for (rf::Node& n : m.root.children)
            if (n.type == QStringLiteral("rf_ports")) ports = &n;
        QVERIFY(ports != nullptr);
        ports->children.clear();
        for (const char* name : {"P1", "P2"}) {
            rf::Node p = m.make(QStringLiteral("rf_internal_port"));
            p.label = QString::fromLatin1(name);
            p.props.insert(QStringLiteral("from"), QStringLiteral("ground"));
            p.props.insert(QStringLiteral("to"), QStringLiteral("M1"));
            p.props.insert(QStringLiteral("x"), QString::fromLatin1(name) == QLatin1String("P1") ? QStringLiteral("0") : QStringLiteral("90[um]"));
            p.props.insert(QStringLiteral("y"), QStringLiteral("5[um]"));
            ports->children.push_back(p);
        }
        rf::Processed processed;
        processed.conductors << strip(-10, 0, 110, 10);
        rf::SolveRequest quasi;
        quasi.solver = QStringLiteral("quasi_static");
        rf::SolveJob job;
        rf::setUpSolve(job, m, processed, rf::Mesh(), quasi, QString());
        QVERIFY(job.loop);
        QCOMPARE(job.inLayer, QStringLiteral("M1"));
        QCOMPARE(job.outLayer, QStringLiteral("M1"));
        // (Beside an edge port on that metal, alike.)
        rf::Node edge = m.make(QStringLiteral("rf_edge_port"));
        edge.label = QStringLiteral("P2");
        edge.props.insert(QStringLiteral("conductor"), QStringLiteral("M1"));
        edge.props.insert(QStringLiteral("x"), QStringLiteral("100[um]"));
        edge.props.insert(QStringLiteral("y"), QStringLiteral("5[um]"));
        ports->children.back() = edge;
        rf::SolveJob beside;
        rf::setUpSolve(beside, m, processed, rf::Mesh(), quasi, QString());
        QVERIFY(beside.loop);
        QCOMPARE(beside.inLayer, QStringLiteral("M1"));
        QCOMPARE(beside.outLayer, QStringLiteral("M1"));
        // (A port between two metals neither of which the other port
        //  reaches - M1 to M2, beside one up from the ground to M3 -: its
        //  end on the metal it goes to, M2.)
        for (const char* name : {"M2", "M3"}) {
            QVERIFY(m.add(m.stackNode().tag, m.make(QStringLiteral("rf_dielectric"))) != nullptr);
            rf::Node metal = m.make(QStringLiteral("rf_metal"));
            metal.label = QString::fromLatin1(name);
            QVERIFY(m.add(m.stackNode().tag, metal) != nullptr);
        }
        rf::Node across = m.make(QStringLiteral("rf_internal_port"));
        across.label = QStringLiteral("P1");
        across.props.insert(QStringLiteral("from"), QStringLiteral("M1"));
        across.props.insert(QStringLiteral("to"), QStringLiteral("M2"));
        across.props.insert(QStringLiteral("x"), QStringLiteral("0"));
        across.props.insert(QStringLiteral("y"), QStringLiteral("5[um]"));
        rf::Node up = m.make(QStringLiteral("rf_internal_port"));
        up.label = QStringLiteral("P2");
        up.props.insert(QStringLiteral("from"), QStringLiteral("ground"));
        up.props.insert(QStringLiteral("to"), QStringLiteral("M3"));
        up.props.insert(QStringLiteral("x"), QStringLiteral("90[um]"));
        up.props.insert(QStringLiteral("y"), QStringLiteral("5[um]"));
        ports->children.clear();
        ports->children.push_back(across);
        ports->children.push_back(up);
        QStringList metals;
        for (const rf::Layer& l : m.stack().layers)
            if (l.kind == rf::Layer::Metal) metals << l.name;
        QCOMPARE(metals, (QStringList{QStringLiteral("M1"), QStringLiteral("M2"), QStringLiteral("M3")}));
        rf::SolveJob apart;
        rf::setUpSolve(apart, m, processed, rf::Mesh(), quasi, QString());
        QCOMPARE(apart.inLayer, QStringLiteral("M2"));
        QCOMPARE(apart.outLayer, QStringLiteral("M3"));
    }

    // The study's Adaptive read as the model reads a flag: a file written
    // by a script gives it as a text, and "true" was no JSON true - the
    // sweep solved whole, nothing said.
    void theStudysAdaptiveIsReadAsAFlag()
    {
        rf::Model m = rf::Model::blank();
        rf::Node* ports = nullptr;
        rf::Node* study = nullptr;
        for (rf::Node& n : m.root.children) {
            if (n.type == QStringLiteral("rf_ports")) ports = &n;
            if (n.type == QStringLiteral("rf_study")) study = &n;
        }
        QVERIFY(ports != nullptr && study != nullptr);
        ports->children.clear();
        rf::Node edge = m.make(QStringLiteral("rf_edge_port"));
        edge.label = QStringLiteral("P1");
        edge.props.insert(QStringLiteral("conductor"), QStringLiteral("M1"));
        edge.props.insert(QStringLiteral("x"), QStringLiteral("-10[um]"));
        edge.props.insert(QStringLiteral("y"), QStringLiteral("5[um]"));
        ports->children.push_back(edge);
        study->props.insert(QStringLiteral("kind"), QStringLiteral("full_wave"));
        study->props.insert(QStringLiteral("from"), QStringLiteral("1[GHz]"));
        study->props.insert(QStringLiteral("to"), QStringLiteral("41[GHz]"));
        study->props.insert(QStringLiteral("points"), 41);
        rf::Processed processed;
        processed.conductors << strip(-10, 0, 110, 10);
        rf::SolveRequest wave;
        wave.solver = QStringLiteral("full_wave");
        for (const auto& [given, adaptive] : QList<std::pair<QJsonValue, bool>>{
                 {QJsonValue(true), true}, {QJsonValue(QStringLiteral("true")), true}, {QJsonValue(QStringLiteral("false")), false}}) {
            study->props.insert(QStringLiteral("adaptive"), given);
            rf::SolveJob job;
            const QString problem = rf::setUpSolve(job, m, processed, rf::Mesh(), wave, QString());
            QVERIFY2(problem.isEmpty(), qPrintable(problem));
            QVERIFY2(job.adaptive == adaptive, qPrintable(given.isString() ? given.toString() : QStringLiteral("JSON true")));
        }
    }

    // A via farm merged feeds its plate across its area in the full wave too
    // (a capacitor's plate fed by 544
    // vias read 1.21 Ohm in series merged, 0.774 unmerged): the vias' runs
    // conduct as their metal in the footprint (Conductor::share). Two plates
    // 60 µm square of 0.2 µm metal on M1 and M2, fed by strips 40 µm long,
    // 36 vias of 2 µm on a 10 µm pitch between them, 100 µm of vacuum over a
    // ground; the series resistance, -1/Y12's, at 1 GHz: 0.5175, 0.5182 Ohm
    // merged and 0.5588 merged as solid metal (asSolid(): the old shrunk block,
    // thinned in place).
    void aViaFarmMergedFeedsItsPlateAcrossItsAreaFullWave()
    {
        rf::Stack two = grounded(1, 100e-6, 0, 0.2e-6, 5.8e7);
        rf::Layer ild;
        ild.kind = rf::Layer::Dielectric;
        ild.name = QStringLiteral("ILD");
        ild.tag = QStringLiteral("ild");
        ild.thickness = 1e-6;
        ild.epsr = 1;
        rf::Layer m2 = two.layers.last();
        m2.name = QStringLiteral("M2");
        m2.tag = QStringLiteral("m2");
        two.layers << ild << m2;
        two = withVia(two, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
        two.layers.last().sigma = 1e5;   // (resistive: the vias some 70 mOhm of it, so that their own conductance tells)
        QMap<QString, QList<QPolygonF>> drawn;
        drawn[QStringLiteral("M1")] = {QPolygonF(QRectF(0, 0, 60, 60)), QPolygonF(QRectF(-40, 20, 40, 20))};
        drawn[QStringLiteral("M2")] = {QPolygonF(QRectF(0, 0, 60, 60)), QPolygonF(QRectF(60, 20, 40, 20))};
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 6; ++j) drawn[QStringLiteral("V1")] << QPolygonF(QRectF(4 + 10 * i, 4 + 10 * j, 2, 2));
        const auto series = [&](bool merge, bool solid) {
            rf::Processing how;
            how.dropSlivers = false;
            how.mergeVias = merge;
            how.viaDistance = 9e-6;
            const rf::Processed done = rf::processShapes(drawn, {}, how, two);
            const QList<rf::Conductor> cs = solid ? rf::asSolid(done.conductors) : done.conductors;
            rf::MeshSettings mesh;
            mesh.maximum = 4e-6;
            const rf::FullWave w = rf::fullWaveOf(rf::meshOf(cs, mesh, two, 1e9), cs, two,
                                                  {edgePort(QPointF(-40, 30), QStringLiteral("M1"), QPointF(-1, 0)),
                                                   edgePort(QPointF(100, 30), QStringLiteral("M2"), QPointF(1, 0))},
                                                  {1e9});
            if (!w.ok()) return Complex(-1, 0);
            const Matrix2 y = zOf(w, 0).inverse();
            return -1.0 / y(0, 1);
        };
        const Complex apart = series(false, false), merged = series(true, false), shrunk = series(true, true);
        qWarning("a plate fed by a via farm, full wave at 1 GHz: R %.4f Ohm unmerged, %.4f merged, %.4f merged as solid metal",
                 apart.real(), merged.real(), shrunk.real());
        QVERIFY2(apart.real() > 0 && merged.real() > 0 && shrunk.real() > 0, "a solve failed");
        QVERIFY2(std::abs(merged.real() / apart.real() - 1) < 0.02, qPrintable(QStringLiteral("%1 against %2").arg(merged.real()).arg(apart.real())));
        QVERIFY2(shrunk.real() / apart.real() - 1 > 0.05, qPrintable(QStringLiteral("%1 against %2").arg(shrunk.real()).arg(apart.real())));
    }

    // A coplanar line in air is as fast as light, whatever its cross-section
    // and its cells: the signal 50 µm,
    // its gaps 2 and 5 µm, its grounds 160, 2 µm of metal as its two faces,
    // at 30 GHz from lines 0.5 and 1.5 mm long. Its cells beside the gaps,
    // fractions of a micrometre wide and tens long, beside shorter ones: each
    // pair's potential at its cells' centres, made symmetric by the mean of
    // the two ways, read eps_eff 1.459 and Z0 40.29 Ohm at 2 µm (the review's
    // 1.093, of 1 and 3 mm at 10 GHz, twelve across). Now the longer's mean
    // potential of the shorter's charge, and the walls facing across the
    // gaps on panels of their own: 1.0081 and 47.84 at 2 µm, 1.0024 and
    // 67.04 at 5 - over 1 by the metal's own inductance at 1e10 S/m, its R/omega
    // beside the line's L (with the metal at 1e14, 0.9974 at 2 µm). Z0 against a
    // 2D boundary-element solve of the cross-section in air, its metal
    // solid: 47.26 and 66.45 Ohm. (At 30 GHz, not
    // the review's 10: a third of the cells, 1.9 s here where 10 GHz took
    // 8.6, and past five minutes under the sanitizers.)
    void aCoplanarLineInAirIsAsFastAsLight()
    {
        rf::Stack st = grounded(1, 100e-6, 0, 2e-6, 1e10);
        st.layers[0].variant = QStringLiteral("open");
        st.layers[2].twoSheets = true;
        const QString m1 = QStringLiteral("M1");
        const double L1 = 500, L2 = 1500;
        const double f = 3e10, k0 = 2 * M_PI * f / kC0;
        for (const auto& [g, z2d] : {std::pair(2.0, 47.264), std::pair(5.0, 66.455)}) {
            QList<Matrix2> chains;
            for (const double l : {L1, L2}) {
                const QList<rf::Conductor> cpw = {on(m1, 0, -25, l, 50), on(m1, 0, 25 + g, l, 160), on(m1, 0, -185 - g, l, 160)};
                rf::MeshSettings how;
                how.cellsAcross = 4;
                how.gaps = true;
                const rf::Mesh mesh = rf::meshOf(cpw, how, st, f);
                QList<rf::FullWavePort> ports = {edgePort(QPointF(0, 0), m1, QPointF(-1, 0)), edgePort(QPointF(l, 0), m1, QPointF(1, 0))};
                for (rf::FullWavePort& p : ports) p.coplanar = true;
                const rf::FullWave w = rf::fullWaveOf(mesh, cpw, st, ports, {f});
                QVERIFY2(w.ok(), qPrintable(why(w)));
                QVERIFY2(w.asymmetry < 1e-6, qPrintable(QString::number(w.asymmetry)));
                chains << chainOf(zOf(w, 0));
            }
            const TwoLine wave = twoLine(chains.at(0), chains.at(1), L1 * 1e-6, L2 * 1e-6, k0);
            const double eps = std::pow(wave.gamma.imag() / k0, 2), z0 = wave.z0.real();
            qWarning("a coplanar line in air, its gaps %g um: eps_eff %.4f, Z0 %.3f Ohm against %.3f", g, eps, z0, z2d);
            QVERIFY2(std::abs(eps - 1) < 0.01, qPrintable(QStringLiteral("eps_eff %1 at %2 um").arg(eps).arg(g)));
            QVERIFY2(std::abs(z0 / z2d - 1) < 0.02, qPrintable(QStringLiteral("Z0 %1 Ohm at %2 um, against %3").arg(z0).arg(g).arg(z2d)));
        }
    }

    // A layer that ends, its correction held as its factors - as past 5000
    // cells, a calibration's long strips over a mesa - is the correction held
    // whole: compressed and dense alike, the same S. Held as its factors, its
    // every entry was a sum over the panels, which a compressed fill asked for
    // millions of times a frequency - all but the whole of the strips' time;
    // P's products now take it as U (V^T x).
    // (And lossy and conducting, its correction solved again at each
    //  frequency: the same.)
    void aCorrectionHeldAsItsFactorsIsTheCorrection()
    {
        QFETCH(bool, lossy);
        rf::Stack st = grounded(9.8, 100e-6, lossy ? 0.02 : 0.0);
        if (lossy)
            for (rf::Layer& l : st.layers)
                if (l.kind == rf::Layer::Substrate) l.sigma = 0.2;
        const rf::Conductor line = strip(0, 0, 1000, 50);
        const rf::Mesh mesh = meshed({line}, 4, 100e-6);
        QList<rf::FullWave> solved;
        for (const auto matrix : {rf::FullWaveControl::Matrix::Compressed, rf::FullWaveControl::Matrix::Dense})
            for (const int limit : {0, 1}) {
                rf::setMostDenseCorrection(limit);
                rf::FullWaveControl control;
                control.matrix = matrix;
                control.extents = {rf::Extent{QStringLiteral("SUB"), {QPolygonF(QRectF(-600, -30, 2200, 130))}, 1.0}};
                solved << rf::fullWaveOf(mesh, {line}, st, {edgePort(QPointF(0, 25)), edgePort(QPointF(1000, 25))}, {5e9, 20e9}, 1e-6, &control);
                rf::setMostDenseCorrection(0);
                QVERIFY2(solved.last().ok(), qPrintable(why(solved.last())));
            }
        for (int k = 0; k < 2; ++k) {
            double compressed = 0, dense = 0, across = 0;
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) {
                    compressed = std::max(compressed, std::abs(solved.at(1).s.at(k).at(i).at(j) - solved.at(0).s.at(k).at(i).at(j)));
                    dense = std::max(dense, std::abs(solved.at(3).s.at(k).at(i).at(j) - solved.at(2).s.at(k).at(i).at(j)));
                    across = std::max(across, std::abs(solved.at(0).s.at(k).at(i).at(j) - solved.at(2).s.at(k).at(i).at(j)));
                }
            QVERIFY2(compressed < 1e-6 && dense < 1e-9 && across < 1e-4,
                     qPrintable(QStringLiteral("%1 GHz: factored against whole %2 compressed, %3 dense; compressed against dense %4")
                                    .arg(k == 0 ? 5 : 20).arg(compressed).arg(dense).arg(across)));
        }
    }
    void aCorrectionHeldAsItsFactorsIsTheCorrection_data()
    {
        QTest::addColumn<bool>("lossy");
        QTest::newRow("lossless") << false;
        QTest::newRow("lossy and conducting") << true;
    }

    // A port's face is its conductor's whole side, though corners on it split
    // it: an outline with two corners on the line's end - as one healed or
    // not may have - drove the cells along the piece the port's point was on,
    // two of the side's six, its feed 30 µm wide where the line is 50; now
    // the line's own face, its S the line's.
    void aPortsFaceIsItsWholeSide()
    {
        const rf::Stack st = grounded(9.8, 100e-6);
        const rf::Conductor whole = strip(0, 0, 1000, 50);
        rf::Conductor split = whole;
        split.outline = QPolygonF({QPointF(0, 0), QPointF(1000, 0), QPointF(1000, 50), QPointF(0, 50), QPointF(0, 30), QPointF(0, 10)});
        QList<rf::FullWave> solved;
        for (const rf::Conductor& c : {whole, split}) {
            const rf::Mesh mesh = meshed({c}, 4, 100e-6);
            solved << rf::fullWaveOf(mesh, {c}, st, {edgePort(QPointF(0, 35)), edgePort(QPointF(1000, 25))}, {10e9});
            QVERIFY2(solved.last().ok(), qPrintable(why(solved.last())));
        }
        QCOMPARE(solved.at(1).feeds.at(0).width, 50.0);
        QCOMPARE(solved.at(1).portsSaid.at(0).section(QLatin1Char(' '), 0, 3), solved.at(0).portsSaid.at(0).section(QLatin1Char(' '), 0, 3));
        double most = 0;
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) most = std::max(most, std::abs(solved.at(1).s.at(0).at(i).at(j) - solved.at(0).s.at(0).at(i).at(j)));
        QVERIFY2(most < 1e-9, qPrintable(QStringLiteral("S %1 apart; %2 against %3").arg(most).arg(solved.at(1).portsSaid.at(0), solved.at(0).portsSaid.at(0))));
    }

    // Past its low-frequency limit a solve says so (a
    // spiral at 10 Hz read S21 -118 dB, an open, with nothing but GMRES's
    // iterations said): a copper line's charges' term outweighs its
    // currents' some 2.6e16 times at 1 Hz, its loss 2 % off when it was
    // solved with the charges eliminated - warned; from 10 Hz up not. With
    // the charges kept as unknowns of their own past 1e10 of it, it
    // is not past its limit at 1 Hz: its loss there that at 10 Hz within a
    // part in a thousand, dense and compressed, the compressed solve's Z the
    // dense one's to a part in 10^4, and said solved so. Compressed, in the
    // loop-tree basis. Both ways its ports' voltages taken along the tree:
    // its series inductance at 10 kHz, Z11 - Z21 under Z's 1.6e7 ohm, that
    // at 1 MHz within 1.5e-4 - dense, of P Q's differences, it was 2.7e-3
    // off. Its fallback where that
    // falls short - forced, its attempts cut to two iterations -: said, on
    // one frequency at a time the highest that tries it, and those below not
    // tried; solved with the charges eliminated, warned at 1 Hz as before.
    void aSolvePastItsLowFrequencyLimitSaysSo()
    {
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        const QList<rf::Conductor> cs{strip(0, 0, 2000, 100)};
        const QList<double> fs{1, 10, 1e3, 1e4, 1e6};
        const auto lost = [](const rf::FullWave& w, int k) {
            const Complex s11 = w.s.at(k).at(0).at(0), s21 = w.s.at(k).at(1).at(0);
            return 1 - std::norm(s11) - std::norm(s21);
        };
        const auto apart = [&fs](const rf::FullWave& a, const rf::FullWave& b) {
            double most = 0;
            for (int k = 0; k < fs.size(); ++k)
                for (int i = 0; i < 2; ++i)
                    for (int j = 0; j < 2; ++j)
                        most = std::max(most, std::abs(a.z.at(k).at(i).at(j) - b.z.at(k).at(i).at(j)) / std::abs(b.z.at(k).at(i).at(j)));
            return most;
        };
        QList<rf::FullWave> ways;
        for (const bool squeezed : {false, true}) {
            rf::FullWaveControl control;
            control.matrix = squeezed ? rf::FullWaveControl::Matrix::Compressed : rf::FullWaveControl::Matrix::Dense;
            const rf::FullWave w = rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))},
                                                  fs, 1e-6, &control);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QVERIFY2(says(w.lines, "The system held compressed") == squeezed, qPrintable(w.lines.join(" | ")));
            // (Compressed, at 1 and 10 Hz, S said not to the digits: Z11 -
            //  Z21, 0.1 Ohm of 10^11, is past GMRES's residual - Z itself and
            //  the loss are held below. Nothing else said.)
            QStringList others;
            for (const QString& x : w.warnings)
                if (!(squeezed && x.contains(QStringLiteral("S there is not to the digits"))
                      && (x.startsWith(QStringLiteral("At 1 Hz")) || x.startsWith(QStringLiteral("At 10 Hz")))))
                    others << x;
            QVERIFY2(!says(others, "past its low-frequency limit") && !says(others, "GMRES"), qPrintable(others.join(" | ")));
            QVERIFY2(!squeezed || says(w.warnings, "At 1 Hz Z's terms are some"), qPrintable(w.warnings.join(" | ")));
            QVERIFY2(says(w.lines, "At 1 Hz the charges' term outweighs the currents'") && says(w.lines, "unknowns of their own"),
                     qPrintable(w.lines.join(" | ")));
            QVERIFY2(says(w.lines, "loops and a tree") == squeezed && !says(w.lines, "fell short"), qPrintable(w.lines.join(" | ")));
            QVERIFY2(std::abs(lost(w, 0) / lost(w, 1) - 1) < 1e-3, qPrintable(QStringLiteral("%1 at 1 Hz, %2 at 10").arg(lost(w, 0)).arg(lost(w, 1))));
            ways << w;
        }
        QVERIFY2(apart(ways.at(1), ways.at(0)) < 1e-4, qPrintable(QString::number(apart(ways.at(1), ways.at(0)))));
        for (const rf::FullWave& w : ways) {
            const auto henries = [&w, &fs](int k) {
                return (w.z.at(k).at(0).at(0) - w.z.at(k).at(1).at(0)).imag() / (2 * M_PI * fs.at(k));
            };
            QVERIFY2(std::abs(henries(3) / henries(4) - 1) < 5e-4, qPrintable(QStringLiteral("%1 H at 10 kHz, %2 at 1 MHz").arg(henries(3)).arg(henries(4))));
            QVERIFY2(w.asymmetry < 1e-12, qPrintable(QString::number(w.asymmetry)));
        }
        rf::FullWaveControl forced;
        forced.matrix = rf::FullWaveControl::Matrix::Compressed;
        forced.threads = 1;
        forced.augmentedMost = 2;
        const rf::FullWave w = rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))},
                                              fs, 1e-6, &forced);
        QVERIFY2(w.ok(), qPrintable(why(w)));
        const QStringList shortAt = w.lines.filter(QStringLiteral("so solved with them eliminated"));
        QVERIFY2(shortAt.size() == 1 && shortAt.first().startsWith(QStringLiteral("At 1e+06 Hz")), qPrintable(w.lines.join(" | ")));
        for (const char* f : {"At 1 Hz the charges' term", "At 10 Hz the charges' term", "At 1000 Hz the charges' term", "At 1e+04 Hz the charges' term"})
            QVERIFY2(w.lines.filter(QLatin1String(f)).join(' ').contains(QStringLiteral("fell short at a higher frequency of this sweep")),
                     qPrintable(w.lines.join(" | ")));
        QVERIFY2(says(w.warnings, "At 1 Hz the solve is past its low-frequency limit"), qPrintable(w.warnings.join(" | ")));
        QVERIFY2(apart(w, ways.at(0)) < 1e-4, qPrintable(QString::number(apart(w, ways.at(0)))));
    }

    void aDielectricConductsAsTheSubstrateDoes()
    {
        const rf::Stack whole = [] {
            rf::Stack s = grounded(11.9, 200e-6);
            s.layers[1].sigma = 2;
            return s;
        }();
        const auto split = [](double sigma) {
            rf::Stack s = grounded(11.9, 150e-6);
            s.layers[1].sigma = 2;
            rf::Layer epi;
            epi.kind = rf::Layer::Dielectric;
            epi.name = QStringLiteral("EPI");
            epi.tag = QStringLiteral("epi");
            epi.thickness = 50e-6;
            epi.epsr = 11.9;
            epi.sigma = sigma;
            s.layers.insert(2, epi);
            return s;
        };
        const rf::FullWave a = line(whole, 1000, 100, 2, 100e-6, 4, {2e9});
        const rf::FullWave b = line(split(2), 1000, 100, 2, 100e-6, 4, {2e9});
        const rf::FullWave c = line(split(20), 1000, 100, 2, 100e-6, 4, {2e9});
        QVERIFY2(a.ok() && b.ok() && c.ok(), qPrintable(why(a) + why(b) + why(c)));
        const double apart = std::abs(b.z.at(0).at(1).at(0) - a.z.at(0).at(1).at(0)) / std::abs(a.z.at(0).at(1).at(0));
        QVERIFY2(apart < 1e-6, qPrintable(QStringLiteral("Z21 %1 apart").arg(apart)));
        const double lossA = 1 - std::norm(a.s.at(0).at(1).at(0)) - std::norm(a.s.at(0).at(0).at(0));
        const double lossC = 1 - std::norm(c.s.at(0).at(1).at(0)) - std::norm(c.s.at(0).at(0).at(0));
        QVERIFY2(lossC > 1.5 * lossA && lossA > 0, qPrintable(QStringLiteral("lost %1 with the epi at 20 S/m, %2 at 2").arg(lossC).arg(lossA)));
        // Read from the model's node.
        rf::Model m = rf::Model::blank();
        rf::Node d = m.make(QStringLiteral("rf_dielectric"));
        d.props.insert(QStringLiteral("sigma"), QStringLiteral("5[S/m]"));
        QVERIFY(m.add(m.stackNode().tag, d) != nullptr);
        bool found = false;
        for (const rf::Layer& l : m.stack().layers)
            if (l.kind == rf::Layer::Dielectric && l.sigma == 5) found = true;
        QVERIFY(found);
    }

    void aMetalsRoughnessIsInItsFullWaveLoss()
    {
        for (const auto& [f, huray, hammerstad] : {std::tuple{1e8, 1.0295383317, 1.0204007997}, std::tuple{1e9, 1.2156071030, 1.1974890999},
                                                   std::tuple{1e10, 1.9389176654, 1.8074968585}, std::tuple{1e11, 2.9929486753, 1.9801471189}}) {
            QVERIFY2(std::abs(rf::hurayFactor(0.5e-6, 2, 5.8e7, f) - huray) < 1e-9, qPrintable(QString::number(f)));
            QVERIFY2(std::abs(rf::roughnessFactor(1e-6, 5.8e7, f) - hammerstad) < 1e-9, qPrintable(QString::number(f)));
        }
        QCOMPARE(rf::hurayFactor(0.5e-6, 0, 5.8e7, 1e10), 1.0);
        const double h = 100e-6, w = 100, sigma = 5.8e7, t = 5e-6, f = 1e10;
        const rf::Stack smooth = grounded(9.8, h, 0, t, sigma);
        rf::Stack huray = smooth, hammerstad = smooth;
        for (rf::Layer& l : huray.layers)
            if (l.kind == rf::Layer::Metal) {
                l.huray = true;
                l.nodule = 0.5e-6;
                l.surfaceRatio = 2;
            }
        for (rf::Layer& l : hammerstad.layers)
            if (l.kind == rf::Layer::Metal) l.roughness = 1e-6;
        const double k0 = 2 * M_PI * f / kC0;
        const auto alphaOf = [&](const rf::Stack& stack, double* quasi) {
            rf::Extraction e;
            const rf::FullWave a = line(stack, 1000, w, 4, 100e-6, 4, {f}, &e);
            const rf::FullWave b = line(stack, 2000, w, 4, 100e-6, 4, {f});
            if (!a.ok() || !b.ok()) return -1.0;
            const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, f);
            *quasi = lp.r;
            return twoLine(chainOf(zOf(a, 0)), chainOf(zOf(b, 0)), 1000e-6, 2000e-6, k0 * std::sqrt(lp.epsilonEff)).gamma.real();
        };
        double rSmooth = 0, rHuray = 0, rHammerstad = 0;
        const double aSmooth = alphaOf(smooth, &rSmooth), aHuray = alphaOf(huray, &rHuray), aHammerstad = alphaOf(hammerstad, &rHammerstad);
        QVERIFY(aSmooth > 0 && aHuray > 0 && aHammerstad > 0);
        const double kHuray = rf::hurayFactor(0.5e-6, 2, sigma, f), kHammerstad = rf::roughnessFactor(1e-6, sigma, f);
        qWarning("10 GHz: alpha %.5g Np/m smooth, %.5g Huray's (x%.4f, its factor %.4f), %.5g Hammerstad's (x%.4f, %.4f); "
                 "the quasi-static R x%.4f, x%.4f",
                 aSmooth, aHuray, aHuray / aSmooth, kHuray, aHammerstad, aHammerstad / aSmooth, kHammerstad, rHuray / rSmooth,
                 rHammerstad / rSmooth);
        for (const auto& [ratio, factor] : {std::pair{aHuray / aSmooth, kHuray}, std::pair{aHammerstad / aSmooth, kHammerstad}})
            QVERIFY2(ratio > 0.94 * factor && ratio < 1.001 * factor, qPrintable(QStringLiteral("x%1 against %2").arg(ratio).arg(factor)));
        QVERIFY2(std::abs(rHuray / rSmooth / kHuray - 1) < 1e-6, qPrintable(QString::number(rHuray / rSmooth)));
    }

    // A dispersive substrate that ends at its shapes: the full wave's
    // correction for its shapes is made once, of statics, so inside them it
    // is its permittivity as given at every frequency - and the answer says
    // so (the review of 3789cfcb: nothing said it). Its panels held to the
    // Mesh node's Most panels.
    void aDispersiveLayerThatEndsSaysHowItIsTaken()
    {
        rf::Stack stack = grounded(9.8, 100e-6, 0.01, 1e-6, 5.8e7);
        for (rf::Layer& l : stack.layers)
            if (l.kind == rf::Layer::Substrate) l.dispersion = QStringLiteral("djordjevic_sarkar");
        const QList<rf::Conductor> conductors{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(conductors, 2, 100e-6, 4);
        rf::FullWaveControl control;
        control.extents << rf::Extent{QStringLiteral("SUB"), {QPolygonF(QRectF(-300, -300, 600, 700))}, 1.0};
        const rf::FullWave w = rf::fullWaveOf(mesh, conductors, stack, {edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))}, {5e9}, 1e-6, &control);
        QVERIFY2(w.ok(), qPrintable(why(w)));
        QVERIFY2(w.lines.join(' ').contains(QStringLiteral("SUB ends at its shapes, and is dispersive")) &&
                     w.lines.join(' ').contains(QStringLiteral("(SUB eps_r 9.8 at 1 GHz)")),
                 qPrintable(w.lines.join(" | ")));
        // Its panels held to what the Mesh node's Most panels gives the solve
        // (FullWaveControl::mostPanels): too few, refused, and said how to
        // raise it and what it would take.
        {
            rf::FullWaveControl few = control;
            few.mostPanels = 10;
            const rf::FullWave r = rf::fullWaveOf(mesh, conductors, stack, {edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))}, {5e9}, 1e-6, &few);
            const QString said = r.problems.join(' ');
            QVERIFY2(!r.ok() && said.contains(QStringLiteral("more than the 10 set up (Most panels on the Mesh node)")) && said.contains(QStringLiteral("GB as they solve")),
                     qPrintable(why(r)));
        }

        // A uniaxial one that ends: its shapes' correction is of an
        // isotropic layer, so it is refused, and said.
        rf::Stack uniaxial = grounded(9.4, 100e-6, 0, 1e-6, 5.8e7);
        for (rf::Layer& l : uniaxial.layers)
            if (l.kind == rf::Layer::Substrate) l.epsz = 11.6;
        const rf::FullWave u = rf::fullWaveOf(mesh, conductors, uniaxial, {edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))}, {5e9}, 1e-6, &control);
        QVERIFY2(!u.ok() && u.problems.join(' ').contains(QStringLiteral("SUB is uniaxial and ends at its shapes")), qPrintable(why(u)));
        // Nor a magnetic one, which would be magnetic across the whole plane
        // (the review of fa249cbd) - a magnetic loss alone the same.
        for (const auto& [mur, mtand] : {std::pair{3.0, 0.0}, std::pair{1.0, 0.05}}) {
            rf::Stack magnetic = grounded(9.4, 100e-6, 0, 1e-6, 5.8e7);
            for (rf::Layer& l : magnetic.layers)
                if (l.kind == rf::Layer::Substrate) {
                    l.mur = mur;
                    l.mtand = mtand;
                }
            const rf::FullWave g = rf::fullWaveOf(mesh, conductors, magnetic, {edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))}, {5e9}, 1e-6, &control);
            QVERIFY2(!g.ok() && g.problems.join(' ').contains(QStringLiteral("SUB is magnetic and ends at its shapes")), qPrintable(why(g)));
        }
    }

    // A layer that ends is solved with its static polarization: right while
    // it is small beside the wavelength in it, and past that said, once -
    // its reach, each outline's size or its far face's height from the
    // nearest conductor, whichever is less, times the wavenumber in the
    // denser of it and beyond past a tenth of a radian - with which way a
    // line on it goes wrong. (A line along a mesa of its substrate read its
    // eps_eff falling with frequency, a microstrip's rises, and nothing
    // said so.)
    void aLayerThatEndsSaysWhereItsStaticPolarizationStopsHolding()
    {
        // (100 µm of eps_r 9.8 under the strip: a tenth of a radian of it
        //  at some 15 GHz.)
        const rf::Stack stack = grounded(9.8, 100e-6, 0, 0, 5.8e7);
        const QList<rf::Conductor> conductors{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(conductors, 2, 100e-6, 4);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))};
        const auto said = [](const QStringList& warnings) {
            QStringList out;
            for (const QString& s : warnings)
                if (s.contains(QLatin1String("its end is solved as a static charge"))) out << s;
            return out;
        };
        const auto solved = [&](const rf::Stack& on, const QList<QRectF>& shapes, double beyond, const QList<double>& at,
                                const QString& layer = QStringLiteral("SUB")) {
            rf::FullWaveControl control;
            QList<QPolygonF> polygons;
            for (const QRectF& r : shapes) polygons << QPolygonF(r);
            control.extents << rf::Extent{layer, polygons, beyond};
            return rf::fullWaveOf(mesh, conductors, on, ports, at, 1e-6, &control);
        };
        const QRectF mesa(-300, -300, 1200, 700);
        const rf::FullWave low = solved(stack, {mesa}, 1.0, {5e9});
        QVERIFY2(low.ok(), qPrintable(why(low)));
        QVERIFY2(said(low.warnings).isEmpty(), qPrintable(said(low.warnings).join(" | ")));
        const rf::FullWave high = solved(stack, {mesa}, 1.0, {5e9, 40e9});
        QVERIFY2(high.ok(), qPrintable(why(high)));
        QCOMPARE(said(high.warnings).size(), 1);
        const QString w = said(high.warnings).first();
        QVERIFY2(w.startsWith(QLatin1String("SUB ends")) && w.contains(QStringLiteral("Its reach, 100 µm, is a tenth of a radian of it at some 15 GHz"))
                     && w.contains(QLatin1String("reads its effective permittivity lower, and falling")),
                 qPrintable(w));
        QCOMPARE(high.endsStatic, QStringList{w});
        // Said of where it stops holding, not of the frequencies solved: the
        // same at 60 GHz.
        {
            const rf::FullWave higher = solved(stack, {mesa}, 1.0, {60e9});
            QVERIFY2(higher.ok(), qPrintable(why(higher)));
            QCOMPARE(said(higher.warnings), QStringList{w});
        }
        // The layer less dense inside its shapes, air there and 9.8 beyond:
        // the line reading high and rising too fast - and no complement
        // offered, the conductors on the less dense part (drawn as its
        // complement, the shapes would be the 9.8, beside the strip).
        {
            const rf::FullWave t = solved(grounded(1, 100e-6, 0, 0, 5.8e7), {mesa}, 9.8, {40e9});
            QVERIFY2(t.ok(), qPrintable(why(t)));
            QVERIFY2(said(t.warnings).size() == 1 && said(t.warnings).first().contains(QLatin1String("at some 15 GHz"))
                         && said(t.warnings).first().contains(QLatin1String("reads its effective permittivity higher, and rising faster"))
                         && !said(t.warnings).first().contains(QLatin1String("Or draw it as its complement")),
                     qPrintable(t.warnings.join(" | ")));
        }
        // The mesa said with its complement as the better way to draw it;
        // drawn so - air in two blocks beside the strip, 9.8 beyond them,
        // the strip on the 9.8 - said four times as late, at some 60 GHz,
        // and not at 40.
        {
            QVERIFY2(w.contains(QLatin1String("Or draw it as its complement")), qPrintable(w));
            const QList<QRectF> beside{QRectF(-300, -300, 1200, 150), QRectF(-300, 250, 1200, 150)};
            const rf::FullWave at40 = solved(grounded(1, 100e-6, 0, 0, 5.8e7), beside, 9.8, {40e9});
            QVERIFY2(at40.ok(), qPrintable(why(at40)));
            QVERIFY2(said(at40.warnings).isEmpty(), qPrintable(said(at40.warnings).join(" | ")));
            const rf::FullWave at80 = solved(grounded(1, 100e-6, 0, 0, 5.8e7), beside, 9.8, {80e9});
            QVERIFY2(at80.ok(), qPrintable(why(at80)));
            QVERIFY2(said(at80.warnings).size() == 1
                         && said(at80.warnings).first().contains(QLatin1String("is four tenths (the conductors beside its shapes, not on them) "
                                                                               "of a radian of it at some 61 GHz"))
                         && !said(at80.warnings).first().contains(QLatin1String("Or draw it as its complement")),
                     qPrintable(said(at80.warnings).join(" | ")));
        }
        // A region long and narrow - 20 µm across, 1000 along: its length
        // its size, the height its reach.
        {
            const rf::FullWave n = solved(stack, {QRectF(290, -300, 20, 1000)}, 1.0, {40e9});
            QVERIFY2(n.ok(), qPrintable(why(n)));
            QVERIFY2(said(n.warnings).size() == 1 && said(n.warnings).first().contains(QStringLiteral("Its reach, 100 µm")), qPrintable(n.warnings.join(" | ")));
        }
        // A speck 20 µm across: its own size its reach, a tenth of a radian
        // at some 76 GHz - and two of them 360 µm apart, each its own; with
        // the mesa beside them, the mesa's.
        for (const QList<QRectF>& shapes : {QList<QRectF>{QRectF(290, 40, 20, 20)}, QList<QRectF>{QRectF(100, 40, 20, 20), QRectF(480, 40, 20, 20)}}) {
            const rf::FullWave sp = solved(stack, shapes, 1.0, {40e9});
            QVERIFY2(sp.ok(), qPrintable(why(sp)));
            QVERIFY2(said(sp.warnings).isEmpty(), qPrintable(said(sp.warnings).join(" | ")));
        }
        // (Their order the union's, by where they are: the mesa left of the
        //  speck, right of it, under it and over it.)
        for (const QList<QRectF>& shapes : {QList<QRectF>{QRectF(100, 40, 20, 20), QRectF(-300, -300, 350, 700)},
                                            QList<QRectF>{QRectF(-200, 40, 20, 20), QRectF(300, -300, 600, 700)},
                                            QList<QRectF>{QRectF(290, 300, 20, 20), QRectF(-300, -300, 1200, 400)},
                                            QList<QRectF>{QRectF(290, -200, 20, 20), QRectF(-300, 0, 1200, 400)}}) {
            const rf::FullWave sp = solved(stack, shapes, 1.0, {40e9});
            QVERIFY2(sp.ok(), qPrintable(why(sp)));
            QVERIFY2(said(sp.warnings).size() == 1 && said(sp.warnings).first().contains(QStringLiteral("Its reach, 100 µm")), qPrintable(sp.warnings.join(" | ")));
        }
        // A cover 2 µm thick over the metal, eps_r 7, ending round the
        // strip: its far face 2 µm from the metal its reach, held to some
        // 900 GHz - not the 102 µm its top stands to, said from 18.
        {
            rf::Stack covered = stack;
            rf::Layer cover;
            cover.kind = rf::Layer::Dielectric;
            cover.name = QStringLiteral("COVER");
            cover.tag = QStringLiteral("cover");
            cover.thickness = 2e-6;
            cover.epsr = 7;
            covered.layers << cover;
            const rf::FullWave cv = solved(covered, {QRectF(-50, -50, 700, 200)}, 1.0, {40e9}, QStringLiteral("COVER"));
            QVERIFY2(cv.ok(), qPrintable(why(cv)));
            QVERIFY2(said(cv.warnings).isEmpty(), qPrintable(said(cv.warnings).join(" | ")));
        }
        // A layer 20 µm thick under 80 µm of another: its far face 100 µm
        // from the metal its reach, said from 15 GHz as the mesa - not its
        // own thickness, held to 76.
        {
            rf::Stack under = grounded(9.8, 20e-6, 0, 0, 5.8e7);
            rf::Layer up;
            up.kind = rf::Layer::Dielectric;
            up.name = QStringLiteral("UP");
            up.tag = QStringLiteral("up");
            up.thickness = 80e-6;
            up.epsr = 9.8;
            under.layers.insert(2, up);
            const rf::FullWave u = solved(under, {mesa}, 1.0, {40e9});
            QVERIFY2(u.ok(), qPrintable(why(u)));
            QVERIFY2(said(u.warnings).size() == 1 && said(u.warnings).first().contains(QStringLiteral("Its reach, 100 µm, is a tenth of a radian of it at some 15 GHz")),
                     qPrintable(u.warnings.join(" | ")));
        }
        // Its figures whole: a board 1.6 mm thick, "1600 µm" and "0.95 GHz";
        // a speck 15 µm across, "102 GHz" - not 1.6e+03, 1e+02.
        {
            const rf::FullWave board = solved(grounded(9.8, 1600e-6, 0, 0, 5.8e7), {QRectF(-4000, -4000, 8600, 8100)}, 1.0, {5e9});
            QVERIFY2(board.ok(), qPrintable(why(board)));
            QVERIFY2(said(board.warnings).size() == 1 && said(board.warnings).first().contains(QStringLiteral("Its reach, 1600 µm, is a tenth of a radian of it at some 0.95 GHz")),
                     qPrintable(board.warnings.join(" | ")));
            const rf::FullWave speck = solved(stack, {QRectF(290, 40, 15, 15)}, 1.0, {200e9});
            QVERIFY2(speck.ok(), qPrintable(why(speck)));
            QVERIFY2(said(speck.warnings).size() == 1 && said(speck.warnings).first().contains(QStringLiteral("Its reach, 15 µm, is a tenth of a radian of it at some 102 GHz")),
                     qPrintable(speck.warnings.join(" | ")));
        }
        // Said once: of an adaptive sweep's rounds, each with a top of its
        // own; and not of a calibration's strips, each of the same layers -
        // the structure says it.
        {
            rf::FullWaveControl control;
            control.extents << rf::Extent{QStringLiteral("SUB"), {QPolygonF(mesa)}, 1.0};
            QList<double> sweep;
            for (int i = 1; i <= 40; ++i) sweep << i * 1e9;
            const rf::Adapted a = rf::adaptiveSweep(sweep, [&](const QList<double>& at) { return rf::fullWaveOf(mesh, conductors, stack, ports, at, 1e-6, &control); });
            QVERIFY2(a.wave.ok(), qPrintable(why(a.wave)));
            QVERIFY(a.rounds > 1);
            QCOMPARE(said(a.wave.warnings).size(), 1);
            rf::MeshSettings how;
            how.cellsAcross = 2;
            how.maximum = 100e-6;
            const rf::Calibration cal = rf::calibrate(stack, how, 0, QStringLiteral("M1"), 100, {40e9}, 1e-6, &control);
            QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
            QVERIFY2(said(cal.warnings).isEmpty(), qPrintable(said(cal.warnings).join(" | ")));
            QCOMPARE(cal.endsStatic, QStringList{w});
            QCOMPARE(rf::stripsEndStatic(cal, high), QStringList());
        }
        // Lines on two metals 40 µm apart under a cover 10 µm thick over
        // the upper, eps_r 7, ending: its far face 10 µm from the nearer
        // metal its reach, held to some 180 GHz - not the 50 µm from the
        // farther, said from 36. A line on the lower alone, as a
        // calibration's strips stand, reaches the 50 µm: said of the strips
        // where the structure is silent, and not where it says the same.
        // (The substrate 10 µm thick, not 100: strips 100 and 200 µm long,
        // not 820 and 1640. A cover 2 µm thick took 7000 panels, 5 s.)
        {
            rf::Stack two = twoMetals();
            two.layers[1].thickness = 10e-6;
            two.layers[3].thickness = 40e-6;
            rf::Layer cover;
            cover.kind = rf::Layer::Dielectric;
            cover.name = QStringLiteral("COVER");
            cover.tag = QStringLiteral("cover");
            cover.thickness = 10e-6;
            cover.epsr = 7;
            two.layers << cover;
            rf::FullWaveControl control;
            control.extents << rf::Extent{QStringLiteral("COVER"), {QPolygonF(QRectF(-20, -20, 240, 100))}, 1.0};
            const QList<rf::Conductor> both{strip(0, 0, 200, 20), on(QStringLiteral("M2"), 0, 40, 200, 20)}, lower{strip(0, 0, 200, 20)};
            const rf::FullWave b = rf::fullWaveOf(meshed(both, 2, 20e-6, 4), both, two,
                                                  {edgePort(QPointF(0, 10)), edgePort(QPointF(200, 10)), edgePort(QPointF(0, 50), QStringLiteral("M2")),
                                                   edgePort(QPointF(200, 50), QStringLiteral("M2"))},
                                                  {50e9}, 1e-6, &control);
            QVERIFY2(b.ok(), qPrintable(why(b)));
            QVERIFY2(said(b.warnings).isEmpty(), qPrintable(said(b.warnings).join(" | ")));
            const rf::FullWave l = rf::fullWaveOf(meshed(lower, 2, 20e-6, 4), lower, two, {edgePort(QPointF(0, 10)), edgePort(QPointF(200, 10))}, {50e9}, 1e-6, &control);
            QVERIFY2(l.ok(), qPrintable(why(l)));
            QVERIFY2(said(l.warnings).size() == 1 && said(l.warnings).first().startsWith(QLatin1String("COVER ends"))
                         && said(l.warnings).first().contains(QStringLiteral("Its reach, 50 µm, is a tenth of a radian of it at some 36 GHz")),
                     qPrintable(l.warnings.join(" | ")));
            rf::MeshSettings how;
            how.cellsAcross = 2;
            how.maximum = 20e-6;
            const rf::Calibration cal = rf::calibrate(two, how, 0, QStringLiteral("M1"), 10, {50e9}, 1e-6, &control);
            QVERIFY2(cal.ok(), qPrintable(cal.problems.join(" | ")));
            QVERIFY2(said(cal.warnings).isEmpty(), qPrintable(said(cal.warnings).join(" | ")));
            QCOMPARE(cal.endsStatic, said(l.warnings));
            const QStringList strips = rf::stripsEndStatic(cal, b);
            QVERIFY2(strips.size() == 1 && strips.first().contains(said(l.warnings).first()), qPrintable(strips.join(" | ")));
            QCOMPARE(rf::stripsEndStatic(cal, l), QStringList());
        }
    }

    // A lossy or conducting layer that ends is lossy inside its shapes and
    // what is beyond them - air - outside. Its slab, beyond's permittivity,
    // kept the layer's tan delta and conductivity everywhere, and its
    // shapes' correction was of the permittivity alone: the layer as one
    // shape over everything read a microstrip's |S21| 0.993744 where the
    // layer everywhere reads 0.995596 (tan delta 0.05), and 0.969617 where
    // it reads 0.981958 (0.5 S/m), its S11's imaginary part twice.
    void aLossyLayerThatEndsIsLossyInsideItsShapes()
    {
        const QList<rf::Conductor> conductors{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(conductors, 2, 100e-6, 4);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))};
        rf::FullWaveControl over, band;
        over.extents << rf::Extent{QStringLiteral("SUB"), {QPolygonF(QRectF(-2000, -2000, 4600, 4100))}, 1.0};
        band.extents << rf::Extent{QStringLiteral("SUB"), {QPolygonF(QRectF(-100, -60, 800, 220))}, 1.0};
        const rf::FullWave air = rf::fullWaveOf(mesh, conductors, grounded(1, 100e-6, 0, 1e-6, 5.8e7), ports, {5e9});
        QVERIFY2(air.ok(), qPrintable(why(air)));
        const double inAir = std::abs(air.s.at(0).at(1).at(0));
        for (const auto& [tand, sigma] : {std::pair{0.0, 0.0}, std::pair{0.05, 0.0}, std::pair{0.0, 0.5}}) {
            rf::Stack stack = grounded(4, 100e-6, tand, 1e-6, 5.8e7);
            for (rf::Layer& l : stack.layers)
                if (l.kind == rf::Layer::Substrate) l.sigma = sigma;
            const rf::FullWave everywhere = rf::fullWaveOf(mesh, conductors, stack, ports, {5e9});
            const rf::FullWave shaped = rf::fullWaveOf(mesh, conductors, stack, ports, {5e9}, 1e-6, &over);
            const rf::FullWave banded = rf::fullWaveOf(mesh, conductors, stack, ports, {5e9}, 1e-6, &band);
            QVERIFY2(everywhere.ok() && shaped.ok() && banded.ok(), qPrintable(why(everywhere) + why(shaped) + why(banded)));
            QVERIFY2(shaped.lines.join(' ').contains(QStringLiteral("SUB ends at its shapes and is lossy or conducts")) == (tand > 0 || sigma > 0),
                     qPrintable(shaped.lines.join(" | ")));
            const Complex e11 = everywhere.s.at(0).at(0).at(0), s11 = shaped.s.at(0).at(0).at(0), b11 = banded.s.at(0).at(0).at(0);
            const double e21 = std::abs(everywhere.s.at(0).at(1).at(0)), s21 = std::abs(shaped.s.at(0).at(1).at(0)),
                         b21 = std::abs(banded.s.at(0).at(1).at(0));
            const QString said = QStringLiteral("tan delta %1, %2 S/m: |S21| everywhere %3, as one shape %4, a band %5 (air %6); "
                                                "S11 (%7, %8), (%9, %10), (%11, %12)")
                                     .arg(tand).arg(sigma).arg(e21, 0, 'f', 6).arg(s21, 0, 'f', 6).arg(b21, 0, 'f', 6).arg(inAir, 0, 'f', 6)
                                     .arg(e11.real(), 0, 'f', 5).arg(e11.imag(), 0, 'f', 5).arg(s11.real(), 0, 'f', 5)
                                     .arg(s11.imag(), 0, 'f', 5).arg(b11.real(), 0, 'f', 5).arg(b11.imag(), 0, 'f', 5);
            // As one shape over everything, the layer everywhere: S to 1e-4
            // (it read S11 0.0018 and 0.05 apart, the lossless 2e-5).
            double apart = 0;
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) apart = std::max(apart, std::abs(shaped.s.at(0).at(i).at(j) - everywhere.s.at(0).at(i).at(j)));
            QVERIFY2(apart < 1e-4, qPrintable(said));
            // As a band under the strip, what it loses between air's and the
            // layer everywhere's.
            const auto lost = [](const rf::FullWave& w) { return 1 - std::norm(w.s.at(0).at(0).at(0)) - std::norm(w.s.at(0).at(1).at(0)); };
            if (tand > 0 || sigma > 0)
                QVERIFY2(lost(banded) > lost(air) && lost(banded) < lost(everywhere),
                         qPrintable(said + QStringLiteral(": lost %1, air %2, everywhere %3").arg(lost(banded)).arg(lost(air)).arg(lost(everywhere))));
        }
    }

    // A lossy, conducting layer that ends with no shape near the
    // conductors is what is beyond its shapes there, its loss and
    // conduction too: the plan set its slab's permittivity to air's and
    // left it the layer's tan delta and conductivity, which the full wave
    // reads from the slab.
    void aLossyLayerThatEndsFarFromTheConductorsIsAir()
    {
        rf::Stack lossy = grounded(4, 100e-6, 0.05, 1e-6, 5.8e7);
        for (rf::Layer& l : lossy.layers)
            if (l.kind == rf::Layer::Substrate) l.sigma = 0.5;
        const rf::Stack air = grounded(1, 100e-6, 0, 1e-6, 5.8e7);
        const QList<rf::Conductor> conductors{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(conductors, 2, 100e-6, 4);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))};
        rf::FullWaveControl control;
        control.extents << rf::Extent{QStringLiteral("SUB"), {QPolygonF(QRectF(20000, 20000, 2, 2))}, 1.0};   // a speck 20 mm off
        const rf::FullWave far = rf::fullWaveOf(mesh, conductors, lossy, ports, {5e9}, 1e-6, &control);
        const rf::FullWave inAir = rf::fullWaveOf(mesh, conductors, air, ports, {5e9});
        QVERIFY2(far.ok() && inAir.ok(), qPrintable(why(far) + why(inAir)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                QVERIFY2(std::abs(far.s.at(0).at(i).at(j) - inAir.s.at(0).at(i).at(j)) < 1e-9,
                         qPrintable(QStringLiteral("S%1%2 (%3, %4) against air's (%5, %6)").arg(i + 1).arg(j + 1)
                                        .arg(far.s.at(0).at(i).at(j).real()).arg(far.s.at(0).at(i).at(j).imag())
                                        .arg(inAir.s.at(0).at(i).at(j).real()).arg(inAir.s.at(0).at(i).at(j).imag())));
    }

    // A metal solved as its two faces: its room beside its walls ends with
    // the layer it is filled with, in the full wave too (thickened() is the
    // two solvers' alike). A pair of 3 µm strips 10 µm apart under 10 µm of
    // eps_r 9.8 drawn only as a speck 20 mm off: the S of that layer as air.
    void aMetalsRoomBesideItsWallsEndsWithTheLayerItIsFilledWith()
    {
        const auto stackOf = [](double over) {
            rf::Stack s = grounded(4, 100e-6, 0, 3e-6, 5.8e7);
            s.layers.last().twoSheets = true;
            rf::Layer cover;
            cover.kind = rf::Layer::Dielectric;
            cover.name = QStringLiteral("OVER");
            cover.tag = QStringLiteral("over");
            cover.thickness = 10e-6;
            cover.epsr = over;
            s.layers << cover;
            return s;
        };
        const QList<rf::Conductor> pair{strip(0, -50, 600, 100), strip(0, 60, 600, 100)};
        const rf::Mesh mesh = meshed(pair, 2, 100e-6, 4);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 0)), edgePort(QPointF(600, 0))};
        rf::FullWaveControl control;
        control.extents << rf::Extent{QStringLiteral("OVER"), {QPolygonF(QRectF(20000, 20000, 2, 2))}, 1.0};   // a speck 20 mm off
        const rf::FullWave speck = rf::fullWaveOf(mesh, pair, stackOf(9.8), ports, {5e9}, 1e-6, &control);
        const rf::FullWave air = rf::fullWaveOf(mesh, pair, stackOf(1), ports, {5e9});
        QVERIFY2(speck.ok() && air.ok(), qPrintable(why(speck) + why(air)));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                QVERIFY2(std::abs(speck.s.at(0).at(i).at(j) - air.s.at(0).at(i).at(j)) < 1e-6,
                         qPrintable(QStringLiteral("S%1%2 (%3, %4) against the layer as air's (%5, %6)").arg(i + 1).arg(j + 1)
                                        .arg(speck.s.at(0).at(i).at(j).real()).arg(speck.s.at(0).at(i).at(j).imag())
                                        .arg(air.s.at(0).at(i).at(j).real()).arg(air.s.at(0).at(i).at(j).imag())));
    }

    // A metal solved as its two faces (its "Solved as"): a sheet at its
    // bottom and one at its top, joined along its edges by its walls, each
    // face with its slab's surface impedance and the two coupled through
    // the metal. Its walls hold field in the air beside them, and its
    // current shares its faces as the field has it.
    // A metal ground's loss, where it is asked for in the full wave too
    // (the ground's "Its loss in the full-wave solve"): the plane is still a
    // perfect one to the fields, and loses on the current the runs' mirror
    // images carry, spread across each cross-section as a 2D solve spreads
    // it. A copper microstrip on 100 µm of alumina over a copper plane: its
    // ground's loss per metre the quasi-static extraction's share of it
    // within 3 % at 10 and 30 GHz (3.31 against 3.34 dB/m, 5.81 against
    // 5.79). Not asked for, the answer is the perfect plane's exactly, and
    // said; the compressed solve's the dense one's.
    void aMetalGroundsLossIsCountedWhereAsked()
    {
        const rf::Stack perfect = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        rf::Stack metal = perfect;
        metal.layers[0].variant = QStringLiteral("metal");
        metal.layers[0].sigma = 5.8e7;
        rf::Stack counted = metal;
        counted.layers[0].lossInFullWave = true;
        const QList<double> fs = {10e9, 30e9};
        const auto lineOf = [](double l) { return QList<rf::Conductor>{strip(0, -47.5, l, 95)}; };
        const auto solve = [&](const rf::Stack& st, double l, rf::FullWaveControl::Matrix matrix = rf::FullWaveControl::Matrix::Dense) {
            const QList<rf::Conductor> line = lineOf(l);
            rf::FullWaveControl control;
            control.matrix = matrix;
            return rf::fullWaveOf(meshed(line, 6, 100e-6), line, st,
                                  {edgePort(QPointF(0, 0), QStringLiteral("M1"), QPointF(-1, 0)), edgePort(QPointF(l, 0), QStringLiteral("M1"), QPointF(1, 0))},
                                  fs, 1e-6, &control);
        };
        const auto kept = [](const rf::FullWave& w, int k) { return std::norm(w.s.at(k).at(0).at(0)) + std::norm(w.s.at(k).at(1).at(0)); };

        // Not asked for: the perfect plane's answer, and said.
        const rf::FullWave asPerfect = solve(perfect, 4000), off = solve(metal, 4000);
        QVERIFY2(asPerfect.ok() && off.ok(), qPrintable(off.problems.join(" | ")));
        for (int k = 0; k < fs.size(); ++k) QVERIFY(std::abs(off.s.at(k).at(1).at(0) - asPerfect.s.at(k).at(1).at(0)) < 1e-12);
        QVERIFY2(says(off.lines, "its loss is not counted here"), qPrintable(off.lines.join(" | ")));
        QVERIFY2(!says(asPerfect.lines, "its loss is not counted here"), qPrintable(asPerfect.lines.join(" | ")));

        // Asked for: said, passive and reciprocal, and its loss per metre
        // the quasi-static extraction's share of the ground.
        const rf::FullWave on = solve(counted, 4000);
        QVERIFY2(on.ok(), qPrintable(on.problems.join(" | ")));
        QVERIFY2(says(on.lines, "The ground plane's own loss"), qPrintable(on.lines.join(" | ")));
        QVERIFY2(on.gain <= 1e-9 && on.asymmetry < 1e-9, qPrintable(QStringLiteral("%1 %2").arg(on.gain).arg(on.asymmetry)));
        const QList<rf::Conductor> piece = lineOf(4000);
        const rf::Extraction e = rf::extract(meshed(piece, 6, 100e-6), piece, metal);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        for (int k = 0; k < fs.size(); ++k) {
            QList<QList<double>> ground;
            rf::resistancePerMetre(e, fs.at(k), &ground);
            const rf::LineParameters lp = rf::lineParameters(e, 0, 4000e-6, fs.at(k));
            QVERIFY(!ground.isEmpty() && lp.ok());
            const double want = 20 / std::log(10.0) * ground.at(0).at(0) / (2 * lp.z0);   // dB/m
            const double got = -10 * std::log10(kept(on, k) / kept(off, k)) / 4000e-6;
            qWarning().noquote() << QStringLiteral("%1 GHz: the ground's loss %2 dB/m, the quasi-static extraction's %3")
                                        .arg(fs.at(k) / 1e9).arg(got, 0, 'f', 3).arg(want, 0, 'f', 3);
            QVERIFY2(std::abs(got / want - 1) < 0.03, qPrintable(QStringLiteral("%1 against %2 dB/m").arg(got).arg(want)));
        }

        // The compressed solve: its operator the ground's whole, its near
        // field's LU the near runs' - the same answer.
        const rf::FullWave held = solve(counted, 4000, rf::FullWaveControl::Matrix::Compressed);
        QVERIFY2(held.ok(), qPrintable(held.problems.join(" | ")));
        for (int k = 0; k < fs.size(); ++k)
            QVERIFY2(std::abs(held.s.at(k).at(1).at(0) - on.s.at(k).at(1).at(0)) < 1e-5,
                     qPrintable(QString::number(std::abs(held.s.at(k).at(1).at(0) - on.s.at(k).at(1).at(0)))));
    }

    void aMetalSolvedAsItsTwoFacesHoldsItsWallsFieldAndSharesItsCurrent()
    {
        const double h = 100e-6, w = 100, sigma = 5.8e7, t = 3e-6;
        // (A copper metal for its loss, and a perfect one of the same
        //  thickness for the line's C and L: at 100 MHz copper's current is
        //  still spread by its resistance, a fifth of w L, which puts L 2 to
        //  3 % over the charge's 1/(c0^2 C0) as a sheet or as its faces.)
        const auto asFaces = [](rf::Stack s) {
            s.layers.last().twoSheets = true;
            return s;
        };
        const rf::Stack copper = grounded(9.8, h, 0, t, sigma), perfect = grounded(9.8, h, 0, t, 0);
        // (A sanitized build solves lines of 1000 and 1500 µm, whose ends
        //  cancel in the low frequencies' differences as the longer ones'
        //  do, and leaves out the copper's loss at 10 GHz and its own
        //  inductance at 2 GHz - the two-line method wants twenty substrate
        //  heights - which the Release builds hold to. A line of two faces
        //  is twice the unknowns, its walls' kernels and three pairs of
        //  heights, and this function was two minutes of a sanitized build.)
        const bool slow = slowBuild();
        const double l1 = slow ? 1000 : 2000, l2 = slow ? 1500 : 3000;
        const QList<double> fs = slow ? QList<double>{1e7} : QList<double>{1e7, 10e9, 2e9};
        const rf::FullWave sa = slow ? rf::FullWave() : line(copper, l1, w, 4, 100e-6, 4, fs);
        const rf::FullWave sb = slow ? rf::FullWave() : line(copper, l2, w, 4, 100e-6, 4, fs);
        const rf::FullWave fa = line(asFaces(copper), l1, w, 4, 100e-6, 4, fs);
        const rf::FullWave fb = line(asFaces(copper), l2, w, 4, 100e-6, 4, fs);
        QVERIFY2((slow || (sa.ok() && sb.ok())) && fa.ok() && fb.ok(), qPrintable(why(sa) + why(sb) + why(fa) + why(fb)));
        // The mesh as given: its cells, and the runs between them a sheet has.
        const rf::Mesh given = meshed({strip(0, 0, l1, w)}, 4, 100e-6);
        const int own = int(given.cells.size()), sheetRuns = given.cost.unknowns;
        // Solved as two sheets and the walls between them, said; handed
        // back on the mesh as given - its own cells, and a run for each of
        // the sheet's.
        QVERIFY2(says(fa.lines, "M1 is solved as its two faces"), qPrintable(fa.lines.join(" | ")));
        QVERIFY2(says(fa.lines, "walls of the metals solved as their two faces"), qPrintable(fa.lines.join(" | ")));
        QVERIFY2(fa.runs > 2 * sheetRuns && fa.cells == 2 * own, qPrintable(QStringLiteral("%1 runs over %2 cells, as a sheet %3 over %4")
                                                                              .arg(fa.runs).arg(fa.cells).arg(sheetRuns).arg(own)));
        QCOMPARE(int(fa.geometry.size()), sheetRuns);
        QCOMPARE(int(fa.currents.at(0).at(0).size()), sheetRuns);
        const QHash<int, double> density = rf::currentDensity(fa, 0, 0);
        QVERIFY(!density.isEmpty());
        for (auto it = density.cbegin(); it != density.cend(); ++it) QVERIFY2(it.key() < own, qPrintable(QString::number(it.key())));
        // Its ports drive both faces of the face they are on, half to each.
        QVERIFY2(says(fa.portsSaid, "half of it on M1's top face"), qPrintable(fa.portsSaid.join(" | ")));

        // 10 MHz: direct current, through the whole metal however the faces
        // share it - the faces coupled through it, which as two sheets
        // apart was half (measured 1.4e-3, as the sheet's).
        const LowFrequency df = lowFrequency(fa, fb, 0, l1 * 1e-6, l2 * 1e-6);
        const double rDc = 1 / (sigma * w * 1e-6 * t);
        qWarning("R' at 10 MHz: as its faces %.5g Ohm/m, 1/(sigma W t) %.5g", df.rPer, rDc);
        QVERIFY2(std::abs(df.rPer / rDc - 1) < 5e-3, qPrintable(QStringLiteral("R' %1 Ohm/m, %2").arg(df.rPer).arg(rDc)));
        // And the current through the line's middle, of both faces folded
        // into the sheet's runs, is what charges the line beyond it: half
        // the ampere at 10 MHz with the far port open, as the sheet's
        // (measured 1e-6).
        const double middle = l1 / 2 * 1e-6;
        const auto through = [middle](const rf::FullWave& fw) {
            Complex sum(0, 0);
            for (int r = 0; r < fw.geometry.size(); ++r) {
                const rf::Filament& f = fw.geometry.at(r);
                if (f.z0 != f.z1 || !((f.from.x() - middle) * (f.to.x() - middle) < 0)) continue;
                sum += (f.to.x() > f.from.x() ? 1.0 : -1.0) * fw.currents.at(0).at(0).at(r);
            }
            return sum;
        };
        qWarning("at 10 MHz through the middle: %.6f A as its faces", std::abs(through(fa)));
        QVERIFY2(std::abs(std::abs(through(fa)) - 0.5) < 1e-3, qPrintable(QStringLiteral("%1 A").arg(std::abs(through(fa)))));
        if (!slow)
            QVERIFY2(std::abs(through(fa) / through(sa) - 1.0) < 1e-3,
                     qPrintable(QStringLiteral("%1 A, as a sheet %2").arg(std::abs(through(fa))).arg(std::abs(through(sa)))));

        // 100 MHz, of the perfect metal: the line per metre as the
        // quasi-static extraction of the same two faces has it, C' to its
        // charge and L' within the two discretizations' 1.5 % (measured
        // -4e-4 and -1.46 %: the full wave's walls carry current, the
        // extraction's L is its vacuum charge's); and the metal's thickness,
        // which lowers eps_eff and Z0 - Hammerstad and Jensen's thickness
        // correction 1.92 and 1.49 %, as a 2D solve of the whole thickness
        // has them (1.84 and 1.47): each within half a point of it (measured
        // 2.34 and 1.53 full wave with its walls' current, the extraction
        // 1.48 and 1.13).
        rf::Extraction ps, pf;
        const rf::FullWave pa = line(perfect, l1, w, 4, 100e-6, 4, {1e8}, &ps);
        const rf::FullWave pb = line(perfect, l2, w, 4, 100e-6, 4, {1e8});
        const QList<double> ps2 = slow ? QList<double>{1e8} : QList<double>{1e8, 2e9};
        const rf::FullWave qa = line(asFaces(perfect), l1, w, 4, 100e-6, 4, ps2, &pf);
        const rf::FullWave qb = line(asFaces(perfect), l2, w, 4, 100e-6, 4, ps2);
        QVERIFY2(pa.ok() && pb.ok() && qa.ok() && qb.ok(), qPrintable(why(pa) + why(pb) + why(qa) + why(qb)));
        QVERIFY(!says(pa.lines, "two faces") && !says(pa.portsSaid, "top face"));
        const LowFrequency ls = lowFrequency(pa, pb, 0, l1 * 1e-6, l2 * 1e-6), lf = lowFrequency(qa, qb, 0, l1 * 1e-6, l2 * 1e-6);
        const rf::LineParameters lps = rf::lineParameters(ps, 0, l1 * 1e-6), lpf = rf::lineParameters(pf, 0, l1 * 1e-6);
        QVERIFY2(lps.ok() && lpf.ok(), qPrintable((lps.problems + lpf.problems).join(" | ")));
        const double epsSheet = ls.cPer * ls.lPer * kC0 * kC0, epsFaces = lf.cPer * lf.lPer * kC0 * kC0;
        const double zSheet = std::sqrt(ls.lPer / ls.cPer), zFaces = std::sqrt(lf.lPer / lf.cPer);
        qWarning("100 MHz: C' %.6g pF/m vs the extraction's %.6g (%.2e); L' %.6g nH/m vs %.6g (%.2e); eps_eff %.4f as a sheet, "
                 "%.4f as its faces (%.2f %%), the extraction's %.4f and %.4f (%.2f %%); Z0 %.3f, %.3f (%.2f %%), the "
                 "extraction's %.3f, %.3f (%.2f %%)",
                 lf.cPer * 1e12, lpf.c * 1e12, lf.cPer / lpf.c - 1, lf.lPer * 1e9, lpf.l * 1e9, lf.lPer / lpf.l - 1, epsSheet,
                 epsFaces, 100 * (epsFaces / epsSheet - 1), lps.epsilonEff, lpf.epsilonEff, 100 * (lpf.epsilonEff / lps.epsilonEff - 1),
                 zSheet, zFaces, 100 * (zFaces / zSheet - 1), lps.z0, lpf.z0, 100 * (lpf.z0 / lps.z0 - 1));
        QVERIFY2(std::abs(lf.cPer / lpf.c - 1) < 1e-3, qPrintable(QStringLiteral("C' %1 F/m, the extraction %2").arg(lf.cPer).arg(lpf.c)));
        QVERIFY2(std::abs(lf.lPer / lpf.l - 1) < 0.015, qPrintable(QStringLiteral("L' %1 H/m, the extraction %2").arg(lf.lPer).arg(lpf.l)));
        for (const auto& [now, was, closed] : {std::tuple(epsFaces, epsSheet, 1.92), std::tuple(lpf.epsilonEff, lps.epsilonEff, 1.92),
                                               std::tuple(zFaces, zSheet, 1.49), std::tuple(lpf.z0, lps.z0, 1.49)})
            QVERIFY2(std::abs(100 * (1 - now / was) - closed) < 0.5,
                     qPrintable(QStringLiteral("%1 as its faces, %2 as a sheet: %3 % lower, Hammerstad and Jensen's %4 %")
                                    .arg(now).arg(was).arg(100 * (1 - now / was)).arg(closed)));

        if (slow) return;
        // 10 GHz: the current through the faces as the field has it - more
        // on the face toward the ground, 56 % to 44 % where the 2D solve of
        // the current through the metal has 59 to 41, and as much drawn into
        // the outer cells as it has, which a sheet's is not - and the loss
        // that solve's 219 Ohm/m (measured +15.5 % on four cells across, the
        // sheet's +18.5 %).
        const rf::LineParameters lp = rf::lineParameters(ps, 0, l1 * 1e-6);
        const double beta = 2 * M_PI * 10e9 / kC0 * std::sqrt(lp.epsilonEff);
        const TwoLine ws = twoLine(chainOf(zOf(sa, 1)), chainOf(zOf(sb, 1)), l1 * 1e-6, l2 * 1e-6, beta);
        const TwoLine wf = twoLine(chainOf(zOf(fa, 1)), chainOf(zOf(fb, 1)), l1 * 1e-6, l2 * 1e-6, beta);
        const double eddy = 219.0 / (2 * lp.z0);
        qWarning("10 GHz: alpha %.4g Np/m as a sheet (%.3f of the 2D solve's), %.4g as its faces (%.3f)", ws.gamma.real(),
                 ws.gamma.real() / eddy - 1, wf.gamma.real(), wf.gamma.real() / eddy - 1);
        QVERIFY2(std::abs(wf.gamma.real() / eddy - 1) < 0.2,
                 qPrintable(QStringLiteral("alpha %1 Np/m, the 2D solve %2").arg(wf.gamma.real()).arg(eddy)));

        // 2 GHz, two skin depths thick: the copper's own inductance - L'
        // over the perfect metal's - that solve's 1.46 %, its edges' share
        // with their reactance their resistance, as a thick metal's is.
        const double beta2 = 2 * M_PI * 2e9 / kC0 * std::sqrt(lp.epsilonEff);
        const TwoLine cu = twoLine(chainOf(zOf(fa, 2)), chainOf(zOf(fb, 2)), l1 * 1e-6, l2 * 1e-6, beta2);
        const TwoLine pec = twoLine(chainOf(zOf(qa, 1)), chainOf(zOf(qb, 1)), l1 * 1e-6, l2 * 1e-6, beta2);
        const double internal = (cu.z0 * cu.gamma).imag() / (pec.z0 * pec.gamma).imag() - 1;
        qWarning("2 GHz: L' of the copper over the perfect metal's, as its faces, %.4f (the 2D solve's 0.0146)", internal);
        QVERIFY2(std::abs(internal / 0.0146 - 1) < 0.25, qPrintable(QStringLiteral("%1, the 2D solve's 0.0146").arg(internal)));
    }

    // Lines on two metals, one over the other: every pair of heights its
    // own Green's functions, and at low frequency the two nets' Maxwell
    // matrix phase B's.
    void linesOnTwoMetalsAreSolvedTogether()
    {
        const rf::Stack two = twoMetals();
        rf::Conductor upper = strip(0, 50, 600, 100);
        upper.layer = QStringLiteral("M2");
        const QList<rf::Conductor> conductors{strip(0, 0, 600, 100), upper};
        const rf::Mesh mesh = meshed(conductors, 4, 50e-6);
        const rf::Extraction e = rf::extract(mesh, conductors, two);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        QCOMPARE(e.names.size(), 2);
        // Each line's two ends, where only its own edge is.
        const QList<QPointF> ports{QPointF(0, 25), QPointF(600, 25), QPointF(0, 125), QPointF(600, 125)};
        const rf::FullWave fw = rf::fullWaveOf(mesh, conductors, two, ports, {1e8});
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        QVERIFY(says(fw.lines, "2 metal height"));
        Eigen::Matrix4cd z;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j) z(i, j) = fw.z[0][i][j];
        const Eigen::Matrix4cd y = z.inverse();
        const double w = 2 * M_PI * 1e8;
        // Each net's ports at one voltage: its block of Y summed.
        const int lower = e.names.at(0).contains(QStringLiteral("M1")) ? 0 : 1;
        for (int a = 0; a < 2; ++a)
            for (int b = 0; b < 2; ++b) {
                const double c = y.block(2 * a, 2 * b, 2, 2).sum().imag() / w;
                const int i = a == 0 ? lower : 1 - lower, j = b == 0 ? lower : 1 - lower;
                const double want = e.maxwell.at(i).at(j);
                qWarning("C[%d][%d] %.6g pF, phase B %.6g (%.2e)", a, b, c * 1e12, want * 1e12, c / want - 1);
                // To 2.5e-3 (measured 6.8e-4 to 1.44e-3): phase B leaves its
                // potential matrix as it is, where this solve makes it
                // symmetric, and on two metals whose cells do not line up
                // that alone is a part in a thousand - made symmetric, phase
                // B met this to 5e-4. A Green's function of the wrong pair
                // of heights is tens of per cent.
                QVERIFY2(std::abs(c / want - 1) < 2.5e-3,
                         qPrintable(QStringLiteral("C[%1][%2] %3 pF, phase B %4").arg(a).arg(b).arg(c * 1e12).arg(want * 1e12)));
            }
    }

    // A junction of three lines: reciprocal whatever it is made of, and
    // passive - lossy, it gives back less than it is given; lossless, all
    // of it but what it radiates.
    void aJunctionIsReciprocalAndPassive()
    {
        rf::Conductor tee;
        tee.layer = QStringLiteral("M1");
        tee.outline = QPolygonF({QPointF(0, 0), QPointF(1000, 0), QPointF(1000, 100), QPointF(550, 100), QPointF(550, 600),
                                 QPointF(450, 600), QPointF(450, 100), QPointF(0, 100)});
        const QList<rf::Conductor> conductors{tee};
        const rf::Mesh mesh = meshed(conductors, 3, 100e-6);
        const QList<QPointF> ports{QPointF(0, 50), QPointF(1000, 50), QPointF(500, 600)};
        for (const bool lossy : {true, false}) {
            const rf::Stack stack = lossy ? grounded(9.8, 100e-6, 0.02, 2e-6, 5.8e7) : grounded(9.8, 100e-6);
            const rf::FullWave fw = rf::fullWaveOf(mesh, conductors, stack, ports, {12e9});
            QVERIFY2(fw.ok(), qPrintable(why(fw)));
            QCOMPARE(fw.z.size(), 1);
            QCOMPARE(fw.z.first().size(), 3);
            Eigen::Matrix3cd z, s;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) {
                    z(i, j) = fw.z[0][i][j];
                    s(i, j) = fw.s[0][i][j];
                }
            const double asymmetry = (z - z.transpose()).norm() / z.norm();
            // What it gives back of a wave in at each port: the least
            // eigenvalue of I - S^H S is the least it keeps.
            const Eigen::Matrix3cd kept = Eigen::Matrix3cd::Identity() - s.adjoint() * s;
            const Eigen::SelfAdjointEigenSolver<Eigen::Matrix3cd> eig(kept);
            const double least = eig.eigenvalues().minCoeff(), most = eig.eigenvalues().maxCoeff();
            qWarning("%s: %d runs, asymmetry %.2e, kept %.3g to %.3g; |S11| %.4f |S21| %.4f |S31| %.4f", lossy ? "lossy" : "lossless",
                     fw.runs, asymmetry, least, most, std::abs(s(0, 0)), std::abs(s(1, 0)), std::abs(s(2, 0)));
            QVERIFY2(asymmetry < 1e-12, qPrintable(QStringLiteral("Z asymmetric by %1").arg(asymmetry)));
            QVERIFY2(least > -1e-9, qPrintable(QStringLiteral("gives back more than it is given: %1").arg(least)));
            if (lossy) QVERIFY2(least > 1e-3, qPrintable(QStringLiteral("a lossy junction keeps %1").arg(least)));
            else QVERIFY2(most < 0.02, qPrintable(QStringLiteral("a lossless junction keeps %1").arg(most)));
        }
    }

    // The current it returns: of the first port at the last frequency,
    // one per run. At low frequency a line's current is what charges the
    // line beyond: half of it at the middle, by symmetry, and all of it at
    // the near end.
    void theCurrentIsWhatChargesTheLineBeyond()
    {
        const double length = 600, w = 100;
        const rf::FullWave fw = line(grounded(9.8, 100e-6), length, w, 4, 50e-6, 4, {1e8});
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        QCOMPARE(fw.currents.size(), 1);
        QCOMPARE(fw.currents.first().size(), 2);
        QCOMPARE(fw.currents.first().first().size(), fw.runs);
        QCOMPARE(fw.geometry.size(), fw.runs);
        QCOMPARE(fw.ends.size(), fw.runs);
        const QList<Complex>& current = fw.currents.first().first();
        // The current across a line x = at (µm): the runs along x that cross it.
        const auto across = [&fw, &current](double at) {
            Complex sum(0, 0);
            for (int r = 0; r < fw.geometry.size(); ++r) {
                const rf::Filament& f = fw.geometry.at(r);
                const double x0 = std::min(f.from.x(), f.to.x()) * 1e6, x1 = std::max(f.from.x(), f.to.x()) * 1e6;
                if (x0 < at && x1 > at) sum += current.at(r) * (f.to.x() > f.from.x() ? 1.0 : -1.0);
            }
            return sum;
        };
        // (Between the first two columns of cells' centres, 12.5 and 37.5 µm
        //  in from either end.)
        const Complex middle = across(length / 2), nearEnd = across(25), farEnd = across(length - 25);
        qWarning("current at the middle %.6f %+.2ej, near the driven end %.4f, near the open one %.4f", middle.real(), middle.imag(),
                 nearEnd.real(), farEnd.real());
        QVERIFY2(std::abs(middle - 0.5) < 1e-4, qPrintable(QStringLiteral("%1 %2j at the middle").arg(middle.real()).arg(middle.imag())));
        QVERIFY2(nearEnd.real() > 0.9 && nearEnd.real() <= 1 + 1e-9, qPrintable(QStringLiteral("%1 near the driven end").arg(nearEnd.real())));
        QVERIFY2(std::abs(farEnd) < 0.1, qPrintable(QStringLiteral("%1 near the open end").arg(farEnd.real())));
    }

    // The model's own ports: an edge port keeps to the metal it names and
    // to the face it says it faces; an internal port drives the cell under
    // it, against the ground or against the cell under it on another metal.
    void itsPortsAreTheModelsOwn()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> one{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(one, 4, 50e-6);
        // At the corner: facing -x drives the strip's end, -y its side.
        const rf::FullWave end = rf::fullWaveOf(mesh, one, stack, {edgePort(QPointF(0, 0), QString(), QPointF(-1, 0))}, {1e9});
        const rf::FullWave side = rf::fullWaveOf(mesh, one, stack, {edgePort(QPointF(0, 0), QString(), QPointF(0, -1))}, {1e9});
        QVERIFY2(end.ok() && side.ok(), qPrintable(why(end) + why(side)));
        const int across = cellsDriven(end.portsSaid.value(0)), along = cellsDriven(side.portsSaid.value(0));
        qWarning("at the corner: %d cells facing -x, %d facing -y", across, along);
        QVERIFY2(across > 0 && along > 2 * across, qPrintable(end.portsSaid.join(" | ") + " / " + side.portsSaid.join(" | ")));
        // And the very faces: each the same port as one in the middle of
        // that face, which no facing need tell apart.
        const rf::FullWave endMiddle = rf::fullWaveOf(mesh, one, stack, {edgePort(QPointF(0, 50))}, {1e9});
        const rf::FullWave sideMiddle = rf::fullWaveOf(mesh, one, stack, {edgePort(QPointF(300, 0))}, {1e9});
        QVERIFY2(endMiddle.ok() && sideMiddle.ok(), qPrintable(why(endMiddle) + why(sideMiddle)));
        QVERIFY(std::abs(end.z[0][0][0] - endMiddle.z[0][0][0]) < 1e-12 * std::abs(endMiddle.z[0][0][0]));
        QVERIFY(std::abs(side.z[0][0][0] - sideMiddle.z[0][0][0]) < 1e-12 * std::abs(sideMiddle.z[0][0][0]));

        // A strip on M1 under a wider one on M2, their ends one over the
        // other: the port keeps to the metal it names.
        const rf::Stack two = twoMetals();
        rf::Conductor wide = strip(0, 0, 600, 300);
        wide.layer = QStringLiteral("M2");
        const QList<rf::Conductor> pair{strip(0, 0, 600, 100), wide};
        const rf::Mesh both = meshed(pair, 4, 50e-6);
        const rf::FullWave onM1 = rf::fullWaveOf(both, pair, two, {edgePort(QPointF(0, 50), QStringLiteral("M1"))}, {1e9});
        const rf::FullWave onM2 = rf::fullWaveOf(both, pair, two, {edgePort(QPointF(0, 50), QStringLiteral("M2"))}, {1e9});
        QVERIFY2(onM1.ok() && onM2.ok(), qPrintable(why(onM1) + why(onM2)));
        qWarning("on M1 %d cells, on M2 %d", cellsDriven(onM1.portsSaid.value(0)), cellsDriven(onM2.portsSaid.value(0)));
        QVERIFY2(cellsDriven(onM2.portsSaid.value(0)) > cellsDriven(onM1.portsSaid.value(0)),
                 qPrintable(onM1.portsSaid.join(" | ") + " / " + onM2.portsSaid.join(" | ")));

        // An internal port to the ground in the middle of the strip: at low
        // frequency the strip is one potential, and it sees its whole C.
        const double w = 2 * M_PI * 1e8;
        const rf::Extraction e = rf::extract(mesh, one, stack);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        const rf::FullWave middle = rf::fullWaveOf(mesh, one, stack, {internalPort(QPointF(300, 50), QStringLiteral("M1"))}, {1e8});
        QVERIFY2(middle.ok(), qPrintable(why(middle)));
        QVERIFY(says(middle.portsSaid, "against the ground"));
        const double c = (1.0 / middle.z[0][0][0]).imag() / w;
        qWarning("an internal port to the ground: C %.6g pF, phase B %.6g (%.2e)", c * 1e12, e.selfCapacitance(0) * 1e12,
                 c / e.selfCapacitance(0) - 1);
        QVERIFY2(std::abs(c / e.selfCapacitance(0) - 1) < 1e-3,
                 qPrintable(QStringLiteral("C %1 pF, phase B %2").arg(c * 1e12).arg(e.selfCapacitance(0) * 1e12)));

        // And between two plates, one over the other: the capacitance between
        // two conductors that hold no charge between them, of phase B's
        // Maxwell matrix (Caa Cbb - Cab^2)/(Caa + Cbb + 2 Cab).
        rf::Conductor upper = strip(0, 0, 300, 300);
        upper.layer = QStringLiteral("M2");
        const QList<rf::Conductor> plates{strip(0, 0, 300, 300), upper};
        const rf::Mesh pm = meshed(plates, 4, 50e-6);
        const rf::Extraction pe = rf::extract(pm, plates, two);
        QVERIFY2(pe.ok() && pe.maxwell.size() == 2, qPrintable(pe.problems.join(" | ")));
        const double caa = pe.maxwell[0][0], cbb = pe.maxwell[1][1], cab = 0.5 * (pe.maxwell[0][1] + pe.maxwell[1][0]);
        const double between = (caa * cbb - cab * cab) / (caa + cbb + 2 * cab);
        const rf::FullWave across2 =
            rf::fullWaveOf(pm, plates, two, {internalPort(QPointF(150, 150), QStringLiteral("M2"), QStringLiteral("M1"))}, {1e8});
        QVERIFY2(across2.ok(), qPrintable(why(across2)));
        QVERIFY(says(across2.portsSaid, "on M1"));
        const double cp = (1.0 / across2.z[0][0][0]).imag() / w;
        qWarning("between the plates: C %.6g pF, of phase B's matrix %.6g (%.2e)", cp * 1e12, between * 1e12, cp / between - 1);
        QVERIFY2(std::abs(cp / between - 1) < 3e-3, qPrintable(QStringLiteral("C %1 pF, phase B %2").arg(cp * 1e12).arg(between * 1e12)));

        // An internal port on no cell of its metal, and against its own cell.
        QVERIFY(says(rf::fullWaveOf(mesh, one, stack, {internalPort(QPointF(300, 50), QStringLiteral("M7"))}, {1e9}).problems,
                     "over no cell"));
        QVERIFY(says(rf::fullWaveOf(mesh, one, stack, {internalPort(QPointF(300, 50), QStringLiteral("M1"), QStringLiteral("M1"))},
                                    {1e9}).problems,
                     "to drive against"));
    }

    // Each port into its own reference: Kurokawa's power waves, against
    // the two-port's closed form; and a solve's S is of its ports' own.
    void eachPortIsReferredToItsOwnImpedance()
    {
        const Complex z11(30, 5), z12(10, -2), z22(70, 20);
        const double r1 = 50, r2 = 25;
        const QList<QList<Complex>> s = rf::scatteringOf({{z11, z12}, {z12, z22}}, QList<double>{r1, r2});
        const Complex d = (z11 + r1) * (z22 + r2) - z12 * z12;
        const Complex want11 = ((z11 - r1) * (z22 + r2) - z12 * z12) / d, want22 = ((z11 + r1) * (z22 - r2) - z12 * z12) / d;
        const Complex want21 = 2.0 * z12 * std::sqrt(r1 * r2) / d;
        QVERIFY(std::abs(s[0][0] - want11) < 1e-14 && std::abs(s[1][1] - want22) < 1e-14);
        QVERIFY(std::abs(s[1][0] - want21) < 1e-14 && std::abs(s[0][1] - want21) < 1e-14);
        // One reference is the old (Z - Z0)(Z + Z0)^-1.
        const QList<QList<Complex>> same = rf::scatteringOf({{z11, z12}, {z12, z22}}, QList<double>{50, 50});
        const QList<QList<Complex>> plain = rf::scatteringOf({{z11, z12}, {z12, z22}}, 50.0);
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) QVERIFY(std::abs(same[i][j] - plain[i][j]) < 1e-15);
        QVERIFY(rf::scatteringOf({{z11}}, QList<double>{50, 50}).isEmpty());

        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> one{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(one, 4, 50e-6);
        const rf::FullWave fw = rf::fullWaveOf(
            mesh, one, stack, {edgePort(QPointF(0, 50), QString(), QPointF(), 50), edgePort(QPointF(600, 50), QString(), QPointF(), 25)},
            {5e9});
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        QCOMPARE(fw.references, (QList<double>{50, 25}));
        QCOMPARE(fw.portNames, (QStringList{QStringLiteral("P1"), QStringLiteral("P2")}));
        const QList<QList<Complex>> own = rf::scatteringOf(fw.z[0], QList<double>{50, 25});
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) QVERIFY(std::abs(fw.s[0][i][j] - own[i][j]) < 1e-15);
        // A reference of nothing at one port is refused, naming it.
        rf::FullWavePort bad = edgePort(QPointF(600, 50), QString(), QPointF(), 0);
        bad.name = QStringLiteral("Out");
        QVERIFY(says(rf::fullWaveOf(mesh, one, stack, {edgePort(QPointF(0, 50)), bad}, {5e9}).problems, "Out"));
    }

    // A sweep's frequencies are solved side by side - the answer the same
    // on one thread as on several -, counted as they are done, and stopped
    // when asked.
    void aSweepIsSolvedSideBySideAndCanBeStopped()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> one{strip(0, 0, 600, 100)};
        const rf::Mesh mesh = meshed(one, 4, 50e-6);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50)), edgePort(QPointF(600, 50))};
        const QList<double> fs{1e9, 4e9, 9e9};
        std::atomic_int done{0};
        rf::FullWaveControl alone;
        alone.threads = 1;
        alone.done = &done;
        const rf::FullWave a = rf::fullWaveOf(mesh, one, stack, ports, fs, 1e-6, &alone);
        QVERIFY2(a.ok(), qPrintable(why(a)));
        QCOMPARE(a.threads, 1);
        QCOMPARE(done.load(), 3);
        rf::FullWaveControl several;
        several.threads = 3;
        const rf::FullWave b = rf::fullWaveOf(mesh, one, stack, ports, fs, 1e-6, &several);
        QVERIFY2(b.ok(), qPrintable(why(b)));
        QCOMPARE(b.threads, 3);
        QCOMPARE(b.frequencies, fs);
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) QCOMPARE(b.z[k][i][j], a.z[k][i][j]);
        // Reciprocal and passive by its own checks.
        QVERIFY2(b.asymmetry < 1e-12 && b.gain < 1e-9, qPrintable(QStringLiteral("%1 %2").arg(b.asymmetry).arg(b.gain)));
        // Stopped before it began: nothing, and said.
        std::atomic_bool stop{true};
        rf::FullWaveControl stopped;
        stopped.stop = &stop;
        const rf::FullWave c = rf::fullWaveOf(mesh, one, stack, ports, fs, 1e-6, &stopped);
        QVERIFY(!c.ok() && c.z.isEmpty() && says(c.problems, "Stopped, 0 of 3"));
    }

    // A frequency's fill shared out among the threads the frequencies at a
    // time leave it - its Green's functions' tables a distance to a thread,
    // its system's columns and P's - is the same to the last digit as on
    // one thread: a copper line solved as its two faces (each face's twin,
    // the walls' vias between them), shorted to the ground by a via at its
    // far end, driven at its edge and at its middle (the ports' paths up
    // from the ground), its runs along it and across it. (A sanitized build
    // solves it as a sheet, at one frequency, on one thread and four, and
    // leaves out the compressed solve: the faces' three pairs of heights and
    // two vias' kernels, made afresh for each solve, were 101 s of it here.)
    void aFrequencysFillIsTheSameOnAnyNumberOfThreads()
    {
        const bool slow = slowBuild();
        rf::Stack stack = withVia(grounded(9.8, 100e-6, 0, 3e-6, 5.8e7), QStringLiteral("V0"), QStringLiteral("ground"),
                                  QStringLiteral("M1"));
        stack.layers[2].twoSheets = !slow;
        const QList<rf::Conductor> shorted = {strip(0, 0, 1000, 100), on(QStringLiteral("V0"), 900, 0, 100, 100)};
        const rf::Mesh mesh = meshed(shorted, 2, 200e-6);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50)), internalPort(QPointF(500, 50), QStringLiteral("M1"))};
        const QList<double> fs = slow ? QList<double>{6e9} : QList<double>{2e9, 9e9};
        const auto solve = [&mesh, &shorted, &stack, &ports, &fs](int threads) {
            // (Its Green's functions made afresh, as many a solve's first
            //  frequencies' are: kept from the solve before, each is made
            //  sooner than a thread starts.)
            rf::forgetGreens();
            rf::FullWaveControl control;
            control.threads = threads;
            return rf::fullWaveOf(mesh, shorted, stack, ports, fs, 1e-6, &control);
        };
        // (Their work dealt, which a loaded machine's late threads otherwise
        //  missed - 0 columns made elsewhere -, and the LU Eigen's:
        //  fillAloneChecked().)
        const auto fillAlone = fillAloneChecked();
        const rf::FillShared before = rf::fillShared();
        const rf::FullWave alone = solve(1);
        QVERIFY2(alone.ok(), qPrintable(why(alone)));
        QCOMPARE(alone.threads, 1);
        QCOMPARE(rf::fillShared().greens, before.greens);
        QCOMPARE(rf::fillShared().columns, before.columns);
        QVERIFY2(!alone.compressed && (slow || says(alone.lines, "walls of the metals solved as their two faces"))
                     && says(alone.lines, "of them to the ground") && says(alone.lines, "path(s) of their own"),
                 qPrintable(alone.lines.join(" | ")));
        // On four threads, each frequency its own share of them, and on
        // seven - more than share out evenly.
        for (const int threads : slow ? QList<int>{4} : QList<int>{4, 7}) {
            const rf::FillShared was = rf::fillShared();
            const rf::FullWave shared = solve(threads);
            QVERIFY2(shared.ok(), qPrintable(why(shared)));
            const int side = int(fs.size());
            QCOMPARE(shared.threads, side * (threads / side));
            QVERIFY2(rf::fillShared().greens > was.greens && rf::fillShared().columns > was.columns,
                     qPrintable(QStringLiteral("%1 of the tables' distances and %2 columns made on other threads")
                                    .arg(rf::fillShared().greens - was.greens).arg(rf::fillShared().columns - was.columns)));
            QVERIFY2(shared.z == alone.z && shared.s == alone.s && shared.currents == alone.currents,
                     qPrintable(QStringLiteral("on %1 threads: %2").arg(threads).arg(howFarApart(shared, alone))));
        }
        // What cannot be made is said as on one thread: of a metal right on
        // the ground plane, the first of its pairs of heights that cannot,
        // and once.
        rf::Stack low = grounded(9.8, 100e-6);
        rf::Layer m0 = low.layers.at(2);
        m0.name = QStringLiteral("M0");
        m0.tag = QStringLiteral("m0");
        low.layers.insert(1, m0);
        const QList<rf::Conductor> two = {on(QStringLiteral("M0"), 0, 0, 1000, 100), strip(0, 200, 1000, 100)};
        QStringList said;
        for (const int threads : {1, 4}) {
            rf::FullWaveControl control;
            control.threads = threads;
            const rf::FullWave fw = rf::fullWaveOf(meshed(two, 2, 200e-6), two, low, {edgePort(QPointF(0, 250), QStringLiteral("M1"))},
                                                   {1e9}, 1e-6, &control);
            QVERIFY2(!fw.ok() && fw.problems.size() == 1 && says(fw.problems, "shorted to it"), qPrintable(why(fw)));
            if (threads == 1)
                said = fw.problems;
            else
                QCOMPARE(fw.problems, said);
        }
        // Held compressed, its Green's functions shared out alike, and its S
        // the dense one's. (Its products are summed a thread at a time, the
        // last digits as the threads fall.)
        if (slow) return;
        rf::forgetGreens();
        rf::FullWaveControl held;
        held.threads = 4;
        held.matrix = rf::FullWaveControl::Matrix::Compressed;
        const rf::FillShared was = rf::fillShared();
        const rf::FullWave compressed = rf::fullWaveOf(mesh, shorted, stack, ports, fs, 1e-6, &held);
        QVERIFY2(compressed.ok() && compressed.compressed, qPrintable(why(compressed)));
        QVERIFY(rf::fillShared().greens > was.greens);
        QCOMPARE(rf::fillShared().columns, was.columns);
        double apart = 0;
        for (int k = 0; k < fs.size(); ++k)
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) apart = std::max(apart, std::abs(compressed.s.at(k).at(i).at(j) - alone.s.at(k).at(i).at(j)));
        QVERIFY2(apart < 1e-5, qPrintable(QStringLiteral("S %1 from the dense solve's").arg(apart)));
    }

    // The static parts a dense solve makes once - each two runs' aligned
    // partial inductances, direct and of the images, and each two cells'
    // static potentials -, shared out among all of its threads before its
    // frequencies, are the same to the last digit as on one thread, and a
    // compressed solve makes none: the compressed solve's strip at a slant,
    // whose runs between cells cut to its outline are oblique and whose
    // cells differ in size - 356 runs over 217 cells.
    //
    // What is checked is the fill, so the dense solve is Eigen's LU, whose
    // arithmetic is the same on any number of threads (fillAloneChecked()).
    // OpenBLAS's, where it is here, runs on one thread alone and on all of
    // its threads on the lane (rf25_openblas.h), and splits its updates
    // among them as their count says: where a machine's kernels round a
    // part-filled block otherwise than a full one, its answer may move in
    // the last digits. Linux's CI (its 0.3.26, its kernels picked by the
    // CPU) failed here on some runners' CPUs and not on others', with no
    // race in the fill under ThreadSanitizer and no entry read unmade; its
    // two are held to its rounding, and how far apart they are said.
    void theStaticPartsAreTheSameOnAnyNumberOfThreads()
    {
        const QString m1 = QStringLiteral("M1");
        rf::Conductor slant;
        slant.layer = m1;
        slant.outline = QPolygonF({QPointF(0, 0), QPointF(1500, 866), QPointF(1500, 966), QPointF(0, 100)});
        const QList<rf::Conductor> one{slant};
        const rf::Mesh mesh = meshed(one, 3, 100e-6);
        const rf::Stack stack = grounded(9.8, 100e-6, 0, 2e-6, 5.8e7);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50), m1, QPointF(-1, 0)),
                                            edgePort(QPointF(1500, 916), m1, QPointF(1, 0))};
        const auto solve = [&mesh, &one, &stack, &ports](int threads, rf::FullWaveControl::Matrix matrix) {
            rf::FullWaveControl control;
            control.threads = threads;
            control.matrix = matrix;
            return rf::fullWaveOf(mesh, one, stack, ports, {5e9}, 1e-6, &control);
        };
        const auto fillAlone = fillAloneChecked();
        const rf::FillShared before = rf::fillShared();
        const rf::FullWave alone = solve(1, rf::FullWaveControl::Matrix::Dense);
        QVERIFY2(alone.ok() && !alone.compressed, qPrintable(why(alone)));
        QCOMPARE(rf::fillShared().statics, before.statics);
        int oblique = 0;
        for (const rf::Filament& f : alone.geometry)
            oblique += std::abs(f.to.x() - f.from.x()) > 1e-12 && std::abs(f.to.y() - f.from.y()) > 1e-12 ? 1 : 0;
        QVERIFY2(oblique > 10, qPrintable(QString::number(oblique)));
        const rf::FillShared was = rf::fillShared();
        const rf::FullWave shared = solve(4, rf::FullWaveControl::Matrix::Dense);
        QVERIFY2(shared.ok(), qPrintable(why(shared)));
        QCOMPARE(shared.threads, 4);
        const long long others = rf::fillShared().statics - was.statics;
        qWarning("%d runs (%d oblique) over %d cells: %lld of the static parts' columns and blocks made on other threads",
                 alone.runs, oblique, alone.cells, others);
        // (Dealt, each thread's share is fixed: of each call's items all but
        //  every fourth - the static parts' columns, then their mirrored
        //  blocks of 16 columns, rf25_fullwave.cpp's kMirrorBlock. Taken as
        //  the threads came free it was 435 to 463 here, and nought may be.)
        const auto dealtOut = [](int items) { return items - (items + 3) / 4; };
        QCOMPARE(others, (long long)(dealtOut(alone.runs + alone.cells) + dealtOut(2 * ((alone.runs + 15) / 16))));
        QVERIFY2(shared.z == alone.z && shared.s == alone.s && shared.currents == alone.currents, qPrintable(howFarApart(shared, alone)));
        if (rf::openBlasLuHere()) {
            rf::setDenseLu(rf::DenseLu::OpenBlas);
            const rf::FullWave oneThread = solve(1, rf::FullWaveControl::Matrix::Dense);
            const rf::FullWave allThreads = solve(4, rf::FullWaveControl::Matrix::Dense);
            rf::setDenseLu(rf::DenseLu::Eigen);
            QVERIFY2(oneThread.ok() && allThreads.ok(), qPrintable(why(oneThread) + why(allThreads)));
            qInfo("OpenBLAS's LU on one thread and on all of them: %s (%s)", qPrintable(howFarApart(allThreads, oneThread)),
                  qPrintable(rf::openBlasLuAbout()));
            QVERIFY2(gapOf(allThreads.z, oneThread.z) < 1e-11 && gapOf(allThreads.s, oneThread.s) < 1e-11,
                     qPrintable(howFarApart(allThreads, oneThread)));
        }
        const rf::FillShared held = rf::fillShared();
        const rf::FullWave compressed = solve(4, rf::FullWaveControl::Matrix::Compressed);
        QVERIFY2(compressed.ok() && compressed.compressed, qPrintable(why(compressed)));
        QCOMPARE(rf::fillShared().statics, held.statics);
    }

    // A compressed solve's static parts kept from one frequency to the next
    // (cacheStatics()) - of the pairs its edge profiles and walls make
    // dear, and of every pair of its dense blocks and near field, made once
    // before its frequencies - are the same to the last digit as made at
    // each frequency as it goes: a copper line solved as its two faces, its
    // edge runs profiled and its edge cells walled, the walls taken at every
    // distance.
    void aCompressedSolvesKeptStaticPartsAreThoseItMadeAsItWent()
    {
        const QString m1 = QStringLiteral("M1");
        rf::Stack stack = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        stack.layers.last().twoSheets = true;
        const QList<rf::Conductor> one{strip(0, 0, 1200, 100)};
        const rf::Mesh mesh = meshed(one, 4, 100e-6);
        const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 50), m1, QPointF(-1, 0)),
                                            edgePort(QPointF(1200, 50), m1, QPointF(1, 0))};
        const auto solve = [&mesh, &one, &stack, &ports](bool kept) {
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.staticCache = kept;
            return rf::fullWaveOf(mesh, one, stack, ports, {2e9, 20e9}, 1e-6, &control);
        };
        const rf::FullWave made = solve(false);
        const rf::FullWave kept = solve(true);
        QVERIFY2(made.ok() && kept.ok() && kept.compressed, qPrintable(why(made) + why(kept)));
        const rf::FillShared counted = rf::fillShared();
        qWarning("%d runs over %d cells: the static parts of %lld pairs of runs and %lld of cells kept",
                 kept.runs, kept.cells, counted.keptRuns, counted.keptCells);
        // (Every run with every run near it, and every cell with every cell
        //  of a wall.)
        QVERIFY2(counted.keptRuns > 10LL * kept.runs, qPrintable(QString::number(counted.keptRuns)));
        QVERIFY2(counted.keptCells > qint64(kept.cells) * kept.cells / 4, qPrintable(QString::number(counted.keptCells)));
        QVERIFY(kept.z == made.z && kept.s == made.s && kept.currents == made.currents);
    }

    // A dense sweep's systems factorized as L D L^T where Accelerate's
    // LAPACK is here (rf25_dense.h) - by default where the machine solves
    // twelve frequencies or more at once - give the LU's answer to its
    // rounding, said; elsewhere it is the LU. L D L^T reads the system's
    // upper triangle alone, so every term the system has must be as
    // symmetric as the LU takes it: a sheet's strip; a copper line solved as
    // its two faces, its walls and their twins' mutual terms, over a copper
    // ground whose loss the full wave counts; and a via between two metals
    // over the same ground.
    void aDenseSweepFactorizedAsLdlIsTheLusAnswer()
    {
        const QString m1 = QStringLiteral("M1"), m2 = QStringLiteral("M2");
        const auto lossyGround = [](rf::Stack s) {
            s.layers[0].variant = QStringLiteral("metal");
            s.layers[0].sigma = 5.8e7;
            s.layers[0].lossInFullWave = true;
            return s;
        };
        struct Case {
            const char* name;
            QList<rf::Conductor> conductors;
            rf::Mesh mesh;
            rf::Stack stack;
            QList<rf::FullWavePort> ports;
        };
        QList<Case> cases;
        const QList<rf::Conductor> one{strip(0, 0, 1500, 100)};
        cases << Case{"sheet", one, meshed(one, 4, 100e-6), grounded(9.8, 100e-6, 0, 3e-6, 5.8e7),
                      {edgePort(QPointF(0, 50), m1, QPointF(-1, 0)), edgePort(QPointF(1500, 50), m1, QPointF(1, 0))}};
        rf::Stack faces = lossyGround(grounded(9.8, 100e-6, 0, 3e-6, 5.8e7));
        faces.layers.last().twoSheets = true;
        const QList<rf::Conductor> short1{strip(0, 0, 1000, 100)};
        cases << Case{"faces", short1, meshed(short1, 4, 100e-6), faces,
                      {edgePort(QPointF(0, 50), m1, QPointF(-1, 0)), edgePort(QPointF(1000, 50), m1, QPointF(1, 0))}};
        const double w = 50;
        const QList<rf::Conductor> climbing = {strip(0, 0, 1000, w), on(m2, 1000 - w, 0, 1000, w), on(QStringLiteral("V1"), 1000 - w, 0, w, w)};
        cases << Case{"via", climbing, evenly(climbing, 2, 100e-6, 2), lossyGround(withVia(twoMetals(), QStringLiteral("V1"), m1, m2)),
                      {edgePort(QPointF(0, w / 2), m1), edgePort(QPointF(2000 - w, w / 2), m2)}};
        // (Three frequencies under the sanitizers, from the lowest to the
        // highest: the three cases' twelve each, three times over, went past
        // QtTest's 900 s on CI's sanitized Linux job, where L D L^T is not
        // Accelerate's and every solve is the LU.)
        const QList<double> fs = slowBuild() ? QList<double>{1e8, 25e9, 50e9}
                                             : QList<double>{1e8, 1e9, 5e9, 10e9, 15e9, 20e9, 25e9, 30e9, 35e9, 40e9, 45e9, 50e9};
        for (const Case& c : cases) {
            const auto solve = [&c, &fs](int symmetric) {
                rf::FullWaveControl control;
                control.matrix = rf::FullWaveControl::Matrix::Dense;
                control.symmetricLu = symmetric;
                return rf::fullWaveOf(c.mesh, c.conductors, c.stack, c.ports, fs, 1e-6, &control);
            };
            const rf::FullWave lu = solve(0), ldl = solve(1), automatic = solve(-1);
            QVERIFY2(lu.ok() && ldl.ok() && automatic.ok(), qPrintable(QLatin1String(c.name) + why(lu) + why(ldl) + why(automatic)));
            QVERIFY(!lu.symmetricLu);
            QCOMPARE(ldl.symmetricLu, rf::luOnAccelerate());
            QCOMPARE(says(ldl.lines, "L D L^T"), ldl.symmetricLu);
            // (Where it would solve twelve frequencies or more at once: the
            // machine's threads and the sweep's frequencies both.)
            QCOMPARE(automatic.symmetricLu, rf::luOnAccelerate() && std::thread::hardware_concurrency() >= 12 && fs.size() >= 12);
            double most = 0;
            for (int k = 0; k < fs.size(); ++k)
                for (int i = 0; i < 2; ++i)
                    for (int j = 0; j < 2; ++j) {
                        most = std::max(most, std::abs(ldl.s.at(k).at(i).at(j) - lu.s.at(k).at(i).at(j)));
                        QVERIFY2(std::abs(ldl.z.at(k).at(i).at(j) - lu.z.at(k).at(i).at(j)) <= 1e-9 * std::abs(lu.z.at(k).at(i).at(j)) + 1e-12,
                                 c.name);
                    }
            qWarning("%s: %d runs over %d cells, S as L D L^T within %.2g of the LU's", c.name, lu.runs, lu.cells, most);
            QVERIFY2(most < 1e-10, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.name)).arg(most)));
        }
    }

    // The current density sampled within the cells (Results > Current
    // density), on cells and runs made by hand: a row of four 10 µm cells
    // of one strip, and of another 2 µm beside it.
    void theCurrentDensitySampledIsTheRunsAndStaysWithinItsConductor()
    {
        rf::Mesh mesh;
        rf::FullWave solved;
        QList<rf::Complex> runs;
        for (int strip = 0; strip < 2; ++strip)
            for (int i = 0; i < 4; ++i) {
                rf::MeshCell c;
                c.layer = QStringLiteral("M1");
                const double y = strip * 12;
                c.outline = QPolygonF(QRectF(10 * i, y, 10, 10));
                c.centre = QPointF(10 * i + 5, y + 5);
                c.area = 100;
                mesh.cells << c;
            }
        // The runs of the first strip: 1, 3 and 5 A/m across its three
        // edges; the second carries none.
        const auto run = [&](int a, int b, double density) {
            rf::Filament f;
            f.from = mesh.cells.at(a).centre * 1e-6;
            f.to = mesh.cells.at(b).centre * 1e-6;
            f.width = 10e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(a, b);
            runs << rf::Complex(density * f.width, 0);
        };
        run(0, 1, 1);
        run(1, 2, 3);
        run(2, 3, 5);
        run(4, 5, 0);

        // Each cell's vector, of the runs on either side: its magnitude the
        // density's.
        const QHash<int, rf::CurrentVector> vectors = rf::currentVectorsOf(solved, runs);
        QCOMPARE(vectors.value(1).x, rf::Complex(2, 0));
        QCOMPARE(vectors.value(0).magnitude(), 1.0);
        QCOMPARE(vectors.value(3).magnitude(), 5.0);

        // Linear: within cell 1 (x 10 to 20) from the 1 A/m across its left
        // edge to the 3 across its right - each at its run's middle -; cell 0
        // has a run on one side alone, its value the whole cell over.
        rf::CurrentDrawing how;
        how.interpolation = rf::CurrentDrawing::Linear;
        how.resolution = 1;
        const rf::CurrentPicture linear = rf::currentPicture(mesh, solved, runs, how);
        QCOMPARE(linear.layers.size(), 1);
        const rf::CurrentRaster& r = linear.layers.first();
        QCOMPARE(r.step, 1.0);
        QCOMPARE(r.width, 40);
        QCOMPARE(r.height, 22);
        const auto at = [&r](double x, double y) {
            return double(r.values.at(qsizetype((y - r.box.top()) / r.step) * r.width + qsizetype((x - r.box.left()) / r.step)));
        };
        for (const double x : {10.5, 13.5, 17.5, 19.5})
            QVERIFY2(std::abs(at(x, 5.5) - (1 + (x - 10) / 5)) < 1e-5, qPrintable(QStringLiteral("%1: %2").arg(x).arg(at(x, 5.5))));
        QVERIFY2(std::abs(at(2.5, 1.5) - 1) < 1e-6 && std::abs(at(37.5, 8.5) - 5) < 1e-6, qPrintable(QString::number(at(2.5, 1.5))));
        QCOMPARE(linear.most, 5.0);
        // (The gap between the strips no metal.)
        QVERIFY(std::isnan(at(20.5, 11.5)));
        // Flat (sampled for its arrows): each cell's own value.
        how.interpolation = rf::CurrentDrawing::Flat;
        how.arrows = true;
        const rf::CurrentPicture flat = rf::currentPicture(mesh, solved, runs, how);
        const rf::CurrentRaster& fr = flat.layers.first();
        QCOMPARE(double(fr.values.at(5 * fr.width + 15)), 2.0);
        QVERIFY(!flat.arrows.isEmpty());
        for (const rf::CurrentArrow& a : flat.arrows) {
            if (a.at.y() > 10) QFAIL("an arrow on the strip with no current");
            QVERIFY2(std::abs(a.along.x() - 1) < 1e-9 && std::abs(a.along.y()) < 1e-9, qPrintable(QString::number(a.along.x())));
        }
        // At a quarter turn, Re(J j) is nought: no arrow of any size (the
        // tab draws none below its scale).
        how.phase = 90;
        for (const rf::CurrentArrow& a : rf::currentPicture(mesh, solved, runs, how).arrows) QVERIFY2(a.value < 1e-12, qPrintable(QString::number(a.value)));

        // Smoothed by a Gaussian wider than the gap: within each strip alone.
        // The first's even 2 A/m stays 2 up to its edges - not dimmed by the
        // gap beside it -; the second, which carries none, gets none of it.
        QList<rf::Complex> even = runs;
        for (int k = 0; k < 3; ++k) even[k] = rf::Complex(2 * 10e-6, 0);
        how = rf::CurrentDrawing();
        how.smoothing = 5;
        how.resolution = 0.5;
        const rf::CurrentPicture smooth = rf::currentPicture(mesh, solved, even, how);
        const rf::CurrentRaster& sr = smooth.layers.first();
        double first = 0, firstLeast = 1e9, second = 0;
        for (int j = 0; j < sr.height; ++j)
            for (int i = 0; i < sr.width; ++i) {
                const float v = sr.values.at(qsizetype(j) * sr.width + i);
                if (std::isnan(v)) continue;
                if ((j + 0.5) * sr.step < 10) {
                    first = std::max(first, double(v));
                    firstLeast = std::min(firstLeast, double(v));
                } else {
                    second = std::max(second, double(v));
                }
            }
        QVERIFY2(std::abs(first - 2) < 1e-4 && std::abs(firstLeast - 2) < 1e-4, qPrintable(QStringLiteral("%1 %2").arg(first).arg(firstLeast)));
        QVERIFY2(second == 0, qPrintable(QString::number(second)));
        // And of the vector: smoothed, the ramp of the first strip is less
        // steep at its middle than linear's, and still within its ends.
        how.interpolation = rf::CurrentDrawing::Linear;
        const rf::CurrentPicture ramp = rf::currentPicture(mesh, solved, runs, how);
        const rf::CurrentRaster& rr = ramp.layers.first();
        const double left = rr.values.at(qsizetype(10) * rr.width + 1), right = rr.values.at(qsizetype(10) * rr.width + rr.width - 2);
        QVERIFY2(left > 1 && right < 5 && left < right, qPrintable(QStringLiteral("%1 %2").arg(left).arg(right)));

        // A resolution that would take too many samples: coarsened, and said.
        how = rf::CurrentDrawing();
        how.interpolation = rf::CurrentDrawing::Linear;
        how.resolution = 1e-4;
        const rf::CurrentPicture fine = rf::currentPicture(mesh, solved, runs, how);
        qint64 samples = 0;
        for (const rf::CurrentRaster& l : fine.layers) samples += qint64(l.width) * l.height;
        QVERIFY2(samples <= rf::kMostCurrentSamples && fine.step > 1e-4, qPrintable(QString::number(samples)));
        QVERIFY2(fine.notes.join(QLatin1Char(' ')).contains(QStringLiteral("not the 0.0001 µm asked")), qPrintable(fine.notes.join(QLatin1Char(' '))));
        // A layer left out (hidden): nothing of it.
        QVERIFY(rf::currentPicture(mesh, solved, runs, how, {QStringLiteral("M1")}).layers.isEmpty());

        // The quantities of a vector.
        const rf::CurrentVector v{rf::Complex(3, 0), rf::Complex(0, 4)};
        QCOMPARE(rf::currentValue(v, rf::CurrentDrawing::Magnitude, 0), 5.0);
        QCOMPARE(rf::currentValue(v, rf::CurrentDrawing::AlongX, 0), 3.0);
        QCOMPARE(rf::currentValue(v, rf::CurrentDrawing::AlongY, 0), 4.0);
        QVERIFY(std::abs(rf::currentValue(v, rf::CurrentDrawing::Instant, 0) - 3) < 1e-12);
        QVERIFY(std::abs(rf::currentValue(v, rf::CurrentDrawing::Instant, 90) - 4) < 1e-12);
        // (At an instant, Re(J exp(j phase)): (1 + j) at 45 degrees is j
        //  sqrt(2), nought at that instant; at -45, sqrt(2).)
        const rf::CurrentVector leading{rf::Complex(1, 1), rf::Complex(0, 0)};
        QVERIFY(std::abs(rf::currentValue(leading, rf::CurrentDrawing::Instant, 45)) < 1e-12);
        QVERIFY(std::abs(rf::currentValue(leading, rf::CurrentDrawing::Instant, -45) - std::sqrt(2.0)) < 1e-12);
        // Its peak: the largest |J| at any instant - 4, at a quarter turn,
        // where |J| (sqrt(|Jx|^2 + |Jy|^2)) is 5. In phase, the two agree.
        QVERIFY(std::abs(rf::currentValue(v, rf::CurrentDrawing::Peak, 0) - 4) < 1e-12);
        QVERIFY(std::abs(rf::currentValue(rf::CurrentVector{rf::Complex(3, 0), rf::Complex(4, 0)}, rf::CurrentDrawing::Peak, 0) - 5) < 1e-12);
        // (Of any vector, the largest of the instants', to a degree's step.)
        const rf::CurrentVector odd{rf::Complex(1.5, -0.7), rf::Complex(-0.4, 2.2)};
        double largest = 0;
        for (int degree = 0; degree < 360; ++degree) largest = std::max(largest, rf::currentValue(odd, rf::CurrentDrawing::Instant, degree));
        const double peak = rf::currentValue(odd, rf::CurrentDrawing::Peak, 0);
        QVERIFY2(peak >= largest - 1e-12 && peak - largest < 1e-3 * peak && peak < odd.magnitude() - 0.1,
                 qPrintable(QStringLiteral("%1 %2 %3").arg(peak).arg(largest).arg(odd.magnitude())));

        // No resolution given, a thousandth of the layout's side - over three
        // layers of a 100 µm square, past the samples' limit: coarsened, and
        // said so too.
        {
            rf::Mesh layers;
            for (const char* name : {"M1", "M2", "M3"}) {
                rf::MeshCell c;
                c.layer = QLatin1String(name);
                c.outline = QPolygonF(QRectF(0, 0, 100, 100));
                c.centre = QPointF(50, 50);
                c.area = 1e4;
                layers.cells << c;
            }
            rf::CurrentDrawing chosen;
            chosen.interpolation = rf::CurrentDrawing::Linear;
            const rf::CurrentPicture coarse = rf::currentPicture(layers, rf::FullWave(), {}, chosen);
            QCOMPARE(coarse.layers.size(), 3);
            QVERIFY2(coarse.step > 0.1, qPrintable(QString::number(coarse.step)));
            QVERIFY2(coarse.notes.join(QLatin1Char(' ')).contains(QStringLiteral("not a thousandth of the layout's side (0.1 µm)")),
                     qPrintable(coarse.notes.join(QLatin1Char(' '))));
            // (One layer of it is within: nothing said.)
            layers.cells.resize(1);
            QVERIFY(rf::currentPicture(layers, rf::FullWave(), {}, chosen).notes.isEmpty());
        }
    }

    // Within one conductor too, the Gaussian does not cross a gap: two arms
    // of four 10 µm cells 2 µm apart, joined at one end by a cell (a U, one
    // conductor), carrying 2 A/m each - one way along the lower, the other
    // along the upper, as round a loop. A blur of the plane cancelled them
    // across the gap (0.41 A/m at the lower arm's inner edge); within the
    // metal, each arm keeps its 2 A/m to its edges, away from the corner.
    void theGaussianKeepsTheGapsWithinAConductor()
    {
        rf::Mesh mesh;
        rf::FullWave solved;
        QList<rf::Complex> runs;
        const auto cell = [&](QRectF box) {
            rf::MeshCell c;
            c.layer = QStringLiteral("M1");
            c.outline = QPolygonF(box);
            c.centre = box.center();
            c.area = box.width() * box.height();
            mesh.cells << c;
        };
        for (int arm = 0; arm < 2; ++arm)
            for (int i = 0; i < 4; ++i) cell(QRectF(10 * i, arm * 12, 10, 10));
        // (The corner, three cells up: 8, 9 and 10.)
        cell(QRectF(40, 0, 10, 10));
        cell(QRectF(40, 10, 10, 2));
        cell(QRectF(40, 12, 10, 10));
        const auto run = [&](int a, int b, double density) {
            rf::Filament f;
            f.from = mesh.cells.at(a).centre * 1e-6;
            f.to = mesh.cells.at(b).centre * 1e-6;
            f.width = 10e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(a, b);
            runs << rf::Complex(density * f.width, 0);
        };
        for (int i = 0; i < 3; ++i) {
            run(i, i + 1, 2);
            run(4 + i, 5 + i, -2);
        }
        run(3, 8, 2);
        run(8, 9, 2);
        run(9, 10, 2);
        run(7, 10, -2);
        rf::CurrentDrawing how;
        how.interpolation = rf::CurrentDrawing::Linear;
        how.smoothing = 5;
        how.resolution = 0.5;
        const rf::CurrentPicture picture = rf::currentPicture(mesh, solved, runs, how);
        QCOMPARE(picture.layers.size(), 1);
        const rf::CurrentRaster& r = picture.layers.first();
        double least = 1e9, most = 0;
        for (int j = 0; j < r.height; ++j)
            for (int i = 0; i < r.width; ++i) {
                const double x = r.box.left() + (i + 0.5) * r.step;
                if (x > 15) continue;   // (away from the corner, five sigma along the metal)
                const float v = r.values.at(qsizetype(j) * r.width + i);
                if (std::isnan(v)) continue;
                least = std::min(least, double(v));
                most = std::max(most, double(v));
            }
        QVERIFY2(std::abs(least - 2) < 1e-4 && std::abs(most - 2) < 1e-4, qPrintable(QStringLiteral("%1 %2").arg(least).arg(most)));
        QVERIFY2(picture.notes.isEmpty(), qPrintable(picture.notes.join(QLatin1Char(' '))));
        // A slot narrower than a sample (0.3 µm, sampled every 1): the two
        // sides' samples touch, but no run joins their cells - kept apart,
        // 2 A/m on the one and nothing on the other.
        {
            rf::Mesh slotted;
            rf::FullWave across;
            QList<rf::Complex> currents;
            for (const double x0 : {0.0, 10.3}) {
                rf::MeshCell c;
                c.layer = QStringLiteral("M1");
                c.outline = QPolygonF(QRectF(x0, 0, 10, 10));
                c.centre = QPointF(x0 + 5, 5);
                c.area = 100;
                slotted.cells << c;
                c.outline = QPolygonF(QRectF(x0, 10, 10, 10));
                c.centre = QPointF(x0 + 5, 15);
                slotted.cells << c;
            }
            for (const int first : {0, 2}) {
                rf::Filament f;
                f.from = slotted.cells.at(first).centre * 1e-6;
                f.to = slotted.cells.at(first + 1).centre * 1e-6;
                f.width = 10e-6;
                across.geometry << f;
                across.ends << QPair<int, int>(first, first + 1);
                currents << rf::Complex(first == 0 ? 2 * f.width : 0, 0);
            }
            rf::CurrentDrawing slot;
            slot.interpolation = rf::CurrentDrawing::Linear;
            slot.smoothing = 5;
            slot.resolution = 1;
            const rf::CurrentPicture slotPicture = rf::currentPicture(slotted, across, currents, slot);
            const rf::CurrentRaster& sr = slotPicture.layers.first();
            double left = 1e9, leftMost = 0, right = 0;
            for (int j = 0; j < sr.height; ++j)
                for (int i = 0; i < sr.width; ++i) {
                    const float v = sr.values.at(qsizetype(j) * sr.width + i);
                    if (std::isnan(v)) continue;
                    if (sr.box.left() + (i + 0.5) * sr.step < 10.15) {
                        left = std::min(left, double(v));
                        leftMost = std::max(leftMost, double(v));
                    } else {
                        right = std::max(right, double(v));
                    }
                }
            QVERIFY2(std::abs(left - 2) < 1e-4 && std::abs(leftMost - 2) < 1e-4 && right < 1e-6,
                     qPrintable(QStringLiteral("%1 %2 %3").arg(left).arg(leftMost).arg(right)));
        }
        // A sigma of more samples than kMostSigmaSamples: the samples
        // coarsened to that part of it, and said.
        how.smoothing = 20;
        const rf::CurrentPicture wide = rf::currentPicture(mesh, solved, runs, how);
        QVERIFY2(std::abs(wide.step - 20.0 / rf::kMostSigmaSamples) < 1e-9, qPrintable(QString::number(wide.step)));
        QVERIFY2(wide.notes.join(QLatin1Char(' ')).contains(QStringLiteral("not the 0.5 µm asked: the smoothing's sigma over 24 samples")),
                 qPrintable(wide.notes.join(QLatin1Char(' '))));
        // (None asked: a thousandth of its 50 µm side, coarsened the same.)
        how.resolution = 0;
        const rf::CurrentPicture chosen = rf::currentPicture(mesh, solved, runs, how);
        QVERIFY2(std::abs(chosen.step - 20.0 / rf::kMostSigmaSamples) < 1e-9, qPrintable(QString::number(chosen.step)));
        QVERIFY2(chosen.notes.join(QLatin1Char(' ')).contains(
                     QStringLiteral("not a thousandth of the layout's side (0.05 µm): the smoothing's sigma over 24 samples")),
                 qPrintable(chosen.notes.join(QLatin1Char(' '))));
        // (Its narrowest metal, the corner's 2 µm, kept two samples across:
        //  a sigma of 40 µm sampled every 1 µm, not every 1.67.)
        how.smoothing = 40;
        const rf::CurrentPicture kept = rf::currentPicture(mesh, solved, runs, how);
        QCOMPARE(kept.step, 1.0);
        QVERIFY2(!kept.notes.join(QLatin1Char(' ')).contains(QStringLiteral("fewer than two samples across")),
                 qPrintable(kept.notes.join(QLatin1Char(' '))));
        // (But no finer than kMostSigmaSamplesNarrow of its sigma: 100 µm
        //  every 2.08, the corner short of two samples across, and said.)
        how.smoothing = 100;
        const rf::CurrentPicture beyond = rf::currentPicture(mesh, solved, runs, how);
        QVERIFY2(std::abs(beyond.step - 100.0 / rf::kMostSigmaSamplesNarrow) < 1e-9, qPrintable(QString::number(beyond.step)));
        QVERIFY2(beyond.notes.join(QLatin1Char(' ')).contains(QStringLiteral("The narrowest metal, 2 µm, has fewer than two samples across")),
                 qPrintable(beyond.notes.join(QLatin1Char(' '))));
    }

    // The smoothing is the same along every way: a strip 2 µm wide of ten
    // 10 µm cells, 1 A/m along its first half and 3 along its second, the
    // sixth cell linear between - laid along x, at 30 degrees and at 45.
    // Smoothed by a Gaussian of 10 µm, its rise from 1.2 to 2.8 spreads
    // from 8 µm to some 27 at each angle alike: passes along the rows and
    // the columns spread it to 11 µm at 30 degrees and 10.75 at 45, the
    // strip only as wide as their runs across it.
    void theSmoothingIsTheSameAlongEveryWay()
    {
        const auto riseAt = [](double degrees, double smoothing, rf::Complex factor = rf::Complex(1, 0)) {
            const double a = degrees * M_PI / 180;
            const auto turned = [a](double s, double t) { return QPointF(s * std::cos(a) - t * std::sin(a), s * std::sin(a) + t * std::cos(a)); };
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            for (int i = 0; i < 10; ++i) {
                rf::MeshCell c;
                c.layer = QStringLiteral("M1");
                c.outline = QPolygonF{turned(10 * i, -1), turned(10 * i + 10, -1), turned(10 * i + 10, 1), turned(10 * i, 1), turned(10 * i, -1)};
                c.centre = turned(10 * i + 5, 0);
                c.angle = a;
                c.area = 20;
                mesh.cells << c;
            }
            for (int i = 0; i < 9; ++i) {
                rf::Filament f;
                f.from = mesh.cells.at(i).centre * 1e-6;
                f.to = mesh.cells.at(i + 1).centre * 1e-6;
                f.width = 2e-6;
                solved.geometry << f;
                solved.ends << QPair<int, int>(i, i + 1);
                runs << factor * rf::Complex((i < 5 ? 1 : 3) * f.width, 0);
            }
            rf::CurrentDrawing how;
            how.interpolation = rf::CurrentDrawing::Linear;
            how.smoothing = smoothing;
            how.resolution = 0.2;
            const rf::CurrentPicture p = rf::currentPicture(mesh, solved, runs, how);
            const rf::CurrentRaster& r = p.layers.first();
            // Along its middle, where it first reaches 1.2 and 2.8.
            double low = -1, high = -1;
            for (double s = 0.5; s < 99.5; s += 0.05) {
                const QPointF q = turned(s, 0);
                const int i = int((q.x() - r.box.left()) / r.step), j = int((q.y() - r.box.top()) / r.step);
                if (i < 0 || j < 0 || i >= r.width || j >= r.height) continue;
                const float v = r.values.at(qsizetype(j) * r.width + i);
                if (std::isnan(v)) continue;
                if (low < 0 && v >= 1.2f) low = s;
                if (high < 0 && v >= 2.8f) high = s;
            }
            return high - low;
        };
        const double along = riseAt(0, 10);
        for (const double degrees : {0.0, 15.0, 30.0, 45.0}) {
            const double sharp = riseAt(degrees, 0), smooth = riseAt(degrees, 10);
            QVERIFY2(std::abs(sharp - 8) < 0.6, qPrintable(QStringLiteral("%1 degrees: %2").arg(degrees).arg(sharp)));
            // (A ramp of 10 µm under a Gaussian of 10: 2.56 sqrt(10^2 + 10^2/12),
            //  26.6 µm from a tenth to nine tenths of it - and at every angle
            //  as along x, to a µm.)
            QVERIFY2(std::abs(smooth - 26.6) < 2.5 && std::abs(smooth - along) < 1,
                     qPrintable(QStringLiteral("%1 degrees: %2, along x %3").arg(degrees).arg(smooth).arg(along)));
        }
        // (Of the vector, each of its parts: a current a quarter turn out of
        //  phase - its x and y all imaginary - smoothed as far.)
        const double imaginary = riseAt(45, 10, rf::Complex(0, 1));
        QVERIFY2(std::abs(imaginary - along) < 1, qPrintable(QStringLiteral("%1, along x %2").arg(imaginary).arg(along)));
    }

    // And it is a Gaussian of its sigma: a strip of ten 10 µm cells drawn
    // flat - nothing to x 40, 0.5 and 1.5 A/m in the two middle cells, 2
    // from x 60 -, smoothed by 5 µm (10 samples) and by 1 µm (2), is its
    // steps each under the error function of that sigma: to a few
    // thousandths, and four to five sigma below them - where a scale of
    // decibels draws its lower decades - within 30 %.
    void theSmoothingIsAGaussianOfItsSigma()
    {
        rf::Mesh mesh;
        rf::FullWave solved;
        QList<rf::Complex> runs;
        for (int i = 0; i < 10; ++i) {
            rf::MeshCell c;
            c.layer = QStringLiteral("M1");
            c.outline = QPolygonF(QRectF(10 * i, 0, 10, 10));
            c.centre = QPointF(10 * i + 5, 5);
            c.area = 100;
            mesh.cells << c;
        }
        for (int i = 0; i < 9; ++i) {
            rf::Filament f;
            f.from = mesh.cells.at(i).centre * 1e-6;
            f.to = mesh.cells.at(i + 1).centre * 1e-6;
            f.width = 10e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(i, i + 1);
            runs << rf::Complex((i < 4 ? 0 : i == 4 ? 1 : 2) * f.width, 0);
        }
        const auto phi = [](double u) { return 0.5 * std::erfc(-u / std::sqrt(2.0)); };
        for (const double sigma : {5.0, 1.0}) {
            rf::CurrentDrawing how;
            how.smoothing = sigma;
            how.resolution = 0.5;
            const rf::CurrentPicture p = rf::currentPicture(mesh, solved, runs, how);
            const rf::CurrentRaster& r = p.layers.first();
            const auto expected = [&](double x) { return 0.5 * phi((x - 40) / sigma) + phi((x - 50) / sigma) + 0.5 * phi((x - 60) / sigma); };
            const auto drawn = [&](double x) { return double(r.values.at(qsizetype(10) * r.width + qsizetype((x - r.box.left()) / r.step))); };
            // (At a sample's middle.)
            const auto middleOf = [&](double x) { return r.box.left() + (std::floor((x - r.box.left()) / r.step) + 0.5) * r.step; };
            for (const double u : {-1.95, -0.45, 0.25, 1.05})
                for (const double edge : {40.0, 50.0, 60.0}) {
                    const double x = middleOf(edge + u * sigma);
                    QVERIFY2(std::abs(drawn(x) - expected(x)) < (sigma > 2 ? 3e-3 : 1e-2),
                             qPrintable(QStringLiteral("sigma %1, %2: %3, not %4").arg(sigma).arg(x).arg(drawn(x)).arg(expected(x))));
                }
            // (Four to five sigma below the first step, its tail - a
            //  millionth of the step at five - within 30 %, where a series
            //  cut short draws nothing; of ten samples' sigma, as at two
            //  the lattice's own tail is several times heavier.)
            if (sigma < 2) continue;
            for (const double u : {-3.95, -4.45, -4.95}) {
                const double x = middleOf(40 + u * sigma);
                QVERIFY2(std::abs(drawn(x) - expected(x)) < 0.3 * expected(x),
                         qPrintable(QStringLiteral("sigma %1, %2: %3, not %4").arg(sigma).arg(x).arg(drawn(x)).arg(expected(x))));
            }
        }
    }

    // A strip one sample wide - along x, and at 45 degrees a chain of
    // samples that touch at their corners alone - smoothed along it as far
    // as the plane: each link carries what its missing neighbours would
    // have (its spread was sqrt(2/3) of sigma along x and sqrt(1/3) at 45
    // degrees).
    void theSmoothingReachesAlongAStripASampleWide()
    {
        for (const bool diagonal : {false, true}) {
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            const int cells = diagonal ? 71 : 100;
            for (int k = 0; k < cells; ++k) {
                rf::MeshCell c;
                c.layer = QStringLiteral("M1");
                c.outline = QPolygonF(QRectF(k, diagonal ? k : 0, 1, 1));
                c.centre = c.outline.boundingRect().center();
                c.area = 1;
                mesh.cells << c;
            }
            const int middle = cells / 2;
            for (int k = 0; k + 1 < cells; ++k) {
                rf::Filament f;
                f.from = mesh.cells.at(k).centre * 1e-6;
                f.to = mesh.cells.at(k + 1).centre * 1e-6;
                f.width = 1e-6;
                solved.geometry << f;
                solved.ends << QPair<int, int>(k, k + 1);
                runs << rf::Complex((k < middle ? 1 : 3) * f.width, 0);
            }
            rf::CurrentDrawing how;
            how.resolution = 1;
            const rf::CurrentPicture sharp = rf::currentPicture(mesh, solved, runs, how);
            how.smoothing = 10;
            const rf::CurrentPicture p = rf::currentPicture(mesh, solved, runs, how);
            const rf::CurrentRaster& r = p.layers.first();
            const auto valueOf = [&](const rf::CurrentRaster& raster, int k) {
                const QPointF at = mesh.cells.at(k).centre;
                return double(raster.values.at(qsizetype((at.y() - raster.box.top()) / raster.step) * raster.width
                                               + qsizetype((at.x() - raster.box.left()) / raster.step)));
            };
            // (Along it, s from the middle cell's centre: its cells' own
            //  values below, in the middle and above - steps at its two
            //  edges, a link apart -, each under the error function.)
            const double low = valueOf(sharp.layers.first(), 0), mid = valueOf(sharp.layers.first(), middle),
                         high = valueOf(sharp.layers.first(), cells - 1);
            QVERIFY(high > mid && mid > low && low > 0);
            const double link = diagonal ? std::sqrt(2.0) : 1.0;
            const auto phi = [](double u) { return 0.5 * std::erfc(-u / std::sqrt(2.0)); };
            for (const int k : {middle - 15, middle - 6, middle - 2, middle + 3, middle + 9}) {
                const double s = (k - middle) * link;
                const double expected = low + (mid - low) * phi((s + link / 2) / 10) + (high - mid) * phi((s - link / 2) / 10);
                const double drawn = valueOf(r, k);
                QVERIFY2(std::abs(drawn - expected) < 0.01 * high,
                         qPrintable(QStringLiteral("%1, %2 µm along: %3, not %4").arg(diagonal ? "at 45 degrees" : "along x").arg(s).arg(drawn).arg(expected)));
            }
            // (Narrower than two samples: said.)
            QVERIFY2(p.notes.join(QLatin1Char(' ')).contains(QStringLiteral("The narrowest metal, 1 µm, has fewer than two samples across")),
                     qPrintable(p.notes.join(QLatin1Char(' '))));
        }
    }

    // What the smoothing spreads it keeps, where a strip narrows - each
    // link carrying the same from either end: a strip 4 µm wide, then 1,
    // then 2, of cells along x, its currents along x and unequal. The sum
    // of |Jx| over its samples, all of them along +x, is the sharp one's.
    // And the narrowest metal of a slanted cell is its width across, not
    // its box's shorter side.
    void theSmoothingKeepsWhatItSpreadsWhereAStripNarrows()
    {
        rf::Mesh mesh;
        rf::FullWave solved;
        QList<rf::Complex> runs;
        const auto cell = [&](QRectF box) {
            rf::MeshCell c;
            c.layer = QStringLiteral("M1");
            c.outline = QPolygonF(box);
            c.centre = box.center();
            c.area = box.width() * box.height();
            mesh.cells << c;
        };
        for (int k = 0; k < 6; ++k) cell(QRectF(4 * k, 0, 4, 4));
        for (int k = 0; k < 12; ++k) cell(QRectF(24 + k, 0, 1, 1));
        for (int k = 0; k < 6; ++k) cell(QRectF(36 + 2 * k, 0, 2, 2));
        for (int k = 0; k + 1 < int(mesh.cells.size()); ++k) {
            rf::Filament f;
            f.from = mesh.cells.at(k).centre * 1e-6;
            f.to = mesh.cells.at(k + 1).centre * 1e-6;
            f.width = std::min(mesh.cells.at(k).outline.boundingRect().height(), mesh.cells.at(k + 1).outline.boundingRect().height()) * 1e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(k, k + 1);
            runs << rf::Complex((1 + k % 3) * f.width, 0);
        }
        rf::CurrentDrawing how;
        how.quantity = rf::CurrentDrawing::AlongX;
        how.resolution = 0.5;
        const auto sumOf = [](const rf::CurrentPicture& p) {
            double sum = 0;
            for (const float v : p.layers.first().values)
                if (!std::isnan(v)) sum += v;
            return sum;
        };
        const double sharp = sumOf(rf::currentPicture(mesh, solved, runs, how));
        how.smoothing = 3;
        const double smooth = sumOf(rf::currentPicture(mesh, solved, runs, how));
        QVERIFY2(sharp > 0 && std::abs(smooth - sharp) < 1e-5 * sharp, qPrintable(QStringLiteral("%1, not %2").arg(smooth).arg(sharp)));

        // (A parallelogram 20 µm high leaning 20 across, 1 µm wide along
        //  x: 0.707 µm across - its area over its box's longer side, 0.952,
        //  would be a long strip's at 45 degrees sqrt(2) times its width.)
        rf::Mesh slanted;
        rf::MeshCell c;
        c.layer = QStringLiteral("M1");
        c.outline = QPolygonF({QPointF(0, 0), QPointF(1, 0), QPointF(21, 20), QPointF(20, 20)});
        c.centre = QPointF(10.5, 10);
        c.area = 20;
        slanted.cells << c;
        c.outline = QPolygonF(QRectF(30, 0, 40, 40));
        c.centre = QPointF(50, 20);
        c.area = 1600;
        slanted.cells << c;
        rf::CurrentDrawing smoothed;
        smoothed.resolution = 1;
        smoothed.smoothing = 2;
        const rf::CurrentPicture p = rf::currentPicture(slanted, rf::FullWave(), {}, smoothed);
        QVERIFY2(p.notes.join(QLatin1Char(' ')).contains(QStringLiteral("The narrowest metal, 0.707 µm, has fewer than two samples across")),
                 qPrintable(p.notes.join(QLatin1Char(' '))));
    }

    // The smoothing's edge cases, each on cells made by hand:
    void theSmoothingsEdgeCases()
    {
        const auto cellOf = [](rf::Mesh& mesh, QRectF box, const QString& layer = QStringLiteral("M1")) {
            rf::MeshCell c;
            c.layer = layer;
            c.outline = QPolygonF(box);
            c.centre = box.center();
            c.area = box.width() * box.height();
            mesh.cells << c;
        };
        const auto runOf = [](const rf::Mesh& mesh, rf::FullWave& solved, QList<rf::Complex>& runs, int a, int b, double density) {
            rf::Filament f;
            f.from = mesh.cells.at(a).centre * 1e-6;
            f.to = mesh.cells.at(b).centre * 1e-6;
            f.width = 1e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(a, b);
            runs << rf::Complex(density * f.width, 0);
        };
        const auto valueAt = [](const rf::CurrentRaster& r, QPointF at) {
            return double(r.values.at(qsizetype((at.y() - r.box.top()) / r.step) * r.width + qsizetype((at.x() - r.box.left()) / r.step)));
        };
        {
            // A corner's way round is metal only where it is joined to both
            // its ends: a cell A with B on its right and C above B, A joined
            // to both by runs, B and C side by side but not. A's corner link
            // to C goes round by B, joined to A but not to C, and by the
            // sample above A, none: it carries both, 3; A's side link to B,
            // nothing across either end joined, 6. So the three samples
            // smooth as exp(t L) of L = [-9 6 3; 6 -6 0; 3 0 -3] / 6, t =
            // sigma^2 / 2 - each of the current's parts, all of x along +x.
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            cellOf(mesh, QRectF(0, 0, 1, 1));
            cellOf(mesh, QRectF(1, 0, 1, 1));
            cellOf(mesh, QRectF(1, 1, 1, 1));
            runOf(mesh, solved, runs, 0, 1, 1);
            runOf(mesh, solved, runs, 0, 2, 2);
            rf::CurrentDrawing how;
            how.quantity = rf::CurrentDrawing::AlongX;
            how.resolution = 1;
            const rf::CurrentPicture sharp = rf::currentPicture(mesh, solved, runs, how);
            how.smoothing = 1.2;
            const rf::CurrentPicture smooth = rf::currentPicture(mesh, solved, runs, how);
            double v[3], expected[3] = {0, 0, 0};
            for (int k = 0; k < 3; ++k) v[k] = valueAt(sharp.layers.first(), mesh.cells.at(k).centre);
            QVERIFY(v[0] > 0 && v[1] > 0 && v[2] > 0);
            const double L[3][3] = {{-9 / 6.0, 1, 0.5}, {1, -1, 0}, {0.5, 0, -0.5}};
            const double t = 1.2 * 1.2 / 2;
            double term[3] = {v[0], v[1], v[2]};
            for (int n = 0; n < 60; ++n) {
                for (int k = 0; k < 3; ++k) expected[k] += term[k];
                double next[3];
                for (int k = 0; k < 3; ++k) next[k] = t / (n + 1) * (L[k][0] * term[0] + L[k][1] * term[1] + L[k][2] * term[2]);
                for (int k = 0; k < 3; ++k) term[k] = next[k];
            }
            for (int k = 0; k < 3; ++k) {
                const double drawn = valueAt(smooth.layers.first(), mesh.cells.at(k).centre);
                QVERIFY2(std::abs(drawn - expected[k]) < 1e-5 * v[2],
                         qPrintable(QStringLiteral("cell %1: %2, not %3").arg(k).arg(drawn).arg(expected[k])));
            }
        }
        {
            // A sample with no link - a pad one sample across, alone -
            // keeps its own value: nothing to spread, and no step of a
            // spectrum of none.
            rf::Mesh mesh;
            cellOf(mesh, QRectF(0, 0, 1, 1));
            rf::CurrentDrawing how;
            how.resolution = 1;
            how.smoothing = 2;
            const rf::CurrentPicture p = rf::currentPicture(mesh, rf::FullWave(), {}, how);
            QCOMPARE(p.layers.size(), 1);
            const double v = valueAt(p.layers.first(), QPointF(0.5, 0.5));
            QVERIFY2(v == 0, qPrintable(QString::number(v)));
        }
        {
            // The narrowest metal of the layers drawn, as the mesher gives
            // it (Mesh::narrowestByLayer), below the cells' own - and a
            // via's narrower, on a layer not drawn, left out. A 40 µm pad
            // smoothed by 30 µm, asked every 0.5 µm:
            rf::Mesh mesh;
            cellOf(mesh, QRectF(0, 0, 40, 40));
            mesh.narrowestByLayer[QStringLiteral("V1")] = 0.1;
            rf::CurrentDrawing how;
            how.resolution = 0.5;
            how.smoothing = 30;
            // - nothing narrow drawn: a 24th of the sigma;
            const rf::CurrentPicture alone = rf::currentPicture(mesh, rf::FullWave(), {}, how);
            QVERIFY2(std::abs(alone.step - 1.25) < 1e-9, qPrintable(QString::number(alone.step)));
            QVERIFY2(!alone.notes.join(QLatin1Char(' ')).contains(QStringLiteral("narrowest")), qPrintable(alone.notes.join(QLatin1Char(' '))));
            // - its narrowest 1.5 µm: two samples across it, the sigma over
            //   40, said so, and nothing of fewer than two;
            mesh.narrowestByLayer[QStringLiteral("M1")] = 1.5;
            const rf::CurrentPicture kept = rf::currentPicture(mesh, rf::FullWave(), {}, how);
            QVERIFY2(std::abs(kept.step - 0.75) < 1e-9, qPrintable(QString::number(kept.step)));
            QVERIFY2(kept.notes.join(QLatin1Char(' ')).contains(QStringLiteral("not the 0.5 µm asked: the smoothing's sigma over 40 samples")),
                     qPrintable(kept.notes.join(QLatin1Char(' '))));
            QVERIFY2(!kept.notes.join(QLatin1Char(' ')).contains(QStringLiteral("fewer than two")), qPrintable(kept.notes.join(QLatin1Char(' '))));
            // - its narrowest 1 µm, asked every 1 µm - between a 48th and a
            //   24th of the sigma: as asked, never finer, and fewer than
            //   two across said.
            mesh.narrowestByLayer[QStringLiteral("M1")] = 1;
            how.resolution = 1;
            const rf::CurrentPicture asked = rf::currentPicture(mesh, rf::FullWave(), {}, how);
            QCOMPARE(asked.step, 1.0);
            QVERIFY2(asked.notes.join(QLatin1Char(' ')).contains(QStringLiteral("The narrowest metal, 1 µm, has fewer than two samples across")),
                     qPrintable(asked.notes.join(QLatin1Char(' '))));
            QVERIFY2(!asked.notes.join(QLatin1Char(' ')).contains(QStringLiteral("sigma over")), qPrintable(asked.notes.join(QLatin1Char(' '))));
        }
        {
            // The mesher's, each layer's own: a 600 by 100 µm strip on M1
            // and a line 2 µm wide on M2. M2 hidden, a sigma of 50 µm
            // samples M1 at a 24th of it, not at two across the line.
            rf::Conductor line = strip(0, 200, 300, 2);
            line.layer = QStringLiteral("M2");
            const QList<rf::Conductor> both{strip(0, 0, 600, 100), line};
            const rf::Mesh mesh = meshed(both, 4, 20e-6);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(QLatin1Char(' '))));
            QVERIFY2(std::abs(mesh.narrowestByLayer.value(QStringLiteral("M1")) - 100) < 1e-6
                         && std::abs(mesh.narrowestByLayer.value(QStringLiteral("M2")) - 2) < 1e-6 && std::abs(mesh.narrowest - 2) < 1e-6,
                     qPrintable(QStringLiteral("%1 %2 %3").arg(mesh.narrowestByLayer.value(QStringLiteral("M1")))
                                    .arg(mesh.narrowestByLayer.value(QStringLiteral("M2"))).arg(mesh.narrowest)));
            rf::CurrentDrawing how;
            how.smoothing = 50;
            const rf::CurrentPicture p = rf::currentPicture(mesh, rf::FullWave(), {}, how, {QStringLiteral("M2")});
            QVERIFY2(std::abs(p.step - 50.0 / rf::kMostSigmaSamples) < 1e-9, qPrintable(QString::number(p.step)));
            QVERIFY2(!p.notes.join(QLatin1Char(' ')).contains(QStringLiteral("narrowest")), qPrintable(p.notes.join(QLatin1Char(' '))));
            // (Its entry alone, not its cells' widths too - the strip's
            //  edge cells narrower: a sigma of 600 µm at a 24th of it.)
            how.smoothing = 600;
            const rf::CurrentPicture far = rf::currentPicture(mesh, rf::FullWave(), {}, how, {QStringLiteral("M2")});
            QVERIFY2(std::abs(far.step - 600.0 / rf::kMostSigmaSamples) < 1e-9, qPrintable(QString::number(far.step)));
            // (Of two rectangles on one layer, 100 and 20 µm wide, the
            //  narrower.)
            const rf::Mesh two = meshed({strip(0, 0, 600, 100), strip(0, 300, 200, 20)}, 4, 20e-6);
            QVERIFY2(two.ok(), qPrintable(two.problems.join(QLatin1Char(' '))));
            QVERIFY2(std::abs(two.narrowestByLayer.value(QStringLiteral("M1")) - 20) < 1e-6,
                     qPrintable(QString::number(two.narrowestByLayer.value(QStringLiteral("M1")))));
            // (A trace with a bend, 3 µm wide, cut along its spine, beside
            //  a wider one on its layer: the narrower kept.)
            rf::Conductor bend;
            bend.layer = QStringLiteral("M3");
            bend.outline = QPolygonF({QPointF(0, 0), QPointF(60, 0), QPointF(60, 60), QPointF(57, 60), QPointF(57, 3), QPointF(0, 3)});
            bend.spine = QPolygonF({QPointF(0, 1.5), QPointF(58.5, 1.5), QPointF(58.5, 60)});
            bend.spineWidth = 3;
            rf::Conductor wide = bend;
            wide.outline = QPolygonF({QPointF(100, 0), QPointF(160, 0), QPointF(160, 60), QPointF(150, 60), QPointF(150, 10), QPointF(100, 10)});
            wide.spine = QPolygonF({QPointF(100, 5), QPointF(155, 5), QPointF(155, 60)});
            wide.spineWidth = 10;
            const rf::Mesh bent = meshed({wide, bend}, 4, 20e-6);
            QVERIFY2(bent.ok(), qPrintable(bent.problems.join(QLatin1Char(' '))));
            QVERIFY2(std::abs(bent.narrowestByLayer.value(QStringLiteral("M3")) - 3) < 1e-6,
                     qPrintable(QString::number(bent.narrowestByLayer.value(QStringLiteral("M3")))));
            // (An L of arms 100 µm, 20 wide, drawn at 30 degrees - meshed
            //  turned, in its own frame: its width.)
            rf::Conductor ell;
            ell.layer = QStringLiteral("M4");
            ell.outline = QPolygonF({QPointF(0, -10), QPointF(110, -10), QPointF(110, 100), QPointF(90, 100), QPointF(90, 10), QPointF(0, 10)});
            ell.spine = QPolygonF({QPointF(0, 0), QPointF(100, 0), QPointF(100, 100)});
            ell.spineWidth = 20;
            QTransform turn;
            turn.rotate(30);
            ell.outline = turn.map(ell.outline);
            ell.spine = turn.map(ell.spine);
            const rf::Mesh turned = meshed({ell}, 4, 20e-6);
            QVERIFY2(turned.ok(), qPrintable(turned.problems.join(QLatin1Char(' '))));
            QVERIFY(std::any_of(turned.cells.cbegin(), turned.cells.cend(), [](const rf::MeshCell& c) { return c.turned(); }));
            QVERIFY2(std::abs(turned.narrowestByLayer.value(QStringLiteral("M4")) - 20) < 1e-3,
                     qPrintable(QString::number(turned.narrowestByLayer.value(QStringLiteral("M4")))));
        }
        {
            // A cell joined to the eight about it, none of them to another:
            // its links all there, but not at the nine points' weights - a
            // side's carrying what the two beside its far end would have.
            // Each link the same from either end, what it spreads it keeps:
            // all their currents' x along +x, the sum of |Jx| the sharp one's.
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            cellOf(mesh, QRectF(1, 1, 1, 1));
            for (int j = 0; j < 3; ++j)
                for (int i = 0; i < 3; ++i)
                    if (i != 1 || j != 1) cellOf(mesh, QRectF(i, j, 1, 1));
            for (int k = 1; k < 9; ++k) {
                const bool left = mesh.cells.at(k).centre.x() < 1.5;
                if (left)
                    runOf(mesh, solved, runs, k, 0, 1 + k % 3);
                else
                    runOf(mesh, solved, runs, 0, k, 1 + k % 3);
            }
            rf::CurrentDrawing how;
            how.quantity = rf::CurrentDrawing::AlongX;
            how.resolution = 1;
            const auto sumOf = [&](const rf::CurrentPicture& p) {
                double sum = 0;
                for (const rf::MeshCell& c : std::as_const(mesh.cells)) sum += valueAt(p.layers.first(), c.centre);
                return sum;
            };
            const double sharp = sumOf(rf::currentPicture(mesh, solved, runs, how));
            how.smoothing = 1.5;
            const double smooth = sumOf(rf::currentPicture(mesh, solved, runs, how));
            QVERIFY2(sharp > 0 && std::abs(smooth - sharp) < 1e-5 * sharp, qPrintable(QStringLiteral("%1, not %2").arg(smooth).arg(sharp)));
        }
    }

    // Where the sampling's edge cases fall, each on cells made by hand:
    void theSamplingHoldsItsCellsNeighboursNarrowOnesAndTheWay()
    {
        const auto cellOf = [](rf::Mesh& mesh, QRectF box) {
            rf::MeshCell c;
            c.layer = QStringLiteral("M1");
            c.outline = QPolygonF(box);
            c.centre = box.center();
            c.area = box.width() * box.height();
            mesh.cells << c;
        };
        const auto runOf = [](const rf::Mesh& mesh, rf::FullWave& solved, QList<rf::Complex>& runs, int a, int b, double density, double width) {
            rf::Filament f;
            f.from = mesh.cells.at(a).centre * 1e-6;
            f.to = mesh.cells.at(b).centre * 1e-6;
            f.width = width * 1e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(a, b);
            runs << rf::Complex(density * f.width, 0);
        };
        const auto valueAt = [](const rf::CurrentPicture& p, double x, double y) {
            const rf::CurrentRaster& r = p.layers.first();
            return double(r.values.at(qsizetype((y - r.box.top()) / r.step) * r.width + qsizetype((x - r.box.left()) / r.step)));
        };
        rf::CurrentDrawing how;
        how.resolution = 1;
        how.interpolation = rf::CurrentDrawing::Linear;

        // Linear in a wide cell between narrow ones (x 0-10, 10-40, 40-50):
        // its runs' middles at 15 and 35, inside it - between its edge and
        // a middle, the middle's value, not carried on past it.
        {
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            cellOf(mesh, QRectF(0, 0, 10, 10));
            cellOf(mesh, QRectF(10, 0, 30, 10));
            cellOf(mesh, QRectF(40, 0, 10, 10));
            runOf(mesh, solved, runs, 0, 1, 1, 10);
            runOf(mesh, solved, runs, 1, 2, 3, 10);
            const rf::CurrentPicture p = rf::currentPicture(mesh, solved, runs, how);
            for (const double x : {10.5, 12.5, 14.5})
                QVERIFY2(std::abs(valueAt(p, x, 5.5) - 1) < 1e-6, qPrintable(QStringLiteral("%1: %2").arg(x).arg(valueAt(p, x, 5.5))));
            for (const double x : {35.5, 39.5})
                QVERIFY2(std::abs(valueAt(p, x, 5.5) - 3) < 1e-6, qPrintable(QStringLiteral("%1: %2").arg(x).arg(valueAt(p, x, 5.5))));
            QVERIFY(std::abs(valueAt(p, 25.5, 5.5) - (1 + 2 * 10.5 / 20)) < 1e-5);
        }

        // Smooth toward the nearest cell beside it on a side: a wide lower
        // cell (x 0-20) carrying 1 A/m along x, two above it - the left one
        // carrying none, the right 5 A/m. Near its top, over the left one
        // it goes toward nought, over the right one toward 5.
        {
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            cellOf(mesh, QRectF(0, 0, 20, 10));    // 0
            cellOf(mesh, QRectF(20, 0, 20, 10));   // 1
            cellOf(mesh, QRectF(0, 10, 10, 10));   // 2
            cellOf(mesh, QRectF(10, 10, 10, 10));  // 3
            cellOf(mesh, QRectF(20, 10, 20, 10));  // 4
            runOf(mesh, solved, runs, 0, 1, 1, 10);
            runOf(mesh, solved, runs, 3, 4, 5, 10);
            runOf(mesh, solved, runs, 0, 2, 0, 10);
            runOf(mesh, solved, runs, 0, 3, 0, 10);
            how.interpolation = rf::CurrentDrawing::Smooth;
            const rf::CurrentPicture p = rf::currentPicture(mesh, solved, runs, how);
            // (At y 9.5, 4.5 of the 10 between the middles: 0.55 of its own
            //  1, and 0.45 of its neighbour's.)
            QVERIFY2(std::abs(valueAt(p, 5.5, 9.5) - 0.55) < 1e-5, qPrintable(QString::number(valueAt(p, 5.5, 9.5))));
            QVERIFY2(std::abs(valueAt(p, 14.5, 9.5) - (0.55 + 0.45 * 5)) < 1e-5, qPrintable(QString::number(valueAt(p, 14.5, 9.5))));
            how.interpolation = rf::CurrentDrawing::Linear;
        }

        // A strip upright (x 0-10, y 0-40) carrying 2 A/m up: its arrows
        // point up, and |Jy| is what it carries, |Jx| nothing. Beside it, a
        // cell narrower than a sample (x 20.6-20.9): it still has the one at
        // its middle.
        {
            rf::Mesh mesh;
            rf::FullWave solved;
            QList<rf::Complex> runs;
            for (int i = 0; i < 4; ++i) cellOf(mesh, QRectF(0, 10 * i, 10, 10));
            cellOf(mesh, QRectF(20.6, 0, 0.3, 40));
            for (int i = 0; i < 3; ++i) runOf(mesh, solved, runs, i, i + 1, 2, 10);
            how.arrows = true;
            const rf::CurrentPicture p = rf::currentPicture(mesh, solved, runs, how);
            // (40 across its 40 µm: one a µm, at their middles - ten across
            //  the strip and forty along it.)
            QCOMPARE(p.spacing, 1.0);
            QCOMPARE(p.arrows.size(), 400);
            for (const rf::CurrentArrow& a : p.arrows)
                QVERIFY2(std::abs(a.along.x()) < 1e-9 && std::abs(a.along.y() - 1) < 1e-9 && std::abs(a.value - 2) < 1e-6,
                         qPrintable(QStringLiteral("%1 %2 %3").arg(a.along.x()).arg(a.along.y()).arg(a.value)));
            QVERIFY2(!std::isnan(valueAt(p, 20.75, 20.5)), "the narrow cell has no sample");
            QVERIFY(std::isnan(valueAt(p, 15.5, 20.5)));
            // (Its picture: the highest y the first row - the narrow cell's
            //  one sample, the 21st row up of 40, the 20th down.)
            const rf::CurrentRaster& r = p.layers.first();
            QCOMPARE(r.height, 40);
            const QImage image = rf::currentImage(r, [](float) { return qRgba(200, 0, 0, 255); });
            QVERIFY(qAlpha(image.pixel(20, 19)) == 255 && qAlpha(image.pixel(20, 20)) == 0);
            QVERIFY(qAlpha(image.pixel(15, 19)) == 0 && qAlpha(image.pixel(5, 0)) == 255);
            // (A current a quarter turn ahead, j 2 A/m up: at 90 degrees,
            //  Re(2j j) = -2, its arrows down.)
            QList<rf::Complex> ahead = runs;
            for (rf::Complex& run : ahead) run *= rf::Complex(0, 1);
            how.phase = 90;
            for (const rf::CurrentArrow& a : rf::currentPicture(mesh, solved, ahead, how).arrows)
                QVERIFY2(std::abs(a.along.y() + 1) < 1e-9 && std::abs(a.value - 2) < 1e-6, qPrintable(QString::number(a.along.y())));
            how.phase = 0;
            how.arrows = false;
            how.quantity = rf::CurrentDrawing::AlongY;
            QVERIFY(std::abs(valueAt(rf::currentPicture(mesh, solved, runs, how), 5.5, 20.5) - 2) < 1e-6);
            how.quantity = rf::CurrentDrawing::AlongX;
            QVERIFY(std::abs(valueAt(rf::currentPicture(mesh, solved, runs, how), 5.5, 20.5)) < 1e-6);
        }
    }

    // Smooth: across the current's way too, between a cell and the one
    // beside it - two rows of four 10 µm cells touching, 1 A/m along the
    // lower and 3 along the upper, joined by runs that carry nothing.
    void smoothTakesTheCellBesideButNotPastTheEdge()
    {
        rf::Mesh mesh;
        rf::FullWave solved;
        QList<rf::Complex> runs;
        for (int row = 0; row < 2; ++row)
            for (int i = 0; i < 4; ++i) {
                rf::MeshCell c;
                c.layer = QStringLiteral("M1");
                c.outline = QPolygonF(QRectF(10 * i, 10 * row, 10, 10));
                c.centre = QPointF(10 * i + 5, 10 * row + 5);
                c.area = 100;
                mesh.cells << c;
            }
        const auto run = [&](int a, int b, double density) {
            rf::Filament f;
            f.from = mesh.cells.at(a).centre * 1e-6;
            f.to = mesh.cells.at(b).centre * 1e-6;
            f.width = 10e-6;
            solved.geometry << f;
            solved.ends << QPair<int, int>(a, b);
            runs << rf::Complex(density * f.width, 0);
        };
        for (int i = 0; i < 3; ++i) {
            run(i, i + 1, 1);
            run(4 + i, 5 + i, 3);
        }
        for (int i = 0; i < 4; ++i) run(i, 4 + i, 0);
        rf::CurrentDrawing how;
        how.resolution = 1;
        const auto valueAt = [&](const rf::CurrentPicture& p, double x, double y) {
            const rf::CurrentRaster& r = p.layers.first();
            return double(r.values.at(qsizetype((y - r.box.top()) / r.step) * r.width + qsizetype((x - r.box.left()) / r.step)));
        };
        // Linear: each row its own, a step at their edge.
        how.interpolation = rf::CurrentDrawing::Linear;
        const rf::CurrentPicture linear = rf::currentPicture(mesh, solved, runs, how);
        QVERIFY(std::abs(valueAt(linear, 15.5, 9.5) - 1) < 1e-6 && std::abs(valueAt(linear, 15.5, 10.5) - 3) < 1e-6);
        // Smooth: from the lower row's middle to the upper's, 1 to 3, 2 at
        // their edge from either side; beyond each middle, toward the
        // metal's edge, each row's own.
        how.interpolation = rf::CurrentDrawing::Smooth;
        const rf::CurrentPicture smooth = rf::currentPicture(mesh, solved, runs, how);
        for (const double y : {5.5, 7.5, 9.5, 10.5, 12.5, 14.5}) {
            const double expected = 1 + (y - 5) / 5;
            QVERIFY2(std::abs(valueAt(smooth, 15.5, y) - expected) < 1e-5, qPrintable(QStringLiteral("%1: %2").arg(y).arg(valueAt(smooth, 15.5, y))));
        }
        QVERIFY2(std::abs(valueAt(smooth, 15.5, 0.5) - 1) < 1e-6 && std::abs(valueAt(smooth, 15.5, 19.5) - 3) < 1e-6,
                 qPrintable(QStringLiteral("%1 %2").arg(valueAt(smooth, 15.5, 0.5)).arg(valueAt(smooth, 15.5, 19.5))));
    }

    // The Current density node: every model has it under Results, it reads
    // as it says, and changing it changes nothing a solution stands on.
    void theCurrentDensityNodeIsReadAndSolvesNothing()
    {
        rf::Model m = rf::Model::blank();
        rf::Node* node = m.root.child(QStringLiteral("rf_results"))->child(QStringLiteral("rf_current_density"));
        QVERIFY(node != nullptr);
        QStringList problems;
        QVERIFY(rf::currentDrawingOf(m, &problems) == rf::CurrentDrawing());
        QVERIFY(problems.isEmpty());
        const QByteArray stamp = rf::solveStampOf(m);
        node->props.insert(QStringLiteral("drive"), QStringLiteral("ampere"));
        node->props.insert(QStringLiteral("quantity"), QStringLiteral("instant"));
        node->props.insert(QStringLiteral("phase"), QStringLiteral("45 + 45"));
        node->props.insert(QStringLiteral("scale"), QStringLiteral("linear"));
        node->props.insert(QStringLiteral("decades"), QStringLiteral("2"));
        node->props.insert(QStringLiteral("bands"), QStringLiteral("0"));
        node->props.insert(QStringLiteral("interpolation"), QStringLiteral("linear"));
        node->props.insert(QStringLiteral("smoothing"), QStringLiteral("2[um]"));
        node->props.insert(QStringLiteral("resolution"), QStringLiteral("0.5[um]"));
        node->props.insert(QStringLiteral("arrows"), true);
        node->props.insert(QStringLiteral("arrows_across"), QStringLiteral("12"));
        rf::CurrentDrawing how = rf::currentDrawingOf(m, &problems);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char(' '))));
        QCOMPARE(how.drive, rf::CurrentDrawing::Ampere);
        QCOMPARE(how.quantity, rf::CurrentDrawing::Instant);
        QCOMPARE(how.phase, 90.0);
        QVERIFY(!how.decibels);
        QCOMPARE(how.decades, 2.0);
        QCOMPARE(how.bands, 0);
        QCOMPARE(how.interpolation, rf::CurrentDrawing::Linear);
        QVERIFY(std::abs(how.smoothing - 2) < 1e-9 && std::abs(how.resolution - 0.5) < 1e-9);
        QVERIFY(how.arrows && how.sampled());
        QCOMPARE(how.arrowsAcross, 12);
        node->props.insert(QStringLiteral("interpolation"), QStringLiteral("smooth"));
        QCOMPARE(rf::currentDrawingOf(m).interpolation, rf::CurrentDrawing::Smooth);
        // (Each quantity by its own name.)
        const QList<QPair<QString, rf::CurrentDrawing::Quantity>> quantities{{QStringLiteral("magnitude"), rf::CurrentDrawing::Magnitude},
                                                                              {QStringLiteral("peak"), rf::CurrentDrawing::Peak},
                                                                              {QStringLiteral("x"), rf::CurrentDrawing::AlongX},
                                                                              {QStringLiteral("y"), rf::CurrentDrawing::AlongY},
                                                                              {QStringLiteral("instant"), rf::CurrentDrawing::Instant}};
        for (const auto& [name, quantity] : quantities) {
            node->props.insert(QStringLiteral("quantity"), name);
            QCOMPARE(rf::currentDrawingOf(m).quantity, quantity);
        }
        // Drawn otherwise, solved the same: the stamp a kept solution is
        // taken by unchanged.
        QCOMPARE(rf::solveStampOf(m), stamp);
        // What does not read: said, and its default kept.
        node->props.insert(QStringLiteral("bands"), QStringLiteral("1"));
        node->props.insert(QStringLiteral("smoothing"), QStringLiteral("-1[um]"));
        node->props.insert(QStringLiteral("phase"), QStringLiteral("nothing"));
        problems.clear();
        how = rf::currentDrawingOf(m, &problems);
        QCOMPARE(how.bands, 24);
        QCOMPARE(how.smoothing, 0.0);
        QCOMPARE(how.phase, 0.0);
        QVERIFY2(problems.size() == 3, qPrintable(problems.join(QStringLiteral(" | "))));
        // A file written before it was: given it, read as before.
        rf::Model old = rf::Model::blank();
        old.root.child(QStringLiteral("rf_results"))->children.clear();
        const std::optional<rf::Model> back = rf::Model::fromJson(QJsonDocument(old.toObject()).toJson());
        QVERIFY(back && back->root.child(QStringLiteral("rf_results"))->child(QStringLiteral("rf_current_density")) != nullptr);
        QCOMPARE(rf::solveStampOf(*back), rf::solveStampOf(old));
    }

    // The current density drawn on the layout, and the Touchstone written,
    // are of the solve.
    void theCurrentDensityAndTheTouchstoneAreOfTheSolve()
    {
        const double length = 600, w = 100;
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> one{strip(0, 0, length, w)};
        const rf::Mesh mesh = meshed(one, 4, 50e-6);
        const rf::FullWave fw = rf::fullWaveOf(mesh, one, stack, QList<QPointF>{QPointF(0, w / 2), QPointF(length, w / 2)}, {1e8, 3e9, 6e9});
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        // At low frequency, across the middle the cells' |J| times their
        // breadth is the half of the port's ampere that charges the far
        // half: of the two columns of cells either side of it, each the
        // mean of its runs, the mean - by symmetry, exactly that half.
        const QHash<int, double> j = rf::currentDensity(fw, 0, 0);
        QVERIFY(!j.isEmpty());
        double left = 0, right = length;
        for (const rf::MeshCell& cell : mesh.cells) {
            if (cell.centre.x() < length / 2) left = std::max(left, cell.centre.x());
            if (cell.centre.x() > length / 2) right = std::min(right, cell.centre.x());
        }
        double middle = 0, atEnd = 0, nearEnd = 0;
        for (auto it = j.cbegin(); it != j.cend(); ++it) {
            const rf::MeshCell& cell = mesh.cells.at(it.key());
            const QRectF box = cell.outline.boundingRect();
            if (std::abs(cell.centre.x() - left) < 1e-6 || std::abs(cell.centre.x() - right) < 1e-6)
                middle += 0.5 * it.value() * box.height() * 1e-6;
            if (box.left() < 50) nearEnd = std::max(nearEnd, it.value());
            if (box.right() > length - 50) atEnd = std::max(atEnd, it.value());
        }
        qWarning("across the middle %.5f A; |J| up to %.4g A/m at the driven end, %.4g at the open one", middle, nearEnd, atEnd);
        QVERIFY2(std::abs(middle - 0.5) < 0.02, qPrintable(QString::number(middle)));
        QVERIFY2(nearEnd > 5 * atEnd, qPrintable(QStringLiteral("%1 %2").arg(nearEnd).arg(atEnd)));
        QVERIFY(rf::currentDensity(fw, 3, 0).isEmpty() && rf::currentDensity(fw, 0, 2).isEmpty());
        // Driven as a circuit drives it - a source of 50 Ohm, the far port
        // ended in 50 -, the millimetre of line is a short piece of wire at
        // 100 MHz: the same current all along it, 2 sqrt(50) / (50 + 50).
        const QHash<int, double> ended = rf::currentDensity(fw, 0, 0, true);
        double endedMiddle = 0;
        for (auto it = ended.cbegin(); it != ended.cend(); ++it) {
            const rf::MeshCell& cell = mesh.cells.at(it.key());
            if (std::abs(cell.centre.x() - left) < 1e-6 || std::abs(cell.centre.x() - right) < 1e-6)
                endedMiddle += 0.5 * it.value() * cell.outline.boundingRect().height() * 1e-6;
        }
        const double through = 2 * std::sqrt(50.0) / 100;
        qWarning("ended in 50 Ohm: across the middle %.6f A, of %.6f", endedMiddle, through);
        QVERIFY2(std::abs(endedMiddle / through - 1) < 0.01, qPrintable(QStringLiteral("%1 A, %2").arg(endedMiddle).arg(through)));

        // A two-port: S11 S21 S12 S22 a line, in the file's reference.
        const QString two = rf::touchstoneOf(fw, 75, {QStringLiteral("a line\nof 600 µm")});
        QVERIFY(two.startsWith(QStringLiteral("! a line\n! of 600 µm\n")));
        QVERIFY(two.contains(QStringLiteral("! Ports: 1 P1, 2 P2\n")) && two.contains(QStringLiteral("# Hz S RI R 75\n")));
        QStringList data;
        for (const QString& line : two.split(QLatin1Char('\n')))
            if (!line.isEmpty() && !line.startsWith(QLatin1Char('!')) && !line.startsWith(QLatin1Char('#'))) data << line;
        QCOMPARE(data.size(), 3);
        const QStringList cells = data.at(2).split(QLatin1Char(' '));
        QCOMPARE(cells.size(), 9);
        const QList<QList<Complex>> s = rf::scatteringOf(fw.z[2], 75.0);
        QCOMPARE(cells.at(0).toDouble(), 6e9);
        QVERIFY(std::abs(cells.at(3).toDouble() - s[1][0].real()) < 1e-11 && std::abs(cells.at(6).toDouble() - s[0][1].imag()) < 1e-11);
        QVERIFY(rf::touchstoneOf(fw, 0).isEmpty() && rf::touchstoneOf(rf::FullWave(), 50).isEmpty());

        // Touchstone's own two-port order is S11 S21 S12 S22, which only a
        // two-port that is not reciprocal can show.
        rf::FullWave oneWay;
        oneWay.frequencies = {1e9};
        oneWay.z = {{{Complex(50, 0), Complex(10, 0)}, {Complex(30, 0), Complex(50, 0)}}};
        oneWay.portNames = {"A", "B"};
        const QList<QList<Complex>> sOneWay = rf::scatteringOf(oneWay.z[0], 50.0);
        QVERIFY(std::abs(sOneWay[1][0] - sOneWay[0][1]) > 0.1);
        QStringList oneLine;
        for (const QString& line : rf::touchstoneOf(oneWay, 50).split(QLatin1Char('\n')))
            if (!line.isEmpty() && !line.startsWith(QLatin1Char('!')) && !line.startsWith(QLatin1Char('#'))) oneLine << line;
        QCOMPARE(oneLine.size(), 1);
        const QStringList terms = oneLine.first().split(QLatin1Char(' '));
        QVERIFY(std::abs(terms.at(3).toDouble() - sOneWay[1][0].real()) < 1e-11);   // S21 second
        QVERIFY(std::abs(terms.at(5).toDouble() - sOneWay[0][1].real()) < 1e-11);   // S12 third

        // Five ports: by rows, four to a line, each row on lines of its own.
        rf::FullWave five;
        five.frequencies = {1e9};
        QList<QList<Complex>> z;
        for (int i = 0; i < 5; ++i) {
            QList<Complex> row;
            for (int k = 0; k < 5; ++k) row << Complex(i == k ? 60.0 : 5.0, 0);
            z << row;
        }
        five.z = {z};
        five.portNames = {"A", "B", "C", "D", "E"};
        const QString many = rf::touchstoneOf(five, 50);
        QStringList rows;
        for (const QString& line : many.split(QLatin1Char('\n')))
            if (!line.isEmpty() && !line.startsWith(QLatin1Char('!')) && !line.startsWith(QLatin1Char('#'))) rows << line;
        QCOMPARE(rows.size(), 10);
        QCOMPARE(rows.at(0).split(QLatin1Char(' ')).size(), 9);   // f and four pairs
        QCOMPARE(rows.at(1).split(QLatin1Char(' '), Qt::SkipEmptyParts).size(), 2);   // the fifth pair
        QCOMPARE(rows.at(2).split(QLatin1Char(' '), Qt::SkipEmptyParts).size(), 8);   // row two's first four
    }

    // A via to the ground at the far end of a line, and an internal port's
    // own path to the same cells shorted - a port's path up from the ground
    // has a field, as a via has (G9 of the phase E check, addPortPaths()).
    // Over the via's own square the port's path is the via: its span, its
    // place at the centre of the cell it lands on, its cross-section; the
    // line shorted by either reads the same. Over the whole cell under a
    // point the path is broader, and the line shorted by the via less by it
    // is the two's partial inductances and their images' in closed form,
    // each cross-section's mean distance with itself standing in for its
    // breadth. Through 200 µm of 9.8 the same, as magnetostatics says: the
    // dielectric's part of G_zz, the potential along the runs and at the
    // port, and the line's G_zx along it all cancel. With the via over one
    // cell, and over two - a pair of vias side by side.
    void aViaToTheGroundIsItsOwnInductance()
    {
        const double h = 200e-6, w = 50, l = 2000, f = 1e8, omega = 2 * M_PI * f;
        // (Rosa's mean distance of a rectangle with itself, 0.2235 (a + b).)
        const auto closed = [h](const QRectF& box) {
            const double g = 0.2235 * (box.width() + box.height()) * 1e-6;
            return kMu0 / (4 * M_PI) * (linePair(0, h, 0, h, g) + linePair(0, h, -h, 0, g));
        };
        for (const int across : {1, 2}) {
            QList<double> broader;
            QRectF cell, part;   // (the last cell under the via, and the via's part of it)
            for (const double epsr : {1.0, 9.8}) {
                const rf::Stack stack = withVia(grounded(epsr, h), QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
                const QList<rf::Conductor> line = {strip(0, 0, l, w)};
                const QList<rf::Conductor> shorted = {strip(0, 0, l, w), on(QStringLiteral("V0"), l - w, 0, w, w)};
                const rf::Mesh meshA = evenly(shorted, across, 400e-6), meshB = evenly(line, across, 400e-6);
                QList<rf::FullWavePort> points = {edgePort(QPointF(0, w / 2))}, squares = points;
                for (const rf::MeshCell& c : meshB.cells)
                    if (c.outline.boundingRect().intersects(QRectF(l - w, 0, w, w))) {
                        points << internalPort(c.centre, QStringLiteral("M1"));
                        cell = c.outline.boundingRect();
                        part = cell.intersected(QRectF(l - w, 0, w, w));
                        rf::FullWavePort over = internalPort(part.center(), QStringLiteral("M1"));
                        over.size = part.size();
                        squares << over;
                    }
                QCOMPARE(points.size(), 1 + across);
                const rf::FullWave a = rf::fullWaveOf(meshA, shorted, stack, {edgePort(QPointF(0, w / 2))}, {f});
                const rf::FullWave b = rf::fullWaveOf(meshB, line, stack, points, {f});
                const rf::FullWave c = rf::fullWaveOf(meshB, line, stack, squares, {f});
                QVERIFY2(a.ok() && b.ok() && c.ok(), qPrintable(why(a) + why(b) + why(c)));
                QVERIFY2(says(a.lines, qPrintable(QStringLiteral("%1 of the runs are vias, %1 of them to the ground").arg(across))),
                         qPrintable(a.lines.join(" | ")));
                const Complex za = a.z.at(0).at(0).at(0);
                const double asVia = (za - 1.0 / keptAdmittance(c, 0, 1)(0, 0)).imag() / omega;
                broader << (za - 1.0 / keptAdmittance(b, 0, 1)(0, 0)).imag() / omega;
                // The port's path over the via's square is the via.
                QVERIFY2(std::abs(asVia) < 1e-4 * closed(part),
                         qPrintable(QStringLiteral("%1 nH off the via's %2").arg(asVia * 1e9).arg(closed(part) * 1e9)));
                // It radiates a little and gives nothing back.
                QVERIFY2(za.real() > 0 && a.gain <= 1e-12, qPrintable(QStringLiteral("Re Z %1, gain %2").arg(za.real()).arg(a.gain)));
                // An ampere in at the port all goes down the via at 100 MHz,
                // drawn on the via's own cells round its sides: each run's
                // density times its perimeter, summed, is the ampere.
                const QHash<int, double> density = rf::currentDensity(a, 0, 0);
                QHash<int, double> down;
                for (auto it = a.viaCells.cbegin(); it != a.viaCells.cend(); ++it) {
                    QVERIFY(meshA.cells.at(it.key()).layer == QLatin1String("V0") && density.contains(it.key()));
                    down.insert(it.value(), density.value(it.key()) * 4 * a.geometry.at(it.value()).width);
                }
                double total = 0;
                for (const double i : std::as_const(down)) total += i;
                QVERIFY2(down.size() == across && std::abs(total - 1.0) < 1e-3,
                         qPrintable(QStringLiteral("%1 via run(s) drawn, %2 A down them").arg(down.size()).arg(total)));
                qWarning().noquote() << QStringLiteral("%1 across, eps_r %2: the via less the port's path over its square %3 nH; "
                                                       "over the cell %4 nH, of the two closed forms %5")
                                            .arg(across).arg(epsr).arg(asVia * 1e9, 0, 'e', 2).arg(broader.last() * 1e9, 0, 'f', 6)
                                            .arg((closed(part) - closed(cell)) * 1e9, 0, 'f', 6);
            }
            // (Over two cells a pair side by side, coupled as near ones are:
            //  measured 1.2 times half the one's, the vias' squares and the
            //  paths' not alike near.)
            const double one = closed(part) - closed(cell);
            if (across == 1) QVERIFY2(std::abs(broader.at(0) / one - 1) < 1e-3, "in vacuum, the closed forms");
            else QVERIFY2(broader.at(0) / (0.5 * one) > 0.7 && broader.at(0) / (0.5 * one) < 1.3, "a pair side by side");
            // (Measured 5e-3: 0.17 pH of the 72 the broader path has - the
            //  dielectric's part of a path's G_zz cancels to a part in a
            //  thousand of the whole, its potential taken across its mean
            //  distance, here 2.5 times the via's.)
            QVERIFY2(std::abs(broader.at(1) / broader.at(0) - 1) < 1e-2, "the dielectric changes nothing");
        }
    }

    // A magnetic substrate (a slab's
    // mu_r, which no solve had). By magnetostatics, the via-to-ground's
    // inductance less its port's broader path's - the case above - would be
    // mu_r times free space's through one magnetic slab, and through two
    // slabs of half the height each their mean, were the field round each
    // vertical current horizontal all along it: it is, and the same across a
    // horizontal face, B its mu times it - but the currents close at its top
    // along the magnetic face, and the full wave reads a little over:
    // measured x1.528, x3.141 and x10.78 for mu_r 1.5, 3 and 10, x2.663 for
    // the two slabs' 2.5 (the kernels themselves exact: test_rf25_wave's
    // aMagneticStacksKernelsAreFreeSpacesAtItsWavenumber). Its dielectric
    // changes it by 0.4 %. And a microstrip on 100 µm of eps_r 4,
    // mu_r 3: the full wave's phase constant and Z0 at 1 GHz are the
    // quasi-static solve's, whose L is by duality the charge solve of the
    // stack with 1/mu_r for each permittivity (its eps_eff then eps_eff
    // mu_eff), within 2 %.
    void aMagneticSubstrateIsInTheFullWave()
    {
        const double h = 200e-6, w = 50, l = 2000, f = 1e8, omega = 2 * M_PI * f;
        const auto inductance = [&](const rf::Stack& bare) {
            const rf::Stack stack = withVia(bare, QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
            const QList<rf::Conductor> line = {strip(0, 0, l, w)};
            const QList<rf::Conductor> shorted = {strip(0, 0, l, w), on(QStringLiteral("V0"), l - w, 0, w, w)};
            const rf::Mesh meshA = evenly(shorted, 1, 400e-6), meshB = evenly(line, 1, 400e-6);
            QList<rf::FullWavePort> points = {edgePort(QPointF(0, w / 2))};
            for (const rf::MeshCell& c : meshB.cells)
                if (c.outline.boundingRect().intersects(QRectF(l - w, 0, w, w))) points << internalPort(c.centre, QStringLiteral("M1"));
            const rf::FullWave a = rf::fullWaveOf(meshA, shorted, stack, {edgePort(QPointF(0, w / 2))}, {f});
            const rf::FullWave b = rf::fullWaveOf(meshB, line, stack, points, {f});
            if (!a.ok() || !b.ok()) {
                qWarning().noquote() << why(a) + why(b);
                return 0.0;
            }
            return (a.z.at(0).at(0).at(0) - 1.0 / keptAdmittance(b, 0, 1)(0, 0)).imag() / omega;
        };
        const auto magnetic = [](rf::Stack s, double mur) {
            for (rf::Layer& layer : s.layers)
                if (layer.kind == rf::Layer::Substrate) layer.mur = mur;
            return s;
        };
        const double free = inductance(grounded(1, h));
        QVERIFY(free > 0);
        for (const auto& [epsr, mur] : {std::pair{1.0, 3.0}, std::pair{9.8, 3.0}}) {
            const double one = inductance(magnetic(grounded(epsr, h), mur));
            qWarning("eps_r %g, mu_r %g: %.5g nH, %.4f times free space's", epsr, mur, one * 1e9, one / free);
            QVERIFY2(one / free > mur && one / free < 1.08 * mur, qPrintable(QStringLiteral("x%1 for mu_r %2").arg(one / free).arg(mur)));
        }
        // Two slabs, mu_r 4 under 1, eps_r 9.8 under 4: their mean, 2.5.
        rf::Stack two = grounded(9.8, h / 2);
        for (rf::Layer& layer : two.layers)
            if (layer.kind == rf::Layer::Substrate) layer.mur = 4;
        rf::Layer upper;
        upper.kind = rf::Layer::Dielectric;
        upper.name = QStringLiteral("D1");
        upper.tag = QStringLiteral("d1");
        upper.thickness = h / 2;
        upper.epsr = 4;
        two.layers.insert(2, upper);
        const double split = inductance(two);
        qWarning("mu_r 4 under 1: %.5g nH, %.4f times free space's (their mean 2.5)", split * 1e9, split / free);
        QVERIFY2(split / free > 2.5 && split / free < 1.08 * 2.5, qPrintable(QStringLiteral("x%1 for their mean 2.5").arg(split / free)));

        // The microstrip, the full wave against the quasi-static solve.
        const double fl = 1e9, k0 = 2 * M_PI * fl / kC0;
        const rf::Stack ferrite = magnetic(grounded(4, 100e-6), 3);
        rf::Extraction e;
        const rf::FullWave a = line(ferrite, 1000, 100, 4, 100e-6, 4, {fl}, &e);
        const rf::FullWave b = line(ferrite, 2000, 100, 4, 100e-6, 4, {fl});
        QVERIFY2(a.ok() && b.ok() && e.ok(), qPrintable(why(a) + why(b) + e.problems.join(" | ")));
        QVERIFY2(says(e.lines, "A layer is magnetic"), qPrintable(e.lines.join(" | ")));
        const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, fl);
        const TwoLine wave = twoLine(chainOf(zOf(a, 0)), chainOf(zOf(b, 0)), 1000e-6, 2000e-6, k0 * std::sqrt(lp.epsilonEff));
        const double em = std::pow(wave.gamma.imag() / k0, 2);
        qWarning("eps_r 4, mu_r 3 at 1 GHz: the full wave's eps_eff mu_eff %.5g and Z0 %.5g Ohm; the quasi-static %.5g, %.5g",
                 em, wave.z0.real(), lp.epsilonEff, lp.z0);
        QVERIFY2(std::abs(em / lp.epsilonEff - 1) < 0.02, qPrintable(QStringLiteral("%1 against %2").arg(em).arg(lp.epsilonEff)));
        QVERIFY2(std::abs(wave.z0.real() / lp.z0 - 1) < 0.02, qPrintable(QStringLiteral("%1 against %2").arg(wave.z0.real()).arg(lp.z0)));
        // And not as though it were not magnetic: eps_eff mu_eff some 2.5
        // times the plain substrate's.
        rf::Extraction plain;
        line(grounded(4, 100e-6), 1000, 100, 4, 100e-6, 4, {fl}, &plain);
        QVERIFY(lp.epsilonEff > 1.5 * rf::lineParameters(plain, 0, 1000e-6, fl).epsilonEff);
        // A magnetic loss alone, mu_r 1: the quasi-static solve says it
        // leaves it out (the review of fa249cbd).
        rf::Stack lossy = grounded(4, 100e-6);
        for (rf::Layer& layer : lossy.layers)
            if (layer.kind == rf::Layer::Substrate) layer.mtand = 0.05;
        rf::Extraction el;
        line(lossy, 1000, 100, 4, 100e-6, 4, {fl}, &el);
        QVERIFY2(el.ok() && says(el.lines, "A layer has a magnetic loss tangent") && !says(el.lines, "A layer is magnetic"),
                 qPrintable(el.lines.join(" | ")));
    }

    // A uniaxial substrate (sapphire's
    // eps_t 9.4 in the plane, eps_z 11.6 along z). A microstrip on 100 µm of
    // it at 1 GHz: the full wave's eps_eff and Z0 are the quasi-static
    // solve's within 1.5 %, whose C is that of the isotropic substrate of
    // sqrt(eps_t eps_z) its depth times sqrt(eps_t/eps_z), to the digit (the
    // static transformation, in the static Green's function); and the via to
    // the ground's inductance less its port's path's - the case above - is
    // the isotropic one's, by magnetostatics, within 1 %.
    void aUniaxialSubstrateIsInTheFullWave()
    {
        const double et = 9.4, ez = 11.6, h = 100e-6, fl = 1e9, k0 = 2 * M_PI * fl / kC0;
        rf::Stack sapphire = grounded(et, h);
        for (rf::Layer& l : sapphire.layers)
            if (l.kind == rf::Layer::Substrate) l.epsz = ez;
        rf::Extraction e;
        const rf::FullWave a = line(sapphire, 1000, 100, 4, 100e-6, 4, {fl}, &e);
        const rf::FullWave b = line(sapphire, 2000, 100, 4, 100e-6, 4, {fl});
        QVERIFY2(a.ok() && b.ok() && e.ok(), qPrintable(why(a) + why(b) + e.problems.join(" | ")));
        const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, fl);
        const TwoLine wave = twoLine(chainOf(zOf(a, 0)), chainOf(zOf(b, 0)), 1000e-6, 2000e-6, k0 * std::sqrt(lp.epsilonEff));
        const double ee = std::pow(wave.gamma.imag() / k0, 2);
        rf::Extraction iso;
        line(grounded(std::sqrt(et * ez), h * std::sqrt(et / ez)), 1000, 100, 4, 100e-6, 4, {fl}, &iso);
        qWarning("sapphire at 1 GHz: the full wave's eps_eff %.5g and Z0 %.5g Ohm; the quasi-static %.5g, %.5g; its C %.6g pF, "
                 "the isotropic equivalent's %.6g",
                 ee, wave.z0.real(), lp.epsilonEff, lp.z0, e.selfCapacitance(0) * 1e12, iso.selfCapacitance(0) * 1e12);
        QVERIFY2(std::abs(ee / lp.epsilonEff - 1) < 0.015, qPrintable(QStringLiteral("%1 against %2").arg(ee).arg(lp.epsilonEff)));
        QVERIFY2(std::abs(wave.z0.real() / lp.z0 - 1) < 0.015, qPrintable(QStringLiteral("%1 against %2").arg(wave.z0.real()).arg(lp.z0)));
        QVERIFY2(std::abs(e.selfCapacitance(0) / iso.selfCapacitance(0) - 1) < 1e-9,
                 qPrintable(QStringLiteral("%1 against %2").arg(e.selfCapacitance(0)).arg(iso.selfCapacitance(0))));
        // Not as though it were isotropic of either.
        rf::Extraction plane;
        line(grounded(et, h), 1000, 100, 4, 100e-6, 4, {fl}, &plane);
        QVERIFY(std::abs(e.selfCapacitance(0) / plane.selfCapacitance(0) - 1) > 0.02);

        // The via, as the case above.
        const double hv = 200e-6, w = 50, l = 2000, f = 1e8, omega = 2 * M_PI * f;
        const auto inductance = [&](const rf::Stack& bare) {
            const rf::Stack stack = withVia(bare, QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
            const QList<rf::Conductor> strips = {strip(0, 0, l, w)};
            const QList<rf::Conductor> shorted = {strip(0, 0, l, w), on(QStringLiteral("V0"), l - w, 0, w, w)};
            const rf::Mesh meshA = evenly(shorted, 1, 400e-6), meshB = evenly(strips, 1, 400e-6);
            QList<rf::FullWavePort> points = {edgePort(QPointF(0, w / 2))};
            for (const rf::MeshCell& c : meshB.cells)
                if (c.outline.boundingRect().intersects(QRectF(l - w, 0, w, w))) points << internalPort(c.centre, QStringLiteral("M1"));
            const rf::FullWave va = rf::fullWaveOf(meshA, shorted, stack, {edgePort(QPointF(0, w / 2))}, {f});
            const rf::FullWave vb = rf::fullWaveOf(meshB, strips, stack, points, {f});
            if (!va.ok() || !vb.ok()) {
                qWarning().noquote() << why(va) + why(vb);
                return 0.0;
            }
            return (va.z.at(0).at(0).at(0) - 1.0 / keptAdmittance(vb, 0, 1)(0, 0)).imag() / omega;
        };
        rf::Stack tall = grounded(et, hv);
        for (rf::Layer& layer : tall.layers)
            if (layer.kind == rf::Layer::Substrate) layer.epsz = ez;
        const double isotropic = inductance(grounded(et, hv)), uniaxial = inductance(tall);
        qWarning("the via: %.5g nH uniaxial, %.5g isotropic", uniaxial * 1e9, isotropic * 1e9);
        QVERIFY(isotropic > 0);
        QVERIFY2(std::abs(uniaxial / isotropic - 1) < 0.01, qPrintable(QStringLiteral("%1 against %2").arg(uniaxial).arg(isotropic)));
    }

    // A metal lid. A centred
    // stripline - 100 µm of eps_r 4, a 100 µm strip, 100 µm more, the lid on
    // it - is TEM: the full wave's eps_eff is eps_r within 0.5 % at 1 and 10
    // GHz (3.9988, 3.9992), its Z0 the quasi-static solve's and Cohn's exact
    // one within 1 % (50.22 and 50.21 Ohm against 50.216). A microstrip
    // under a lid over 200 µm of air: at 1 GHz the full wave's eps_eff and
    // Z0 the quasi-static's within 1 %, its C above the open line's.
    // (The lines are read from two lengths with the ports' own paths up from
    // the ground left out: between a ground and a lid those paths couple to
    // each other as two long wires do, not dying with distance as over an
    // open ground, and the two lengths do not cancel it - with them the
    // stripline's L per metre read 4 % high from 1 and 2 mm, 1.9 % from 2
    // and 4 mm. That coupling is the ports', and the solve says so.) And a
    // lid near a line, below.
    void aLidIsInTheFullWave()
    {
        const auto lidded = [](double epsUpper, double upper, double gap) {
            rf::Stack s = grounded(epsUpper > 0 ? epsUpper : 9.8, 100e-6);
            if (upper > 0) {
                rf::Layer d;
                d.kind = rf::Layer::Dielectric;
                d.name = QStringLiteral("UP");
                d.tag = QStringLiteral("up");
                d.thickness = upper;
                d.epsr = epsUpper;
                s.layers << d;
            }
            rf::Layer lid;
            lid.kind = rf::Layer::Cover;
            lid.name = QStringLiteral("LID");
            lid.tag = QStringLiteral("lid");
            lid.variant = QStringLiteral("perfect");
            lid.thickness = gap;
            s.layers << lid;
            return s;
        };
        const double b = 200e-6, w = 100e-6;
        const double k = 1 / std::cosh(M_PI * w / (2 * b)), kp = std::tanh(M_PI * w / (2 * b));
        const auto ellipticK = [](double m) {
            double a = 1, g = std::sqrt(1 - m * m);
            for (int i = 0; i < 60 && std::abs(a - g) > 1e-16 * a; ++i) {
                const double next = (a + g) / 2;
                g = std::sqrt(a * g);
                a = next;
            }
            return M_PI / (2 * a);
        };
        const double cohn = 376.730313668 / 2 / 4 * ellipticK(k) / ellipticK(kp);
        rf::FullWaveControl noPaths;
        noPaths.portPaths = false;
        const auto solve = [&noPaths](const rf::Stack& st, double length, double f) {
            const QList<rf::Conductor> cs{strip(0, 0, length, 100)};
            return rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(length, 50))}, {f}, 1e-6, &noPaths);
        };
        // A lid near the line - 20 µm over the strip, its runs 100 µm long -:
        // its L per metre at 1 GHz the quasi-static one's within 1 % (0.9999;
        // the lid's image left in the remainder, read at the runs' middles,
        // it was 9 % low).
        {
            const rf::Stack st = lidded(0, 0, 20e-6);
            rf::Extraction e;
            line(st, 1000, 100, 4, 100e-6, 4, {1e9}, &e);
            const rf::FullWave a = solve(st, 1000, 1e9), c = solve(st, 2000, 1e9);
            QVERIFY2(a.ok() && c.ok() && e.ok(), qPrintable(why(a) + why(c)));
            // Its sides open, its ports returning through the ground: the
            // guide they feed warned of, not only noted.
            QVERIFY2(says(a.warnings, "The lid has no side walls"), qPrintable(a.warnings.join(" | ")));
            const LowFrequency lf = lowFrequency(a, c, 0, 1000e-6, 2000e-6);
            const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, 1e9);
            QVERIFY2(std::abs(lf.lPer / lp.l - 1) < 0.01, qPrintable(QStringLiteral("L %1 nH/mm against %2").arg(lf.lPer * 1e6).arg(lp.l * 1e6)));
            // The compressed solve's the dense one's: its static parts, kept
            // once, hold the lid's image as the dense one's do.
            rf::FullWaveControl compressed = noPaths;
            compressed.matrix = rf::FullWaveControl::Matrix::Compressed;
            const QList<rf::Conductor> cs{strip(0, 0, 2000, 100)};
            const rf::FullWave h = rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, {1e9}, 1e-6, &compressed);
            QVERIFY2(h.ok(), qPrintable(why(h)));
            QVERIFY2(std::abs(h.z.at(0).at(1).at(0) / c.z.at(0).at(1).at(0) - 1.0) < 1e-4,
                     qPrintable(QStringLiteral("Z21 %1 compressed, %2 dense").arg(std::abs(h.z.at(0).at(1).at(0))).arg(std::abs(c.z.at(0).at(1).at(0)))));
        }
        for (const auto& [st, name] : {std::pair{lidded(4, 100e-6, 0), QStringLiteral("stripline")},
                                       std::pair{lidded(0, 0, 200e-6), QStringLiteral("microstrip under a lid")}}) {
            rf::Extraction e;
            line(st, 1000, 100, 4, 100e-6, 4, {1e9}, &e);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            // (The microstrip at 1 GHz alone: at 10 GHz it is dispersive, and
            //  the quasi-static no reference - eps_eff 6.17 against 6.06.)
            for (const double fl : name == QStringLiteral("stripline") ? QList<double>{1e9, 10e9} : QList<double>{1e9}) {
                const double k0 = 2 * M_PI * fl / kC0;
                const rf::FullWave a = solve(st, 1000, fl), c = solve(st, 2000, fl);
                QVERIFY2(a.ok() && c.ok(), qPrintable(why(a) + why(c)));
                QVERIFY2(says(a.lines, "A perfect metal lid closes the stack"), qPrintable(a.lines.join(" | ")));
                const rf::LineParameters lp = rf::lineParameters(e, 0, 1000e-6, fl);
                const TwoLine wave = twoLine(chainOf(zOf(a, 0)), chainOf(zOf(c, 0)), 1000e-6, 2000e-6, k0 * std::sqrt(lp.epsilonEff));
                const double ee = std::pow(wave.gamma.imag() / k0, 2);
                qWarning("%s at %g GHz: the full wave's eps_eff %.5g and Z0 %.5g Ohm; the quasi-static %.5g, %.5g (Cohn's Z0 %.5g)", qPrintable(name),
                         fl / 1e9, ee, wave.z0.real(), lp.epsilonEff, lp.z0, cohn);
                QVERIFY2(std::abs(ee / lp.epsilonEff - 1) < 0.01, qPrintable(QStringLiteral("%1 against %2").arg(ee).arg(lp.epsilonEff)));
                QVERIFY2(std::abs(wave.z0.real() / lp.z0 - 1) < 0.01, qPrintable(QStringLiteral("%1 against %2").arg(wave.z0.real()).arg(lp.z0)));
                if (name == QStringLiteral("stripline")) {
                    QVERIFY2(std::abs(ee / 4 - 1) < 0.005, qPrintable(QString::number(ee)));
                    QVERIFY2(std::abs(wave.z0.real() / cohn - 1) < 0.01, qPrintable(QStringLiteral("%1 against Cohn's %2").arg(wave.z0.real()).arg(cohn)));
                }
            }
            if (name == QStringLiteral("stripline")) {
                // The guide's second wave, its TE1: a half wave across 200 µm
                // of eps_r 4, c0 / (2 b sqrt(eps_r)).
                const double te1 = kC0 / (2 * b * 2);
                QVERIFY2(std::abs(rf::secondSurfaceWave(st, 1e13) / te1 - 1) < 1e-6,
                         qPrintable(QStringLiteral("%1 GHz against %2").arg(rf::secondSurfaceWave(st, 1e13) / 1e9).arg(te1 / 1e9)));
            } else {
                rf::Extraction open;
                line(grounded(9.8, 100e-6), 1000, 100, 4, 100e-6, 4, {1e9}, &open);
                QVERIFY(e.selfCapacitance(0) > open.selfCapacitance(0));
            }
        }
    }

    // A box: a line between two of its
    // walls, its ports at them, the walls their reference.
    //  - A centred stripline of eps_r 4, 200 µm, its walls along it 2 mm
    //    off: TEM - from two lengths eps_eff 4 within 0.5 %, Z0 Cohn's within
    //    1 % (3.9973, 50.214 Ohm against 50.216): the images across the
    //    walls it ends on, a current's the same
    //    and a charge's the opposite, and those along it far.
    //  - The same in vacuum, its walls along it 100 µm off each edge: its C
    //    per metre the channel's 2D one (34.19 pF/m, test_rf25_static's
    //    reference) within 1 % (34.16); and the split between the guide's
    //    modes the rectangle sums and the rest the images sum, moved, moves
    //    Z21 by 1.2e-4.
    //  - A box 5 by 5 mm, 0.25 mm of eps_r 10 under 0.25 mm of air, two
    //    stubs 0.25 mm long from opposite walls: |S21| peaks at its TM110, by
    //    the two slabs' transverse resonance (30.908 GHz), within 0.2 %; the
    //    resonance said beside the answer, and a frequency near it flagged.
    void aBoxIsInTheFullWave()
    {
        const auto boxed = [](double epsr, double b, const QRectF& box) {
            rf::Stack s = grounded(epsr, b / 2);
            rf::Layer d;
            d.kind = rf::Layer::Dielectric;
            d.name = QStringLiteral("UP");
            d.tag = QStringLiteral("up");
            d.thickness = b / 2;
            d.epsr = epsr;
            rf::Layer lid;
            lid.kind = rf::Layer::Cover;
            lid.name = QStringLiteral("LID");
            lid.tag = QStringLiteral("lid");
            lid.variant = QStringLiteral("perfect");
            lid.walls = true;
            lid.box = box;
            s.layers << d << lid;
            return s;
        };
        const auto solve = [](const rf::Stack& st, double length, double width, const QList<double>& fs, const rf::FullWaveControl* control = nullptr) {
            const QList<rf::Conductor> cs{strip(0, 0, length, width)};
            return rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st,
                                  {edgePort(QPointF(0, width / 2), QStringLiteral("M1"), QPointF(-1, 0)),
                                   edgePort(QPointF(length, width / 2), QStringLiteral("M1"), QPointF(1, 0))},
                                  fs, 1e-6, control);
        };
        const double b = 200e-6, w = 100e-6, er = 4;
        const auto ellipticK = [](double m) {
            double a = 1, g = std::sqrt(1 - m * m);
            for (int i = 0; i < 60 && std::abs(a - g) > 1e-16 * a; ++i) {
                const double next = (a + g) / 2;
                g = std::sqrt(a * g);
                a = next;
            }
            return M_PI / (2 * a);
        };
        const double cohn = 376.730313668 / std::sqrt(er) / 4 * ellipticK(1 / std::cosh(M_PI * w / (2 * b))) / ellipticK(std::tanh(M_PI * w / (2 * b)));
        // The stripline, its walls along it far.
        {
            const double fl = 1e9, k0 = 2 * M_PI * fl / kC0;
            const auto stack = [&](double l) { return boxed(er, b, QRectF(QPointF(0, -2e-3), QPointF(l * 1e-6, 2.1e-3))); };
            const rf::FullWave a = solve(stack(1000), 1000, 100, {fl}), c = solve(stack(2000), 2000, 100, {fl});
            QVERIFY2(a.ok() && c.ok(), qPrintable(why(a) + why(c)));
            // (Its walls close the lid's guide: nothing warned of it.)
            QVERIFY2(!says(a.warnings, "The lid has no side walls"), qPrintable(a.warnings.join(" | ")));
            const TwoLine wave = twoLine(chainOf(zOf(a, 0)), chainOf(zOf(c, 0)), 1000e-6, 2000e-6, k0 * 2);
            const double ee = std::pow(wave.gamma.imag() / k0, 2);
            qWarning("a boxed stripline at 1 GHz: eps_eff %.5g, Z0 %.5g Ohm (Cohn's %.5g)", ee, wave.z0.real(), cohn);
            QVERIFY2(std::abs(ee / er - 1) < 0.005, qPrintable(QString::number(ee)));
            QVERIFY2(std::abs(wave.z0.real() / cohn - 1) < 0.01, qPrintable(QStringLiteral("%1 against %2").arg(wave.z0.real()).arg(cohn)));
            QVERIFY2(says(a.lines, "The box resonates"), qPrintable(a.lines.join(" | ")));
            // A port off the walls: refused.
            const rf::FullWave off = solve(boxed(er, b, QRectF(QPointF(-100e-6, -2e-3), QPointF(1000e-6, 2.1e-3))), 1000, 100, {fl});
            QVERIFY2(!off.ok() && says(off.problems, "In a box a port stands at a wall"), qPrintable(why(off)));
            // A shape past the walls, or wholly outside the box: refused by
            // name - each came to "nothing finite".
            {
                const QList<rf::Conductor> cs{strip(0, 0, 1000, 100), strip(0, 2500, 1000, 100)};
                const rf::FullWave outside = rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, stack(1000),
                                                            {edgePort(QPointF(0, 50), QStringLiteral("M1"), QPointF(-1, 0)),
                                                             edgePort(QPointF(1000, 50), QStringLiteral("M1"), QPointF(1, 0))},
                                                            {fl});
                QVERIFY2(!outside.ok() && says(outside.problems, "In a box every shape is inside its walls"), qPrintable(why(outside)));
                // (Asked compressed, a box is held dense, and said.)
                rf::FullWaveControl compressed;
                compressed.matrix = rf::FullWaveControl::Matrix::Compressed;
                const rf::FullWave asked = solve(stack(1000), 1000, 100, {fl}, &compressed);
                QVERIFY2(asked.ok() && says(asked.lines, "a solve in a box is held dense"), qPrintable(why(asked)));
            }
        }
        // In a channel, in vacuum; and the split moved.
        {
            const double fl = 1e9;
            const auto stack = [&](double l) { return boxed(1, b, QRectF(QPointF(0, -100e-6), QPointF(l * 1e-6, 200e-6))); };
            const rf::FullWave a = solve(stack(1000), 1000, 100, {fl}), c = solve(stack(2000), 2000, 100, {fl});
            QVERIFY2(a.ok() && c.ok(), qPrintable(why(a) + why(c)));
            const LowFrequency lf = lowFrequency(a, c, 0, 1000e-6, 2000e-6);
            qWarning("a vacuum stripline in a channel: C %.5g pF/m, L %.5g nH/m", lf.cPer * 1e12, lf.lPer * 1e9);
            QVERIFY2(std::abs(lf.cPer / 34.186e-12 - 1) < 0.01, qPrintable(QStringLiteral("C %1 pF/m against 34.19").arg(lf.cPer * 1e12)));
            QVERIFY2(std::abs(lf.lPer * lf.cPer * kC0 * kC0 - 1) < 0.01, qPrintable(QStringLiteral("L C c^2 %1").arg(lf.lPer * lf.cPer * kC0 * kC0)));
            rf::FullWaveControl split;
            split.boxSplit = 5000;
            const rf::FullWave moved = solve(stack(1000), 1000, 100, {fl}, &split);
            QVERIFY2(moved.ok(), qPrintable(why(moved)));
            // (1.2e-4 apart: the rectangle's sum is read at the cells' middles,
            //  the images over the cells, and the guide's TE1 and TM1 below
            //  their cutoff, which it takes at the default split, die over 64
            //  µm - cells 25 µm wide.)
            QVERIFY2(std::abs(moved.z.at(0).at(1).at(0) / a.z.at(0).at(1).at(0) - 1.0) < 5e-4,
                     qPrintable(QStringLiteral("Z21 %1, the split moved %2").arg(std::abs(a.z.at(0).at(1).at(0))).arg(std::abs(moved.z.at(0).at(1).at(0)))));
        }
        // The resonator: on 0.25 mm of eps_r 10 under as much air, where a
        // current on the face couples to the guide's quasi-TEM mode (in one
        // fill the TM110 mode is E_z alone, and a horizontal current, J.E
        // nought, does not touch it). Its TM110 by the two slabs' transverse
        // resonance, written here: the TM line shorted at both ends,
        // Z1 tan(kz1 d) + Z2 tan(kz2 d) = 0 at kr = sqrt(2) pi/a, Z = kz/(w eps).
        {
            const double a = 5e-3, d = 0.25e-3;
            const auto across = [&](double fr) {
                const double wr = 2 * M_PI * fr, kr = std::sqrt(2.0) * M_PI / a;
                const Complex k1 = std::sqrt(Complex(wr * wr * kMu0 * rf::kEps0 * 10 - kr * kr, 0)), k2 = std::sqrt(Complex(wr * wr * kMu0 * rf::kEps0 - kr * kr, 0));
                return (k1 / (wr * rf::kEps0 * 10) * std::tan(k1 * d) + k2 / (wr * rf::kEps0) * std::tan(k2 * d)).real();
            };
            double lo = 10e9, hi = 60e9;
            for (int i = 0; i < 200; ++i) {
                const double mid = 0.5 * (lo + hi);
                if ((across(mid) > 0) == (across(lo) > 0)) lo = mid;
                else hi = mid;
            }
            const double f110 = 0.5 * (lo + hi);
            rf::Stack st = boxed(10, 2 * d, QRectF(0, 0, a, a));
            st.layers[st.layers.size() - 2].epsr = 1;   // (the air over the face)
            // (Stubs 0.25 mm long: their own loading lowers the resonance -
            //  |S21| peaked 1.12 % low with 1 mm stubs, 0.25 % with 0.5 mm, on
            //  it within the sweep's eighth of a per cent with these.)
            const double stub = 250;
            const QList<rf::Conductor> cs{strip(0, 2400, stub, 200), strip(5000 - stub, 2400, stub, 200)};
            QList<double> fs;
            for (int i = 0; i <= 40; ++i) fs << f110 * (0.96 + 0.05 * i / 40);
            const rf::FullWave r = rf::fullWaveOf(meshed(cs, 2, 100e-6, 4), cs, st,
                                                  {edgePort(QPointF(0, 2500), QStringLiteral("M1"), QPointF(-1, 0)),
                                                   edgePort(QPointF(5000, 2500), QStringLiteral("M1"), QPointF(1, 0))},
                                                  fs);
            QVERIFY2(r.ok(), qPrintable(why(r)));
            int peak = 0;
            for (int k = 0; k < fs.size(); ++k)
                if (std::abs(r.s.at(k).at(1).at(0)) > std::abs(r.s.at(peak).at(1).at(0))) peak = k;
            qWarning("the box's resonator: |S21| peaks at %.5g GHz (%.3g), TM110 at %.5g", fs.at(peak) / 1e9, std::abs(r.s.at(peak).at(1).at(0)), f110 / 1e9);
            QVERIFY2(std::abs(fs.at(peak) / f110 - 1) < 0.002, qPrintable(QStringLiteral("%1 GHz against %2").arg(fs.at(peak) / 1e9).arg(f110 / 1e9)));
            QVERIFY2(says(r.lines, qPrintable(QString::number(f110 / 1e9, 'g', 5))), qPrintable(r.lines.join(" | ")));
            QVERIFY(!r.warnings.isEmpty());
        }
    }

    // A number an expression comes to that is not finite is refused, where
    // it was taken: a substrate "1/0" thick
    // read as infinity, no problem said, and the charge solve was at work
    // for ever; a permittivity of "0/0" solved to answers said to be right;
    // a lumped element's R of "0/0" passed its check of nought or above as
    // NaN, its S NaN and said to be right.
    // What a stack says that it was solved without:
    // a metal with a conductivity and no thickness,
    // lossless in the full wave - a 1 mm line's series R 3.7e-8 Ohm at 1 GHz
    // -, warned of; and a dielectric whose loss tangent is too high for
    // Djordjevic-Sarkar - eps -0.33 at 300 GHz of 0.3 at 1 GHz, gain -,
    // refused by the solvers too, not by the model's reader alone.
    void whatAStackSolvedWithoutIsSaid()
    {
        const QList<rf::Conductor> line{strip(0, 0, 1000, 100)};
        const QList<rf::FullWavePort> ends{edgePort(QPointF(0, 50)), edgePort(QPointF(1000, 50))};
        const rf::FullWave thin = rf::fullWaveOf(meshed(line, 3, 100e-6), line, grounded(4, 100e-6, 0, 0, 5.8e7), ends, {1e9});
        QVERIFY2(thin.ok() && says(thin.warnings, "M1 has a conductivity but no thickness"), qPrintable(why(thin) + thin.warnings.join(" | ")));
        const rf::FullWave thick = rf::fullWaveOf(meshed(line, 3, 100e-6), line, grounded(4, 100e-6, 0, 2e-6, 5.8e7), ends, {1e9});
        QVERIFY2(thick.ok() && !says(thick.warnings, "no thickness"), qPrintable(why(thick) + thick.warnings.join(" | ")));
        rf::Stack lossy = grounded(4, 100e-6, 0.3);
        lossy.layers[1].dispersion = QStringLiteral("djordjevic_sarkar");
        lossy.layers[1].dispersionAt = 1e9;
        QVERIFY2(says(rf::layersOf(lossy).problems, "too high for Djordjevic-Sarkar"), qPrintable(rf::layersOf(lossy).problems.join(" | ")));
        lossy.layers[1].tand = 0.02;
        QVERIFY(rf::layersOf(lossy).ok());
        const rf::FullWave refused = rf::fullWaveOf(meshed(line, 3, 100e-6), line, [&] {
            rf::Stack s = lossy;
            s.layers[1].tand = 0.3;
            return s;
        }(), ends, {1e9});
        QVERIFY2(!refused.ok() && says(refused.problems, "too high for Djordjevic-Sarkar"), qPrintable(why(refused)));
        // And what the reader says cannot be, refused by the solvers, not taken
        // as something else - a loss tangent below nought was solved as nought,
        // a permeability of nought or less as 1, an eps_z under 1 as none (the
        // review of 1213eeef). A thickness of nothing is not among them: a sheet.
        // And the reader's others, which were solved smooth, isotropic or not
        // dispersive (the review of 3f31f0c4): an eps_y under 1, a dispersion
        // given at 0 Hz or past 1 THz, a metal's roughness below nought,
        // Huray nodules of no radius, a surface ratio below nought.
        const QList<std::tuple<std::function<void(rf::Stack&)>, const char*>> wrong{
            {[](rf::Stack& s) { s.layers[1].epsr = 0.5; }, "relative permittivity below 1 (0.5)"},
            {[](rf::Stack& s) { s.layers[1].tand = -0.02; }, "loss tangent below zero"},
            {[](rf::Stack& s) { s.layers[1].sigma = -1; }, "conductivity below zero"},
            {[](rf::Stack& s) { s.layers[1].mur = 0; }, "permeability of no more than nought"},
            {[](rf::Stack& s) { s.layers[1].mtand = -0.1; }, "magnetic loss tangent below zero"},
            {[](rf::Stack& s) { s.layers[1].epsz = 0.5; }, "permittivity along z below 1 (0.5)"},
            {[](rf::Stack& s) { s.layers[1].epsy = 0.5; }, "permittivity along x or y below 1"},
            {[](rf::Stack& s) {
                 s.layers[1].dispersion = QStringLiteral("djordjevic_sarkar");
                 s.layers[1].dispersionAt = 0;
             },
             "outside Djordjevic-Sarkar's poles"},
            {[](rf::Stack& s) {
                 s.layers[1].dispersion = QStringLiteral("djordjevic_sarkar");
                 s.layers[1].dispersionAt = 1e13;
             },
             "outside Djordjevic-Sarkar's poles"},
            {[](rf::Stack& s) { s.layers[2].roughness = -1e-6; }, "M1 has a roughness below zero"},
            // (A metal's conductivity below nought was solved as a perfect
            //  conductor, as nought is: the review's P61.)
            {[](rf::Stack& s) { s.layers[2].sigma = -5.8e7; }, "M1 has a conductivity below zero"},
            // (And a ground plane's: of metal, or a surface impedance.)
            {[](rf::Stack& s) {
                 s.layers[0].variant = QStringLiteral("metal");
                 s.layers[0].sigma = -5.8e7;
             },
             "GND has a conductivity below zero"},
            {[](rf::Stack& s) {
                 s.layers[0].variant = QStringLiteral("impedance");
                 s.layers[0].sigma = -0.01;
             },
             "GND has a surface impedance below zero"},
            {[](rf::Stack& s) {
                 s.layers[2].huray = true;
                 s.layers[2].surfaceRatio = 2;
             },
             "M1's nodules have no radius"},
            {[](rf::Stack& s) {
                 s.layers[2].huray = true;
                 s.layers[2].nodule = 0.5e-6;
                 s.layers[2].surfaceRatio = -1;
             },
             "M1's surface ratio is below nought"},
            // (Past 1e12 no material's: the wavelength in it a hair, and
            //  the mesh's cells cut to it past any count.)
            {[](rf::Stack& s) { s.layers[1].epsr = 1e300; }, "SUB has a relative permittivity above 1e12 (1e+300)"},
            {[](rf::Stack& s) { s.layers[1].epsz = 2e12; }, "SUB has a relative permittivity above 1e12 (2e+12 along z)"},
            // (Every one of them, as the model's own check has them: along x
            //  and beyond its shapes too, and one along an axis of no number.)
            {[](rf::Stack& s) { s.layers[1].epsx = 2e12; }, "SUB has a relative permittivity above 1e12 (2e+12 along x)"},
            {[](rf::Stack& s) { s.layers[1].beyond = 2e12; }, "SUB has a relative permittivity above 1e12 (2e+12 beyond its shapes)"},
            {[](rf::Stack& s) { s.layers[1].epsy = std::numeric_limits<double>::quiet_NaN(); }, "SUB has a relative permittivity above 1e12 (nan along y)"}};
        for (const auto& [make, words] : wrong) {
            rf::Stack s = grounded(4, 100e-6, 0, 2e-6, 5.8e7);
            make(s);
            QVERIFY2(says(rf::valueProblemsOf(s), words), qPrintable(QString::fromLatin1(words) + ": " + rf::valueProblemsOf(s).join(" | ")));
            const rf::FullWave w = rf::fullWaveOf(meshed(line, 3, 100e-6), line, s, ends, {1e9});
            QVERIFY2(!w.ok() && says(w.problems, words), qPrintable(QString::fromLatin1(words) + ": " + why(w)));
            const rf::Extraction e = rf::extract(meshed(line, 3, 100e-6), line, s);
            QVERIFY2(!e.ok() && says(e.problems, words), qPrintable(QString::fromLatin1(words) + ": " + e.problems.join(" | ")));
        }
        QVERIFY(rf::valueProblemsOf(grounded(4, 100e-6, 0, 2e-6, 5.8e7)).isEmpty());
        QVERIFY(rf::layersOf(grounded(4, 100e-6)).ok());
    }

    void aNumberThatIsNotFiniteIsRefused()
    {
        for (const char* text : {"0/0", "1/0", "sqrt(-1)"}) {
            rf::Model m = rf::Model::blank();
            rf::Node e = m.make(QStringLiteral("rf_internal_port"));
            e.label = QStringLiteral("R9");
            e.props.insert(QStringLiteral("element"), QStringLiteral("lumped"));
            e.props.insert(QStringLiteral("r"), QString::fromLatin1(text));
            for (rf::Node& n : m.root.children)
                if (n.type == QStringLiteral("rf_ports")) n.children.push_back(e);
            QString problem;
            QVERIFY2(rf::portsOf(m, &problem).isEmpty() && problem.contains(QStringLiteral("R9")), qPrintable(QString::fromLatin1(text) + ": " + problem));
        }
        for (const QString key : {QStringLiteral("thickness"), QStringLiteral("epsr")})
            for (const char* text : {"0/0", "1/0"}) {
                rf::Model m = rf::Model::blank();
                for (rf::Node& n : m.stackNode().children)
                    if (n.type == QStringLiteral("rf_substrate")) n.props.insert(key, QString::fromLatin1(text));
                const rf::Stack st = m.stack();
                QVERIFY2(says(st.problems, "no finite number"), qPrintable(key + " " + QString::fromLatin1(text) + ": " + st.problems.join(" | ")));
            }
        // And not solved: a thickness that would not read was taken as
        // nought, and solved to "its matrix is singular" - the reason, which
        // the stack said, never said by the solve (the review of cd6e59b9).
        for (const char* text : {"1e400[um]", "-sqrt(-11e-6)"}) {
            rf::Model m = rf::Model::blank();
            for (rf::Node& n : m.stackNode().children)
                if (n.type == QStringLiteral("rf_substrate")) n.props.insert(QStringLiteral("thickness"), QString::fromLatin1(text));
            rf::Processed processed;
            processed.conductors << strip(0, 0, 100, 10);
            for (const char* solver : {"quasi_static", "full_wave"}) {
                rf::SolveRequest request;
                request.solver = QLatin1String(solver);
                rf::SolveJob job;
                const QString why = rf::setUpSolve(job, m, processed, rf::Mesh(), request, QString());
                QVERIFY2(why.contains(QStringLiteral("thickness is not a number")),
                         qPrintable(QStringLiteral("%1 %2: %3").arg(QLatin1String(text), QLatin1String(solver), why)));
            }
        }
        rf::Model m = rf::Model::blank();
        for (rf::Node& n : m.root.children)
            if (n.type == QStringLiteral("rf_study")) n.props.insert(QStringLiteral("to"), QStringLiteral("1/0"));
        QString problem;
        QVERIFY2(rf::studySweep(m, &problem).isEmpty() && problem.contains(QStringLiteral("no finite number")), qPrintable(problem));

        // A shape "1/0" long, and a sweep past kMostSweepPoints: said by the
        // model's problems, as its stack's 1/0 is, and not only by the solve -
        // the shape's as no finite number, not "not a constant".
        rf::Model own = rf::Model::blank();
        QString metal;
        for (const rf::Layer& l : own.stack().layers)
            if (l.kind == rf::Layer::Metal && metal.isEmpty()) metal = l.name;
        QVERIFY(!metal.isEmpty());
        QVERIFY(own.add(own.layout().tag, own.make(QStringLiteral("rf_shapes"))) != nullptr);
        rf::Node strip = own.make(QStringLiteral("rf_shape"));
        strip.label = QStringLiteral("S1");
        strip.props = QJsonObject{{"layer", metal}, {"x", "0"}, {"y", "0"}, {"width", "1/0"}, {"height", "50[um]"}};
        QVERIFY(own.add(own.layout().child(QStringLiteral("rf_shapes"))->tag, strip) != nullptr);
        QVERIFY2(says(own.problems(), "comes to inf, no finite number"), qPrintable(own.problems().join(" | ")));
        own.root.child(QStringLiteral("rf_study"))->props.insert(QStringLiteral("points"), QStringLiteral("200001"));
        QVERIFY2(says(own.problems(), "past the 100001"), qPrintable(own.problems().join(" | ")));
        // And the study's other refusals, in the solve's own words (the review
        // of 1213eeef: they were the solve's alone).
        for (const auto& [key, text, words] : QList<std::tuple<const char*, const char*, const char*>>{
                 {"points", "1/0", "Study: points is not a number (it comes to inf, no finite number)"},
                 {"points", "0", "A sweep wants at least one point"},
                 {"points", "-3", "A sweep wants at least one point"},
                 {"from", "-1[GHz]", "cannot be less than nothing"},
                 {"to", "1/0", "Study: to is not a number (it comes to inf, no finite number)"}}) {
            rf::Model m = rf::Model::blank();
            QVERIFY2(m.problems().filter(QStringLiteral("sweep")).isEmpty() && m.problems().filter(QStringLiteral("Study")).isEmpty(),
                     qPrintable(m.problems().join(" | ")));
            m.root.child(QStringLiteral("rf_study"))->props.insert(QLatin1String(key), QString::fromLatin1(text));
            QString solve;
            rf::studySweep(m, &solve);
            QVERIFY2(solve.contains(QLatin1String(words)) && m.problems().contains(solve),
                     qPrintable(QStringLiteral("%1 %2: %3 against %4").arg(key, text, solve, m.problems().join(" | "))));
        }
    }

    // Lumped elements: each solved as
    // a port, then folded in by its own impedance at each frequency. On a
    // line of 100 µm on 100 µm of eps_r 9.8 (some 49 Ohm), 1 mm, edge ports:
    //  - a series R of 50 Ohm across a 20 µm gap at its middle - an internal
    //    port over one pad returning through a terminal over the other -:
    //    S21 = 2 Z0/(2 Z0 + R), 2/3, at 0.2 GHz within 1 %;
    //  - a shunt C of 3 pF to the ground at its middle: S11 = -j w C Z0/(2 +
    //    j w C Z0) at 0.5 GHz within 3 %;
    //  - a parallel L and C to the ground at their exact resonance: the line
    //    unloaded, to 1e-9 - an open folded as one, its admittance nought -,
    //    and nothing in parallel, an admittance of nought exactly, to 1e-12;
    //  - a series L and C to the ground: S21's notch at 1/(2 pi sqrt(LC)),
    //    3.18 GHz, within 3 % (the element's path up from the ground);
    //  - each answer's ports the measuring ones alone, and passive.
    void lumpedElementsAreFoldedIn()
    {
        const rf::Stack st = grounded(9.8, 100e-6);
        const auto element = [](const QString& name, QPointF at, double r, double l, double c, bool parallel) {
            rf::FullWavePort p = internalPort(at, QStringLiteral("M1"));
            p.name = name;
            p.size = QSizeF(20, 100);
            p.lumped.on = true;
            p.lumped.r = r;
            p.lumped.l = l;
            p.lumped.c = c;
            p.lumped.parallel = parallel;
            return p;
        };
        const rf::FullWavePort p1 = edgePort(QPointF(0, 50), QStringLiteral("M1"), QPointF(-1, 0));
        const rf::FullWavePort p2 = edgePort(QPointF(1000, 50), QStringLiteral("M1"), QPointF(1, 0));
        // Read from a model: an internal port whose "What it is" says lumped.
        {
            rf::Model m = rf::Model::blank();
            rf::Node e = m.make(QStringLiteral("rf_internal_port"));
            e.label = QStringLiteral("R9");
            e.props.insert(QStringLiteral("element"), QStringLiteral("lumped"));
            e.props.insert(QStringLiteral("r"), QStringLiteral("47"));
            e.props.insert(QStringLiteral("l"), QStringLiteral("2[nH]"));
            e.props.insert(QStringLiteral("topology"), QStringLiteral("parallel"));
            rf::Node* ports = nullptr;
            for (rf::Node& n : m.root.children)
                if (n.type == QStringLiteral("rf_ports")) ports = &n;
            QVERIFY(ports != nullptr);
            ports->children.push_back(e);
            QString problem;
            const QList<rf::FullWavePort> read = rf::portsOf(m, &problem);
            QVERIFY2(problem.isEmpty(), qPrintable(problem));
            bool found = false;
            for (const rf::FullWavePort& p : read)
                if (p.name == QStringLiteral("R9"))
                    found = p.lumped.on && p.lumped.r == 47 && std::abs(p.lumped.l - 2e-9) < 1e-21 && p.lumped.c == 0 && p.lumped.parallel;
            QVERIFY(found);
            ports->children.back().props.insert(QStringLiteral("r"), QStringLiteral("-1"));
            rf::portsOf(m, &problem);
            QVERIFY2(problem.contains(QStringLiteral("nought or above")), qPrintable(problem));
            ports->children.back().props.insert(QStringLiteral("r"), QStringLiteral("47"));
            // An element is no port elsewhere either (the review of 8abc6cbb):
            // the quasi-static loop's two ends are the model's two measuring
            // ports, the element listed before them; and a TRL calibration of
            // the two-port it is is not refused as a three-port.
            {
                const rf::Node element = ports->children.back();
                ports->children.clear();   // (the blank model's own ports, if any)
                ports->children.push_back(element);
            }
            for (const char* name : {"P8", "P9"}) {
                rf::Node e2 = m.make(QStringLiteral("rf_edge_port"));
                e2.label = QLatin1String(name);
                e2.props.insert(QStringLiteral("x"), name == QByteArray("P8") ? QStringLiteral("10[um]") : QStringLiteral("20[um]"));
                ports->children.push_back(e2);
            }
            rf::Processed processed;
            processed.conductors << strip(0, 0, 100, 10);
            rf::SolveRequest quasi;
            quasi.solver = QStringLiteral("quasi_static");
            rf::SolveJob loopJob;
            rf::setUpSolve(loopJob, m, processed, rf::Mesh(), quasi, QString());
            QVERIFY(loopJob.loop);
            QCOMPARE(loopJob.in, QPointF(10, 0));
            QCOMPARE(loopJob.out, QPointF(20, 0));
            rf::Node trl = m.make(QStringLiteral("rf_trl"));
            ports->children.push_back(trl);
            rf::SolveRequest wave;
            wave.solver = QStringLiteral("full_wave");
            rf::SolveJob trlJob;
            const QString trlSaid = rf::setUpSolve(trlJob, m, processed, rf::Mesh(), wave, QString());
            QVERIFY2(!trlSaid.contains(QStringLiteral("two-port")), qPrintable(trlSaid));
            // (A sweep with 0 Hz refused as it is set up, before anything is
            //  solved: TRL's lines have no phase there.)
            wave.frequencies = {0, 1e9};
            rf::SolveJob dcJob;
            const QString dcSaid = rf::setUpSolve(dcJob, m, processed, rf::Mesh(), wave, QString());
            QVERIFY2(dcSaid.contains(QStringLiteral("at 0 Hz they have none")), qPrintable(dcSaid));
        }
        // The series R across a gap.
        {
            const QList<rf::Conductor> halves{strip(0, 0, 490, 100), strip(510, 0, 490, 100)};
            rf::FullWavePort r = element(QStringLiteral("R1"), QPointF(480, 50), 50, 0, 0, false);
            rf::PortTerminal pad;
            pad.name = QStringLiteral("R1-");
            pad.at = QPointF(520, 50);
            pad.metal = QStringLiteral("M1");
            pad.size = QSizeF(20, 100);
            r.terminals = true;
            r.returns = {pad};
            const rf::FullWave w = rf::fullWaveOf(meshed(halves, 4, 50e-6), halves, st, {p1, p2, r}, {0.2e9});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            QCOMPARE(w.portNames.size(), 2);
            QCOMPARE(w.s.at(0).size(), 2);
            const double s21 = std::abs(w.s.at(0).at(1).at(0));
            qWarning("a series R of 50 Ohm across a gap: |S21| %.5g (2/3)", s21);
            QVERIFY2(std::abs(s21 / (2.0 / 3) - 1) < 0.01, qPrintable(QString::number(s21)));
            QVERIFY(w.gain < 1e-6);
            QVERIFY(says(w.lines, "Lumped elements"));
            // Its currents with the element's in them: the three-port solved
            // plain, port 1's ampere drives I3 = -Z31/(Z33 + R) through the
            // element (port 2 open), and the runs carry port 1's own currents
            // and I3 of the element's.
            rf::FullWavePort plain = r;
            plain.lumped.on = false;
            const rf::FullWave raw = rf::fullWaveOf(meshed(halves, 4, 50e-6), halves, st, {p1, p2, plain}, {0.2e9});
            QVERIFY2(raw.ok(), qPrintable(why(raw)));
            const Complex i3 = -raw.z.at(0).at(2).at(0) / (raw.z.at(0).at(2).at(2) + 50.0);
            double worst = 0, scale = 0;
            for (int q = 0; q < w.currents.at(0).at(0).size(); ++q) {
                const Complex want = raw.currents.at(0).at(0).at(q) + i3 * raw.currents.at(0).at(2).at(q);
                worst = std::max(worst, std::abs(w.currents.at(0).at(0).at(q) - want));
                scale = std::max(scale, std::abs(want));
            }
            QVERIFY2(worst < 1e-9 * scale, qPrintable(QStringLiteral("%1 apart of %2").arg(worst).arg(scale)));
        }
        const QList<rf::Conductor> line{strip(0, 0, 1000, 100)};
        const rf::Mesh mesh = meshed(line, 4, 50e-6);
        // The shunt C.
        {
            const double f = 0.5e9, c = 3e-12, x = 2 * M_PI * f * c * 50;
            const rf::FullWave w = rf::fullWaveOf(mesh, line, st, {p1, p2, element(QStringLiteral("C1"), QPointF(500, 50), 0, 0, c, true)}, {f});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            const Complex want = -Complex(0, x) / (2.0 + Complex(0, x));
            qWarning("a shunt C of 3 pF: |S11| %.5g, the circuit's %.5g", std::abs(w.s.at(0).at(0).at(0)), std::abs(want));
            QVERIFY2(std::abs(std::abs(w.s.at(0).at(0).at(0)) / std::abs(want) - 1) < 0.03, qPrintable(QString::number(std::abs(w.s.at(0).at(0).at(0)))));
            QVERIFY(w.gain < 1e-6);
        }
        // The parallel L and C at their exact resonance: an open.
        {
            const double f0 = 2e9, l = 1e-9, c = 1 / (std::pow(2 * M_PI * f0, 2) * l);
            const rf::FullWave loaded = rf::fullWaveOf(mesh, line, st, {p1, p2, element(QStringLiteral("T1"), QPointF(500, 50), 0, l, c, true)}, {f0});
            const rf::FullWave bare = rf::fullWaveOf(mesh, line, st, {p1, p2}, {f0});
            // (And nothing in parallel: an admittance of nought exactly, which
            //  as an impedance is infinite, and NaN.)
            const rf::FullWave empty = rf::fullWaveOf(mesh, line, st, {p1, p2, element(QStringLiteral("O1"), QPointF(500, 50), 0, 0, 0, true)}, {f0});
            QVERIFY2(loaded.ok() && bare.ok() && empty.ok(), qPrintable(why(loaded) + why(bare) + why(empty)));
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j)
                    QVERIFY2(std::abs(loaded.s.at(0).at(i).at(j) - bare.s.at(0).at(i).at(j)) < 1e-9
                                 && std::abs(empty.s.at(0).at(i).at(j) - bare.s.at(0).at(i).at(j)) < 1e-12,
                             qPrintable(QStringLiteral("S%1%2 %3 against %4").arg(i + 1).arg(j + 1).arg(std::abs(loaded.s.at(0).at(i).at(j))).arg(std::abs(bare.s.at(0).at(i).at(j)))));
        }
        // The series L and C to the ground: a notch.
        {
            const double l = 1e-9, c = 2.5e-12, f0 = 1 / (2 * M_PI * std::sqrt(l * c));
            QList<double> fs;
            for (int i = 0; i <= 30; ++i) fs << f0 * (0.85 + 0.2 * i / 30);
            const rf::FullWave w = rf::fullWaveOf(mesh, line, st, {p1, p2, element(QStringLiteral("N1"), QPointF(500, 50), 0, l, c, false)}, fs);
            QVERIFY2(w.ok(), qPrintable(why(w)));
            int notch = 0;
            for (int k = 0; k < fs.size(); ++k)
                if (std::abs(w.s.at(k).at(1).at(0)) < std::abs(w.s.at(notch).at(1).at(0))) notch = k;
            qWarning("a series L C to the ground: the notch at %.4g GHz (|S21| %.3g), 1/(2 pi sqrt(LC)) %.4g", fs.at(notch) / 1e9,
                     std::abs(w.s.at(notch).at(1).at(0)), f0 / 1e9);
            QVERIFY2(std::abs(fs.at(notch) / f0 - 1) < 0.03, qPrintable(QStringLiteral("%1 GHz").arg(fs.at(notch) / 1e9)));
            QVERIFY(std::abs(w.s.at(notch).at(1).at(0)) < 0.2);
            QVERIFY(w.gain < 1e-6);
        }
    }

    // A coax or via port: a line fed from below, an internal port at each end up
    // from the ground through the substrate, its current up a path of its own
    // with a via's field - a probe's. Its eps_eff and Z0 from two lengths at
    // 5 GHz are the edge-fed line's within 1 % (each feed's own discontinuity
    // the same at both lengths, and gone).
    void aLineFedFromBelowIsTheLineFedAtItsEdge()
    {
        const rf::Stack st = grounded(9.8, 100e-6);
        const double fl = 5e9, k0 = 2 * M_PI * fl / kC0;
        const auto solve = [&](double length, bool below) {
            const QList<rf::Conductor> cs{strip(0, 0, length, 100)};
            const QList<rf::FullWavePort> ports = below
                                                      ? QList<rf::FullWavePort>{internalPort(QPointF(25, 50), QStringLiteral("M1")),
                                                                                internalPort(QPointF(length - 25, 50), QStringLiteral("M1"))}
                                                      : QList<rf::FullWavePort>{edgePort(QPointF(0, 50), QStringLiteral("M1"), QPointF(-1, 0)),
                                                                                edgePort(QPointF(length, 50), QStringLiteral("M1"), QPointF(1, 0))};
            return rf::fullWaveOf(meshed(cs, 4, 50e-6), cs, st, ports, {fl});
        };
        QList<double> ee, z0;
        for (const bool below : {false, true}) {
            const rf::FullWave a = solve(1000, below), c = solve(2000, below);
            QVERIFY2(a.ok() && c.ok(), qPrintable(why(a) + why(c)));
            const TwoLine wave = twoLine(chainOf(zOf(a, 0)), chainOf(zOf(c, 0)), 1000e-6, 2000e-6, k0 * 2.5);
            ee << std::pow(wave.gamma.imag() / k0, 2);
            z0 << wave.z0.real();
        }
        qWarning("fed at its edge: eps_eff %.5g, Z0 %.5g Ohm; from below: %.5g, %.5g", ee.at(0), z0.at(0), ee.at(1), z0.at(1));
        QVERIFY2(std::abs(ee.at(1) / ee.at(0) - 1) < 0.01, qPrintable(QStringLiteral("%1 against %2").arg(ee.at(1)).arg(ee.at(0))));
        QVERIFY2(std::abs(z0.at(1) / z0.at(0) - 1) < 0.01, qPrintable(QStringLiteral("%1 against %2").arg(z0.at(1)).arg(z0.at(0))));
    }

    // A bond wire:
    // 25 µm across, from a pad on 10 µm of vacuum over a ground to a pad
    // 1 mm away shorted to the ground, its arc 150 µm over them, driven
    // from the ground at the first pad. Its L at 100 MHz is the arc's and its
    // image's (a numerical Neumann integral of the parabola in 400 pieces and
    // of its mirror, the wire's own by the thin-wire kernel, written here)
    // within 10 % - 0.631 against 0.580 nH, the staircase's legs over the
    // arc's rise. Its resistance at 1 GHz, gold, its run as long as its span,
    // a round wire's along it and its legs' within 10 % (0.1581 against
    // 0.1463 Ohm: meshed without the bond-wired stack, its runs not cut with
    // a cell under each leg).
    // A bond wire high over its ground, meshed as the app meshes it (the
    // solve stack's round-wire layers): its R is a round wire's along its
    // span and its legs, its skin a cylinder's, whatever the cells across
    // - each of its strips one cell across and each leg one bar (at six
    // across, its strips' current crowded to their edges and
    // its legs were bundles of thin vias, 1.8 to 2.3 times a round wire's,
    // where one across read 1.04). Gold, 25 µm, 1.5 mm, its pads 254 µm over
    // the ground, at 1 GHz.
    void aBondWiresResistanceIsARoundWiresOnAnyMesh()
    {
        const double a = 12.5e-6, za = 254e-6, fr = 1e9, sigma = 4.1e7;
        rf::Stack base = withVia(grounded(1, za), QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
        rf::BondWire gold;
        gold.name = QStringLiteral("W1");
        gold.fromMetal = gold.toMetal = QStringLiteral("M1");
        gold.diameter = 2 * a;
        gold.sigma = sigma;
        // (And drawn at a slant, its R its own along x: cut into slices along
        //  the layout's axes, each a cell, it read 2.2 % low at 5 degrees,
        //  12 % at 15 and 17 % at 45 - and its layers' narrowest metal the
        //  slices' widths, 0.17 to 0.71 of the wire's.)
        QHash<int, double> straight;   // (each loop's and count's R along x)
        for (const double degrees : {0.0, 5.0, 15.0, 45.0})
        for (const double height : {150e-6, 300e-6}) {
            const double turn = degrees * M_PI / 180;
            const QPointF way(std::cos(turn), std::sin(turn)), end = 1500 * way;
            const QList<rf::Conductor> pads{strip(-50, -50, 100, 100), strip(end.x() - 50, end.y() - 50, 100, 100),
                                            on(QStringLiteral("V0"), end.x() - 25, end.y() - 25, 50, 50)};
            gold.to = end;
            gold.height = height;
            const rf::BondWired bw = rf::withBondWires(base, pads, {gold});
            QVERIFY2(bw.ok(), qPrintable(bw.problems.join(" | ")));
            // Its length: its span, and its fitted heights' steps up and down.
            QList<double> z;
            double h = 0;
            for (const rf::Layer& layer : bw.stack.layers) {
                if (layer.kind == rf::Layer::Metal && layer.standsFor == gold.name) z << h;
                if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) h += layer.thickness;
            }
            QCOMPARE(z.size(), 3);
            double legs = std::abs(z.first() - za) + std::abs(z.last() - za);
            for (int i = 0; i + 1 < z.size(); ++i) legs += std::abs(z.at(i + 1) - z.at(i));
            // (A round wire's R along its path, its skin a cylinder's - 10.7 %
            //  over the thin-skin R, rs/(2 pi a), the skin a fifth of its
            //  radius here.)
            const double want = rf::roundWireImpedance(sigma, a, fr).real() * (1.5e-3 + legs);
            for (const int across : {1, 6}) {
                rf::MeshSettings how;
                how.maximum = 25e-6;
                how.cellsAcross = across;
                const rf::Mesh mesh = rf::meshOf(bw.conductors, how, bw.stack, 0);
                // (One cell across each strip, one to each leg: a strip e^1.5 a
                //  wide across the way the wire runs, a leg a/0.44705 square.)
                const QPointF normal(-way.y(), way.x());
                for (const rf::MeshCell& cell : mesh.cells) {
                    const rf::Layer* layer = bw.stack.named(cell.layer);
                    if (layer == nullptr || !layer->roundWire) continue;
                    double width = 0;
                    if (layer->kind == rf::Layer::Via) {
                        width = cell.outline.boundingRect().height();
                    } else {
                        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
                        for (const QPointF& q : cell.outline) {
                            lo = std::min(lo, QPointF::dotProduct(q, normal));
                            hi = std::max(hi, QPointF::dotProduct(q, normal));
                        }
                        width = hi - lo;
                    }
                    const double across = layer->kind == rf::Layer::Via ? a / 0.44705 : std::exp(1.5) * a;
                    QVERIFY2(std::abs(width * 1e-6 / across - 1) < 1e-3,
                             qPrintable(QStringLiteral("at %1 degrees a cell of %2 %3 µm across").arg(degrees).arg(cell.layer).arg(width)));
                }
                // (The mesh's narrowest conductor the via's 50 µm: no leg's
                //  27.96 or strip's 56.02 - a round wire is one cell across
                //  whatever is asked, not cut by it -; and without the via,
                //  the pads' 100.)
                QVERIFY2(std::abs(mesh.narrowest - 50) < 1e-9, qPrintable(QString::number(mesh.narrowest)));
                QList<rf::Conductor> noVia = bw.conductors;
                noVia.removeIf([](const rf::Conductor& c) { return c.layer == QLatin1String("V0"); });
                const double without = rf::meshOf(noVia, how, bw.stack, 0).narrowest;
                QVERIFY2(std::abs(without - 100) < 1e-9, qPrintable(QString::number(without)));
                // (Its cells along a run all one length - its ends not graded,
                //  as a flat strip's are -, and with a largest cell of 1 mm
                //  four times as long as the run is wide at most, as a strip
                //  is stretched: no shorter for the cells asked across it.
                //  Its two end cells aside: each a leg's footprint, centred on
                //  it - aShortBondWiresResistanceIsItsSum.)
                for (const double maximum : {25e-6, 1e-3}) {
                    rf::MeshSettings loose = how;
                    loose.maximum = maximum;
                    const rf::Mesh m = maximum == how.maximum ? mesh : rf::meshOf(bw.conductors, loose, bw.stack, 0);
                    QHash<QString, QList<QPair<double, double>>> spans;
                    QHash<QString, QPair<double, double>> ends;
                    for (const rf::MeshCell& cell : m.cells) {
                        const rf::Layer* layer = bw.stack.named(cell.layer);
                        if (layer == nullptr || !layer->roundWire || layer->kind != rf::Layer::Metal) continue;
                        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
                        for (const QPointF& q : cell.outline) {
                            lo = std::min(lo, QPointF::dotProduct(q, way));
                            hi = std::max(hi, QPointF::dotProduct(q, way));
                        }
                        spans[cell.layer] << qMakePair(lo, hi);
                        auto& e = ends[cell.layer];
                        if (spans.value(cell.layer).size() == 1) e = qMakePair(lo, hi);
                        e = qMakePair(std::min(e.first, lo), std::max(e.second, hi));
                    }
                    QHash<QString, QList<double>> lengths;
                    for (auto it = spans.cbegin(); it != spans.cend(); ++it)
                        for (const auto& [lo, hi] : it.value())
                            if (lo > ends.value(it.key()).first + 1e-6 && hi < ends.value(it.key()).second - 1e-6) lengths[it.key()] << hi - lo;
                    QVERIFY(!lengths.isEmpty());
                    for (auto it = lengths.cbegin(); it != lengths.cend(); ++it) {
                        const auto [shortest, longest] = std::minmax_element(it.value().cbegin(), it.value().cend());
                        const QString said = QStringLiteral("at %1 degrees, %2 across, largest cell %3 µm: %4's cells %5 to %6 µm long")
                                                 .arg(degrees).arg(across).arg(maximum * 1e6).arg(it.key()).arg(*shortest).arg(*longest);
                        QVERIFY2(*longest - *shortest < 1e-6 * *longest, qPrintable(said));
                        QVERIFY2(*longest <= maximum * 1e6 * (1 + 1e-9) && *longest <= 4 * std::exp(1.5) * a * 1e6 * (1 + 1e-9), qPrintable(said));
                        QVERIFY2(*longest > (maximum < 1e-4 ? 0.5 * maximum * 1e6 : 2 * std::exp(1.5) * a * 1e6), qPrintable(said));
                    }
                }
                // (Its strips' layers' narrowest the strip's own width, not
                //  its cells' lengths along it: a sigma of 800 µm, the vias
                //  hidden, keeps two samples across the wire, and nothing
                //  said of fewer.)
                QSet<QString> vias;
                for (const rf::Layer& layer : bw.stack.layers) {
                    if (layer.kind == rf::Layer::Via) vias << layer.name;
                    if (layer.kind != rf::Layer::Metal || !layer.roundWire) continue;
                    QVERIFY2(std::abs(mesh.narrowestByLayer.value(layer.name) * 1e-6 / (std::exp(1.5) * a) - 1) < 1e-6,
                             qPrintable(QStringLiteral("%1: %2 µm").arg(layer.name).arg(mesh.narrowestByLayer.value(layer.name))));
                }
                rf::CurrentDrawing smoothed;
                smoothed.smoothing = 800;
                const rf::CurrentPicture drawn = rf::currentPicture(mesh, rf::FullWave(), {}, smoothed, vias);
                QVERIFY2(std::abs(drawn.step - std::exp(1.5) * a * 1e6 / 2) < 1e-6, qPrintable(QString::number(drawn.step)));
                QVERIFY2(!drawn.notes.join(QLatin1Char(' ')).contains(QStringLiteral("fewer than two")), qPrintable(drawn.notes.join(QLatin1Char(' '))));
                const rf::FullWave w = rf::fullWaveOf(mesh, bw.conductors, bw.stack, {internalPort(QPointF(0, 0), QStringLiteral("M1"))}, {fr});
                QVERIFY2(w.ok(), qPrintable(why(w)));
                const double r = w.z.at(0).at(0).at(0).real();
                qWarning("%g degrees, loop %g µm, %d across: R %.4g Ohm, a round wire's %.4g", degrees, height * 1e6, across, r, want);
                QVERIFY2(std::abs(r / want - 1) < 0.01, qPrintable(QStringLiteral("loop %1 µm, %2 across: %3 Ohm against %4")
                                                                       .arg(height * 1e6).arg(across).arg(r).arg(want)));
                const int key = int(std::lround(height * 1e6)) * 10 + across;
                if (degrees == 0) straight.insert(key, r);
                else
                    QVERIFY2(std::abs(r / straight.value(key) - 1) < 1e-3,
                             qPrintable(QStringLiteral("at %1 degrees, loop %2 µm, %3 across: %4 Ohm, along x %5")
                                            .arg(degrees).arg(height * 1e6).arg(across).arg(r).arg(straight.value(key))));
            }
        }
    }

    void aShortBondWiresResistanceIsItsSum()
    {
        // A bond wire over a short span, its legs most of its length: its R
        // a round wire's along its path, its skin a cylinder's, along x and
        // at a slant, at two largest cells - at 1 GHz, the skin a fifth of
        // its radius, and at 3 GHz, the wire short against the wavelength
        // at both. Its runs cut evenly from their ends, the cell a leg's
        // current enters was centred up to half a cell off it, and the wire
        // over 150 µm read 11 % under the thin-skin R, over 400 µm 14 %. Its
        // runs sheets of a scaled sigma and its legs bars, exact at direct
        // current and with the skin thin, at 1 GHz it read 3.8 % under that,
        // and 13 % under the round wire.
        const double a = 12.5e-6, za = 254e-6, sigma = 4.1e7;
        for (const double fr : {1e9, 3e9}) {
        const rf::Stack base = withVia(grounded(1, za), QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
        for (const double degrees : {0.0, 30.0})
            for (const double span : {150.0, 300.0})
                for (const double height : {150e-6, 300e-6}) {
                    const double turn = degrees * M_PI / 180;
                    const QPointF way(std::cos(turn), std::sin(turn)), end = span * way;
                    const QList<rf::Conductor> pads{strip(-50, -50, 100, 100), strip(end.x() - 50, end.y() - 50, 100, 100),
                                                    on(QStringLiteral("V0"), end.x() - 25, end.y() - 25, 50, 50)};
                    rf::BondWire gold;
                    gold.name = QStringLiteral("W1");
                    gold.fromMetal = gold.toMetal = QStringLiteral("M1");
                    gold.to = end;
                    gold.diameter = 2 * a;
                    gold.sigma = sigma;
                    gold.height = height;
                    const rf::BondWired bw = rf::withBondWires(base, pads, {gold});
                    QVERIFY2(bw.ok(), qPrintable(bw.problems.join(" | ")));
                    // (Its path: its span, and its legs - up to its runs, and
                    //  between them where they step: each leg's two metals'
                    //  heights.)
                    QHash<QString, double> heightOf;
                    double h = 0;
                    for (const rf::Layer& layer : bw.stack.layers) {
                        if (layer.kind == rf::Layer::Metal) heightOf.insert(layer.name, h);
                        if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) h += layer.thickness;
                    }
                    double legs = 0;
                    QList<QPointF> legsAt;
                    for (const rf::Conductor& c : bw.conductors) {
                        const rf::Layer* via = bw.stack.named(c.layer);
                        if (via == nullptr || via->kind != rf::Layer::Via || !via->roundWire) continue;
                        legs += std::abs(heightOf.value(via->to) - heightOf.value(via->from));
                        legsAt << c.outline.boundingRect().center();
                    }
                    QCOMPARE(legsAt.size(), 4);
                    const double want = rf::roundWireImpedance(sigma, a, fr).real() * (span * 1e-6 + legs);
                    for (const double maximum : {25e-6, 10e-6}) {
                        rf::MeshSettings how;
                        how.maximum = maximum;
                        how.cellsAcross = 1;
                        const rf::Mesh mesh = rf::meshOf(bw.conductors, how, bw.stack, 0);
                        // (Each leg lands on a cell of each run it joins centred
                        //  on it, along the run; the rest no longer than the
                        //  largest cell - a run shorter than three widths, no
                        //  strip to stretch, had cells a width long.)
                        int landed = 0;
                        for (const rf::MeshCell& cell : mesh.cells) {
                            const rf::Layer* layer = bw.stack.named(cell.layer);
                            if (layer == nullptr || !layer->roundWire || layer->kind != rf::Layer::Metal) continue;
                            const bool under = std::any_of(legsAt.cbegin(), legsAt.cend(),
                                                           [&cell](QPointF at) { return cell.outline.containsPoint(at, Qt::OddEvenFill); });
                            if (!under) {
                                double lo = std::numeric_limits<double>::infinity(), hi = -lo;
                                for (const QPointF& q : cell.outline) {
                                    lo = std::min(lo, QPointF::dotProduct(q, way));
                                    hi = std::max(hi, QPointF::dotProduct(q, way));
                                }
                                QVERIFY2(hi - lo <= maximum * 1e6 * (1 + 1e-9), qPrintable(QStringLiteral("at %1 degrees, span %2 µm: a cell of %3 "
                                                                                                          "%4 µm long")
                                                                                               .arg(degrees).arg(span).arg(cell.layer).arg(hi - lo)));
                            }
                            for (const QPointF& at : std::as_const(legsAt)) {
                                if (!cell.outline.containsPoint(at, Qt::OddEvenFill)) continue;
                                ++landed;
                                const double off = QPointF::dotProduct(cell.centre - at, way);
                                QVERIFY2(std::abs(off) < 1e-6, qPrintable(QStringLiteral("at %1 degrees, span %2 µm: %3's cell under a leg "
                                                                                         "centred %4 µm off it")
                                                                              .arg(degrees).arg(span).arg(cell.layer).arg(off)));
                            }
                        }
                        QCOMPARE(landed, 6);
                        // (A run beside it on its first run's layer, no leg
                        //  landing on it, cut evenly: none of the first run's
                        //  legs' footprints, its cells all one length.)
                        if (maximum == 25e-6) {
                            QList<rf::Conductor> beside = bw.conductors;
                            rf::Conductor copy = *std::find_if(beside.cbegin(), beside.cend(), [](const rf::Conductor& c) {
                                return c.layer == QLatin1String("W1_1");
                            });
                            const QPointF normal(-way.y(), way.x()), shift = 300 * normal;
                            copy.outline.translate(shift);
                            copy.spine.translate(shift);
                            beside << copy;
                            QList<double> lengths;
                            for (const rf::MeshCell& cell : rf::meshOf(beside, how, bw.stack, 0).cells) {
                                if (cell.layer != QLatin1String("W1_1") || QPointF::dotProduct(cell.centre, normal) < 150) continue;
                                double lo = std::numeric_limits<double>::infinity(), hi = -lo;
                                for (const QPointF& q : cell.outline) {
                                    lo = std::min(lo, QPointF::dotProduct(q, way));
                                    hi = std::max(hi, QPointF::dotProduct(q, way));
                                }
                                lengths << hi - lo;
                            }
                            QVERIFY(!lengths.isEmpty());
                            const auto [shortest, longest] = std::minmax_element(lengths.cbegin(), lengths.cend());
                            QVERIFY2(*longest - *shortest < 1e-6 * *longest,
                                     qPrintable(QStringLiteral("at %1 degrees, span %2 µm: the run beside's cells %3 to %4 µm long")
                                                    .arg(degrees).arg(span).arg(*shortest).arg(*longest)));
                        }
                        const rf::FullWave w = rf::fullWaveOf(mesh, bw.conductors, bw.stack, {internalPort(QPointF(0, 0), QStringLiteral("M1"))},
                                                              {fr});
                        QVERIFY2(w.ok(), qPrintable(why(w)));
                        const double r = w.z.at(0).at(0).at(0).real();
                        QVERIFY2(std::abs(r / want - 1) < 0.01, qPrintable(QStringLiteral("%1 GHz, at %2 degrees, span %3 µm, loop %4 µm, cells "
                                                                                          "up to %5 µm: %6 Ohm against %7")
                                                                               .arg(fr * 1e-9).arg(degrees).arg(span).arg(height * 1e6)
                                                                               .arg(maximum * 1e6).arg(r).arg(want)));
                    }
                }
        }
    }

    void theRoundWireImpedanceIsACylinders()
    {
        // k J0(ka) / (2 pi a sigma J1(ka)) of a gold wire 25 µm across: at
        // direct current 1/(sigma pi a^2) and mu0/(8 pi) of inductance; then
        // against Bessel's integral (1/pi) int cos(n t - z sin t) dt, worked
        // apart from it, either side of where it turns from its series to
        // its recurrence (|ka| 1) and from that to Hankel's (|ka| 1000).
        const double a = 12.5e-6, sigma = 4.1e7, mu0 = 4e-7 * M_PI;
        const double dc = 1 / (sigma * M_PI * a * a), inner = mu0 / (8 * M_PI);
        for (const double f : {1e-9, 1.0, 1e3}) {
            const Complex z = rf::roundWireImpedance(sigma, a, f);
            QVERIFY2(std::abs(z.real() / dc - 1) < 1e-9, qPrintable(QStringLiteral("%1 Hz: R %2").arg(f).arg(z.real() / dc)));
            QVERIFY2(std::abs(z.imag() / (2 * M_PI * f) / inner - 1) < 1e-6, qPrintable(QStringLiteral("%1 Hz: L %2").arg(f).arg(z.imag())));
        }
        QCOMPARE(rf::roundWireImpedance(sigma, a, 0), Complex(dc, 0));
        QCOMPARE(rf::roundWireImpedance(0, a, 1e9), Complex(0, 0));
        static const double known[][3] = {
            // Hz, R over direct current's, internal L over mu0/(8 pi)
            {1.9e7, 1.0047920985, 0.9976047186},    // |ka| 0.98
            {2.1e7, 1.0058490946, 0.9970765975},    // 1.03
            {1e9, 2.7824923778, 0.3940394787},      // 7.1
            {1e11, 25.3968737668, 0.0397663141},    // 71
            {1.9e13, 346.8501800626, 0.0028851687}, // 980
            {2.1e13, 364.6359430032, 0.0027443430}, // 1031
        };
        for (const auto& [f, r, l] : known) {
            const Complex z = rf::roundWireImpedance(sigma, a, f);
            QVERIFY2(std::abs(z.real() / dc / r - 1) < 1e-7 && std::abs(z.imag() / (2 * M_PI * f) / inner / l - 1) < 1e-7,
                     qPrintable(QStringLiteral("%1 Hz: R %2 (%3), L %4 (%5)").arg(f).arg(z.real() / dc, 0, 'g', 11).arg(r, 0, 'g', 11)
                                    .arg(z.imag() / (2 * M_PI * f) / inner, 0, 'g', 11).arg(l, 0, 'g', 11)));
        }
    }

    // A bond wire along x halved along its length by a plane of symmetry, a
    // magnetic wall, solves as the whole does: each of its runs half a strip
    // and each leg half a square, carrying its share of the wire's own
    // impedance (roundWireImpedance()) - twice the whole's per length.
    // Within 2 %: the half's runs are cut as pieces, not along a centreline,
    // their cells not centred on the legs (rf25_mesh.cpp), 0.7 % off at
    // 1.5 mm.
    void aBondWireHalvedByAPlaneSolvesAsTheWhole()
    {
        const double a = 12.5e-6, za = 254e-6, sigma = 4.1e7, fr = 1e9;
        const rf::Stack base = withVia(grounded(1, za), QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
        {
            const double span = 1500;
            const QList<rf::Conductor> pads{strip(-50, -50, 100, 100), strip(span - 50, -50, 100, 100), on(QStringLiteral("V0"), span - 25, -25, 50, 50)};
            rf::BondWire gold;
            gold.name = QStringLiteral("W1");
            gold.fromMetal = gold.toMetal = QStringLiteral("M1");
            gold.to = QPointF(span, 0);
            gold.diameter = 2 * a;
            gold.sigma = sigma;
            gold.height = 150e-6;
            const rf::BondWired bw = rf::withBondWires(base, pads, {gold});
            QVERIFY(bw.ok());
            QList<rf::Conductor> half;
            for (rf::Conductor c : bw.conductors) {
                const QRectF box = c.outline.boundingRect();
                c.outline = QPolygonF(QRectF(box.left(), 0, box.width(), box.bottom()));
                c.spine.clear();
                c.spineWidth = 0;
                half << c;
            }
            const QList<rf::FullWavePort> ports{edgePort(QPointF(-50, 0), QStringLiteral("M1"), QPointF(-1, 0))};
            rf::MeshSettings how;
            how.maximum = 25e-6;
            how.cellsAcross = 1;
            const rf::Mesh mw = rf::meshOf(bw.conductors, how, bw.stack, 0);
            const rf::FullWave whole = rf::fullWaveOf(mw, bw.conductors, bw.stack, ports, {fr});
            QVERIFY2(whole.ok(), qPrintable(why(whole)));
            how.symmetryAxis = 2;
            how.symmetryAt = 0;
            const rf::Mesh mh = rf::meshOf(half, how, bw.stack, 0);
            rf::FullWaveControl wall;
            wall.symmetry.axis = 2;
            wall.symmetry.at = 0;
            wall.symmetry.magnetic = true;
            const rf::FullWave halved = rf::fullWaveOf(mh, half, bw.stack, ports, {fr}, 1e-6, &wall);
            QVERIFY2(halved.ok(), qPrintable(why(halved)));
            const Complex zw = whole.z.at(0).at(0).at(0), zh = halved.z.at(0).at(0).at(0);
            // (An edge port on the plane: the half's Z the whole's.)
            QVERIFY2(std::abs(zh.real() / zw.real() - 1) < 0.02 && std::abs(zh.imag() / zw.imag() - 1) < 0.02,
                     qPrintable(QStringLiteral("the half %1 + j%2 Ohm, the whole %3 + j%4").arg(zh.real()).arg(zh.imag()).arg(zw.real()).arg(zw.imag())));
        }
    }

    // A bond wire in the loop's solve (inductanceOf()): its R at direct
    // current a round wire's along its path, its L the path's own as a round
    // wire's - its outside field by Neumann's integral (wireLoopInductance())
    // and mu0/8pi per length inside -, over short and long spans and two
    // heights, one cell across at two largest cells. Its R the full wave's at
    // 0 Hz, and held compressed its L the dense one's. Its legs bars of a
    // sigma that has the wire's R with the skin thin, the loop read its R up
    // to 22 % over the wire's (over 150 µm, 300 µm high); its runs bars of
    // their layers' thickness, its legs strips, its L 9.5 % under over 1.5 mm
    // and 13 % over at 150 µm.
    void aBondWiresLoopIsTheRoundWiresAtDirectCurrent()
    {
        const auto automatic = qScopeGuard([] { rf::setLoopDenseLimit(0); });
        const double a = 12.5e-6, za = 254e-6, sigma = 4.1e7;
        // (Its pads near perfect, their cells centred under its legs.)
        const rf::Stack base = grounded(1, za, 0, 10e-6, 5.8e10);
        for (const double span : {150.0, 300.0, 1500.0})
            for (const double height : {150e-6, 300e-6}) {
                const QList<rf::Conductor> pads{strip(-37.5, -37.5, 75, 75), strip(span - 37.5, -37.5, 75, 75)};
                rf::BondWire gold;
                gold.name = QStringLiteral("W1");
                gold.fromMetal = gold.toMetal = QStringLiteral("M1");
                gold.to = QPointF(span, 0);
                gold.diameter = 2 * a;
                gold.sigma = sigma;
                gold.height = height;
                const rf::BondWired bw = rf::withBondWires(base, pads, {gold});
                QVERIFY2(bw.ok(), qPrintable(bw.problems.join(" | ")));
                // (Its path: up each leg, along each run - the steps at its
                //  legs' places, between their metals' heights.)
                QHash<QString, double> heightOf;
                double h = 0;
                for (const rf::Layer& layer : bw.stack.layers) {
                    if (layer.kind == rf::Layer::Metal) heightOf.insert(layer.name, h);
                    if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) h += layer.thickness;
                }
                QList<QPair<double, QPair<double, double>>> legs;
                for (const rf::Conductor& c : bw.conductors)
                    if (const rf::Layer* via = bw.stack.named(c.layer); via != nullptr && via->kind == rf::Layer::Via && via->roundWire)
                        legs << qMakePair(c.outline.boundingRect().center().x() * 1e-6, qMakePair(heightOf.value(via->from), heightOf.value(via->to)));
                QCOMPARE(legs.size(), 4);
                std::sort(legs.begin(), legs.end());
                QList<QPointF> path{QPointF(0, za)};
                for (const auto& leg : std::as_const(legs)) {
                    const double now = path.last().y(), next = std::abs(leg.second.first - now) < 1e-9 ? leg.second.second : leg.second.first;
                    path << QPointF(leg.first, now) << QPointF(leg.first, next);
                }
                QVERIFY(std::abs(path.last().y() - za) < 1e-12 && std::abs(path.last().x() - span * 1e-6) < 1e-9);
                double length = 0;
                for (int k = 0; k + 1 < path.size(); ++k) length += std::hypot(path.at(k + 1).x() - path.at(k).x(), path.at(k + 1).y() - path.at(k).y());
                const double rWire = length / (sigma * M_PI * a * a);
                const double lWire = rf::wireLoopInductance(path, a, false) + 4e-7 / 8 * length;
                for (const double maximum : {25e-6, 10e-6}) {
                    rf::MeshSettings how;
                    how.maximum = maximum;
                    how.cellsAcross = 1;
                    const rf::Mesh mesh = rf::meshOf(bw.conductors, how, bw.stack, 0);
                    const rf::Inductance loop = rf::inductanceOf(mesh, bw.conductors, bw.stack, QPointF(0, 0), QPointF(span, 0), 1e-6, 0, nullptr,
                                                                 QStringLiteral("M1"), QStringLiteral("M1"));
                    QVERIFY2(loop.ok(), qPrintable(loop.problems.join(" | ")));
                    const QString said = QStringLiteral("span %1 µm, %2 µm high, cells up to %3 µm: R %4 Ohm against %5, L %6 pH against %7")
                                             .arg(span).arg(height * 1e6).arg(maximum * 1e6).arg(loop.rDc).arg(rWire).arg(loop.lDc * 1e12)
                                             .arg(lWire * 1e12);
                    QVERIFY2(std::abs(loop.rDc / rWire - 1) < 1e-3, qPrintable(said));
                    QVERIFY2(std::abs(loop.lDc / lWire - 1) < 0.015, qPrintable(said));
                    if (maximum != 25e-6 || height != 150e-6 || span == 300.0) continue;
                    // (Its R at 0 Hz in the full wave, its ports on its pads'
                    //  far edges: series, between them, Z0 ((1 + S11)(1 + S22)
                    //  - S12 S21) / 2 S12.)
                    const QList<rf::FullWavePort> ports{edgePort(QPointF(-37.5, 0), QStringLiteral("M1"), QPointF(-1, 0)),
                                                        edgePort(QPointF(span + 37.5, 0), QStringLiteral("M1"), QPointF(1, 0))};
                    const rf::FullWave w = rf::fullWaveOf(mesh, bw.conductors, bw.stack, ports, {0});
                    QVERIFY2(w.ok(), qPrintable(why(w)));
                    const auto& sp = w.s.at(0);
                    const Complex series = 50.0 * ((1.0 + sp.at(0).at(0)) * (1.0 + sp.at(1).at(1)) - sp.at(0).at(1) * sp.at(1).at(0)) / (2.0 * sp.at(0).at(1));
                    QVERIFY2(std::abs(series.real() / loop.rDc - 1) < 1e-3,
                             qPrintable(QStringLiteral("span %1 µm: the full wave's R at 0 Hz %2 Ohm, the loop's %3").arg(span).arg(series.real()).arg(loop.rDc)));
                    // (Held compressed: each run's own term the dense one's.)
                    rf::setLoopDenseLimit(10);
                    const rf::Inductance held = rf::inductanceOf(mesh, bw.conductors, bw.stack, QPointF(0, 0), QPointF(span, 0), 1e-6, 0, nullptr,
                                                                 QStringLiteral("M1"), QStringLiteral("M1"));
                    rf::setLoopDenseLimit(0);
                    QVERIFY2(held.ok() && held.compressed, qPrintable(held.problems.join(" | ")));
                    QVERIFY2(std::abs(held.l / loop.l - 1) < 1e-4,
                             qPrintable(QStringLiteral("span %1 µm: L held compressed %2 pH, dense %3").arg(span).arg(held.l * 1e12).arg(loop.l * 1e12)));
                }
            }
    }

    // A round wire cut several ways in the loop's solve: each run its share
    // of the wire's strip, e^1.5 a wide, and each leg's cell its share of the
    // square a/0.44705 a side, keep the wire's R and L between them - its
    // internal mu0/8pi as resistances in parallel, a leg's mean distance the
    // square's. A straight wire 500 µm long, one, three and five cells across;
    // a leg 200 µm tall alone between two pads, in one, four and sixteen
    // cells.
    void aRoundWireCutSeveralWaysKeepsItsLoop()
    {
        const double a = 12.5e-6, za = 254e-6, sigma = 4.1e7, side = a / 0.44705;
        {
            const double length = 500e-6;
            rf::Stack stack = grounded(1, za);
            rf::Layer& wire = stack.layers.last();
            wire.thickness = std::exp(1.5) * a / M_PI;
            wire.sigma = sigma * M_PI * M_PI / std::exp(3.0);
            wire.roundWire = true;
            wire.wireRadius = a;
            wire.wireSigma = sigma;
            const double w = std::exp(1.5) * a * 1e6;
            const QList<rf::Conductor> line{strip(0, -w / 2, length * 1e6, w)};
            const double rWire = length / (sigma * M_PI * a * a);
            const double lWire = rf::wireLoopInductance({QPointF(0, za), QPointF(length, za)}, a, false) + 4e-7 / 8 * length;
            for (const int across : {1, 3, 5}) {
                const rf::Mesh mesh = evenly(line, across, across == 1 ? 100e-6 : 25e-6);
                QSet<double> centres;
                for (const rf::MeshCell& cell : mesh.cells) centres.insert(std::round(cell.centre.y() * 1e6));
                QCOMPARE(int(centres.size()), across);
                const rf::Inductance loop = rf::inductanceOf(mesh, line, stack, QPointF(0, 0), QPointF(length * 1e6, 0), 1e-6, 0, nullptr,
                                                             QStringLiteral("M1"), QStringLiteral("M1"));
                QVERIFY2(loop.ok(), qPrintable(loop.problems.join(" | ")));
                const QString said = QStringLiteral("%1 across: R %2 Ohm against %3, L %4 pH against %5")
                                         .arg(across).arg(loop.rDc).arg(rWire).arg(loop.lDc * 1e12).arg(lWire * 1e12);
                QVERIFY2(std::abs(loop.rDc / rWire - 1) < 1e-3, qPrintable(said));
                QVERIFY2(std::abs(loop.lDc / lWire - 1) < 5e-3, qPrintable(said));
            }
        }
        {
            const double h = 200e-6;
            rf::Stack stack = grounded(1, za, 0, 10e-6, 5.8e10);
            rf::Layer air;
            air.kind = rf::Layer::Dielectric;
            air.name = QStringLiteral("AIR");
            air.thickness = h;
            air.epsr = 1;
            rf::Layer top = stack.layers.last();
            top.name = QStringLiteral("M2");
            stack.layers << air << top;
            stack = withVia(stack, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
            rf::Layer& via = stack.layers.last();
            via.sigma = sigma * M_PI * M_PI * a * a / (4 * side * side);
            via.roundWire = true;
            via.wireRadius = a;
            via.wireSigma = sigma;
            const double s = side * 1e6;
            const QList<rf::Conductor> parts{strip(-1.5 * s, -1.5 * s, 3 * s, 3 * s), on(QStringLiteral("M2"), -1.5 * s, -1.5 * s, 3 * s, 3 * s),
                                             on(QStringLiteral("V1"), -s / 2, -s / 2, s, s)};
            const double rWire = h / (sigma * M_PI * a * a);
            const double lWire = rf::wireLoopInductance({QPointF(0, za), QPointF(0, za + h)}, a, false) + 4e-7 / 8 * h;
            for (const int cut : {1, 2, 4}) {
                const rf::Mesh mesh = evenly(parts, 1, side / cut * 1.0001, 1);
                int cells = 0;
                for (const rf::MeshCell& cell : mesh.cells) cells += cell.layer == QStringLiteral("V1") ? 1 : 0;
                QCOMPARE(cells, cut * cut);
                // (Its ends a fifth of its side off its middle: at it, a leg of
                //  one cell and its pads' middle cells, the loop's solve at
                //  direct current does not hold - a stub of no length.)
                const QPointF end(0.2 * s, 0);
                const rf::Inductance loop =
                    rf::inductanceOf(mesh, parts, stack, end, end, 1e-6, 0, nullptr, QStringLiteral("M1"), QStringLiteral("M2"));
                QVERIFY2(loop.ok(), qPrintable(loop.problems.join(" | ")));
                const QString said = QStringLiteral("a leg in %1 cells: R %2 Ohm against %3, L %4 pH against %5")
                                         .arg(cells).arg(loop.rDc).arg(rWire).arg(loop.lDc * 1e12).arg(lWire * 1e12);
                QVERIFY2(std::abs(loop.rDc / rWire - 1) < 1e-3, qPrintable(said));
                QVERIFY2(std::abs(loop.lDc / lWire - 1) < 0.03, qPrintable(said));
            }
        }
    }

    // A bond wire turned any way off the axes is solved alike: its legs one
    // cell each, its R the same and the loop's the full wave's. Turned 30
    // degrees its joints' middles fell on whole micrometres one way and not
    // the other, its legs' squares a nanometre longer one way on the
    // layout's grid, and each was meshed as two cells: its loop's R 2.2 %
    // over the full wave's, where at 20 degrees it was 0.6. And a wire 50 µm
    // across turned 10 degrees, its far pad's corners given to the digit:
    // the joint on a corner of four of the pad's cells, the leg landed by its
    // centre on the layout's grid and the loop's end, under a nanometre off
    // it, in the cell across the corner - the loop's R 7.5 % over the full
    // wave's, against 2.4 % turned 30 degrees.
    void aTurnedBondWireIsSolvedAsAnyTurnedOne()
    {
        QMap<double, QList<double>> loops, waves;
        for (const auto& [diameter, deg] : {std::pair{25.0, 20.0}, {25.0, 30.0}, {50.0, 10.0}, {50.0, 30.0}}) {
            const double th = deg * M_PI / 180;
            const double bx = 1500 * std::cos(th), by = 1500 * std::sin(th);
            const QString padB = QStringLiteral("[[\"%1\", \"%2\"], [\"%3\", \"%2\"], [\"%3\", \"%4\"], [\"%1\", \"%4\"]]")
                                     .arg(bx - 75, 0, 'g', 12).arg(by - 75, 0, 'g', 12).arg(bx + 75, 0, 'g', 12).arg(by + 75, 0, 'g', 12);
            const QString json = QStringLiteral(R"({"format": "qucs-s rf 2.5d 1", "tree": {"type": "rf_model", "tag": "model", "label": "Model", "children": [
            {"type": "rf_stack", "tag": "stack", "label": "Stack", "children": [
                {"type": "rf_ground", "tag": "gnd", "label": "Ground", "properties": {"kind": "perfect"}},
                {"type": "rf_substrate", "tag": "sub", "label": "Alumina", "properties": {"epsr": "9.8", "sigma": "0", "tand": "0", "thickness": "254[um]"}},
                {"type": "rf_metal", "tag": "m1", "label": "M1", "properties": {"model": "sheet", "sigma": "4.1e7", "thickness": "10[um]"}},
                {"type": "rf_cover", "tag": "cov", "label": "Cover", "properties": {"kind": "open"}}]},
            {"type": "rf_layout", "tag": "lay", "label": "Layout", "properties": {"unit": "1[um]"}, "children": [
                {"type": "rf_layer_map", "tag": "map", "label": "Layer map", "properties": {"rows": []}},
                {"type": "rf_processing", "tag": "proc", "label": "Processing"},
                {"type": "rf_shapes", "tag": "shapes", "label": "Shapes", "children": [
                    {"type": "rf_shape", "tag": "padA", "label": "padA", "properties": {"layer": "M1", "shape": "polygon",
                        "points": [["-75", "-75"], ["75", "-75"], ["75", "75"], ["-75", "75"]]}},
                    {"type": "rf_shape", "tag": "padB", "label": "padB", "properties": {"layer": "M1", "shape": "polygon", "points": PADB}},
                    {"type": "rf_bondwire", "tag": "bw", "label": "Wire", "properties": {"diameter": "DIAM[um]", "fit": false,
                        "from_metal": "M1", "to_metal": "M1", "height": "150[um]", "pieces": "3", "profile": "arc", "sigma": "4.1e7",
                        "x0": "0", "y0": "0", "x1": "BX[um]", "y1": "BY[um]"}}]},
                {"type": "rf_cutout", "tag": "cutout", "label": "Cutout"}]},
            {"type": "rf_ports", "tag": "ports", "label": "Ports", "children": [
                {"type": "rf_internal_port", "tag": "P1", "label": "P1", "properties": {"from": "ground", "to": "M1", "width": "50[um]",
                    "height": "50[um]", "x": "0", "y": "0"}},
                {"type": "rf_internal_port", "tag": "P2", "label": "P2", "properties": {"from": "ground", "to": "M1", "width": "50[um]",
                    "height": "50[um]", "x": "BX[um]", "y": "BY[um]"}}]},
            {"type": "rf_mesh", "tag": "mesh", "label": "Mesh", "properties": {"cells_across": "24", "maximum": "25[um]"}},
            {"type": "rf_study", "tag": "study", "label": "Study", "properties": {"kind": "full_wave", "from": "0[GHz]", "to": "5[GHz]", "points": "2"}}]}})")
                                     .replace(QStringLiteral("PADB"), padB).replace(QStringLiteral("DIAM"), QString::number(diameter)).replace(QStringLiteral("BX"), QString::number(bx, 'g', 12))
                                     .replace(QStringLiteral("BY"), QString::number(by, 'g', 12));
            QString error;
            const std::optional<rf::Model> model = rf::Model::fromJson(json.toUtf8(), &error);
            QVERIFY2(model.has_value(), qPrintable(error));
            qucs_s::layout::Layout none;
            qucs_s::layout::Cell top;
            top.name = QStringLiteral("TOP");
            none.cells << top;
            none.topCells << 0;
            none.byName.insert(top.name, 0);
            rf::SolveJob loopJob, waveJob;
            rf::SolveRequest quasi;
            quasi.solver = QStringLiteral("quasi_static");
            quasi.loopOnly = true;
            const rf::ModelSolution loop = rf::solveModel(loopJob, *model, none, QString(), QDir::tempPath(), quasi);
            rf::SolveRequest wave;
            wave.solver = QStringLiteral("full_wave");
            wave.frequencies = {0.0};
            const rf::ModelSolution full = rf::solveModel(waveJob, *model, none, QString(), QDir::tempPath(), wave);
            QVERIFY2(loop.inductance != nullptr && loop.inductance->ok() && full.wave != nullptr && full.wave->ok(),
                     qPrintable(loop.problem + full.problem));
            const auto& sp = full.wave->s.at(0);
            const double rw = (50.0 * ((1.0 + sp.at(0).at(0)) * (1.0 + sp.at(1).at(1)) - sp.at(0).at(1) * sp.at(1).at(0)) / (2.0 * sp.at(0).at(1))).real();
            QMap<QString, int> legCells;
            for (const rf::MeshCell& c : loop.mesh->cells)
                if (c.layer.startsWith(QLatin1String("Wire_v"))) ++legCells[c.layer];
            QCOMPARE(legCells.size(), 4);
            for (auto it = legCells.cbegin(); it != legCells.cend(); ++it)
                QVERIFY2(it.value() == 1, qPrintable(QStringLiteral("%1 degrees: %2 in %3 cells").arg(deg).arg(it.key()).arg(it.value())));
            // (The loop over the full wave by more as the wire is thicker:
            //  0.6 % at 25 µm, 2.4 % at 50.)
            QVERIFY2(std::abs(loop.inductance->rDc / rw - 1) < (diameter < 30 ? 0.01 : 0.03),
                     qPrintable(QStringLiteral("%1 µm, %2 degrees: the loop's R %3 Ohm, the full wave's %4").arg(diameter).arg(deg).arg(loop.inductance->rDc).arg(rw)));
            loops[diameter] << loop.inductance->rDc;
            waves[diameter] << rw;
        }
        for (const double diameter : loops.keys())
            QVERIFY2(std::abs(loops.value(diameter).at(1) / loops.value(diameter).at(0) - 1) < 1e-4
                         && std::abs(waves.value(diameter).at(1) / waves.value(diameter).at(0) - 1) < 1e-4,
                     qPrintable(QStringLiteral("%1 µm: the loop's R %2 and %3, the full wave's %4 and %5 Ohm at its two headings")
                                    .arg(diameter).arg(loops.value(diameter).at(0)).arg(loops.value(diameter).at(1))
                                    .arg(waves.value(diameter).at(0)).arg(waves.value(diameter).at(1))));
    }

    // A loop's end inside a pad on a side or corner of the cell a via lands
    // on, to within the layout's grid, goes in at that cell - of its own
    // layer, not the one the via comes up from - and says so, as an end in
    // that cell does; half a micrometre into the cell across the corner, at
    // that one, the pad's sheet between them in its R. (On the corner a
    // nanometre off it, the end was taken in the cell holding it: a bond
    // wire's loop 7.5 % over the full wave's,
    // aTurnedBondWireIsSolvedAsAnyTurnedOne.)
    void aLoopsEndBesideAViaGoesInWhereItLands()
    {
        rf::Stack stack = grounded(1, 100e-6, 0, 10e-6, 4.1e7);
        rf::Layer gap;
        gap.kind = rf::Layer::Dielectric;
        gap.name = QStringLiteral("GAP");
        gap.thickness = 20e-6;
        gap.epsr = 1;
        rf::Layer top = stack.layers.last();
        top.name = QStringLiteral("M2");
        top.tag = QStringLiteral("m2");
        stack.layers << gap << top;
        stack = withVia(stack, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
        stack.layers.last().sigma = 4.1e7;
        const double s = 50;
        const QList<rf::Conductor> parts{strip(-1.5 * s, -1.5 * s, 3 * s, 3 * s), on(QStringLiteral("M2"), -1.5 * s, -1.5 * s, 3 * s, 3 * s),
                                         on(QStringLiteral("V1"), -s / 2, -s / 2, s, s)};
        const rf::Mesh mesh = evenly(parts, 1, s * 1e-6 * 1.0001, 1);
        QMap<QString, int> cells;
        for (const rf::MeshCell& cell : mesh.cells) ++cells[cell.layer];
        QCOMPARE(cells.value(QStringLiteral("M1")), 9);
        QCOMPARE(cells.value(QStringLiteral("M2")), 9);
        QCOMPARE(cells.value(QStringLiteral("V1")), 1);
        // (From the middle of the via's cell on the other layer to a point
        //  by the corner of its cell on this one.)
        const QPointF corner(s / 2, s / 2), nm(1e-3, 1e-3);
        for (const auto& [layer, other] : {std::pair{QStringLiteral("M2"), QStringLiteral("M1")}, {QStringLiteral("M1"), QStringLiteral("M2")}}) {
            const auto solved = [&](QPointF at) {
                return rf::inductanceOf(mesh, parts, stack, QPointF(-0.2 * s, 0), at, 1e-6, 0, nullptr, other, layer);
            };
            const rf::Inductance in = solved(corner - 0.5 * nm), at = solved(corner), across = solved(corner + 0.5 * nm),
                                 past = solved(corner + 500 * nm);
            for (const rf::Inductance* loop : {&in, &at, &across, &past})
                QVERIFY2(loop->ok(), qPrintable(layer + QStringLiteral(": ") + loop->problems.join(" | ")));
            const QString said = QStringLiteral("%1: R %2 Ohm half a nanometre inside the via's cell, %3 on its corner, %4 half a "
                                                "nanometre across it, %5 half a micrometre across")
                                     .arg(layer).arg(in.rDc).arg(at.rDc).arg(across.rDc).arg(past.rDc);
            QVERIFY2(std::abs(at.rDc / in.rDc - 1) < 1e-4 && std::abs(across.rDc / in.rDc - 1) < 1e-4, qPrintable(said));
            QVERIFY2(past.rDc > 1.5 * in.rDc, qPrintable(said));
            // (Each end's own line: the start, in the via's cell on the
            //  other layer, a landing too.)
            const auto endSays = [](const rf::Inductance& loop, const QString& end, const char* words) {
                return std::any_of(loop.lines.cbegin(), loop.lines.cend(),
                                   [&](const QString& l) { return l.startsWith(end) && l.contains(QLatin1String(words)); });
            };
            for (const rf::Inductance* loop : {&in, &at, &across, &past})
                QVERIFY2(endSays(*loop, QStringLiteral("The loop's start, at "), "in or beside the cell a via lands on: the current goes in at that cell"),
                         qPrintable(loop->lines.join(" | ")));
            for (const rf::Inductance* loop : {&in, &at, &across})
                QVERIFY2(endSays(*loop, QStringLiteral("Its end, at "), "in or beside the cell a via lands on: the current goes in at that cell"),
                         qPrintable(loop->lines.join(" | ")));
            QVERIFY2(endSays(past, QStringLiteral("Its end, at "), "is inside a conductor, on none of its edges: the current goes in at the one cell nearest"),
                     qPrintable(past.lines.join(" | ")));
        }
    }

    // A model of a bond wire as the tab solves it (solveModel()): 25 µm of
    // gold in three pieces over 1.5 mm between two pads 150 µm square of 10
    // µm gold, each fed by an internal port up from the ground at its
    // middle, where the wire's leg comes down too - a corner of four cells.
    // The loop's R at direct current the full wave's at 0 Hz: its two ends
    // on the pads, not the ground (no layer: the loop went in at the wire's
    // own run, its legs up from the pads out of it, 10 % low), and each in
    // the cell its leg lands on (in another of the four, the pad's sheet
    // between them, 2.7 to 4 % high).
    void aBondWiresLoopFromItsPadsIsTheFullWavesAtDirectCurrent()
    {
        const QByteArray json = R"({"format": "qucs-s rf 2.5d 1", "tree": {"type": "rf_model", "tag": "model", "label": "Model", "children": [
            {"type": "rf_stack", "tag": "stack", "label": "Stack", "children": [
                {"type": "rf_ground", "tag": "gnd", "label": "Ground", "properties": {"kind": "perfect"}},
                {"type": "rf_substrate", "tag": "sub", "label": "Alumina", "properties": {"epsr": "9.8", "sigma": "0", "tand": "0", "thickness": "254[um]"}},
                {"type": "rf_metal", "tag": "m1", "label": "M1", "properties": {"model": "sheet", "sigma": "4.1e7", "thickness": "10[um]"}},
                {"type": "rf_cover", "tag": "cov", "label": "Cover", "properties": {"kind": "open"}}]},
            {"type": "rf_layout", "tag": "lay", "label": "Layout", "properties": {"unit": "1[um]"}, "children": [
                {"type": "rf_layer_map", "tag": "map", "label": "Layer map", "properties": {"rows": []}},
                {"type": "rf_processing", "tag": "proc", "label": "Processing"},
                {"type": "rf_shapes", "tag": "shapes", "label": "Shapes", "children": [
                    {"type": "rf_shape", "tag": "padA", "label": "padA", "properties": {"layer": "M1", "shape": "polygon",
                        "points": [["-75", "-75"], ["75", "-75"], ["75", "75"], ["-75", "75"]]}},
                    {"type": "rf_shape", "tag": "padB", "label": "padB", "properties": {"layer": "M1", "shape": "polygon",
                        "points": [["1425", "-75"], ["1575", "-75"], ["1575", "75"], ["1425", "75"]]}},
                    {"type": "rf_bondwire", "tag": "bw", "label": "Wire", "properties": {"diameter": "25[um]", "fit": false,
                        "from_metal": "M1", "to_metal": "M1", "height": "150[um]", "pieces": "3", "profile": "arc", "sigma": "4.1e7",
                        "x0": "0", "y0": "0", "x1": "1.5[mm]", "y1": "0"}}]},
                {"type": "rf_cutout", "tag": "cutout", "label": "Cutout"}]},
            {"type": "rf_ports", "tag": "ports", "label": "Ports", "children": [
                {"type": "rf_internal_port", "tag": "P1", "label": "P1", "properties": {"from": "ground", "to": "M1", "width": "50[um]",
                    "height": "50[um]", "x": "0", "y": "0"}},
                {"type": "rf_internal_port", "tag": "P2", "label": "P2", "properties": {"from": "ground", "to": "M1", "width": "50[um]",
                    "height": "50[um]", "x": "1.5[mm]", "y": "0"}}]},
            {"type": "rf_mesh", "tag": "mesh", "label": "Mesh", "properties": {"cells_across": "24", "maximum": "25[um]"}},
            {"type": "rf_study", "tag": "study", "label": "Study", "properties": {"kind": "full_wave", "from": "0[GHz]", "to": "5[GHz]", "points": "2"}}]}})";
        QString error;
        const std::optional<rf::Model> model = rf::Model::fromJson(json, &error);
        QVERIFY2(model.has_value(), qPrintable(error));
        // (Its own shapes alone: the one empty cell a tab gives such a model.)
        qucs_s::layout::Layout none;
        qucs_s::layout::Cell top;
        top.name = QStringLiteral("TOP");
        none.cells << top;
        none.topCells << 0;
        none.byName.insert(top.name, 0);
        rf::SolveJob loopJob;
        rf::SolveRequest quasi;
        quasi.solver = QStringLiteral("quasi_static");
        quasi.loopOnly = true;
        const rf::ModelSolution loop = rf::solveModel(loopJob, *model, none, QString(), QDir::tempPath(), quasi);
        QVERIFY2(loop.inductance != nullptr && loop.inductance->ok(), qPrintable(loop.problem));
        // (Its runs' layers not warned of as metal thick on narrow
        //  conductors, whose sheet reads the full wave's L high: each a strip
        //  the round wire's field needs, its inside the wire's own.)
        for (const QString& w : std::as_const(loop.mesh->warnings))
            QVERIFY2(!(w.startsWith(QStringLiteral("Wire_")) && w.contains(QStringLiteral("on conductors as narrow as"))), qPrintable(w));
        rf::SolveJob waveJob;
        rf::SolveRequest wave;
        wave.solver = QStringLiteral("full_wave");
        wave.frequencies = {0.0};
        const rf::ModelSolution full = rf::solveModel(waveJob, *model, none, QString(), QDir::tempPath(), wave);
        QVERIFY2(full.wave != nullptr && full.wave->ok(), qPrintable(full.problem));
        const auto& sp = full.wave->s.at(0);
        const Complex series = 50.0 * ((1.0 + sp.at(0).at(0)) * (1.0 + sp.at(1).at(1)) - sp.at(0).at(1) * sp.at(1).at(0)) / (2.0 * sp.at(0).at(1));
        // (Within 1 %: the loop's ends points, a stub each to its cell's
        //  middle, the full wave's ports the cells under them.)
        QVERIFY2(std::abs(loop.inductance->rDc / series.real() - 1) < 0.01,
                 qPrintable(QStringLiteral("the loop's R %1 Ohm, the full wave's at 0 Hz %2: %3")
                                .arg(loop.inductance->rDc).arg(series.real()).arg(loop.inductance->lines.join(" | "))));
        // (Each end at a pad's middle, a corner of four cells, the lowest of
        //  them its leg's landing: said as in at it, not as the one cell
        //  nearest, though that cell is the same.)
        for (const QString& end : {QStringLiteral("The loop's start, at "), QStringLiteral("Its end, at ")})
            QVERIFY2(std::any_of(loop.inductance->lines.cbegin(), loop.inductance->lines.cend(),
                                 [&](const QString& l) { return l.startsWith(end) && l.contains(QLatin1String("in or beside the cell a via lands on")); }),
                     qPrintable(loop.inductance->lines.join(" | ")));
        // Cut into five pieces, more than is solved yet: each solve says
        // so, the loop as the full wave - it said only that the layout was
        // in pieces that nothing joins, its wire left out.
        QByteArray five = json;
        five.replace(R"("pieces": "3")", R"("pieces": "5")");
        const std::optional<rf::Model> fiveModel = rf::Model::fromJson(five, &error);
        QVERIFY2(fiveModel.has_value(), qPrintable(error));
        rf::SolveJob fiveLoopJob, fiveWaveJob;
        const rf::ModelSolution fiveLoop = rf::solveModel(fiveLoopJob, *fiveModel, none, QString(), QDir::tempPath(), quasi);
        const rf::ModelSolution fiveWave = rf::solveModel(fiveWaveJob, *fiveModel, none, QString(), QDir::tempPath(), wave);
        // On pads of a metal with no thickness, a sheet: the wire is laid
        // as on any, its R the full wave's. (The stack's "M1 has no
        // thickness" kept its layers out: the wire left out without a word
        // but that its layers were none of the stack's, the pads solved
        // apart - the loop "in pieces that nothing joins", the full wave's
        // series R infinite.)
        {
            QByteArray sheet = json;
            sheet.replace(R"("model": "sheet", "sigma": "4.1e7", "thickness": "10[um]")", R"("model": "sheet", "sigma": "4.1e7", "thickness": "0")");
            QVERIFY(sheet != json);
            const std::optional<rf::Model> sheetModel = rf::Model::fromJson(sheet, &error);
            QVERIFY2(sheetModel.has_value(), qPrintable(error));
            QVERIFY(says(sheetModel->stack().problems, "M1 has no thickness"));
            rf::SolveJob sheetLoopJob, sheetWaveJob;
            const rf::ModelSolution sheetLoop = rf::solveModel(sheetLoopJob, *sheetModel, none, QString(), QDir::tempPath(), quasi);
            QVERIFY2(sheetLoop.inductance != nullptr && sheetLoop.inductance->ok(),
                     qPrintable(sheetLoop.problem + (sheetLoop.inductance ? sheetLoop.inductance->problems.join(' ') : QString())));
            const rf::ModelSolution sheetWave = rf::solveModel(sheetWaveJob, *sheetModel, none, QString(), QDir::tempPath(), wave);
            QVERIFY2(sheetWave.wave != nullptr && sheetWave.wave->ok(), qPrintable(sheetWave.problem));
            const auto& ss = sheetWave.wave->s.at(0);
            const Complex sheetSeries = 50.0 * ((1.0 + ss.at(0).at(0)) * (1.0 + ss.at(1).at(1)) - ss.at(0).at(1) * ss.at(1).at(0)) / (2.0 * ss.at(0).at(1));
            QVERIFY2(std::isfinite(sheetSeries.real()) && std::abs(sheetLoop.inductance->rDc / sheetSeries.real() - 1) < 0.02,
                     qPrintable(QStringLiteral("the loop's R %1 Ohm, the full wave's at 0 Hz %2").arg(sheetLoop.inductance->rDc).arg(sheetSeries.real())));
            for (const QString& w : std::as_const(sheetLoop.mesh->warnings))
                QVERIFY2(!w.contains(QStringLiteral("is no layer of the stack")), qPrintable(w));
        }
        // On a substrate of no thickness, M1 on the ground: every solve
        // refuses it. (The wire's air a dielectric to solve in, the charge
        // solve took M1 on its own image: C11 -5.7e18 fF, nothing said.)
        {
            QByteArray flat = json;
            flat.replace(R"("thickness": "254[um]")", R"("thickness": "0")");
            QVERIFY(flat != json);
            const std::optional<rf::Model> flatModel = rf::Model::fromJson(flat, &error);
            QVERIFY2(flatModel.has_value(), qPrintable(error));
            rf::SolveRequest charge;
            charge.solver = QStringLiteral("quasi_static");
            for (const rf::SolveRequest& request : {charge, quasi, wave}) {
                rf::SolveJob flatJob;
                const rf::ModelSolution s = rf::solveModel(flatJob, *flatModel, none, QString(), QDir::tempPath(), request);
                const QString said = s.problem + (s.inductance ? s.inductance->problems.join(QLatin1Char(' ')) : QString());
                QVERIFY2(said.contains(QStringLiteral("M1 lies on the ground with no dielectric between")),
                         qPrintable(request.solver + QStringLiteral(": ") + said));
            }
            // On a ground of metal or of an impedance as on a perfect one;
            // on an open ground, no plane, nothing.
            for (const QString& kind : {QStringLiteral("metal"), QStringLiteral("impedance"), QStringLiteral("open")}) {
                QByteArray onPlane = flat;
                onPlane.replace(R"("label": "Ground", "properties": {"kind": "perfect"})",
                                 QStringLiteral(R"("label": "Ground", "properties": {"kind": "%1", "sigma": "5.8e7", "impedance": "0.01"})").arg(kind).toUtf8());
                QVERIFY(onPlane != flat);
                const std::optional<rf::Model> groundModel = rf::Model::fromJson(onPlane, &error);
                QVERIFY2(groundModel.has_value(), qPrintable(error));
                const QString said = rf::valueProblemsOf(groundModel->stack()).join(QLatin1Char(' '));
                QVERIFY2(said.contains(QStringLiteral("M1 lies on the ground with no dielectric between")) == (kind != QLatin1String("open")),
                         qPrintable(kind + QStringLiteral(": ") + said));
            }
            // And under a metal lid of no height, as on the ground; a lid
            // above it, or an open cover of no height - air -, nothing.
            for (const QString& kind : {QStringLiteral("perfect"), QStringLiteral("open")})
                for (const QString& height : {QStringLiteral("0"), QStringLiteral("100[um]")}) {
                    QByteArray lidded = json;
                    lidded.replace(R"("label": "Cover", "properties": {"kind": "open"})",
                                   QStringLiteral(R"("label": "Cover", "properties": {"kind": "%1", "height": "%2"})").arg(kind, height).toUtf8());
                    QVERIFY(lidded != json);
                    const std::optional<rf::Model> lidModel = rf::Model::fromJson(lidded, &error);
                    QVERIFY2(lidModel.has_value(), qPrintable(error));
                    const QString said = rf::valueProblemsOf(lidModel->stack()).join(QLatin1Char(' '));
                    QVERIFY2(said.contains(QStringLiteral("M1 lies under the metal lid with no dielectric between"))
                                 == (kind == QLatin1String("perfect") && height == QLatin1String("0")),
                             qPrintable(kind + QStringLiteral(", ") + height + QStringLiteral(": ") + said));
                }
        }
        // Beside a wire that does not read, the wire is laid and solved as
        // alone, the other said; on a stack whose values do not read, no
        // wire is laid.
        {
            QByteArray beside = json;
            beside.replace(R"({"type": "rf_bondwire", "tag": "bw", "label": "Wire",)",
                           R"({"type": "rf_bondwire", "tag": "bad", "label": "Bad", "properties": {"diameter": "x[um]", "fit": false,
                        "from_metal": "M1", "to_metal": "M1", "height": "150[um]", "pieces": "3", "profile": "arc", "sigma": "4.1e7",
                        "x0": "0", "y0": "0", "x1": "1500[um]", "y1": "0"}},
                    {"type": "rf_bondwire", "tag": "bw", "label": "Wire",)");
            QVERIFY(beside != json);
            const std::optional<rf::Model> besideModel = rf::Model::fromJson(beside, &error);
            QVERIFY2(besideModel.has_value(), qPrintable(error));
            const rf::Stack laid = besideModel->solveStack();
            QVERIFY2(says(laid.problems, "the bond wire Bad is not read"), qPrintable(laid.problems.join(' ')));
            QVERIFY(std::any_of(laid.layers.cbegin(), laid.layers.cend(), [](const rf::Layer& l) { return l.name.startsWith(QLatin1String("Wire_")); }));
            rf::SolveJob besideJob;
            const rf::ModelSolution besideLoop = rf::solveModel(besideJob, *besideModel, none, QString(), QDir::tempPath(), quasi);
            QVERIFY2(besideLoop.inductance != nullptr && besideLoop.inductance->ok(), qPrintable(besideLoop.problem));
            QVERIFY2(std::abs(besideLoop.inductance->rDc / loop.inductance->rDc - 1) < 1e-9,
                     qPrintable(QStringLiteral("beside the wire that does not read %1 Ohm, alone %2").arg(besideLoop.inductance->rDc).arg(loop.inductance->rDc)));
            QByteArray unreadStack = json;
            unreadStack.replace(R"("epsr": "9.8")", R"("epsr": "x")");
            QVERIFY(unreadStack != json);
            const std::optional<rf::Model> unreadModel = rf::Model::fromJson(unreadStack, &error);
            QVERIFY2(unreadModel.has_value(), qPrintable(error));
            const rf::Stack bare = unreadModel->solveStack();
            QVERIFY(!bare.unread.isEmpty());
            QVERIFY2(std::none_of(bare.layers.cbegin(), bare.layers.cend(), [](const rf::Layer& l) { return l.name.startsWith(QLatin1String("Wire_")); }),
                     "a wire laid on a stack whose values do not read");
        }
        for (const rf::ModelSolution* s : {&fiveLoop, &fiveWave}) {
            // (A loop alone's refusal is its inductance's, as the tab shows it.)
            const QString said = s->problem + (s->inductance ? s->inductance->problems.join(QLatin1Char(' ')) : QString());
            QVERIFY2(said.contains(QStringLiteral("Wire is cut into 5 pieces: more than four is not solved yet"))
                         && !said.contains(QStringLiteral("nothing joins")),
                     qPrintable(said));
        }
    }

    void aBondWireIsItsArc()
    {
        rf::Stack base = grounded(1, 10e-6);
        base = withVia(base, QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
        const QList<rf::Conductor> pads{strip(-50, -50, 100, 100), strip(950, -50, 100, 100), on(QStringLiteral("V0"), 975, -25, 50, 50)};
        const double f = 1e8, a = 12.5e-6, height = 150e-6, za = 10e-6;
        const auto solved = [&](const rf::BondWire& wire, double frequency) {
            const rf::BondWired bw = rf::withBondWires(base, pads, {wire});
            if (!bw.ok()) {
                qWarning().noquote() << bw.problems.join(" | ");
                return Complex(0, 0);
            }
            const rf::FullWave w = rf::fullWaveOf(evenly(bw.conductors, 1, 25e-6), bw.conductors, bw.stack,
                                                  {internalPort(QPointF(0, 0), QStringLiteral("M1"))}, {frequency});
            if (!w.ok()) {
                qWarning().noquote() << why(w);
                return Complex(0, 0);
            }
            return w.z.at(0).at(0).at(0);
        };
        rf::BondWire wire;
        wire.name = QStringLiteral("W1");
        wire.fromMetal = wire.toMetal = QStringLiteral("M1");
        wire.from = QPointF(0, 0);
        wire.to = QPointF(1000, 0);
        wire.height = height;
        wire.diameter = 2 * a;
        const double l = solved(wire, f).imag() / (2 * M_PI * f);
        // A Neumann integral of a path (s, z) of straight parts, its mirror
        // below the ground carrying the opposite current: the reference,
        // written here apart from the model's own (wireLoopInductance()).
        const auto neumann = [a](const QList<QPointF>& path, int perPart) {
            QList<std::array<double, 4>> pieces;   // x0, z0, x1, z1
            for (int k = 0; k + 1 < path.size(); ++k)
                for (int i = 0; i < perPart; ++i) {
                    const QPointF p0 = path.at(k) + (path.at(k + 1) - path.at(k)) * (double(i) / perPart);
                    const QPointF p1 = path.at(k) + (path.at(k + 1) - path.at(k)) * (double(i + 1) / perPart);
                    if (p0 != p1) pieces << std::array<double, 4>{p0.x(), p0.y(), p1.x(), p1.y()};
                }
            static const double gx[4] = {-0.8611363115940526, -0.3399810435848563, 0.3399810435848563, 0.8611363115940526};
            static const double gw[4] = {0.3478548451374538, 0.6521451548625461, 0.6521451548625461, 0.3478548451374538};
            double sum = 0;
            for (const auto& p : pieces)
                for (const auto& q : pieces)
                    for (const double mirror : {1.0, -1.0}) {
                        const double qz0 = mirror * q[1], qz1 = mirror * q[3];
                        const double tx = p[2] - p[0], tz = p[3] - p[1], sx = q[2] - q[0], sz = qz1 - qz0;
                        double part = 0;
                        for (int i = 0; i < 4; ++i)
                            for (int j = 0; j < 4; ++j) {
                                const double ui = 0.5 * (1 + gx[i]), uj = 0.5 * (1 + gx[j]);
                                const double dx = p[0] + ui * tx - (q[0] + uj * sx), dz = p[1] + ui * tz - (qz0 + uj * sz);
                                const double r = mirror > 0 ? std::sqrt(dx * dx + dz * dz + a * a) : std::hypot(dx, dz);
                                part += 0.25 * gw[i] * gw[j] / r;
                            }
                        // (The mirror's current opposite, its direction mirrored in z.)
                        const double dot = mirror > 0 ? tx * sx + tz * sz : -(tx * sx - tz * (-sz));
                        sum += 1e-7 * dot * part;
                    }
            return sum;
        };
        // The parabola z(x) = za + 4 height u (1 - u) in 400 chords.
        QList<QPointF> arc;
        for (int i = 0; i <= 400; ++i) arc << QPointF(i / 400.0 * 1e-3, za + 4 * height * (i / 400.0) * (1 - i / 400.0));
        const double ref = neumann(arc, 1);
        // The model's own integral of it, what the heights are fitted to.
        QVERIFY2(std::abs(rf::wireLoopInductance(rf::bondWirePath(wire, za, za, 1e-3), a) / ref - 1) < 2e-3,
                 qPrintable(QStringLiteral("%1 against %2").arg(rf::wireLoopInductance(rf::bondWirePath(wire, za, za, 1e-3), a)).arg(ref)));
        // Its runs' heights fitted: each of one to four pieces within 3 % of
        // the arc's, at 25 µm cells (and at 12.5 and 6.25 µm: 0.577, 0.577,
        // 0.574 and 0.576 nH; 0.571, 0.571, 0.564 and 0.565 - the strips
        // narrower in the field as the cells resolve their edges). Unfitted,
        // at their mean ln heights, three pieces 0.613 nH, 6 % over: the
        // staircase's legs add their rise where the arc's adds in quadrature
        // to its span. (From five pieces on, each step between runs adds an
        // error of the mesh's: 5, 9 and 15 of them 0.607, 0.629 and 0.658 nH
        // here, 0.556, 0.520 and 0.415 at 12.5 µm cells: refused.)
        qWarning("a bond wire's L: %.4g nH in 3 pieces; the arc's %.4g nH", l * 1e9, ref * 1e9);
        QVERIFY2(std::abs(l / ref - 1) < 0.03, qPrintable(QStringLiteral("%1 nH against %2").arg(l * 1e9).arg(ref * 1e9)));
        for (const int count : {1, 2, 4}) {
            rf::BondWire other = wire;
            other.pieces = count;
            const double lc = solved(other, f).imag() / (2 * M_PI * f);
            QVERIFY2(std::abs(lc / ref - 1) < 0.03, qPrintable(QStringLiteral("%1 pieces: %2 nH").arg(count).arg(lc * 1e9)));
        }
        rf::BondWire unfitted = wire;
        unfitted.fit = false;
        const double lu = solved(unfitted, f).imag() / (2 * M_PI * f);
        QVERIFY2(lu / ref - 1 > 0.04, qPrintable(QStringLiteral("unfitted, %1 nH").arg(lu * 1e9)));
        {
            rf::BondWire many = wire;
            many.pieces = 9;
            const rf::BondWired bw = rf::withBondWires(base, pads, {many});
            QVERIFY2(!bw.ok() && bw.problems.join(QLatin1Char(' ')).contains(QStringLiteral("9 pieces")), qPrintable(bw.problems.join(" | ")));
        }
        // A ball bond's loop: straight up 150 µm from the first pad, flat over
        // a fifth of the span, straight down to the second - against its own
        // corners' integral, written here.
        rf::BondWire ball = wire;
        ball.ball = true;
        ball.knee = 0.2;
        const QList<QPointF> loop{QPointF(0, za), QPointF(0, za + height), QPointF(0.2e-3, za + height), QPointF(1e-3, za)};
        const double refBall = neumann(loop, 100), lb = solved(ball, f).imag() / (2 * M_PI * f);
        qWarning("a ball bond's L: %.4g nH in 3 pieces; its loop's %.4g nH", lb * 1e9, refBall * 1e9);
        QVERIFY2(std::abs(lb / refBall - 1) < 0.03, qPrintable(QStringLiteral("%1 nH against %2").arg(lb * 1e9).arg(refBall * 1e9)));
        {
            // (Its first piece all over the flat: its run at the loop's height
            //  itself, its first leg the rise. The fit leaves L its loop's
            //  whatever the pieces' heights, so they are checked here.)
            rf::BondWire five = ball;
            five.pieces = 5;
            const QList<double> levels = rf::bondWireLevels(five, za, za);
            QVERIFY2(std::abs(levels.first() / (za + height) - 1) < 1e-9, qPrintable(QString::number(levels.first())));
            QVERIFY(levels.at(1) < za + height && levels.at(4) < levels.at(1));
        }
        QVERIFY2(std::abs(rf::wireLoopInductance(loop, a) / refBall - 1) < 2e-3,
                 qPrintable(QStringLiteral("%1 against %2").arg(rf::wireLoopInductance(loop, a)).arg(refBall)));
        // Its resistance: gold at 1 GHz, a low loop so that its run is nearly
        // its span: a round wire's Rs/(2 pi a) along its span and its legs,
        // their way the steps between its fitted runs' heights.
        rf::BondWire gold = wire;
        gold.sigma = 4.1e7;
        gold.height = 30e-6;
        const double fr = 1e9;
        QList<double> z;
        {
            const rf::BondWired bw = rf::withBondWires(base, pads, {gold});
            double h = 0;
            for (const rf::Layer& layer : bw.stack.layers) {
                if (layer.kind == rf::Layer::Metal && layer.standsFor == gold.name) z << h;
                if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) h += layer.thickness;
            }
        }
        QCOMPARE(z.size(), 3);
        double legs = 0;
        {
            const QList<double> levels = rf::bondWireLevels(gold, za, za);
            const double scale = (z.first() - za) / (levels.first() - za);
            QList<double> fitted;
            for (const double v : levels) fitted << za + scale * (v - za);
            legs = std::abs(fitted.first() - za) + std::abs(fitted.last() - za);
            for (int i = 0; i + 1 < fitted.size(); ++i) legs += std::abs(fitted.at(i + 1) - fitted.at(i));
        }
        // (A round wire's, its skin a cylinder's: 10.7 % over the thin-skin
        //  R, rs/(2 pi a), here.
        //  Meshed without the bond-wired stack, its runs are not cut with a
        //  cell under each leg, and read some 8 % over it.)
        const double r = solved(gold, fr).real(), want = rf::roundWireImpedance(gold.sigma, a, fr).real() * (1e-3 + legs);
        qWarning("a gold bond wire's R at 1 GHz: %.4g Ohm, a round wire's along its span and its legs %.4g", r, want);
        QVERIFY2(std::abs(r / want - 1) < 0.1, qPrintable(QStringLiteral("%1 Ohm against %2").arg(r).arg(want)));
        // And the strip's edges crowd no loss to them: with them, R was 1.7
        // times this.

        // The arc's one-piece height: 4 H/e^2 of the arc over a ground (the
        // mean of ln u(1 - u) -2), 0.541 H.
        QVERIFY2(std::abs(rf::bondWireLevels(1e-12, 1e-12, 1e-4, 1).first() / (4e-4 * std::exp(-2.0)) - 1) < 0.01,
                 qPrintable(QString::number(rf::bondWireLevels(1e-12, 1e-12, 1e-4, 1).first())));
        // What it refuses: a pad on no metal; a loop through the dielectrics.
        rf::BondWire stray = wire;
        stray.toMetal = QStringLiteral("M9");
        QVERIFY(!rf::withBondWires(base, pads, {stray}).ok());
        rf::Stack buried = grounded(1, 10e-6);
        rf::Layer over;
        over.kind = rf::Layer::Dielectric;
        over.name = QStringLiteral("OX");
        over.tag = QStringLiteral("ox");
        over.thickness = 500e-6;
        over.epsr = 4;
        buried.layers << over;
        QVERIFY(!rf::withBondWires(buried, pads, {wire}).ok());
        // In a model: Layout > Shapes' bond wire, its layers in the model's
        // stack and its runs and legs among its own shapes.
        {
            rf::Model m = rf::Model::blank();
            rf::Node* shapes = nullptr;
            for (rf::Node& n : m.root.children)
                if (n.type == QStringLiteral("rf_layout"))
                    for (rf::Node& c : n.children)
                        if (c.type == QStringLiteral("rf_shapes")) shapes = &c;
            if (shapes == nullptr) {
                for (rf::Node& n : m.root.children)
                    if (n.type == QStringLiteral("rf_layout")) {
                        n.children.push_back(m.make(QStringLiteral("rf_shapes")));
                        shapes = &n.children.back();
                    }
            }
            QVERIFY(shapes != nullptr);
            QString metal;
            for (const rf::Layer& l : m.stack().layers)
                if (l.kind == rf::Layer::Metal) metal = l.name;
            rf::Node w = m.make(QStringLiteral("rf_bondwire"));
            w.label = QStringLiteral("W7");
            w.props.insert(QStringLiteral("from_metal"), metal);
            w.props.insert(QStringLiteral("to_metal"), metal);
            w.props.insert(QStringLiteral("x1"), QStringLiteral("800[um]"));
            shapes->children.push_back(w);
            // Its layers in the solve's stack, none of them in the board's.
            const rf::Stack st = m.solveStack();
            QVERIFY2(st.ok(), qPrintable(st.problems.join(" | ")));
            QVERIFY(st.named(QStringLiteral("W7_3")) != nullptr && st.named(QStringLiteral("W7_v0")) != nullptr);
            QCOMPARE(st.named(QStringLiteral("W7_3"))->standsFor, QStringLiteral("W7"));
            const rf::Stack board = m.stack();
            QVERIFY2(board.ok(), qPrintable(board.problems.join(" | ")));
            for (const rf::Layer& l : board.layers) QVERIFY2(l.standsFor.isEmpty() && !l.name.startsWith(QStringLiteral("W7")), qPrintable(l.name));
            // (Two air slabs - the outer runs as high as each other - three
            //  metals and four legs: every layer the solve adds the wire's.)
            QCOMPARE(std::count_if(st.layers.cbegin(), st.layers.cend(), [](const rf::Layer& l) { return l.standsFor == QStringLiteral("W7"); }),
                     qsizetype(st.layers.size() - board.layers.size()));
            QCOMPARE(st.layers.size() - board.layers.size(), qsizetype(9));
            int wireShapes = 0;
            QList<rf::Conductor> conductors;
            for (const rf::OwnShape& s : rf::ownShapesOf(m)) {
                if (s.layer.startsWith(QStringLiteral("W7_"))) ++wireShapes;
                rf::Conductor c;
                c.layer = s.layer;
                c.outline = s.outline;
                conductors << c;
            }
            QCOMPARE(wireShapes, 7);   // (three runs, four legs)
            // What shows or writes the board - the stack drawing, the XML
            // stackup, the process file, the HFSS export - has no layer of
            // the wire's, and says it is not written.
            const rf::StackDrawing drawing = rf::stackDrawingOf(m);
            QVERIFY2(drawing.ok(), qPrintable(drawing.problems.join(" | ")));
            for (const auto& band : drawing.bands) QVERIFY2(!band.name.startsWith(QStringLiteral("W7")), qPrintable(band.name));
            for (const auto& box : drawing.boxes) QVERIFY2(!box.name.startsWith(QStringLiteral("W7")), qPrintable(box.name));
            for (const rf::StackWritten& written : {rf::hfssStackupOf(m, QStringLiteral("wired")), rf::emxProcessOf(m, QStringLiteral("wired"))}) {
                QVERIFY2(written.ok(), qPrintable(written.problems.join(" | ")));
                QVERIFY2(!written.text.contains(QStringLiteral("W7_")), qPrintable(written.text.left(400)));
                QVERIFY2(written.notes.join(QLatin1Char(' ')).contains(QStringLiteral("The bond wire W7 is not in")),
                         qPrintable(written.notes.join(" | ")));
            }
            // (Its pads, and a port on the first.)
            for (const double x : {0.0, 800.0}) {
                rf::Conductor pad;
                pad.layer = metal;
                pad.outline = QPolygonF(QRectF(x - 50, -50, 100, 100));
                conductors << pad;
            }
            for (rf::Node& n : m.root.children)
                if (n.type == QStringLiteral("rf_ports")) {
                    rf::Node port = m.make(QStringLiteral("rf_internal_port"));
                    port.label = QStringLiteral("P1");
                    port.props.insert(QStringLiteral("to"), metal);
                    port.props.insert(QStringLiteral("from"), QStringLiteral("ground"));
                    n.children.push_back(port);
                }
            const rf::HfssExport hfss = rf::hfssExportOf(m, conductors, {}, QStringLiteral("wired"));
            QVERIFY2(hfss.ok(), qPrintable(hfss.problems.join(" | ")));
            QVERIFY(!hfss.script.contains(QStringLiteral("W7_")) && !hfss.control.contains(QStringLiteral("W7_")));
            QVERIFY2(hfss.notes.join(QLatin1Char(' ')).contains(QStringLiteral("The bond wire W7 is not in")), qPrintable(hfss.notes.join(" | ")));
        }
    }

    // An edge port on a slanted face drives the whole face:
    // its cells' corners, cut by the layout's booleans, lie up
    // to 0.7 nm off the face's line, where they were looked for within 1e-6
    // of its length - none of a 100 µm face's at 30 degrees, and the port
    // drove the one cell nearest, a 2 mm line's S21 -55.6 degrees at 10
    // GHz against -50.1 along x, |S11| 0.532 against 0.466. Now its 19
    // cells, S21 within 1.6 % of the line's along x - the slanted mesh's
    // own, 0.7 % at twelve cells across.
    void anEdgePortOnASlantedFaceDrivesTheWholeFace()
    {
        const rf::Stack stack = grounded(4, 200e-6, 0, 0, 5.8e7);
        QList<Complex> s21;
        for (const double deg : {0.0, 30.0}) {
            const double a = deg * M_PI / 180, ca = std::cos(a), sa = std::sin(a);
            const auto rot = [&](double x, double y) { return QPointF(x * ca - y * sa, x * sa + y * ca); };
            rf::Conductor c;
            c.layer = QStringLiteral("M1");
            c.outline = QPolygonF(QList<QPointF>{rot(0, -50), rot(2000, -50), rot(2000, 50), rot(0, 50)});
            rf::MeshSettings how;
            how.maximum = 100e-6;
            how.cellsAcross = 6;
            const rf::Mesh mesh = rf::meshOf({c}, how, stack, 10e9);
            const rf::FullWave w = rf::fullWaveOf(mesh, {c}, stack, {edgePort(rot(0, 0)), edgePort(rot(2000, 0))}, {10e9});
            QVERIFY2(w.ok(), qPrintable(why(w)));
            for (const QString& said : w.portsSaid)
                QVERIFY2(!said.contains(QStringLiteral("drives the 1 cell(s)")), qPrintable(w.portsSaid.join(" | ")));
            s21 << w.s.at(0).at(1).at(0);
        }
        const double phase = std::arg(s21.at(1)) / std::arg(s21.at(0)) - 1;
        qWarning("a line at 30 degrees: S21 %.5f at %.3f degrees, along x %.5f at %.3f (%+.2f %%)", std::abs(s21.at(1)), std::arg(s21.at(1)) * 180 / M_PI,
                 std::abs(s21.at(0)), std::arg(s21.at(0)) * 180 / M_PI, 100 * phase);
        QVERIFY2(std::abs(phase) < 0.025 && std::abs(std::abs(s21.at(1)) - std::abs(s21.at(0))) < 0.005, qPrintable(QString::number(phase)));
    }

    // A plane of symmetry's half solves a metal as its faces as the whole
    // does: the film rule and a run's breadth
    // across its conductor were of the half, a strip the plane halves along
    // its length half as wide - a 1.5 µm metal on a 100 µm stepped line a
    // film whole and two faces in the half, Z21 0.85 % apart and twice the
    // charges; a 50 µm one's series reactance 0.75 % under the whole's, its
    // section's share of a slab's inside taken of half its breadth, and 8e-4
    // with that mended, walls stood along the cut. Now the whole's to 1e-8.
    void aSymmetryPlanesHalfSolvesItsFacesAsTheWholeDoes()
    {
        for (const double thickness : {1.5e-6, 50e-6}) {
            rf::Stack stack = grounded(4, 200e-6, 0, thickness, 5.8e7);
            stack.layers[2].twoSheets = true;
            const QList<rf::Conductor> whole{strip(0, -50, 1000, 100), strip(1000, -150, 1000, 300), strip(2000, -50, 1000, 100)};
            QList<rf::Conductor> half;
            for (const rf::Conductor& c : whole) {
                const QRectF box = c.outline.boundingRect();
                half << strip(box.left(), 0, box.width(), box.bottom());
            }
            rf::MeshSettings how;
            how.maximum = 100e-6;
            how.cellsAcross = 4;
            how.gaps = true;
            const rf::Mesh a = rf::meshOf(whole, how, stack, 6e9);
            how.symmetryAxis = 2;
            how.symmetryAt = 0;
            const rf::Mesh b = rf::meshOf(half, how, stack, 6e9);
            QCOMPARE(b.charges * 2, a.charges);
            const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 0)), edgePort(QPointF(3000, 0))};
            rf::FullWaveControl control;
            control.symmetry.axis = 2;
            control.symmetry.at = 0;
            control.symmetry.magnetic = true;
            const rf::FullWave wa = rf::fullWaveOf(a, whole, stack, ports, {1e8, 6e9}, 1e-6, nullptr);
            const rf::FullWave wb = rf::fullWaveOf(b, half, stack, ports, {1e8, 6e9}, 1e-6, &control);
            QVERIFY2(wa.ok() && wb.ok(), qPrintable(why(wa) + why(wb)));
            QCOMPARE(says(wb.lines, "it is a film"), says(wa.lines, "it is a film"));
            for (int k = 0; k < 2; ++k) {
                const auto series = [k](const rf::FullWave& w) { return w.z.at(k).at(0).at(0) - w.z.at(k).at(1).at(0); };
                const double z21 = std::abs(wa.z.at(k).at(1).at(0) - wb.z.at(k).at(1).at(0)) / std::abs(wa.z.at(k).at(1).at(0));
                const double se = std::abs(series(wa) - series(wb)) / std::abs(series(wa));
                qWarning("%g µm at %g Hz: the half's Z21 %.2e and series %.2e of the whole's", thickness * 1e6, wa.frequencies.at(k), z21, se);
                QVERIFY2(z21 < 1e-10 && se < 1e-7, qPrintable(QStringLiteral("%1 %2").arg(z21).arg(se)));
            }
        }
    }

    // An edge port on a corner, no facing given, is asked for one:
    // of the two edges it is on, it took one as found
    // - a port at a line's end's corner drove its 2000 µm side, 32 cells,
    // and nothing said. Given its facing, the end. Where two shapes meet
    // along the line's axis, their edges between them are no corner.
    void anEdgePortOnACornerIsAskedItsFacing()
    {
        const rf::Stack stack = grounded(4, 200e-6, 0, 0, 5.8e7);
        rf::MeshSettings how;
        how.maximum = 100e-6;
        how.cellsAcross = 6;
        const QList<rf::Conductor> line{strip(0, -50, 2000, 100)};
        const rf::Mesh mesh = rf::meshOf(line, how, stack, 10e9);
        const rf::FullWave corner = rf::fullWaveOf(mesh, line, stack, {edgePort(QPointF(0, -50)), edgePort(QPointF(2000, 0))}, {1e9});
        QVERIFY2(!corner.ok() && corner.problems.join(' ').contains(QStringLiteral("is on a corner")), qPrintable(why(corner)));
        const rf::FullWave facing =
            rf::fullWaveOf(mesh, line, stack, {edgePort(QPointF(0, -50), QString(), QPointF(-1, 0)), edgePort(QPointF(2000, 0))}, {1e9});
        QVERIFY2(facing.ok() && facing.portsSaid.first().contains(QStringLiteral("8 cell(s)")), qPrintable(why(facing) + facing.portsSaid.join(" | ")));
        // (A port at the middle of a line's end, the line more than 500 times
        //  as long as it is wide: on its long sides too by their thousandth,
        //  and taken for a corner, a 6000 by 10 µm line refused - the review
        //  of ff1233ad. A corner is where the two edges meet.)
        const QList<rf::Conductor> longLine{strip(0, -5, 6000, 10)};
        rf::MeshSettings along = how;
        along.maximum = 500e-6;
        along.cellsAcross = 2;
        const rf::Mesh thin = rf::meshOf(longLine, along, stack, 1e9);
        const rf::FullWave ends = rf::fullWaveOf(thin, longLine, stack, {edgePort(QPointF(0, 0)), edgePort(QPointF(6000, 0))}, {1e9});
        QVERIFY2(ends.ok(), qPrintable(why(ends)));
        QCOMPARE(rf::portPlace(longLine, QPointF(0, 0)), rf::PortPlace::OnEdge);
        QCOMPARE(rf::portPlace(longLine, QPointF(0, -5)), rf::PortPlace::OnCorner);
        // On a keyhole's slit - the cut of no width from the outline to the
        // hole, metal on both its sides -: inside, not on a face, with a
        // facing or without; it drove 12 cells along the slit as its face.
        // On the outline beside
        // it, an edge.
        {
            rf::Conductor keyhole;
            keyhole.layer = QStringLiteral("M1");
            keyhole.outline = QPolygonF({QPointF(0, 0), QPointF(1000, 0), QPointF(1000, 1000), QPointF(0, 1000), QPointF(0, 500),
                                         QPointF(400, 500), QPointF(400, 600), QPointF(600, 600), QPointF(600, 400), QPointF(400, 400),
                                         QPointF(400, 500), QPointF(0, 500)});
            QCOMPARE(rf::portPlace({keyhole}, QPointF(100, 500)), rf::PortPlace::Inside);
            QCOMPARE(rf::portPlace({keyhole}, QPointF(100, 500), QString(), QPointF(0, 1)), rf::PortPlace::Inside);
            QCOMPARE(rf::portPlace({keyhole}, QPointF(0, 250), QString(), QPointF(-1, 0)), rf::PortPlace::OnEdge);
            QCOMPARE(rf::portPlace({keyhole}, QPointF(500, 600), QString(), QPointF(0, -1)), rf::PortPlace::OnEdge);
        }
        const QList<rf::Conductor> halves{strip(0, -50, 2000, 50), strip(0, 0, 2000, 50)};
        const rf::Mesh two = rf::meshOf(halves, how, stack, 10e9);
        const rf::FullWave between = rf::fullWaveOf(two, halves, stack, {edgePort(QPointF(0, 0)), edgePort(QPointF(2000, 0))}, {1e9});
        QVERIFY2(between.ok(), qPrintable(why(between)));
    }

    // A plane of symmetry: the half beyond it, every charge's, run's, via's
    // and port path's mirror in it, against the whole solved as it is.
    //  - A magnetic wall along a line's axis, its edge ports on it: the
    //    whole's Z half the half's. A pair of vias to the ground either side
    //    of the axis, one of them and its mirror.
    //  - Two coupled lines either side of the plane, edge ports off it: a
    //    magnetic wall the even mode, Z11 + Z13, an electric one the odd,
    //    Z11 - Z13, of the whole's four ports.
    void aSymmetryPlaneIsTheWholesHalf()
    {
        const rf::Stack stack = withVia(grounded(4, 200e-6), QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
        const QList<double> f{1e9, 6e9};
        // Meshed as the app meshes it (MeshSettings' plane, the tab's from the
        // Processing): a stepped line's half is the whole's cells above the
        // plane, exactly half of them, its edges graded as the whole's and
        // its cut not - and its two ends alike, S11 its S22
        // (meshed alone, two thirds of the whole's cells, its strips
        // cut twice as finely, its ends 2e-4 apart). A sheet, and one 35 µm
        // thick, whose walls' charge is in it: the half's cut no wall.
        for (const double thickness : {0.0, 35e-6}) {
            const rf::Stack stack = withVia(grounded(4, 200e-6, 0, thickness, 5.8e7), QStringLiteral("V0"), QStringLiteral("ground"),
                                            QStringLiteral("M1"));
            const QList<rf::Conductor> whole{strip(0, -50, 1000, 100), strip(1000, -150, 1000, 300), strip(2000, -50, 1000, 100)};
            QList<rf::Conductor> half;
            for (const rf::Conductor& c : whole) {
                const QRectF box = c.outline.boundingRect();
                half << strip(box.left(), 0, box.width(), box.bottom());
            }
            rf::MeshSettings how;
            how.maximum = 100e-6;
            how.cellsAcross = 4;
            how.gaps = true;
            const rf::Mesh a = rf::meshOf(whole, how, stack, 6e9);
            how.symmetryAxis = 2;
            how.symmetryAt = 0;
            const rf::Mesh b = rf::meshOf(half, how, stack, 6e9);
            QVERIFY2(a.ok() && b.ok(), qPrintable((a.problems + b.problems).join(" | ")));
            QCOMPARE(b.cells.size() * 2, a.cells.size());
            for (const rf::MeshCell& cell : b.cells) {
                bool found = false;
                for (const rf::MeshCell& other : a.cells)
                    found = found || (std::abs(other.centre.x() - cell.centre.x()) < 1e-9 && std::abs(other.centre.y() - cell.centre.y()) < 1e-9
                                      && std::abs(other.area - cell.area) < 1e-9 * cell.area);
                QVERIFY2(found, qPrintable(QStringLiteral("the half's cell at %1, %2 is not the whole's").arg(cell.centre.x()).arg(cell.centre.y())));
            }
            QVERIFY2(b.lines.join(' ').contains(QStringLiteral("Meshed as the whole with its mirror")), qPrintable(b.lines.join(" | ")));
            const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 0)), edgePort(QPointF(3000, 0))};
            rf::FullWaveControl control;
            control.symmetry.axis = 2;
            control.symmetry.at = 0;
            control.symmetry.magnetic = true;
            const rf::FullWave wa = rf::fullWaveOf(a, whole, stack, ports, {6e9}, 1e-6, nullptr);
            const rf::FullWave wb = rf::fullWaveOf(b, half, stack, ports, {6e9}, 1e-6, &control);
            QVERIFY2(wa.ok() && wb.ok(), qPrintable(why(wa) + why(wb)));
            const auto& sa = wa.s.at(0);
            const auto& sb = wb.s.at(0);
            const double ends = std::abs(sb.at(0).at(0) - sb.at(1).at(1)), apart = std::abs(sb.at(1).at(0) - sa.at(1).at(0));
            qWarning("a stepped line, its metal %g µm, meshed whole, %d cells, and as its half, %d: S11 - S22 %.2e of the half, S21 %.2e "
                     "from the whole's",
                     thickness * 1e6, int(a.cells.size()), int(b.cells.size()), ends, apart);
            QVERIFY2(ends < 1e-9, qPrintable(QString::number(ends)));
            QVERIFY2(apart < 1e-9, qPrintable(QString::number(apart)));
        }
        const auto solve = [&](const QList<rf::Conductor>& conductors, int across, const QList<rf::FullWavePort>& ports,
                               const rf::FullWaveControl* control) {
            return rf::fullWaveOf(evenly(conductors, across, 100e-6), conductors, stack, ports, f, 1e-6, control);
        };
        const auto worst = [](const rf::FullWave& a, const std::function<Complex(int, int, int)>& b, int n) {
            double most = 0, largest = 0;
            for (int k = 0; k < a.z.size(); ++k)
                for (int i = 0; i < n; ++i)
                    for (int j = 0; j < n; ++j) {
                        most = std::max(most, std::abs(a.z.at(k).at(i).at(j) - b(k, i, j)));
                        largest = std::max(largest, std::abs(b(k, i, j)));
                    }
            return most / largest;
        };
        {
            const QList<rf::Conductor> whole{strip(0, -50, 2000, 100), on(QStringLiteral("V0"), 1000, -50, 25, 25),
                                             on(QStringLiteral("V0"), 1000, 25, 25, 25)};
            const QList<rf::Conductor> half{strip(0, 0, 2000, 50), on(QStringLiteral("V0"), 1000, 25, 25, 25)};
            const QList<rf::FullWavePort> ports{edgePort(QPointF(0, 0)), edgePort(QPointF(2000, 0))};
            const rf::FullWave a = solve(whole, 4, ports, nullptr);
            rf::FullWaveControl control;
            control.symmetry.axis = 2;
            control.symmetry.at = 0;
            control.symmetry.magnetic = true;
            const rf::FullWave b = solve(half, 2, ports, &control);
            QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
            QCOMPARE(b.cells * 2, a.cells);
            const double off = worst(b, [&a](int k, int i, int j) { return a.z.at(k).at(i).at(j); }, 2);
            qWarning("a line and two vias, halved by a magnetic wall: %d cells against %d, Z within %.2e; |S21| at 6 GHz %.6f "
                     "against %.6f",
                     b.cells, a.cells, off, std::abs(b.s.at(1).at(1).at(0)), std::abs(a.s.at(1).at(1).at(0)));
            QVERIFY2(off < 1e-9, qPrintable(QString::number(off)));
            QVERIFY(b.lines.join(QLatin1Char(' ')).contains(QStringLiteral("half the half's")));
            // (Its time, finer: a quarter of the dense matrix, an eighth of
            //  its LU.)
            QElapsedTimer clock;
            clock.start();
            const rf::FullWave fine = rf::fullWaveOf(evenly(whole, 8, 25e-6), whole, stack, ports, {6e9}, 1e-6, nullptr);
            const qint64 wholeMs = clock.restart();
            const rf::FullWave halfFine = rf::fullWaveOf(evenly(half, 4, 25e-6), half, stack, ports, {6e9}, 1e-6, &control);
            const qint64 halfMs = clock.elapsed();
            QVERIFY2(fine.ok() && halfFine.ok(), qPrintable(why(fine) + why(halfFine)));
            qWarning("finer, %d cells against %d: %lld ms against %lld; |S21| %.6f against %.6f", halfFine.cells, fine.cells, halfMs, wholeMs,
                     std::abs(halfFine.s.at(0).at(1).at(0)), std::abs(fine.s.at(0).at(1).at(0)));
        }
        {
            const QList<rf::Conductor> whole{strip(0, 50, 2000, 100), strip(0, -150, 2000, 100)};
            const QList<rf::Conductor> half{strip(0, 50, 2000, 100)};
            const QList<rf::FullWavePort> four{edgePort(QPointF(0, 100)), edgePort(QPointF(2000, 100)), edgePort(QPointF(0, -100)),
                                               edgePort(QPointF(2000, -100))};
            const QList<rf::FullWavePort> two{four.at(0), four.at(1)};
            const rf::FullWave a = solve(whole, 4, four, nullptr);
            QVERIFY2(a.ok(), qPrintable(why(a)));
            for (const bool magnetic : {true, false}) {
                rf::FullWaveControl control;
                control.symmetry.axis = 2;
                control.symmetry.magnetic = magnetic;
                const rf::FullWave b = solve(half, 4, two, &control);
                QVERIFY2(b.ok(), qPrintable(why(b)));
                const double sign = magnetic ? 1 : -1;
                const double off = worst(b, [&a, sign](int k, int i, int j) { return a.z.at(k).at(i).at(j) + sign * a.z.at(k).at(i).at(j + 2); }, 2);
                qWarning("coupled lines, a %s wall: Z within %.2e of the whole's %s mode", magnetic ? "magnetic" : "electric", off,
                         magnetic ? "even" : "odd");
                QVERIFY2(off < 1e-9, qPrintable(QString::number(off)));
            }
        }
        // Through the layout's Processing: a plane x = 500 µm across a line
        // along y, its whole drawn - the half beyond it kept, and solved
        // with its mirror as the whole is.
        {
            rf::Processing how;
            how.symmetryAxis = 1;
            how.symmetryAt = 500e-6;
            QMap<QString, QList<QPolygonF>> byLayer;
            byLayer[QStringLiteral("M1")] << QPolygonF(QRectF(450, 0, 100, 2000));
            byLayer[QStringLiteral("V0")] << QPolygonF(QRectF(450, 1000, 25, 25)) << QPolygonF(QRectF(525, 1000, 25, 25));
            const rf::Processed processed = rf::processShapes(byLayer, {}, how, stack, 1e-6);
            QVERIFY2(processed.ok(), qPrintable(processed.problems.join(" | ")));
            QRectF kept;
            for (const rf::Conductor& c : processed.conductors) kept = kept.isNull() ? c.outline.boundingRect() : kept.united(c.outline.boundingRect());
            QVERIFY2(std::abs(kept.left() - 500) < 1e-6 && std::abs(kept.right() - 550) < 1e-6, qPrintable(QStringLiteral("%1 to %2").arg(kept.left()).arg(kept.right())));
            QCOMPARE(processed.conductors.size(), 2);
            // (Against the whole drawn about x = 0: the whole about x = 500
            //  µm reads 6.8e-5 apart from it - the plain solve's own, moved
            //  in the plane -, where the half beyond x = 500 and its mirror
            //  read as the whole about nought does, to its last digits.)
            const QList<rf::Conductor> whole{on(QStringLiteral("M1"), -50, 0, 100, 2000), on(QStringLiteral("V0"), -50, 1000, 25, 25),
                                             on(QStringLiteral("V0"), 25, 1000, 25, 25)};
            const rf::FullWave a = solve(whole, 4, {edgePort(QPointF(0, 0)), edgePort(QPointF(0, 2000))}, nullptr);
            rf::FullWaveControl control;
            control.symmetry.axis = 1;
            control.symmetry.at = 500e-6;
            const rf::FullWave b = solve(processed.conductors, 2, {edgePort(QPointF(500, 0)), edgePort(QPointF(500, 2000))}, &control);
            QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
            const double off = worst(b, [&a](int k, int i, int j) { return a.z.at(k).at(i).at(j); }, 2);
            qWarning("a line along y, halved across x = 500 um through the Processing: Z within %.2e of the whole's", off);
        }
        // The model's Processing: its Symmetry read; and, with one, no
        // export of the half as the board.
        {
            rf::Model m = rf::Model::blank();
            rf::Node* processing = m.layout().child(QStringLiteral("rf_processing"));
            if (processing == nullptr) {
                m.layout().children.push_back(m.make(QStringLiteral("rf_processing")));
                processing = &m.layout().children.back();
            }
            processing->props.insert(QStringLiteral("symmetry"), QStringLiteral("y"));
            processing->props.insert(QStringLiteral("symmetry_at"), QStringLiteral("20[um]"));
            processing->props.insert(QStringLiteral("symmetry_wall"), QStringLiteral("electric"));
            QStringList problems;
            const rf::Processing how = rf::processingOf(*processing, m.parameters(), &problems);
            QVERIFY2(problems.isEmpty(), qPrintable(problems.join(" | ")));
            QCOMPARE(how.symmetryAxis, 2);
            QVERIFY(std::abs(how.symmetryAt - 20e-6) < 1e-15);
            QVERIFY(!how.symmetryMagnetic);
            // (The tab's mesh has it - its half meshed as the whole and cut.)
            const rf::MeshSettings meshing = rf::tabMeshSettings(m, nullptr);
            QCOMPARE(meshing.symmetryAxis, 2);
            QVERIFY(std::abs(meshing.symmetryAt - 20) < 1e-9);
            const rf::HfssExport hfss = rf::hfssExportOf(m, {strip(0, 20, 100, 50)}, {}, QStringLiteral("half"));
            QVERIFY(hfss.problems.join(QLatin1Char(' ')).contains(QStringLiteral("plane of symmetry")));
        }
        // What it refuses: a conductor across the plane; one touching an
        // electric wall; a port on it; ports on and off a magnetic one.
        rf::FullWaveControl electric;
        electric.symmetry.axis = 2;
        electric.symmetry.magnetic = false;
        rf::FullWaveControl magnetic = electric;
        magnetic.symmetry.magnetic = true;
        QVERIFY(!solve({strip(0, -50, 2000, 100)}, 4, {edgePort(QPointF(0, 0))}, &magnetic).ok());
        QVERIFY(!solve({strip(0, 0, 2000, 50)}, 2, {edgePort(QPointF(0, 25))}, &electric).ok());
        QVERIFY(!solve({strip(0, 50, 2000, 100)}, 4, {edgePort(QPointF(0, 0)), edgePort(QPointF(2000, 100))}, &magnetic).ok());
    }

    // A via of a metal is a bar: at 10 MHz, the skin far deeper than its
    // half-width, its resistance is its length over sigma and its area -
    // the line shorted by it less by an ideal short, in its real part.
    void aViasResistanceIsItsBars()
    {
        const double h = 200e-6, w = 50, l = 2000, f = 1e7, sigma = 1e6;
        rf::Stack stack = withVia(grounded(9.8, h), QStringLiteral("V0"), QStringLiteral("ground"), QStringLiteral("M1"));
        stack.layers.last().sigma = sigma;
        const QList<rf::Conductor> line = {strip(0, 0, l, w)};
        const QList<rf::Conductor> shorted = {strip(0, 0, l, w), on(QStringLiteral("V0"), l - w, 0, w, w)};
        const rf::Mesh meshB = evenly(line, 1, 400e-6);
        QPointF end;
        for (const rf::MeshCell& c : meshB.cells)
            if (c.outline.boundingRect().intersects(QRectF(l - w, 0, w, w))) end = c.centre;
        const rf::FullWave a = rf::fullWaveOf(evenly(shorted, 1, 400e-6), shorted, stack, {edgePort(QPointF(0, w / 2))}, {f});
        const rf::FullWave b = rf::fullWaveOf(meshB, line, stack, {edgePort(QPointF(0, w / 2)), internalPort(end, QStringLiteral("M1"))}, {f});
        QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
        const Complex extra = a.z.at(0).at(0).at(0) - 1.0 / keptAdmittance(b, 0, 1)(0, 0);
        const double want = h / (sigma * w * w * 1e-12);
        qWarning().noquote() << QStringLiteral("a via of %1 S/m at 10 MHz: R %2 Ohm, h/(sigma A) %3 (%4)")
                                    .arg(sigma).arg(extra.real(), 0, 'f', 6).arg(want, 0, 'f', 6).arg(extra.real() / want - 1, 0, 'e', 2);
        QVERIFY2(std::abs(extra.real() / want - 1) < 1e-3,
                 qPrintable(QStringLiteral("R %1 Ohm, of h/(sigma A) %2").arg(extra.real()).arg(want)));
    }

    // A via between two metals in a line that climbs from M1 to M2, and an
    // internal port from M1 to M2 joining the same lines, shorted - the
    // port's path from M1 to M2 has a field, as the via has (G9 of the phase
    // E check, addPortPaths()). Over the via's own square, the cell under
    // its point, the path is the via, and the two-port's series inductance
    // at a low frequency (-1/Y12) reads the same either way; over a square
    // 20 µm across, a narrower path, the via less it is the two's partial
    // inductances and their images' in closed form, through 100 µm of 4 on
    // 100 µm of 9.8 as in vacuum. The two-port is reciprocal and passive -
    // in vacuum too, where a port's path without a field had S give back
    // 2e-5 of a wave - and joined: the line's wave passes.
    // A via as tall as it is wide or taller carries charge on its walls in
    // the full wave too, the quasi-static solve's panels tied to the cells
    // its via joins (Context::nw, Kernels::walls): a cube over a ground read
    // 7.64 fF at 10 MHz with its via a wire between two sheets, where the
    // quasi-static solve reads 9.387. The two solves alike for two posts,
    // compressed as dense, through a layer ended over everything as drawn
    // everywhere, lossy, cut by a plane of symmetry, four times as tall as
    // wide, unlike on one layer, and beside a pillar to the ground.
    // The walls' tie has room for so many panels a frequency: the vias'
    // walls take it first, the walls facing across a narrow gap what they
    // leave. Given it first, the facing walls of a comb beside 44 posts to
    // the ground took 1496 of 1545 cells and the posts' walls were left
    // out, a post without its walls 0.844 of its capacitance; beside 40 they
    // kept 160 panels of 1280. Here a post, its 144 panels, beside two
    // strips of 2 µm metal 2 µm apart, their 96, in a room of 192: the post
    // keeps all 144, and the strips' walls are cut to the 48 left.
    void theViasWallsTakeTheTiesRoomFirst()
    {
        const double a = 100e-6;
        rf::Stack st = twoMetals();
        for (rf::Layer& layer : st.layers) {
            if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) layer.thickness = a;
            layer.epsr = 1;
            layer.tand = 0;
            if (layer.name == QLatin1String("M2")) {
                layer.thickness = 2e-6;
                layer.twoSheets = true;
            }
        }
        st = withVia(st, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
        const QString m2 = QStringLiteral("M2");
        const QList<rf::Conductor> c = {strip(0, 0, 100, 100), on(m2, 0, 0, 100, 100), on(QStringLiteral("V1"), 0, 0, 100, 100),
                                        on(m2, 150, 0, 200, 20), on(m2, 150, 22, 200, 20)};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        how.gaps = true;
        const rf::Mesh mesh = rf::meshOf(c, how, st, 1e9);
        const QList<rf::FullWavePort> port = {internalPort(QPointF(50, 50), QStringLiteral("M1"))};
        // (Room enough, 144 and 96; 192 for both.)
        rf::FullWaveControl control;
        control.mostWallPanels = 192;
        const rf::FullWave w = rf::fullWaveOf(mesh, c, st, port, {1e7}, 1e-6, &control);
        QVERIFY2(w.ok(), qPrintable(why(w)));
        QVERIFY2(says(w.lines, "1 via(s) of V1 are as tall as they are wide or taller: their walls carry charge, 144 panels in all"),
                 qPrintable(w.lines.join(" | ")));
        QVERIFY2(says(w.lines, "The walls facing across the narrow gaps hold their charge on cells of their own, 48 in all"),
                 qPrintable(w.lines.join(" | ")));
        // Saying that the vias' walls took the rest of the room.
        QVERIFY2(says(w.lines, "to come within the 48 this solve has room for (the room given them, less the vias' walls' 144 panel(s))"),
                 qPrintable(w.lines.join(" | ")));
        // In a room of 144, none left them.
        control.mostWallPanels = 144;
        const rf::FullWave none = rf::fullWaveOf(mesh, c, st, port, {1e7}, 1e-6, &control);
        QVERIFY2(none.ok(), qPrintable(why(none)));
        QVERIFY2(says(none.lines, "more than the 0 this solve has room for (the room given them, less the vias' walls' 144 panel(s))"),
                 qPrintable(none.lines.join(" | ")));
    }

    // The tie's room a frequency grows with the machine's memory: a 16th of
    // it, 512 MB to 8 GB - where 512 MB alone left the facing walls of a
    // capacitor of 55,680 cells 191 panels, the rest spread on their faces,
    // its series C 3.8 % under a 3D solve's.
    void theWallsTieGrowsWithTheMemory()
    {
        const double memory = rf::physicalMemory(), budget = rf::wallBudget();
        QVERIFY2(budget >= 512e6 && budget <= 8e9, qPrintable(QString::number(budget)));
        if (memory >= 16 * 512e6 && memory <= 16 * 8e9)
            QVERIFY2(std::abs(budget - memory / 16) < 1, qPrintable(QStringLiteral("%1 of %2").arg(budget).arg(memory)));
        if (memory >= 32e9) QVERIFY2(budget >= 2e9, qPrintable(QString::number(budget)));
    }

    // The facing walls are given the room the vias' walls' panels tied
    // leave: a coplanar line's fences of 14 vias to the ground have 224
    // panels, 64 of them on no run of their via and left out, beside two
    // strips of 3 um metal 3 um apart, whose walls want 56. In a room of
    // 260 the vias keep their 224 and the facing walls their 56, within the
    // 100 the 160 tied leave - counted from all 224, 36, they were cut.
    void theFacingWallsGetTheRoomTheViasTiedLeave()
    {
        rf::Stack st = withVia(grounded(9.8, 200e-6), QStringLiteral("V1"), QStringLiteral("ground"), QStringLiteral("M1"));
        for (rf::Layer& l : st.layers)
            if (l.kind == rf::Layer::Metal) {
                l.thickness = 3e-6;
                l.twoSheets = true;
            }
        const QString m1 = QStringLiteral("M1");
        QList<rf::Conductor> c = {on(m1, 0, -50, 1000, 100), on(m1, 0, 100, 1000, 250), on(m1, 0, -350, 1000, 250)};
        for (double x = 25; x < 1000; x += 150)
            for (const double y : {200.0, -250.0}) c << on(QStringLiteral("V1"), x, y, 50, 50);
        c << on(m1, 0, 500, 300, 20) << on(m1, 0, 523, 300, 20);
        const rf::Mesh mesh = meshed(c, 3, 1e-3);
        QList<rf::FullWavePort> ports = {edgePort(QPointF(0, 0), m1, QPointF(-1, 0)), edgePort(QPointF(1000, 0), m1, QPointF(1, 0))};
        for (rf::FullWavePort& p : ports) p.coplanar = true;
        rf::FullWaveControl control;
        control.mostWallPanels = 260;
        const rf::FullWave w = rf::fullWaveOf(mesh, c, st, ports, {10e9}, 1e-6, &control);
        QVERIFY2(w.ok(), qPrintable(why(w)));
        QVERIFY2(says(w.lines, "their walls carry charge, 224 panels in all") && says(w.lines, "64 panel(s) of the vias' walls are on no run"),
                 qPrintable(w.lines.join(" | ")));
        QVERIFY2(says(w.lines, "The walls facing across the narrow gaps hold their charge on cells of their own, 56 in all (M1 2 up)."),
                 qPrintable(w.lines.join(" | ")));
        QVERIFY2(!says(w.lines, "Fewer slices up"), qPrintable(w.lines.join(" | ")));
    }

    // The compressed solve's near field takes the vias' walls' correction
    // between every two cells they are tied to, near or not: it couples
    // them through the walls' panels, and the near pairs' alone left a farm
    // of 144 vias some 15 iterations more. Two posts far apart: their ends'
    // cells are held together in the near field only through it.
    void theViasWallsAreTiedInTheNearFieldBetweenEveryTwoCells()
    {
        const double a = 100e-6;
        rf::Stack st = twoMetals();
        for (rf::Layer& layer : st.layers) {
            if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) layer.thickness = a;
            layer.epsr = 1;
            layer.tand = 0;
        }
        st = withVia(st, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
        QList<rf::Conductor> c;
        for (const double x : {0.0, 1000.0})
            c << strip(x, 0, 100, 100) << on(QStringLiteral("M2"), x, 0, 100, 100) << on(QStringLiteral("V1"), x, 0, 100, 100);
        rf::MeshSettings how;
        how.cellsAcross = 4;
        const rf::Mesh mesh = rf::meshOf(c, how, st, 1e9);
        const QList<rf::FullWavePort> ports = {internalPort(QPointF(50, 50), QStringLiteral("M1")), internalPort(QPointF(1050, 50), QStringLiteral("M1"))};
        const auto solve = [&](bool walls) {
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.viaWalls = walls;
            return rf::fullWaveOf(mesh, c, st, ports, {1e7}, 1e-6, &control);
        };
        const rf::FullWave with = solve(true), without = solve(false);
        QVERIFY2(with.ok() && with.compressed && without.ok() && without.compressed, qPrintable(why(with) + why(without)));
        QVERIFY2(says(with.lines, "their walls carry charge"), qPrintable(with.lines.join(" | ")));
        qInfo("The near field's P: %.0f terms with the vias' walls, %.0f without", with.nearTerms, without.nearTerms);
        QVERIFY2(with.nearTerms > without.nearTerms, qPrintable(QStringLiteral("%1 and %2").arg(with.nearTerms).arg(without.nearTerms)));
    }

    void aViaAsTallAsItIsWideCarriesChargeOnItsWallsFullWave()
    {
        const double a = 100e-6, f = 1e7, omega = 2 * M_PI * f;
        const auto stackOf = [&](double ild, double tand, double sub) {
            rf::Stack s = twoMetals();
            for (rf::Layer& layer : s.layers) {
                if (layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate) layer.thickness = a;
                layer.epsr = layer.kind == rf::Layer::Dielectric ? ild : sub;
                layer.tand = layer.kind == rf::Layer::Dielectric || layer.kind == rf::Layer::Substrate ? tand : 0;
            }
            return withVia(s, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
        };
        const auto post = [](double x, double w = 100) {
            return QList<rf::Conductor>{strip(x, 0, w, w), on(QStringLiteral("M2"), x, 0, w, w), on(QStringLiteral("V1"), x, 0, w, w)};
        };
        const auto cOf = [&](const rf::FullWave& fw, int i, int j, int kept) { return keptAdmittance(fw, 0, kept)(i, j).imag() / omega; };
        const auto gOf = [&](const rf::FullWave& fw, int i, int j) { return keptAdmittance(fw, 0, 2)(i, j).real() / omega; };
        const auto near = [](double x, double y, double tol) { return std::abs(x / y - 1) < tol; };
        const auto fF = [](double c) { return QString::number(c * 1e15, 'g', 6); };

        // The cube, in air: with its walls the quasi-static solve's C; without,
        // the wire's - and at 10 GHz the same, giving back nothing.
        const QList<rf::Conductor> cube = post(0);
        const rf::Mesh mesh = evenly(cube, 8, 12.5e-6, 1);
        const QList<rf::FullWavePort> port = {internalPort(QPointF(50, 50), QStringLiteral("M1"))};
        rf::FullWaveControl none;
        none.viaWalls = false;
        const rf::FullWave with = rf::fullWaveOf(mesh, cube, stackOf(1, 0, 1), port, {f, 10e9});
        const rf::FullWave without = rf::fullWaveOf(mesh, cube, stackOf(1, 0, 1), port, {f}, 1e-6, &none);
        const rf::Extraction e = rf::extract(mesh, cube, stackOf(1, 0, 1));
        QVERIFY2(with.ok() && without.ok() && e.ok(), qPrintable(why(with) + why(without) + e.problems.join(" | ")));
        QVERIFY2(says(with.lines, "1 via(s) of V1 are as tall as they are wide or taller: their walls carry charge, 256 panels in all"),
                 qPrintable(with.lines.join(" | ")));
        const double cw = cOf(with, 0, 0, 1), co = cOf(without, 0, 0, 1), cq = e.maxwell.at(0).at(0);
        const double c10 = (1.0 / with.z.at(1).at(0).at(0)).imag() / (2 * M_PI * 10e9);
        QVERIFY2(near(cw, cq, 2e-3) && co < 0.85 * cq && near(c10, cw, 1e-2) && with.gain <= 1e-12,
                 qPrintable(QStringLiteral("C %1 fF with its walls, %2 without, %3 quasi-static; %4 at 10 GHz, gain %5")
                                .arg(fF(cw), fF(co), fF(cq), fF(c10)).arg(with.gain)));

        // Its via drawn as two, 40 and 60 µm tall, stacked through a pad of
        // their own size - a pillar under its cap -: each squat, the column
        // the cube, its C the cube's.
        {
            rf::Stack split = twoMetals();
            for (rf::Layer& layer : split.layers) {
                layer.epsr = 1;
                if (layer.kind == rf::Layer::Substrate) layer.thickness = a;
                if (layer.kind == rf::Layer::Dielectric) layer.thickness = 0.6 * a;
            }
            rf::Layer gap = split.layers.at(3), pad = split.layers.at(2);
            gap.name = QStringLiteral("ILD1");
            gap.tag = QStringLiteral("ild1");
            gap.thickness = 0.4 * a;
            pad.name = QStringLiteral("MP");
            pad.tag = QStringLiteral("mp");
            split.layers.insert(3, pad);
            split.layers.insert(3, gap);
            split = withVia(withVia(split, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("MP")), QStringLiteral("V2"),
                            QStringLiteral("MP"), QStringLiteral("M2"));
            const QList<rf::Conductor> pillar = {strip(0, 0, 100, 100), on(QStringLiteral("MP"), 0, 0, 100, 100), on(QStringLiteral("M2"), 0, 0, 100, 100),
                                                 on(QStringLiteral("V1"), 0, 0, 100, 100), on(QStringLiteral("V2"), 0, 0, 100, 100)};
            const rf::FullWave twice = rf::fullWaveOf(evenly(pillar, 8, 12.5e-6, 1), pillar, split, port, {f});
            QVERIFY2(twice.ok(), qPrintable(why(twice)));
            QVERIFY2(says(twice.lines, "2 of them are stacked on each other through pads no larger than themselves"),
                     qPrintable(twice.lines.join(" | ")));
            QVERIFY2(near(cOf(twice, 0, 0, 1), cw, 5e-3), qPrintable(QStringLiteral("C %1 fF stacked, %2 whole").arg(fF(cOf(twice, 0, 0, 1)), fF(cw))));
        }

        // Two posts through eps_r 4: the quasi-static solve's C11 and C12,
        // dense and compressed; and the layer ended over everything, as it
        // drawn everywhere.
        const QList<rf::Conductor> two = post(0) + post(200);
        const rf::Mesh mesh2 = evenly(two, 8, 12.5e-6, 1);
        const QList<rf::FullWavePort> ports = {internalPort(QPointF(50, 50), QStringLiteral("M1")),
                                               internalPort(QPointF(250, 50), QStringLiteral("M1"))};
        rf::FullWaveControl squeezed;
        squeezed.matrix = rf::FullWaveControl::Matrix::Compressed;
        rf::FullWaveControl ends;
        rf::Extent over;
        over.layer = QStringLiteral("ILD");
        over.shapes = {QPolygonF(QRectF(-2000, -2000, 4300, 4100))};
        over.beyond = 1;
        ends.extents << over;
        const rf::FullWave dense = rf::fullWaveOf(mesh2, two, stackOf(4, 0, 1), ports, {f});
        const rf::FullWave compressed = rf::fullWaveOf(mesh2, two, stackOf(4, 0, 1), ports, {f}, 1e-6, &squeezed);
        const rf::FullWave ended = rf::fullWaveOf(mesh2, two, stackOf(4, 0, 1), ports, {f}, 1e-6, &ends);
        const rf::Extraction e2 = rf::extract(mesh2, two, stackOf(4, 0, 1));
        QVERIFY2(dense.ok() && compressed.ok() && ended.ok() && e2.ok(), qPrintable(why(dense) + why(compressed) + why(ended)));
        QVERIFY2(says(compressed.lines, "held compressed"), qPrintable(compressed.lines.join(" | ")));
        for (const auto& [i, j] : {std::pair(0, 0), std::pair(0, 1)}) {
            const double d = cOf(dense, i, j, 2), q = e2.maxwell.at(i).at(j), z = cOf(compressed, i, j, 2), x = cOf(ended, i, j, 2);
            QVERIFY2(near(d, q, 2e-3) && near(z, d, 1e-4) && near(x, d, 1e-2),
                     qPrintable(QStringLiteral("C%1%2 %3 fF dense, %4 quasi-static, %5 compressed, %6 ended over everything")
                                    .arg(i + 1).arg(j + 1).arg(fF(d), fF(q), fF(z), fF(x))));
        }

        // Lossy alike throughout: G = tan delta eps dC/deps, the walls' tie of
        // the frequency's permittivity. And the layer lossy, ended over
        // everything: its walls' panels buried in it, their share of their
        // charge complex - of the static share it read next to no loss.
        const auto alike = [&](double scale, double tand) { return rf::fullWaveOf(mesh2, two, stackOf(4 * scale, tand, 4 * scale), ports, {f}); };
        const rf::FullWave l0 = alike(1, 0.01), c0 = alike(1, 0), c1 = alike(1.001, 0);
        const rf::FullWave endedLossy = rf::fullWaveOf(mesh2, two, stackOf(4, 0.01, 1), ports, {f}, 1e-6, &ends);
        const rf::FullWave drawnLossy = rf::fullWaveOf(mesh2, two, stackOf(4, 0.01, 1), ports, {f});
        QVERIFY2(l0.ok() && c0.ok() && c1.ok() && endedLossy.ok() && drawnLossy.ok(), qPrintable(why(l0) + why(endedLossy)));
        for (const auto& [i, j] : {std::pair(0, 0), std::pair(0, 1)}) {
            const double expect = 0.01 * (cOf(c1, i, j, 2) - cOf(c0, i, j, 2)) / 0.001;
            QVERIFY2(near(gOf(l0, i, j), expect, 1e-3), qPrintable(QStringLiteral("G%1%2 %3 fF/rad, tan delta eps dC/deps %4")
                                                                         .arg(i + 1).arg(j + 1).arg(fF(gOf(l0, i, j)), fF(expect))));
        }
        QVERIFY2(near(gOf(endedLossy, 0, 0), gOf(drawnLossy, 0, 0), 2e-2),
                 qPrintable(QStringLiteral("G11 %1 fF/rad ended over everything, %2 drawn everywhere")
                                .arg(fF(gOf(endedLossy, 0, 0)), fF(gOf(drawnLossy, 0, 0)))));

        // A magnetic plane of symmetry through the cube's via: its walls cut
        // at the plane, the half the whole's even mode.
        const QList<rf::FullWavePort> pair = {internalPort(QPointF(25, 50), QStringLiteral("M1")), internalPort(QPointF(75, 50), QStringLiteral("M1"))};
        const rf::FullWave both = rf::fullWaveOf(mesh, cube, stackOf(4, 0, 1), pair, {f});
        QList<rf::Conductor> half;
        for (rf::Conductor c : cube) {
            c.outline = QPolygonF(QRectF(50, 0, 50, 100));
            half << c;
        }
        rf::FullWaveControl mirror;
        mirror.symmetry.axis = 1;
        mirror.symmetry.at = 50e-6;
        const rf::FullWave halved = rf::fullWaveOf(evenly(half, 4, 12.5e-6, 1), half, stackOf(4, 0, 1), {pair.at(1)}, {f}, 1e-6, &mirror);
        QVERIFY2(both.ok() && halved.ok(), qPrintable(why(both) + why(halved)));
        QVERIFY2(says(halved.lines, "their walls carry charge, 128 panels in all"), qPrintable(halved.lines.join(" | ")));
        const Complex even = both.z.at(0).at(1).at(1) + both.z.at(0).at(1).at(0), own = halved.z.at(0).at(0).at(0);
        QVERIFY2(std::abs(own / even - 1.0) < 1e-5, qPrintable(QStringLiteral("Z %1 Ohm the half, %2 the whole's even mode").arg(own.imag()).arg(even.imag())));

        // A post four times as tall as wide: 16 slices up it in the
        // quasi-static solve, eight here.
        rf::Stack tall = stackOf(1, 0, 1);
        for (rf::Layer& layer : tall.layers)
            if (layer.kind == rf::Layer::Dielectric) layer.thickness = 2 * a;
        const QList<rf::Conductor> pole = post(0, 50);
        const rf::Mesh pm = evenly(pole, 4, 12.5e-6, 1);
        const rf::FullWave poled = rf::fullWaveOf(pm, pole, tall, {internalPort(QPointF(25, 25), QStringLiteral("M1"))}, {f});
        const rf::Extraction ep = rf::extract(pm, pole, tall);
        QVERIFY2(poled.ok() && ep.ok(), qPrintable(why(poled)));
        QVERIFY2(near(cOf(poled, 0, 0, 1), ep.maxwell.at(0).at(0), 5e-3),
                 qPrintable(QStringLiteral("C %1 fF, quasi-static %2").arg(fF(cOf(poled, 0, 0, 1)), fF(ep.maxwell.at(0).at(0)))));

        // Two vias of one layer, unlike - four slices up the one, eight up the
        // other, as the mesh beside each has them -: eight up each, their
        // panels at the same heights, ten in all with the metals' - of the
        // walls' tie alone, made once; at the frequency the metals' three.
        const QList<rf::Conductor> unlike = post(0, 50) + post(200);
        const rf::Mesh um = evenly(unlike, 4, 25e-6, 1);
        const QList<rf::FullWavePort> up = {internalPort(QPointF(25, 25), QStringLiteral("M1")), internalPort(QPointF(250, 50), QStringLiteral("M1"))};
        const rf::FullWave twin = rf::fullWaveOf(um, unlike, stackOf(1, 0, 1), up, {f});
        const rf::Extraction eu = rf::extract(um, unlike, stackOf(1, 0, 1));
        QVERIFY2(twin.ok() && eu.ok(), qPrintable(why(twin)));
        QVERIFY2(says(twin.lines, "The Green's functions of 3 pair(s) of heights")
                     && says(twin.lines, "The vias' walls' tie: the near field's Green's functions of 55 pair(s) of heights, the panels' "
                                         "with the metals', made once"),
                 qPrintable(twin.lines.join(" | ")));
        for (const auto& [i, j] : {std::pair(0, 0), std::pair(1, 1), std::pair(0, 1)})
            QVERIFY2(near(cOf(twin, i, j, 2), eu.maxwell.at(i).at(j), 1e-2),
                     qPrintable(QStringLiteral("C%1%2 %3 fF, quasi-static %4").arg(i + 1).arg(j + 1).arg(fF(cOf(twin, i, j, 2)), fF(eu.maxwell.at(i).at(j)))));

        // Beside a pillar to the ground: the pillar's walls tied to the ground
        // below, its pad above.
        const rf::Stack grounded = withVia(stackOf(4, 0, 1), QStringLiteral("V0"), QStringLiteral("GND"), QStringLiteral("M1"));
        const QList<rf::Conductor> beside = post(0) + QList<rf::Conductor>{strip(200, 0, 100, 100), on(QStringLiteral("V0"), 200, 0, 100, 100)};
        const rf::Mesh bm = evenly(beside, 8, 12.5e-6, 1);
        const rf::FullWave pillar = rf::fullWaveOf(bm, beside, grounded, {ports.at(0)}, {f});
        const rf::Extraction eb = rf::extract(bm, beside, grounded);
        QVERIFY2(pillar.ok() && eb.ok(), qPrintable(why(pillar) + eb.problems.join(" | ")));
        QVERIFY2(says(pillar.lines, "2 via(s) of V1, V0 are as tall as they are wide or taller") || says(pillar.lines, "2 via(s) of V0, V1"),
                 qPrintable(pillar.lines.join(" | ")));
        QVERIFY2(near(cOf(pillar, 0, 0, 1), eb.maxwell.at(0).at(0), 5e-3),
                 qPrintable(QStringLiteral("C %1 fF, quasi-static %2").arg(fF(cOf(pillar, 0, 0, 1)), fF(eb.maxwell.at(0).at(0)))));
    }

    void aViaBetweenTwoMetalsJoinsThem()
    {
        // (Sanitized, five solves where there are eleven: the line at its low
        //  frequency alone, the joint over the via's own square in vacuum
        //  alone and never driven the other way round, and the thick metal
        //  not at all. Each frequency here builds the horizontal kernels of
        //  two heights and the vertical ones of three spans - the via's and
        //  the two ports' paths' - some 38 s under the sanitizers, and the
        //  eleven ran past QtTest's 300.)
        const bool slow = slowBuild();
        const double h1 = 100e-6, h2 = 100e-6, w = 50, f = 1e8, omega = 2 * M_PI * f;
        // (A square's: Rosa's mean distance 0.2235 (a + b), from height lo.)
        const auto closed = [h2](double side, double lo) {
            const double g = 0.2235 * 2 * side * 1e-6;
            return kMu0 / (4 * M_PI) * (linePair(lo, lo + h2, lo, lo + h2, g) + linePair(lo, lo + h2, -lo - h2, -lo, g));
        };
        const auto joints = [w](const QList<rf::FullWavePort>& ends, double side, bool down = false) {
            rf::FullWavePort joint = internalPort(QPointF(1000 - w / 2, w / 2), QStringLiteral("M2"), QStringLiteral("M1"));
            if (down) std::swap(joint.metal, joint.from);
            if (side > 0) joint.size = QSizeF(side, side);
            return QList<rf::FullWavePort>{ends.at(0), ends.at(1), joint};
        };
        QList<double> narrower;
        for (const bool vacuum : {true, false}) {
            rf::Stack two = twoMetals();
            for (rf::Layer& layer : two.layers)
                if (layer.kind == rf::Layer::Dielectric) layer.thickness = h2;
            if (vacuum)
                for (rf::Layer& layer : two.layers) layer.epsr = 1;
            two = withVia(two, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
            const QList<rf::Conductor> lines = {strip(0, 0, 1000, w), on(QStringLiteral("M2"), 1000 - w, 0, 1000, w)};
            const QList<rf::Conductor> climbing = lines + QList<rf::Conductor>{on(QStringLiteral("V1"), 1000 - w, 0, w, w)};
            const QList<rf::FullWavePort> ends = {edgePort(QPointF(0, w / 2), QStringLiteral("M1")),
                                                  edgePort(QPointF(2000 - w, w / 2), QStringLiteral("M2"))};
            const QList<double> fs = slow ? QList<double>{f} : QList<double>{f, 5e9, 20e9};
            const rf::FullWave a = rf::fullWaveOf(evenly(climbing, 1, 400e-6, 1), climbing, two, ends, fs);
            const rf::FullWave d = rf::fullWaveOf(evenly(lines, 1, 400e-6, 1), lines, two, joints(ends, 20), {f});
            QVERIFY2(a.ok() && d.ok(), qPrintable(why(a) + why(d)));
            QVERIFY2(says(a.lines, "1 of the runs are vias, 0 of them to the ground"), qPrintable(a.lines.join(" | ")));
            const Eigen::MatrixXcd ya = keptAdmittance(a, 0, 2), yd = keptAdmittance(d, 0, 2);
            narrower << (-1.0 / ya(0, 1) + 1.0 / yd(0, 1)).imag() / omega;
            QString asVia = QStringLiteral("not solved");
            if (!slow || vacuum) {
                const rf::FullWave b = rf::fullWaveOf(evenly(lines, 1, 400e-6, 1), lines, two, joints(ends, 0), {f});
                QVERIFY2(b.ok(), qPrintable(why(b)));
                const double off = (-1.0 / ya(0, 1) + 1.0 / keptAdmittance(b, 0, 2)(0, 1)).imag() / omega;
                QVERIFY2(std::abs(off) < 1e-4 * closed(w, h1),
                         qPrintable(QStringLiteral("%1 nH off the via's %2").arg(off * 1e9).arg(closed(w, h1) * 1e9)));
                asVia = QStringLiteral("%1 nH").arg(off * 1e9, 0, 'e', 2);
            }
            if (!slow) {
                // (Driven the other way round, to M1 from M2, its path's
                //  current comes down: the same short.)
                const rf::FullWave e = rf::fullWaveOf(evenly(lines, 1, 400e-6, 1), lines, two, joints(ends, 20, true), {f});
                QVERIFY2(e.ok(), qPrintable(why(e)));
                const Complex one = 1.0 / yd(0, 1), other = 1.0 / keptAdmittance(e, 0, 2)(0, 1);
                QVERIFY2(std::abs(one - other) < 1e-9 * std::abs(one),
                         qPrintable(QStringLiteral("%1 Ohm one way round, %2 the other").arg(std::abs(one)).arg(std::abs(other))));
            }
            QVERIFY2(a.asymmetry < 1e-10 && a.gain <= 1e-12, qPrintable(QStringLiteral("asymmetry %1, gain %2").arg(a.asymmetry).arg(a.gain)));
            QVERIFY2(std::abs(a.s.at(0).at(1).at(0)) > 0.9,
                     qPrintable(QStringLiteral("|S21| %1 at 100 MHz").arg(std::abs(a.s.at(0).at(1).at(0)))));
            QString passes;
            for (int k = 0; k < fs.size(); ++k)
                passes += QStringLiteral(" %1 at %2 GHz").arg(std::abs(a.s.at(k).at(1).at(0)), 0, 'f', 4).arg(fs.at(k) / 1e9);
            qWarning().noquote() << QStringLiteral("%1: the via less the port's path over its square %2; over 20 µm %3 nH, of the "
                                                   "two closed forms %4; |S21|%5")
                                        .arg(vacuum ? QStringLiteral("vacuum") : QStringLiteral("9.8 and 4"))
                                        .arg(asVia).arg(narrower.last() * 1e9, 0, 'f', 6)
                                        .arg((closed(w, h1) - closed(20, h1)) * 1e9, 0, 'f', 6).arg(passes);
        }
        QVERIFY2(std::abs(narrower.at(0) / (closed(w, h1) - closed(20, h1)) - 1) < 2e-3, "in vacuum, the closed forms");
        QVERIFY2(std::abs(narrower.at(1) / narrower.at(0) - 1) < 5e-3, "the dielectrics change nothing");

        if (!slow) {   // M1 2 µm thick and solved as its two faces (its "Solved as"):
            // the via leaves its top face, so it is 2 µm shorter than it
            // would be from its bottom, and an internal port between the two
            // metals stands on that top face too - its path the via over the
            // via's square, and over 20 µm the closed forms from there, in
            // vacuum.
            const double t = 2e-6;
            rf::Stack two = twoMetals();
            for (rf::Layer& layer : two.layers) {
                if (layer.kind == rf::Layer::Dielectric) layer.thickness = h2;
                layer.epsr = 1;
                if (layer.name == QLatin1String("M1")) {
                    layer.thickness = t;
                    layer.twoSheets = true;
                }
            }
            two = withVia(two, QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2"));
            const QList<rf::Conductor> lines = {strip(0, 0, 1000, w), on(QStringLiteral("M2"), 1000 - w, 0, 1000, w)};
            const QList<rf::Conductor> climbing = lines + QList<rf::Conductor>{on(QStringLiteral("V1"), 1000 - w, 0, w, w)};
            const QList<rf::FullWavePort> ends = {edgePort(QPointF(0, w / 2), QStringLiteral("M1")),
                                                  edgePort(QPointF(2000 - w, w / 2), QStringLiteral("M2"))};
            const rf::FullWave a = rf::fullWaveOf(evenly(climbing, 1, 400e-6, 1), climbing, two, ends, {f});
            const rf::FullWave b = rf::fullWaveOf(evenly(lines, 1, 400e-6, 1), lines, two, joints(ends, 0), {f});
            const rf::FullWave d = rf::fullWaveOf(evenly(lines, 1, 400e-6, 1), lines, two, joints(ends, 20), {f});
            QVERIFY2(a.ok() && b.ok() && d.ok(), qPrintable(why(a) + why(b) + why(d)));
            QVERIFY2(says(a.lines, "1 of the runs are vias, 0 of them to the ground"), qPrintable(a.lines.join(" | ")));
            // (The port's current goes up from that face: a wide metal's two
            //  faces meet only round its edges, as a thick one's do once its
            //  skin is thin.)
            QVERIFY2(says(b.portsSaid, "the cell under it on M1's top face"), qPrintable(b.portsSaid.join(" | ")));
            // The via's cells, on the mesh as given, are its run.
            QVERIFY(!a.viaCells.isEmpty());
            for (auto it = a.viaCells.cbegin(); it != a.viaCells.cend(); ++it)
                QVERIFY2(it.value() >= 0 && it.value() < a.geometry.size() && a.geometry.at(it.value()).z0 != a.geometry.at(it.value()).z1,
                         qPrintable(QStringLiteral("cell %1, run %2").arg(it.key()).arg(it.value())));
            const Eigen::MatrixXcd ya = keptAdmittance(a, 0, 2), yb = keptAdmittance(b, 0, 2), yd = keptAdmittance(d, 0, 2);
            const double asVia = (-1.0 / ya(0, 1) + 1.0 / yb(0, 1)).imag() / omega;
            const double less = (-1.0 / ya(0, 1) + 1.0 / yd(0, 1)).imag() / omega;
            const double top = h1 + t, fromTop = closed(w, top) - closed(20, top);
            qWarning("from M1's top face: the via less the port's path over its square %.2e nH; over 20 µm %.6f nH, of the "
                     "closed forms from there %.6f (%.2e)",
                     asVia * 1e9, less * 1e9, fromTop * 1e9, less / fromTop - 1);
            QVERIFY2(std::abs(asVia) < 1e-4 * closed(w, top), qPrintable(QStringLiteral("%1 nH").arg(asVia * 1e9)));
            QVERIFY2(std::abs(less / fromTop - 1) < 2e-2, qPrintable(QStringLiteral("%1 nH, %2").arg(less * 1e9).arg(fromTop * 1e9)));
            QVERIFY2(a.asymmetry < 1e-10, qPrintable(QStringLiteral("asymmetry %1").arg(a.asymmetry)));
        }
    }

    // A grounded coplanar line driven by edge ports that return through the
    // conductors either side of it on the line of its edge, as a ground-
    // signal-ground probe's do, or through the ground plane: 100 µm on 200
    // µm of 9.8, 50 µm slots, 250 µm grounds with a fence of vias down each.
    // A millimetre of it once lost a
    // third of the power at 60 GHz through the ground and less as the line
    // was longer - at the ends - which was the ports' own paths up from the
    // ground, without a field then (G9 of the phase E check, addPortPaths()):
    // with theirs the two returns lose alike, under a percent.
    void aCoplanarPortReturnsThroughItsGrounds()
    {
        const rf::Stack stack = withVia(grounded(9.8, 200e-6), QStringLiteral("V1"), QStringLiteral("ground"), QStringLiteral("M1"));
        const double l = 1000;
        const QString m1 = QStringLiteral("M1");
        QList<rf::Conductor> cpw = {on(m1, 0, -50, l, 100), on(m1, 0, 100, l, 250), on(m1, 0, -350, l, 250)};
        for (double x = 25; x < l; x += 150)
            for (const double y : {200.0, -250.0}) cpw << on(QStringLiteral("V1"), x, y, 50, 50);
        const rf::Mesh mesh = meshed(cpw, 3, 1e-3);
        const QList<double> fs = {60e9};
        const QList<rf::FullWavePort> ground = {edgePort(QPointF(0, 0), m1, QPointF(-1, 0)), edgePort(QPointF(l, 0), m1, QPointF(1, 0))};
        QList<rf::FullWavePort> beside = ground;
        for (rf::FullWavePort& p : beside) p.coplanar = true;
        const rf::FullWave viaGround = rf::fullWaveOf(mesh, cpw, stack, ground, fs);
        const rf::FullWave viaBeside = rf::fullWaveOf(mesh, cpw, stack, beside, fs);
        QVERIFY2(viaGround.ok(), qPrintable(why(viaGround)));
        QVERIFY2(viaBeside.ok(), qPrintable(why(viaBeside)));
        QVERIFY2(says(viaBeside.portsSaid, "against the conductors beside it") && says(viaBeside.portsSaid, "either side"),
                 qPrintable(viaBeside.portsSaid.join(" | ")));
        QVERIFY2(says(viaBeside.lines, "a coplanar port's through the conductors beside it"), qPrintable(viaBeside.lines.join(" | ")));
        QVERIFY2(viaBeside.asymmetry < 1e-9 && viaBeside.gain <= 1e-6,
                 qPrintable(QStringLiteral("%1 %2").arg(viaBeside.asymmetry).arg(viaBeside.gain)));
        const auto lost = [](const rf::FullWave& w) {
            const Complex s11 = w.s.at(0).at(0).at(0), s21 = w.s.at(0).at(1).at(0);
            return 1 - std::norm(s11) - std::norm(s21);
        };
        qWarning().noquote() << QStringLiteral("1 mm at 60 GHz loses %1 of the power returned through the ground, %2 "
                                               "through the conductors beside it")
                                    .arg(lost(viaGround), 0, 'f', 4).arg(lost(viaBeside), 0, 'f', 4);
        QVERIFY2(lost(viaBeside) < 0.02 && lost(viaGround) < 0.02 && lost(viaGround) > 0,
                 qPrintable(QStringLiteral("%1 through the ground, %2 beside").arg(lost(viaGround)).arg(lost(viaBeside))));
        // An ampere into P1 at 10 GHz goes along the signal from its face,
        // and comes back alike along each ground: the grounds tied, and the
        // solve sharing the current out between them. (Not all of it by the
        // runs out of the faces' cells: some charges them, and on a ground
        // some goes down the fence's first via, which stands on its face.)
        const rf::FullWave low = rf::fullWaveOf(mesh, cpw, stack, beside, {10e9});
        QVERIFY2(low.ok(), qPrintable(why(low)));
        // (What leaves each face's own cells by the runs out of them, so
        //  that it holds whatever length the cells along the line have.)
        const auto onFace = [&mesh](int cell) { return cell >= 0 && std::abs(mesh.cells.at(cell).outline.boundingRect().left()) < 1e-6; };
        double signal = 0, upper = 0, lower = 0;
        for (int r = 0; r < low.geometry.size(); ++r) {
            const rf::Filament& f = low.geometry.at(r);
            const int a = low.ends.at(r).first, b = low.ends.at(r).second;
            if (f.z0 != f.z1 || onFace(a) == onFace(b)) continue;
            const double i = (onFace(a) ? 1 : -1) * low.currents.at(0).at(0).at(r).real();
            const double y = mesh.cells.at(onFace(a) ? a : b).centre.y();
            if (std::abs(y) < 50) signal += i;
            else if (y > 100 && y < 350) upper += i;
            else if (y < -100 && y > -350) lower += i;
        }
        QVERIFY2(signal > 0.8 && signal < 1.05 && upper < -0.2 && std::abs(upper - lower) < 1e-3 * std::abs(upper),
                 qPrintable(QStringLiteral("%1 %2 %3").arg(signal).arg(upper).arg(lower)));
        {   // Of 3 µm of metal solved as its two faces (its "Solved as"), the
            // port and the grounds beside it drive both faces, half each -
            // a face of a thick conductor is its whole wall - and the same
            // current comes back alike along each ground, folded into the
            // mesh's own runs.
            rf::Stack thick = stack;
            for (rf::Layer& l : thick.layers)
                if (l.kind == rf::Layer::Metal) {
                    l.thickness = 3e-6;
                    l.twoSheets = true;
                }
            const rf::FullWave faced = rf::fullWaveOf(mesh, cpw, thick, beside, {10e9});
            QVERIFY2(faced.ok(), qPrintable(why(faced)));
            QVERIFY2(says(faced.portsSaid, "half of it on M1's top face") && says(faced.portsSaid, "half on their top faces"),
                     qPrintable(faced.portsSaid.join(" | ")));
            // Its feed's fences found as the layout has them, its walls no
            // via of it: the strips of a calibration copy them.
            QVERIFY2(faced.feeds.at(0).unlike.isEmpty() && faced.feeds.at(0).vias.size() == low.feeds.at(0).vias.size()
                         && !faced.feeds.at(0).vias.isEmpty(),
                     qPrintable(QStringLiteral("%1 via(s), %2; as a sheet %3").arg(faced.feeds.at(0).vias.size())
                                    .arg(faced.feeds.at(0).unlike).arg(low.feeds.at(0).vias.size())));
            QVERIFY(!says(low.portsSaid, "top face"));
            QVERIFY2(faced.asymmetry < 1e-9 && faced.gain <= 1e-6, qPrintable(QStringLiteral("%1 %2").arg(faced.asymmetry).arg(faced.gain)));
            QCOMPARE(faced.geometry.size(), low.geometry.size());
            double s2 = 0, u2 = 0, l2 = 0;
            for (int r = 0; r < faced.geometry.size(); ++r) {
                const rf::Filament& f = faced.geometry.at(r);
                const int a = faced.ends.at(r).first, b = faced.ends.at(r).second;
                if (f.z0 != f.z1 || onFace(a) == onFace(b)) continue;
                const double i = (onFace(a) ? 1 : -1) * faced.currents.at(0).at(0).at(r).real();
                const double y = mesh.cells.at(onFace(a) ? a : b).centre.y();
                if (std::abs(y) < 50) s2 += i;
                else if (y > 100 && y < 350) u2 += i;
                else if (y < -100 && y > -350) l2 += i;
            }
            QVERIFY2(s2 > 0.8 && s2 < 1.05 && u2 < -0.2 && std::abs(u2 - l2) < 1e-3 * std::abs(u2),
                     qPrintable(QStringLiteral("%1 %2 %3").arg(s2).arg(u2).arg(l2)));
        }
        // A ground on one side only is a ground-signal probe's.
        const QList<rf::Conductor> gs = {cpw.at(0), cpw.at(1)};
        const rf::FullWave oneSide = rf::fullWaveOf(meshed(gs, 3, 1e-3), gs, grounded(9.8, 200e-6), beside, {10e9});
        QVERIFY2(oneSide.ok(), qPrintable(why(oneSide)));
        QVERIFY2(says(oneSide.portsSaid, "on one side"), qPrintable(oneSide.portsSaid.join(" | ")));
        // And none beside it is said, not solved as something else.
        const QList<rf::Conductor> alone = {cpw.at(0)};
        const rf::FullWave none = rf::fullWaveOf(meshed(alone, 3, 1e-3), alone, grounded(9.8, 200e-6), beside, {10e9});
        QVERIFY(!none.ok());
        QVERIFY2(why(none).contains(QStringLiteral("none either side")), qPrintable(why(none)));
    }

    // An internal port over a rectangle (the ports placed by hand, 1
    // November: a rectangle drawn on a metal): every cell of its metal the
    // rectangle overlaps driven together against the ground, by its share
    // of the area, as an edge port's face is shared out. Over a line's end,
    // the whole width and no deeper than its last cells, it drives what the
    // edge port there does; its path up from the ground is a column as deep
    // as the cells where the edge port's is a ribbon along the face (G9 of
    // the phase E check, addPortPaths()), and it is within a few thousandths
    // of that port at 20 GHz - nearer than the one cell under a point. A
    // sliver 2 µm deep along the face, its path all but the ribbon, is four
    // times the nearer: the edge port's path is as wide as its face and no
    // deeper, whatever length its cells have along the line. (With no field
    // on either path the rectangle was the edge port to the last digit.) A
    // rectangle over no cell of its metal is said.
    void anInternalPortOverARectangleDrivesItsCells()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> line = {strip(0, 0, 2000, 100)};
        const rf::Mesh mesh = meshed(line, 3, 100e-6);
        const QList<double> fs = {20e9};
        const rf::FullWave edges = rf::fullWaveOf(mesh, line, stack, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, fs);
        rf::FullWavePort near = internalPort(QPointF(25, 50), QStringLiteral("M1")), far = internalPort(QPointF(1975, 50), QStringLiteral("M1"));
        const rf::FullWave points = rf::fullWaveOf(mesh, line, stack, {near, far}, fs);
        near.size = far.size = QSizeF(50, 100);
        const rf::FullWave boxes = rf::fullWaveOf(mesh, line, stack, {near, far}, fs);
        rf::FullWavePort nearSliver = near, farSliver = far;
        nearSliver.at = QPointF(1, 50);
        farSliver.at = QPointF(1999, 50);
        nearSliver.size = farSliver.size = QSizeF(2, 100);
        const rf::FullWave slivers = rf::fullWaveOf(mesh, line, stack, {nearSliver, farSliver}, fs);
        QVERIFY2(edges.ok() && points.ok() && boxes.ok() && slivers.ok(),
                 qPrintable(why(edges) + why(points) + why(boxes) + why(slivers)));
        QVERIFY2(says(slivers.portsSaid, "drives the 5 cell(s) of M1 under its 2 by 100"), qPrintable(slivers.portsSaid.join(" | ")));
        QVERIFY2(says(boxes.portsSaid, "drives the 5 cell(s) of M1 under its 50 by 100") && says(boxes.portsSaid, "rectangle at 25, 50"),
                 qPrintable(boxes.portsSaid.join(" | ")));
        QVERIFY2(says(points.portsSaid, "drives the cell at 25, 50"), qPrintable(points.portsSaid.join(" | ")));
        QVERIFY(boxes.asymmetry < 1e-9 && boxes.gain < 1e-6);
        const Complex e21 = edges.s.at(0).at(1).at(0), b21 = boxes.s.at(0).at(1).at(0), p21 = points.s.at(0).at(1).at(0);
        const Complex e11 = edges.s.at(0).at(0).at(0), b11 = boxes.s.at(0).at(0).at(0), p11 = points.s.at(0).at(0).at(0);
        const Complex s21 = slivers.s.at(0).at(1).at(0), s11 = slivers.s.at(0).at(0).at(0);
        QVERIFY2(std::abs(b11 - e11) < 5e-3 && std::abs(b21 - e21) < 8e-3 && std::abs(p11 - e11) > 2 * std::abs(b11 - e11)
                     && std::abs(p21 - e21) > 2 * std::abs(b21 - e21) && std::abs(s11 - e11) < 0.4 * std::abs(b11 - e11)
                     && std::abs(s21 - e21) < 0.4 * std::abs(b21 - e21),
                 qPrintable(QStringLiteral("off the edge ports': as a rectangle S11 %1, S21 %2; as a point %3, %4; as a sliver %5, %6")
                                .arg(std::abs(b11 - e11)).arg(std::abs(b21 - e21)).arg(std::abs(p11 - e11)).arg(std::abs(p21 - e21))
                                .arg(std::abs(s11 - e11)).arg(std::abs(s21 - e21))));
        // Over nothing of its metal: said.
        rf::FullWavePort off = internalPort(QPointF(1000, 400), QStringLiteral("M1"));
        off.size = QSizeF(40, 40);
        const rf::FullWave none = rf::fullWaveOf(mesh, line, stack, {off}, fs);
        QVERIFY(!none.ok());
        QVERIFY2(none.problems.join(' ').contains(QStringLiteral("rectangle at 1000, 400 µm is over no cell of M1")),
                 qPrintable(why(none)));
        // A point off the metal: refused, as the rectangle is - it drove the
        // nearest cell and named its own point as the cell's.
        // On the strip's edge, taken.
        const rf::FullWave offPoint = rf::fullWaveOf(mesh, line, stack, {internalPort(QPointF(1000, 120), QStringLiteral("M1"))}, fs);
        QVERIFY2(!offPoint.ok() && says(offPoint.problems, "is over no cell of M1 that a current reaches"), qPrintable(why(offPoint)));
        const rf::FullWave onEdge = rf::fullWaveOf(mesh, line, stack, {internalPort(QPointF(1000, 100), QStringLiteral("M1"))}, fs);
        QVERIFY2(onEdge.ok(), qPrintable(why(onEdge)));
        // Driven from a metal with nothing under its point - M1 ending 400 µm
        // short of it -: refused; it took the nearest cell 400 µm off as "the
        // cell under it".
        {
            rf::Conductor up = strip(0, 0, 1000, 100);
            up.layer = QStringLiteral("M2");
            const QList<rf::Conductor> both{strip(0, 0, 400, 100), up};
            const rf::FullWave unheld =
                rf::fullWaveOf(meshed(both, 3, 100e-6), both, twoMetals(), {internalPort(QPointF(800, 50), QStringLiteral("M2"), QStringLiteral("M1"))}, fs);
            QVERIFY2(!unheld.ok() && says(unheld.problems, "has no cell of M1 under it to drive against"), qPrintable(why(unheld)));
        }
        // A rectangle over two strips not otherwise joined ties them through
        // the port: warned of (|S21| 0.17 where over one strip 0.9998, nothing
        // said); over one strip, not.
        {
            const QList<rf::Conductor> pair{strip(0, 0, 2000, 100), strip(0, 200, 2000, 100)};
            const rf::Mesh two = meshed(pair, 3, 100e-6);
            rf::FullWavePort across = internalPort(QPointF(25, 150), QStringLiteral("M1"));
            across.size = QSizeF(20, 400);
            const rf::FullWave tied = rf::fullWaveOf(two, pair, stack, {across, edgePort(QPointF(2000, 50))}, fs);
            QVERIFY2(tied.ok() && says(tied.warnings, "lies over 2 pieces of metal not otherwise joined"), qPrintable(why(tied) + tied.warnings.join(" | ")));
            QVERIFY2(!says(boxes.warnings, "pieces of metal"), qPrintable(boxes.warnings.join(" | ")));
        }
    }

    // A GSSG on 150 µm of InP with nothing under it.
    // A port on each signal returns through the two
    // grounds - the outermost of the four, there being no ground plane and
    // none marked - past the other signal, the grounds tied as a GSSG
    // probe's are; the two at each end a differential pair. With no plane
    // what goes into a port comes out of it, and the potential's nought, at
    // infinity, drops out: at 2 GHz each mode is the quasi-static
    // extraction's of the same mesh, the differential mode the odd mode's
    // and the common mode the even's - infinity floating there, as the
    // structure's charge is none in all here.
    void aGssgReturnsThroughItsGroundsWithNoGroundPlane()
    {
        rf::Stack open = grounded(12.4, 150e-6);
        open.layers[0].variant = QStringLiteral("open");
        const double l1 = 600, l2 = 1200;
        const QList<rf::Conductor> c1 = gssg(l1), c2 = gssg(l2);
        const rf::Mesh m1 = meshed(c1, 3, 100e-6), m2 = meshed(c2, 3, 100e-6);
        const rf::FullWave a = rf::fullWaveOf(m1, c1, open, gssgPorts(l1), {2e9});
        const rf::FullWave b = rf::fullWaveOf(m2, c2, open, gssgPorts(l2), {2e9});
        QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
        QVERIFY2(says(b.lines, "There is no ground plane") && says(b.lines, "the outermost across the line"),
                 qPrintable(b.lines.join(" | ")));
        // Each signal's port against both grounds, past the other signal -
        // whose strips its feed cannot be - and the grounds' names said.
        const QRegularExpression through(QStringLiteral("return through (M1[ #0-9]*) and (M1[ #0-9]*), the outermost"));
        const QRegularExpressionMatch grounds = through.match(b.lines.join(' '));
        QVERIFY2(grounds.hasMatch(), qPrintable(b.lines.join(" | ")));
        for (int p = 0; p < 4; ++p) {
            const QString& said = b.portsSaid.at(p);
            QVERIFY2(said.contains(QStringLiteral("which is no return")) && said.contains(grounds.captured(1))
                         && said.contains(grounds.captured(2)) && said.contains(QStringLiteral("either side")),
                     qPrintable(said));
            QVERIFY2(b.feeds.at(p).unlike.contains(QStringLiteral("no return, lies between it and its return")),
                     qPrintable(b.feeds.at(p).unlike));
        }
        QCOMPARE(b.pairs, (QList<QPair<int, int>>{qMakePair(0, 1), qMakePair(2, 3)}));
        QVERIFY2(says(b.lines, "Differential pairs, each its plus port first: P1 and P2; P3 and P4"), qPrintable(b.lines.join(" | ")));
        QVERIFY2(b.asymmetry < 1e-9 && b.gain <= 1e-6, qPrintable(QStringLiteral("%1 %2").arg(b.asymmetry).arg(b.gain)));
        // The modes: a symmetric GSSG turns none into the other, to the
        // mesh's own symmetry.
        QStringList order, of;
        const QList<QList<Complex>> modes = rf::mixedModeOf(b, 0, &order, &of);
        QCOMPARE(order, (QStringList{"D1", "D2", "C1", "C2"}));
        QCOMPARE(of, (QStringList{"P1 - P2", "P3 - P4", "P1 + P2", "P3 + P4"}));
        double converted = 0;
        for (int i = 0; i < 2; ++i)
            for (int j = 2; j < 4; ++j) converted = std::max({converted, std::abs(modes[i][j]), std::abs(modes[j][i])});
        QVERIFY2(converted < 1e-6, qPrintable(QString::number(converted)));
        // Each mode by the two lengths, against the extraction's: within
        // 1.5 %, the partial inductances' L under the charge's 1/(c0^2 C0)
        // as the existing line's is (n_eff and Z both 0.8 % under for the
        // odd mode, 1.2 % for the even, at three cells across; 1.1 and 1.3
        // at two, 0.6 and 1.0 at four).
        const rf::Extraction e = rf::extract(m2, c2, open);
        const rf::SignalLines lines = rf::signalsOf(e, l2 * 1e-6);
        QVERIFY2(lines.ok() && lines.nets.size() == 2, qPrintable(lines.problem));
        const double k0 = 2 * M_PI * 2e9 / kC0;
        for (const bool odd : {true, false}) {
            const double sign = odd ? -1 : 1;
            const double c = lines.c[0][0] + sign * lines.c[0][1], c0 = lines.c0[0][0] + sign * lines.c0[0][1];
            const double nStatic = std::sqrt(c / c0), zStatic = 1 / (kC0 * std::sqrt(c * c0));
            const int i = odd ? 0 : 2;
            const double reference = odd ? 100 : 25;
            const TwoLine two = twoLine(modeChain(a, 0, i, i + 1, reference), modeChain(b, 0, i, i + 1, reference), l1 * 1e-6,
                                        l2 * 1e-6, nStatic * k0);
            const double n = two.gamma.imag() / k0;
            // (The mode's own Z0 is the line's: the differential mode's is
            //  twice the odd mode's, the common mode's half the even's.)
            const double z = two.z0.real() * (odd ? 0.5 : 2.0);
            qWarning("%s mode: n_eff %.5f, extraction %.5f (%.2e); Z %.3f Ohm, extraction %.3f (%.2e)", odd ? "odd" : "even", n,
                     nStatic, n / nStatic - 1, z, zStatic, z / zStatic - 1);
            QVERIFY2(std::abs(n / nStatic - 1) < 0.015 && std::abs(z / zStatic - 1) < 0.015,
                     qPrintable(QStringLiteral("%1: n_eff %2 against %3, Z %4 against %5")
                                    .arg(odd ? "odd" : "even").arg(n).arg(nStatic).arg(z).arg(zStatic)));
        }
        // Driven against the ground there is none to return through, and
        // that is said rather than driven against infinity: an edge port of
        // the ground, an internal one from it, or a via down to it.
        QList<rf::FullWavePort> grounded = gssgPorts(l1, false);
        grounded[1].coplanar = false;
        const rf::FullWave edge = rf::fullWaveOf(m1, c1, open, grounded, {2e9});
        QVERIFY(!edge.ok());
        QVERIFY2(says(edge.problems, "There is no ground plane under the stack, and P2 return(s) through the ground"), qPrintable(why(edge)));
        const rf::FullWave inside = rf::fullWaveOf(m1, c1, open, {internalPort(QPointF(300, 50), QStringLiteral("M1"))}, {2e9});
        QVERIFY2(says(inside.problems, "drive an internal port from a metal"), qPrintable(why(inside)));
        // From a metal it is solved: a pair of strips one over the other,
        // driven between them at each end.
        rf::Stack pair = twoMetals();
        pair.layers[0].variant = QStringLiteral("open");
        const QList<rf::Conductor> broadside{on(QStringLiteral("M1"), 0, 0, 800, 100), on(QStringLiteral("M2"), 0, 0, 800, 100)};
        const rf::FullWave between = rf::fullWaveOf(meshed(broadside, 2, 100e-6), broadside, pair,
                                                    {internalPort(QPointF(25, 50), QStringLiteral("M2"), QStringLiteral("M1")),
                                                     internalPort(QPointF(775, 50), QStringLiteral("M2"), QStringLiteral("M1"))},
                                                    {2e9});
        QVERIFY2(between.ok() && between.asymmetry < 1e-9 && between.gain <= 1e-6, qPrintable(why(between)));
        rf::Stack down = withVia(open, QStringLiteral("V1"), QStringLiteral("ground"), QStringLiteral("M1"));
        QList<rf::Conductor> viaed = c1;
        viaed << on(QStringLiteral("V1"), 300, 200, 50, 50);
        const rf::FullWave via = rf::fullWaveOf(meshed(viaed, 2, 100e-6), viaed, down, gssgPorts(l1), {2e9});
        QVERIFY2(says(via.problems, "go down to the ground, and there is no ground plane"), qPrintable(why(via)));
    }

    // A differential pair, and the conductors a coplanar port returns
    // through named. The mixed-mode S is T S T',
    // T orthogonal: each pair's differential mode, then each common mode,
    // then the ports of no pair - as Touchstone 2.0's [Mixed-Mode Order]
    // writes it. A pair is checked as given; and over a ground plane, where
    // nothing makes the GSSG's grounds its returns, a port that would return
    // through the other signal is said, then returns through the grounds
    // once they are marked.
    void aDifferentialPairsModesAreItsMixedModeS()
    {
        rf::Stack open = grounded(12.4, 150e-6);
        open.layers[0].variant = QStringLiteral("open");
        const double l = 600;
        const QList<rf::Conductor> c = gssg(l);
        const rf::Mesh mesh = meshed(c, 2, 100e-6);
        QList<rf::FullWavePort> ports = gssgPorts(l);
        ports[1].pair = QStringLiteral("P1");   // (named from both ends: one pair)
        const rf::FullWave fw = rf::fullWaveOf(mesh, c, open, ports, {5e9, 10e9});
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        QCOMPARE(fw.pairs, (QList<QPair<int, int>>{qMakePair(0, 1), qMakePair(2, 3)}));
        // T S T' by hand, and power kept: T is orthogonal.
        const double h = 1 / std::sqrt(2.0);
        Eigen::MatrixXd t = Eigen::MatrixXd::Zero(4, 4);
        t(0, 0) = h, t(0, 1) = -h, t(1, 2) = h, t(1, 3) = -h, t(2, 0) = h, t(2, 1) = h, t(3, 2) = h, t(3, 3) = h;
        for (int k = 0; k < 2; ++k) {
            Eigen::MatrixXcd s(4, 4);
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j) s(i, j) = fw.s.at(k).at(i).at(j);
            const Eigen::MatrixXcd want = t * s * t.transpose();
            const QList<QList<Complex>> got = rf::mixedModeOf(fw, k);
            double off = 0;
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j) off = std::max(off, std::abs(got[i][j] - want(i, j)));
            QVERIFY2(off < 1e-12, qPrintable(QString::number(off)));
        }
        QVERIFY(rf::mixedModeOf(fw, 2).isEmpty());
        // A port of no pair stays as it is, after the modes.
        QList<rf::FullWavePort> three = gssgPorts(l, false);
        three[0].pair = QStringLiteral("P2");
        const rf::FullWave partly = rf::fullWaveOf(mesh, c, open, three, {5e9});
        QVERIFY2(partly.ok(), qPrintable(why(partly)));
        QStringList order, of;
        const QList<QList<Complex>> modes = rf::mixedModeOf(partly, 0, &order, &of);
        QCOMPARE(order, (QStringList{"D1", "C1", "P3", "P4"}));
        QCOMPARE(of, (QStringList{"P1 - P2", "P1 + P2", "P3", "P4"}));
        QVERIFY(std::abs(modes[2][3] - partly.s.at(0).at(2).at(3)) < 1e-15);
        // Touchstone 2.0 of the modes: [Mixed-Mode Order] after [Reference],
        // each matrix the modes'. None without a pair.
        const QString text = rf::touchstone2Of(fw, {QStringLiteral("a GSSG")}, true);
        QVERIFY2(text.contains(QStringLiteral("[Reference] 50 50 50 50\n[Mixed-Mode Order] D1,2 D3,4 C1,2 C3,4\n[Network Data]\n")),
                 qPrintable(text.left(800)));
        QVERIFY2(text.contains(QStringLiteral("! Mixed-mode S: D1,2 P1 - P2, D3,4 P3 - P4, C1,2 P1 + P2, C3,4 P3 + P4")), qPrintable(text.left(800)));
        const QList<QList<Complex>> first = rf::mixedModeOf(fw, 0);
        const QStringList data = text.section(QStringLiteral("[Network Data]\n"), 1).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        const QStringList row = data.at(0).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        QCOMPARE(row.at(0).toDouble(), 5e9);
        QVERIFY2(std::abs(row.at(1).toDouble() - first[0][0].real()) < 1e-9 && std::abs(row.at(2).toDouble() - first[0][0].imag()) < 1e-9
                     && std::abs(row.at(3).toDouble() - first[0][1].real()) < 1e-9,
                 qPrintable(data.at(0)));
        QVERIFY(rf::touchstone2Of(partly, {}, true).contains(QStringLiteral("[Mixed-Mode Order] D1,2 C1,2 S3 S4\n")));
        QVERIFY(rf::touchstone2Of(rf::fullWaveOf(mesh, c, open, gssgPorts(l, false), {5e9}), {}, true).isEmpty());
        QVERIFY(!rf::touchstone2Of(fw).contains(QStringLiteral("Mixed")));
        // A pair checked as given: a port the layout has not, itself, a
        // port in two pairs, and two references.
        const auto refusal = [&](QList<rf::FullWavePort> given) {
            const rf::FullWave w = rf::fullWaveOf(mesh, c, open, given, {5e9});
            return w.ok() ? QString() : why(w);
        };
        QList<rf::FullWavePort> bad = gssgPorts(l, false);
        bad[0].pair = QStringLiteral("P9");
        QVERIFY2(refusal(bad).contains(QStringLiteral("P1 is paired with P9, and the layout has no port called that")), qPrintable(refusal(bad)));
        bad[0].pair = QStringLiteral("P1");
        QVERIFY2(refusal(bad).contains(QStringLiteral("P1 is paired with itself")), qPrintable(refusal(bad)));
        bad[0].pair = QStringLiteral("P2");
        bad[2].pair = QStringLiteral("P2");
        QVERIFY2(refusal(bad).contains(QStringLiteral("P2 is in two pairs")), qPrintable(refusal(bad)));
        bad[2].pair.clear();
        bad[1].impedance = 25;
        QVERIFY2(refusal(bad).contains(QStringLiteral("P1 and P2 are a pair, and their reference impedances differ (50 and 25 Ohm)")),
                 qPrintable(refusal(bad)));
        // Over a ground plane, nothing marked: the nearest conductor either
        // side would be the other signal - said, not solved; marked, the
        // grounds are its returns.
        const rf::Stack plane = grounded(12.4, 150e-6);
        const rf::FullWave unmarked = rf::fullWaveOf(mesh, c, plane, gssgPorts(l), {5e9});
        QVERIFY2(says(unmarked.problems, "which P2 drives: mark the conductors the lines return through"), qPrintable(why(unmarked)));
        const QList<rf::ReturnMark> marks = {{QPointF(300, 200), QStringLiteral("M1")}, {QPointF(300, -200), QString()}};
        const rf::FullWave marked = rf::fullWaveOf(mesh, c, plane, gssgPorts(l), {5e9}, 1e-6, nullptr, marks);
        QVERIFY2(marked.ok(), qPrintable(why(marked)));
        QVERIFY2(says(marked.lines, "marked as returns") && says(marked.portsSaid, "which is no return"),
                 qPrintable((marked.lines + marked.portsSaid).join(" | ")));
        QVERIFY2(says(marked.lines, "The ground plane is taken as perfect"), qPrintable(marked.lines.join(" | ")));
    }

    // Phase E: past the dense solve's few thousand runs and cells the
    // system is held compressed - each block between clusters apart beside
    // their size of low rank - and solved by GMRES, preconditioned by the
    // near field's sparse LU. Asked for where the dense solve can be had
    // too, it is the dense solve: a line from 10 MHz to 40 GHz; a metal
    // solved as its two faces, its walls vias between them and carrying the
    // edge runs' current (its walls' kernels the compressed solve's too); a
    // lossy tee; two metals and
    // a via; a GSSG with no ground plane, its ports coplanar and paired; a
    // pad on a farm of vias at 100 MHz, as near singular as a system gets,
    // where it is GMRES's residual that counts (at 1e-6 it was 1e-3 out);
    // and a strip at a slant, whose runs between cells cut to its outline
    // are oblique - in both of L's kernels at once. Measured within 2.6e-7
    // of the dense solve's S at its tolerance of 1e-5; held here to 2e-6,
    // reciprocal and passive as the dense solve is.
    void aCompressedSolveIsTheDenseOne()
    {
        const bool slow = slowBuild();
        struct Case {
            const char* name;
            QList<rf::Conductor> conductors;
            rf::Mesh mesh;
            rf::Stack stack;
            QList<rf::FullWavePort> ports;
            QList<double> fs;
        };
        QList<Case> cases;
        const QString m1 = QStringLiteral("M1");
        const QList<rf::Conductor> line{strip(0, 0, 3000, 100)};
        cases << Case{"line", line, meshed(line, 4, 150e-6, 6), grounded(9.8, 100e-6),
                      {edgePort(QPointF(0, 50)), edgePort(QPointF(3000, 50))},
                      slow ? QList<double>{1e7, 10e9} : QList<double>{1e7, 10e9, 40e9}};
        if (!slow) {
            rf::Stack faces = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
            faces.layers.last().twoSheets = true;
            const QList<rf::Conductor> short1{strip(0, 0, 1000, 100)};
            cases << Case{"faces", short1, meshed(short1, 4, 100e-6, 4), faces,
                          {edgePort(QPointF(0, 50)), edgePort(QPointF(1000, 50))}, {1e7, 10e9}};
        }
        rf::Conductor tee;
        tee.layer = m1;
        tee.outline = QPolygonF({QPointF(0, 0), QPointF(1000, 0), QPointF(1000, 100), QPointF(550, 100), QPointF(550, 600),
                                 QPointF(450, 600), QPointF(450, 100), QPointF(0, 100)});
        cases << Case{"tee", {tee}, meshed({tee}, 3, 100e-6), grounded(9.8, 100e-6, 0.02, 2e-6, 5.8e7),
                      {edgePort(QPointF(0, 50)), edgePort(QPointF(1000, 50)), edgePort(QPointF(500, 600))}, {12e9}};
        const double w = 50;
        const QList<rf::Conductor> climbing = {strip(0, 0, 1000, w), on(QStringLiteral("M2"), 1000 - w, 0, 1000, w),
                                               on(QStringLiteral("V1"), 1000 - w, 0, w, w)};
        cases << Case{"via", climbing, evenly(climbing, 2, 100e-6, 2),
                      withVia(twoMetals(), QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("M2")),
                      {edgePort(QPointF(0, w / 2), m1), edgePort(QPointF(2000 - w, w / 2), QStringLiteral("M2"))},
                      slow ? QList<double>{1e8} : QList<double>{1e8, 20e9}};
        rf::Stack open = grounded(12.4, 150e-6);
        open.layers[0].variant = QStringLiteral("open");
        const QList<rf::Conductor> pairs = gssg(600);
        cases << Case{"gssg", pairs, meshed(pairs, 3, 100e-6), open, gssgPorts(600), {2e9}};
        QList<rf::Conductor> farm = {on(m1, 0, -50, 1000, 100), on(m1, 1000, -300, 600, 600)};
        for (int i = 0; i < (slow ? 6 : 12); ++i)
            for (int j = 0; j < (slow ? 6 : 12); ++j) farm << on(QStringLiteral("V1"), 1020 + 48 * i * (slow ? 2 : 1), -280 + 48 * j * (slow ? 2 : 1), 20, 20);
        cases << Case{"farm", farm, meshed(farm, 3, 50e-6),
                      withVia(grounded(9.8, 200e-6), QStringLiteral("V1"), QStringLiteral("ground"), m1),
                      {edgePort(QPointF(0, 0), m1, QPointF(-1, 0))}, {1e8}};
        rf::Conductor slant;
        slant.layer = m1;
        slant.outline = QPolygonF({QPointF(0, 0), QPointF(1500, 866), QPointF(1500, 966), QPointF(0, 100)});
        cases << Case{"slant", {slant}, meshed({slant}, 3, 100e-6), grounded(9.8, 100e-6, 0, 2e-6, 5.8e7),
                      {edgePort(QPointF(0, 50), m1, QPointF(-1, 0)), edgePort(QPointF(1500, 916), m1, QPointF(1, 0))}, {5e9}};
        for (const Case& c : cases) {
            rf::FullWaveControl dense, held;
            dense.matrix = rf::FullWaveControl::Matrix::Dense;
            held.matrix = rf::FullWaveControl::Matrix::Compressed;
            const rf::FullWave d = rf::fullWaveOf(c.mesh, c.conductors, c.stack, c.ports, c.fs, 1e-6, &dense);
            const rf::FullWave h = rf::fullWaveOf(c.mesh, c.conductors, c.stack, c.ports, c.fs, 1e-6, &held);
            QVERIFY2(d.ok() && h.ok(), qPrintable(QStringLiteral("%1: %2 | %3").arg(QLatin1String(c.name), why(d), why(h))));
            QVERIFY(!d.compressed && h.compressed);
            QVERIFY2(says(h.lines, "The system held compressed") && says(h.lines, "Solved by GMRES"), qPrintable(h.lines.join(" | ")));
            double worst = 0;
            for (int k = 0; k < c.fs.size(); ++k)
                for (int i = 0; i < d.s.at(k).size(); ++i)
                    for (int j = 0; j < d.s.at(k).size(); ++j) worst = std::max(worst, std::abs(h.s[k][i][j] - d.s[k][i][j]));
            qWarning("%s: %d runs over %d cells, S within %.2g of the dense solve's; %.2f MB, rank %d, %d iteration(s), "
                     "residual %.2g, asymmetry %.2g, gain %.2g (dense %.2g)",
                     c.name, h.runs, h.cells, worst, h.memory / 1e6, h.largestRank, h.iterations, h.residual, h.asymmetry, h.gain,
                     d.gain);
            QVERIFY2(worst < 2e-6, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.name)).arg(worst)));
            QVERIFY2(h.asymmetry < 1e-9, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.name)).arg(h.asymmetry)));
            QVERIFY2(h.gain <= d.gain + 1e-9, qPrintable(QStringLiteral("%1: %2 / %3").arg(QLatin1String(c.name)).arg(h.gain).arg(d.gain)));
            QVERIFY(h.iterations > 0 && h.residual <= 1e-10 && h.memory > 0 && h.tolerance == 1e-5);
            // The near field's LU is what keeps the iterations few - 10 to 36
            // here, at 10 MHz too - where the system is as ill conditioned as
            // a low frequency's: without it GMRES does not get there at all.
            // (The farm 82 with the edge's profile, its cells' charge spread
            //  over sub-strips: the near field's LU a little further from the
            //  whole.)
            QVERIFY2(h.iterations < 90, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(c.name)).arg(h.iterations)));
            // And the plainest of them a little over what they take: the near
            // field's P whole, not its diagonal alone, about halves them (a
            // line 13 against 30, a via 10 against 18, the slant 16 against 29).
            const QLatin1String name(c.name);
            // (The farm at 80 to 82: at its residual's edge, the last digits of
            //  its kernels - the Green's tables' arithmetic of 14 November -
            //  sway it by two. 87 with its vias' walls, ten times as tall as
            //  wide - the walls' correction in the near field between the
            //  cells they are tied to; 97 between near cells alone.)
            const int few = name == QLatin1String("line") ? 20 : name == QLatin1String("via") ? 14 : name == QLatin1String("slant") ? 24
                          : name == QLatin1String("farm") ? 89 : 80;
            QVERIFY2(h.iterations <= few, qPrintable(QStringLiteral("%1: %2 iterations").arg(name).arg(h.iterations)));
            if (QLatin1String(c.name) == QLatin1String("slant")) {
                // Its runs oblique, most of them, and both kernels' own.
                int oblique = 0;
                for (const rf::Filament& f : h.geometry) {
                    const double dx = f.to.x() - f.from.x(), dy = f.to.y() - f.from.y();
                    oblique += std::abs(dx) > 1e-12 && std::abs(dy) > 1e-12 ? 1 : 0;
                }
                QVERIFY2(oblique > 10, qPrintable(QString::number(oblique)));
            }
        }
    }

    // Dense asked by the study's Matrix past the limit: set up where a
    // frequency fits in the memory a solve may take, said, its S the dense
    // solve's within the limit - refused, a fenced line that stalled
    // compressed solved dense only with the limit raised for the whole
    // application. Past that memory, refused with what it would take. Not
    // the study's (denseBeyondLimit false), refused as before.
    void denseAskedPastTheLimitIsSetUpAsFarAsTheMemoryHoldsIt()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> l{strip(0, 0, 3000, 100)};
        const rf::Mesh mesh = meshed(l, 4, 150e-6, 6);
        const QList<rf::FullWavePort> ends{edgePort(QPointF(0, 50)), edgePort(QPointF(3000, 50))};
        const auto refused = [](const rf::FullWave& fw, const char* words) {
            return !fw.ok() && fw.z.isEmpty() && says(fw.problems, words);
        };
        rf::FullWaveControl asked;
        asked.mostUnknowns = 200;
        asked.matrix = rf::FullWaveControl::Matrix::Dense;
        asked.denseBeyondLimit = true;
        const rf::FullWave past = rf::fullWaveOf(mesh, l, stack, ends, {10e9}, 1e-6, &asked);
        const rf::FullWave within = rf::fullWaveOf(mesh, l, stack, ends, {10e9});
        QVERIFY2(past.ok() && within.ok() && !past.compressed && !within.compressed, qPrintable(why(past) + why(within)));
        QVERIFY2(past.runs + past.cells > 200 && says(past.lines, "Held dense as the study's Matrix asks, past the limit of 200 runs and cells"),
                 qPrintable(past.lines.join(" | ")));
        QVERIFY(!says(within.lines, "Held dense as the study's Matrix asks"));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) QCOMPARE(past.s[0][i][j], within.s[0][i][j]);
        rf::FullWaveControl tight = asked;
        tight.mostBytes = 1e5;
        const rf::FullWave over = rf::fullWaveOf(mesh, l, stack, ends, {10e9}, 1e-6, &tight);
        QVERIFY(over.tooLarge);
        QVERIFY2(refused(over, "held dense as the study's Matrix asks, past the limit of 200") && refused(over, "a solve may take here"),
                 qPrintable(why(over)));
        rf::FullWaveControl unasked = asked;
        unasked.denseBeyondLimit = false;
        const rf::FullWave refusedOne = rf::fullWaveOf(mesh, l, stack, ends, {10e9}, 1e-6, &unasked);
        QVERIFY2(refusedOne.tooLarge && refused(refusedOne, "more than a dense complex matrix is set up for (200 in all)"),
                 qPrintable(why(refusedOne)));
    }

    // Dense up to the limit and compressed past it, unasked: the limit
    // lowered here, a line past it held compressed and said so, its S the
    // dense solve's. And in a Release build lines too fine for a dense solve
    // - ten cells across, 4 and 6 mm long, some 5700 and 8500 runs and
    // cells - are the line they are: at 10 GHz the two-line method's
    // effective permittivity within 2e-3 of Kirschning and Jansen from its
    // own quasi-static one, and its Z0 within a per cent of sqrt(L'/C').
    void pastTheDenseLimitItIsHeldCompressed()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> l{strip(0, 0, 3000, 100)};
        const rf::Mesh mesh = meshed(l, 4, 150e-6, 6);
        const QList<rf::FullWavePort> ends{edgePort(QPointF(0, 50)), edgePort(QPointF(3000, 50))};
        rf::FullWaveControl low;
        low.mostUnknowns = 200;
        const rf::FullWave held = rf::fullWaveOf(mesh, l, stack, ends, {10e9}, 1e-6, &low);
        const rf::FullWave dense = rf::fullWaveOf(mesh, l, stack, ends, {10e9});
        QVERIFY2(held.ok() && dense.ok(), qPrintable(why(held) + why(dense)));
        QVERIFY(held.compressed && !dense.compressed);
        QVERIFY2(says(held.lines, "past the 200 a dense matrix is set up for"), qPrintable(held.lines.join(" | ")));
        QVERIFY(!says(dense.lines, "held compressed"));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) QVERIFY(std::abs(held.s[0][i][j] - dense.s[0][i][j]) < 2e-6);
        if (slowBuild()) return;
        const double h = 100e-6, w = 100, epsr = 9.8;
        const QList<double> fs{1e8, 10e9};
        rf::FullWaveControl past;
        past.mostUnknowns = 1000;
        const auto fine = [&](double length) {
            const QList<rf::Conductor> c{strip(0, 0, length, w)};
            return rf::fullWaveOf(meshed(c, 10, 25e-6, 4), c, stack, {edgePort(QPointF(0, w / 2)), edgePort(QPointF(length, w / 2))}, fs,
                                  1e-6, &past);
        };
        const rf::FullWave a = fine(4000), b = fine(6000);
        QVERIFY2(a.ok() && b.ok(), qPrintable(why(a) + why(b)));
        QVERIFY2(a.compressed && b.compressed && a.runs + a.cells > 5000 && b.runs + b.cells > 8000,
                 qPrintable(QStringLiteral("%1 and %2").arg(a.runs + a.cells).arg(b.runs + b.cells)));
        const LowFrequency lf = lowFrequency(a, b, 0, 4000e-6, 6000e-6);
        const double eps0 = kC0 * kC0 * lf.lPer * lf.cPer, z0 = std::sqrt(lf.lPer / lf.cPer);
        const double k0 = 2 * M_PI * fs.at(1) / kC0;
        const double kj = kirschningJansen(eps0, epsr, w * 1e-6 / h, fs.at(1) / 1e9, h * 1e3);
        const TwoLine wave = twoLine(chainOf(zOf(a, 1)), chainOf(zOf(b, 1)), 4000e-6, 6000e-6, k0 * std::sqrt(kj));
        const double eps = std::pow(wave.gamma.imag() / k0, 2);
        qWarning("ten across, %d and %d runs and cells: eps_eff %.5f (quasi-static %.5f), Kirschning and Jansen %.5f; Z0 %.3f "
                 "%+.3fj vs %.3f; %.1f MB, %d iteration(s)",
                 a.runs + a.cells, b.runs + b.cells, eps, eps0, kj, wave.z0.real(), wave.z0.imag(), z0, b.memory / 1e6, b.iterations);
        QVERIFY2(std::abs(eps / kj - 1) < 2e-3, qPrintable(QStringLiteral("eps_eff %1, K&J %2").arg(eps).arg(kj)));
        QVERIFY2(std::abs(wave.z0 - z0) < 0.01 * z0, qPrintable(QStringLiteral("Z0 %1, %2").arg(wave.z0.real()).arg(z0)));
        QVERIFY2(a.iterations < 80 && b.iterations < 80, qPrintable(QStringLiteral("%1 %2").arg(a.iterations).arg(b.iterations)));
    }

    void whatItCannotSolveIsSaid()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> one{strip(0, 0, 400, 100)};
        const rf::Mesh mesh = meshed(one, 4, 50e-6);
        const QList<QPointF> ports{QPointF(0, 50), QPointF(400, 50)};
        const auto refused = [](const rf::FullWave& fw, const char* words) {
            return !fw.ok() && fw.z.isEmpty() && says(fw.problems, words);
        };
        QVERIFY(rf::fullWaveOf(mesh, one, stack, ports, {1e9}).ok());
        // No mesh, no port, no frequency, a frequency of nothing, none at all, a reference of nothing.
        QVERIFY(refused(rf::fullWaveOf(rf::Mesh(), one, stack, ports, {1e9}), "mesh the layout"));
        QVERIFY(refused(rf::fullWaveOf(mesh, one, stack, QList<QPointF>(), {1e9}), "port"));
        QVERIFY(refused(rf::fullWaveOf(mesh, one, stack, ports, {}), "No frequency"));
        // (In its own words, before anything is solved: the retarded Green's
        //  functions refuse it too, but only once the static parts are filled
        //  and every frequency before it solved.)
        // (Nought is solved, as the metals' resistance alone: out of order
        //  too.)
        {
            const rf::FullWave both = rf::fullWaveOf(mesh, one, stack, ports, {1e9, 0});
            QVERIFY2(both.ok() && both.z.size() == 2, qPrintable(why(both)));
        }
        QVERIFY(refused(rf::fullWaveOf(mesh, one, stack, ports, {-1e9}), "needs nought or above"));
        QVERIFY(refused(rf::fullWaveOf(mesh, one, stack, ports, {std::nan("")}), "needs nought or above"));
        QVERIFY(refused(rf::fullWaveOf(mesh, one, stack, ports, {1e9}, 0), "reference"));
        // No ground plane for the ports to return through: their current
        // comes back through the conductors or not at all.
        rf::Stack open = stack;
        open.layers[0].variant = QStringLiteral("open");
        QVERIFY(refused(rf::fullWaveOf(mesh, one, open, ports, {1e9}), "no ground plane under the stack, and P1, P2 return(s)"));
        // Two ports on the same face.
        QVERIFY(refused(rf::fullWaveOf(mesh, one, stack, {QPointF(0, 20), QPointF(0, 80)}, {1e9}), "same face"));
        // More runs and cells than this build sets up a dense matrix for, a
        // dense solve asked: said and not solved - six thousand at most since
        // a metal can be solved as its two faces, which doubles its cells (the
        // recheck of 75ff6f9) - and the compressed solve named. Held
        // compressed, as the automatic choice holds it past that, more memory
        // than a solve may take is said the same way, before anything is
        // filled. (The bound lowered here.)
        const QList<rf::Conductor> square{strip(0, 0, 2000, 2000)};
        const rf::Mesh squareMesh = meshed(square, 0, 25e-6, 1);
        rf::FullWaveControl asDense, tight;
        asDense.matrix = rf::FullWaveControl::Matrix::Dense;
        tight.mostBytes = 1e7;
        const rf::FullWave big = rf::fullWaveOf(squareMesh, square, stack, {edgePort(QPointF(0, 1000))}, {1e9}, 1e-6, &asDense);
        QVERIFY(big.tooLarge);
        // (The limit in effect: RF 2.5D > Settings…'s, Automatic's here.)
        const QByteArray inAll = QStringLiteral("(%1 in all)").arg(rf::denseLimit()).toUtf8();
        QVERIFY2(refused(big, inAll.constData()) && refused(big, "hold it compressed") && refused(big, "raise the limit"),
                 qPrintable(why(big)));
        const rf::FullWave over = rf::fullWaveOf(squareMesh, square, stack, {edgePort(QPointF(0, 1000))}, {1e9}, 1e-6, &tight);
        QVERIFY(over.tooLarge);
        QVERIFY2(refused(over, "held compressed, would take some") && refused(over, "a solve may take here"), qPrintable(why(over)));
        // A port inside a conductor, on none of its edges, drives the one
        // cell nearest and says so, warned (anEdgePortStandsOnTheEdgeItDrives:
        // it drove the face nearest it, however far, until 18 November).
        const rf::FullWave inside = rf::fullWaveOf(mesh, one, stack, {QPointF(200, 70)}, {1e9});
        QVERIFY2(inside.ok(), qPrintable(why(inside)));
        QVERIFY2(says(inside.portsSaid, "is on no face, and drives the one cell nearest"), qPrintable(inside.portsSaid.join(" | ")));
        QVERIFY2(says(inside.warnings, "is inside a conductor, on none of its edges"), qPrintable(inside.warnings.join(" | ")));
        // A via, whose current runs up and down.
        rf::Stack two;
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            return l;
        };
        rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1);
        via.from = QStringLiteral("M1");
        via.to = QStringLiteral("M2");
        two.layers << layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1) << layer(rf::Layer::Substrate, QStringLiteral("SUB"), 100e-6, 9.8)
                   << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1) << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), 10e-6, 4)
                   << via << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
        rf::Conductor upper = strip(300, 0, 400, 100), joint = strip(300, 0, 100, 100);
        upper.layer = QStringLiteral("M2");
        joint.layer = QStringLiteral("V1");
        const QList<rf::Conductor> stacked{strip(0, 0, 400, 100), upper, joint};
        const rf::FullWave joined = rf::fullWaveOf(meshed(stacked, 4, 50e-6), stacked, two, ports, {1e9});
        QVERIFY2(joined.ok(), qPrintable(why(joined)));
        QVERIFY2(says(joined.lines, "are vias"), qPrintable(joined.lines.join(" | ")));
        // A via over no metal it joins is left out, and warned of - said in
        // the notes alone, a ground via drawn off the strip it was to short
        // went with no word -; one joined, not.
        rf::Conductor stray = strip(900, 0, 50, 50);
        stray.layer = QStringLiteral("V1");
        const QList<rf::Conductor> astray{strip(0, 0, 400, 100), upper, joint, stray};
        const rf::FullWave left = rf::fullWaveOf(meshed(astray, 4, 50e-6), astray, two, ports, {1e9});
        QVERIFY2(left.ok(), qPrintable(why(left)));
        QVERIFY2(says(left.lines, "land on no metal") && says(left.warnings, "a via drawn off the pads of its two metals joins nothing"),
                 qPrintable(left.warnings.join(" | ")));
        // ... said with which via, what it misses and where: 152 to 256 of
        // an assembly's cells were said as a count alone, and could not be
        // found. Two places apart, the larger first; one of them has M1
        // under it, so it misses M2 alone.
        {
            rf::Conductor wide = strip(1200, 0, 100, 50), under = strip(1500, 0, 50, 50), half = strip(1500, 0, 50, 50);
            wide.layer = half.layer = QStringLiteral("V1");
            const QList<rf::Conductor> apart{strip(0, 0, 400, 100), upper, joint, stray, wide, under, half};
            const rf::FullWave twice = rf::fullWaveOf(meshed(apart, 4, 50e-6), apart, two, ports, {1e9});
            QVERIFY2(twice.ok(), qPrintable(why(twice)));
            const QString said = twice.warnings.filter(QStringLiteral("land on no metal")).join(QLatin1Char(' '));
            const QRegularExpressionMatch both =
                QRegularExpression(QStringLiteral("(\\d+) cell\\(s\\) of V1, neither M1 under them nor M2 over them, at \\(1250, 25\\) µm \\((\\d+) cell\\(s\\)\\); "
                                                  "\\(925, 25\\) µm \\((\\d+) cell\\(s\\)\\)"))
                    .match(said);
            QVERIFY2(both.hasMatch() && both.captured(1).toInt() == both.captured(2).toInt() + both.captured(3).toInt()
                         && both.captured(2).toInt() > both.captured(3).toInt(),
                     qPrintable(said));
            QVERIFY2(said.contains(QRegularExpression(QStringLiteral("\\d+ cell\\(s\\) of V1, no M2 over them, at \\(1525, 25\\) µm"))), qPrintable(said));
        }
        // Past four places, how many more.
        {
            QList<rf::Conductor> farm{strip(0, 0, 400, 100), upper, joint};
            for (int i = 0; i < 6; ++i) {
                rf::Conductor v = strip(1000 + 100 * i, 0, 20, 20);
                v.layer = QStringLiteral("V1");
                farm << v;
            }
            const rf::FullWave six = rf::fullWaveOf(meshed(farm, 4, 50e-6), farm, two, ports, {1e9});
            QVERIFY2(six.ok(), qPrintable(why(six)));
            const QString said = six.warnings.filter(QStringLiteral("land on no metal")).join(QLatin1Char(' '));
            QVERIFY2(said.count(QStringLiteral(") µm (")) == 4 && said.contains(QStringLiteral("; 2 more place(s).")), qPrintable(said));
        }
        QVERIFY2(!says(joined.warnings, "land on no metal"), qPrintable(joined.warnings.join(" | ")));
        // A via from M1 to M3 through a shape of M2 between them, which it
        // does not join: warned of - as made it shorts to it, and a 3D
        // solver's export does; it was solved apart with no word.
        // Clear of M2, not.
        {
            rf::Stack three = two;
            three.layers.removeIf([](const rf::Layer& l) { return l.kind == rf::Layer::Via; });
            three.layers << layer(rf::Layer::Dielectric, QStringLiteral("ILD2"), 10e-6, 4) << layer(rf::Layer::Metal, QStringLiteral("M3"), 0, 1);
            rf::Layer v13 = layer(rf::Layer::Via, QStringLiteral("V13"), 0, 1);
            v13.from = QStringLiteral("M1");
            v13.to = QStringLiteral("M3");
            three.layers << v13;
            rf::Conductor top = strip(300, 0, 400, 100), through = strip(300, 0, 100, 100), middle = strip(250, -50, 200, 200),
                          aside = strip(250, 300, 200, 200);
            top.layer = QStringLiteral("M3");
            through.layer = QStringLiteral("V13");
            middle.layer = aside.layer = QStringLiteral("M2");
            const QList<rf::FullWavePort> ends{edgePort(QPointF(0, 50), QStringLiteral("M1"), QPointF(-1, 0)),
                                               edgePort(QPointF(700, 50), QStringLiteral("M3"), QPointF(1, 0))};
            const QList<rf::Conductor> shorted{strip(0, 0, 400, 100), top, through, middle};
            const rf::FullWave past = rf::fullWaveOf(meshed(shorted, 4, 50e-6), shorted, three, ends, {1e9});
            QVERIFY2(past.ok(), qPrintable(why(past)));
            QVERIFY2(says(past.warnings, "of V13 pass through a shape of M2, a metal between the two it joins"), qPrintable(past.warnings.join(" | ")));
            const QList<rf::Conductor> clear{strip(0, 0, 400, 100), top, through, aside};
            const rf::FullWave apart = rf::fullWaveOf(meshed(clear, 4, 50e-6), clear, three, ends, {1e9});
            QVERIFY2(apart.ok() && !says(apart.warnings, "pass through a shape"), qPrintable(why(apart) + apart.warnings.join(" | ")));
        }
        // More than the dense limit holds, a dense solve asked (unasked, it
        // is held compressed).
        const QList<rf::Conductor> plate{strip(0, 0, 1000, 1000)};
        rf::MeshSettings fine;
        fine.maximum = 20e-6;
        fine.cellsAcross = 0;
        fine.edges = false;
        QVERIFY(refused(rf::fullWaveOf(rf::meshOf(plate, fine, rf::Stack(), 0), plate, stack, {edgePort(QPointF(0, 500))}, {1e9},
                                       1e-6, &asDense),
                        "more than a dense complex matrix is set up for"));
    }

    // Where a stack begins to carry a second surface wave: over a ground, its TE1's cutoff - a quarter wave of
    // k0 (eps - 1)^1/2 through one slab, 39.79 GHz through 635 µm of
    // alumina; through two where tan(kz1 h1) tan(kz2 h2) = kz1/kz2; with no
    // ground, the slab's half wave. None up to the frequency asked: nought.
    void theSecondSurfaceWaveIsTE1sCutoff()
    {
        const double one = rf::secondSurfaceWave(grounded(9.8, 635e-6), 1e12);
        QVERIFY2(std::abs(one / (kC0 / (4 * 635e-6 * std::sqrt(8.8))) - 1) < 1e-9, qPrintable(QString::number(one)));
        QCOMPARE(rf::secondSurfaceWave(grounded(9.8, 635e-6), 30e9), 0.0);
        // Silicon under 20 µm of oxide: the root of the two slabs' own
        // equation, found apart.
        rf::Stack two = grounded(11.9, 300e-6);
        rf::Layer oxide;
        oxide.kind = rf::Layer::Dielectric;
        oxide.name = QStringLiteral("OX");
        oxide.tag = QStringLiteral("ox");
        oxide.thickness = 20e-6;
        oxide.epsr = 3.9;
        two.layers.insert(2, oxide);
        const double silicon = kC0 / (4 * 300e-6 * std::sqrt(10.9));
        const auto rest = [](double f) {
            const double k0 = 2 * M_PI * f / kC0, k1 = k0 * std::sqrt(10.9), k2 = k0 * std::sqrt(2.9);
            return std::tan(k1 * 300e-6) * std::tan(k2 * 20e-6) - k1 / k2;
        };
        double lo = 0.8 * silicon, hi = silicon * (1 - 1e-9);
        for (int i = 0; i < 100; ++i) (rest(0.5 * (lo + hi)) < 0 ? lo : hi) = 0.5 * (lo + hi);
        const double both = rf::secondSurfaceWave(two, 1e12);
        qWarning().noquote() << QStringLiteral("TE1: silicon alone %1 GHz, under oxide %2 (its own root %3)")
                                    .arg(silicon / 1e9, 0, 'f', 4).arg(both / 1e9, 0, 'f', 4).arg(lo / 1e9, 0, 'f', 4);
        QVERIFY2(std::abs(both / lo - 1) < 1e-6 && both < silicon, qPrintable(QString::number(both)));
        // No ground: a half wave.
        rf::Stack free = grounded(9.8, 635e-6);
        free.layers.removeFirst();
        const double half = rf::secondSurfaceWave(free, 1e12);
        QVERIFY2(std::abs(half / (kC0 / (2 * 635e-6 * std::sqrt(8.8))) - 1) < 1e-9, qPrintable(QString::number(half)));
    }

    // Past it a strip is as passive as below it (G9 of the phase E check,
    // its cause found after: what gave power back there was the ports' own
    // paths up from the ground, without a field - addPortPaths()). On 635
    // µm of alumina a strip alone at 42 GHz, past its TE1 at 39.79, gives
    // back nothing, and a loss tangent of a hundredth loses the more - where
    // at 41.5 GHz it gave back 2.2 times, and with the loss more again. The
    // cutoff is said among the lines, the top of a microstrip's band on it,
    // and is no warning; a sweep below it says nothing of it.
    void pastTheSecondSurfaceWaveAStripIsPassive()
    {
        const bool slow = slowBuild();
        const double l = slow ? 2500 : 5000;
        const QList<rf::Conductor> line = {strip(0, 0, l, 600)};
        const rf::Mesh mesh = meshed(line, 2, slow ? 400e-6 : 200e-6);
        const QList<rf::FullWavePort> ports = {edgePort(QPointF(0, 300), QString(), QPointF(-1, 0)),
                                               edgePort(QPointF(l, 300), QString(), QPointF(1, 0))};
        const rf::FullWave below = rf::fullWaveOf(mesh, line, grounded(9.8, 635e-6), ports, {36e9});
        QVERIFY2(below.ok(), qPrintable(why(below)));
        QVERIFY2(below.warnings.isEmpty() && !says(below.lines, "second surface wave"), qPrintable(below.lines.join(" | ")));
        QVERIFY2(below.secondWave > 39.7e9 && below.secondWave < 39.9e9, qPrintable(QString::number(below.secondWave)));
        double most[2] = {0, 0};
        for (int i = 0; i < 2; ++i) {
            const rf::FullWave past = rf::fullWaveOf(mesh, line, grounded(9.8, 635e-6, i == 0 ? 0 : 0.01), ports, {36e9, 42e9});
            QVERIFY2(past.ok(), qPrintable(why(past)));
            QVERIFY2(past.warnings.isEmpty(), qPrintable(past.warnings.join(" | ")));
            QVERIFY2(says(past.lines, "From 39.79 GHz the stack carries a second surface wave, its TE1"),
                     qPrintable(past.lines.join(" | ")));
            Eigen::Matrix2cd s;
            s << past.s.at(1).at(0).at(0), past.s.at(1).at(0).at(1), past.s.at(1).at(1).at(0), past.s.at(1).at(1).at(1);
            most[i] = Eigen::SelfAdjointEigenSolver<Eigen::Matrix2cd>(s.adjoint() * s).eigenvalues().maxCoeff();
            QVERIFY2(past.gain <= 1e-6 && most[i] < 1, qPrintable(QStringLiteral("%1 at 42 GHz").arg(most[i])));
        }
        qWarning("past TE1, at 42 GHz: of a wave in at most %.4f comes back out, %.4f with a loss tangent of 0.01", most[0], most[1]);
        QVERIFY2(most[1] < most[0], "the loss loses the more");
    }

    // A port's own path up from the ground is a current of its own and
    // radiates as one (G9): a patch 200 µm square a millimetre over the
    // ground in vacuum, driven by an internal port, is a short monopole
    // whose current is the same all the way up and whose charge is at its
    // top, its radiation resistance 160 pi^2 (h/lambda)^2 - 0.158 Ohm at 3
    // GHz, as much again at four times that at 6. The path's vector
    // potential is three halves of it, and the charge's scalar potential
    // takes a half away: without the path's field a port had the half alone,
    // a resistance of -0.079 Ohm, and gave back.
    void aPortsPathRadiatesAsAMonopole()
    {
        const double h = 1e-3;
        const QList<rf::Conductor> patch = {strip(0, 0, 200, 200)};
        const rf::Mesh mesh = evenly(patch, 2, 100e-6, 1);
        const QList<double> fs = {3e9, 6e9};
        const rf::FullWave fw = rf::fullWaveOf(mesh, patch, grounded(1.0, h), {internalPort(QPointF(50, 50), QStringLiteral("M1"))}, fs);
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        for (int k = 0; k < fs.size(); ++k) {
            const double r = fw.z.at(k).at(0).at(0).real(), lambda = kC0 / fs.at(k);
            const double monopole = 160 * M_PI * M_PI * (h / lambda) * (h / lambda);
            qWarning("a millimetre's path at %.0f GHz: %.6f Ohm, a short monopole's %.6f (%.2e)", fs.at(k) / 1e9, r, monopole,
                     r / monopole - 1);
            QVERIFY2(std::abs(r / monopole - 1) < 0.02, qPrintable(QStringLiteral("%1 Ohm, %2").arg(r).arg(monopole)));
        }
    }

    // G9 with nothing but vacuum under the strip, and no surface wave of any
    // kind to blame: a strip 600 µm wide 2 mm over its ground, 5 mm long,
    // gave back up to 49 times what it was given at 64 GHz, its ports' paths
    // without a field. With theirs it is passive over the sweep.
    void aStripOverVacuumGivesNothingBack()
    {
        const bool slow = slowBuild();
        const QList<rf::Conductor> line = {strip(0, 0, 5000, 600)};
        const rf::Mesh mesh = meshed(line, 2, slow ? 400e-6 : 200e-6);
        const QList<double> fs = slow ? QList<double>{34e9, 64e9} : QList<double>{16e9, 28e9, 34e9, 46e9, 58e9, 64e9};
        const rf::FullWave fw = rf::fullWaveOf(mesh, line, grounded(1.0, 2e-3),
                                               {edgePort(QPointF(0, 300), QString(), QPointF(-1, 0)),
                                                edgePort(QPointF(5000, 300), QString(), QPointF(1, 0))},
                                               fs);
        QVERIFY2(fw.ok(), qPrintable(why(fw)));
        double most = 0;
        for (int k = 0; k < fs.size(); ++k) {
            Eigen::Matrix2cd s;
            s << fw.s.at(k).at(0).at(0), fw.s.at(k).at(0).at(1), fw.s.at(k).at(1).at(0), fw.s.at(k).at(1).at(1);
            most = std::max(most, Eigen::SelfAdjointEigenSolver<Eigen::Matrix2cd>(s.adjoint() * s).eigenvalues().maxCoeff());
        }
        qWarning("over 2 mm of vacuum: of a wave in at most %.4f comes back out", most);
        const int driven = cellsDriven(fw.portsSaid.value(0)) + cellsDriven(fw.portsSaid.value(1));
        QVERIFY2(driven > 2 && says(fw.lines, qPrintable(QStringLiteral("by %1 path(s) of their own").arg(driven))),
                 qPrintable(fw.lines.join(" | ")));
        QVERIFY2(fw.gain <= 1e-6 && most < 1 && fw.asymmetry < 1e-9,
                 qPrintable(QStringLiteral("%1, gain %2, asymmetry %3").arg(most).arg(fw.gain).arg(fw.asymmetry)));
    }

    // A stack's Green's functions are kept between solves (keepGreens()),
    // and what a solve gives does not hang on what was solved before it: a
    // line solved keeping nothing, and again after a line twice as long on
    // the same stack has kept its tables, reads the same to the last digit -
    // the second solve building nothing, its tables the first part of the
    // longer one's - and so again. (At 1 and 2 GHz, where a grid begun at a
    // thousandth of the farthest distance would have begun at 2 µm for the
    // one and 4 for the other.)
    void aSolveReadsTheSameWhateverWasSolvedBefore()
    {
        const bool slow = slowBuild();
        const rf::Stack stack = grounded(9.8, 254e-6);
        const QList<double> fs = slow ? QList<double>{1e9} : QList<double>{1e9, 2e9};
        const auto solve = [&stack, &fs](double l) {
            const QList<rf::Conductor> line = {strip(0, 0, l, 250)};
            return rf::fullWaveOf(meshed(line, 2, 200e-6), line, stack,
                                  {edgePort(QPointF(0, 125), QString(), QPointF(-1, 0)), edgePort(QPointF(l, 125), QString(), QPointF(1, 0))},
                                  fs);
        };
        rf::keepGreens(0);
        const rf::FullWave own = solve(2000), longOwn = solve(4000);
        QVERIFY2(own.ok() && longOwn.ok(), qPrintable(why(own) + why(longOwn)));
        QCOMPARE(rf::greensKept().tables, 0);
        rf::keepGreens(256e6);
        rf::forgetGreens();
        const rf::FullWave longKept = solve(4000);
        const long long built = rf::greensKept().built;
        const rf::FullWave kept = solve(2000);
        QVERIFY2(kept.ok() && longKept.ok(), qPrintable(why(kept) + why(longKept)));
        QCOMPARE(rf::greensKept().built, built);
        QVERIFY(rf::greensKept().reused > 0);
        QVERIFY2(kept.z == own.z && longKept.z == longOwn.z, "to the last digit, kept or not");
        const rf::FullWave again = solve(2000);
        QVERIFY(again.z == own.z && rf::greensKept().built == built);
        rf::forgetGreens();
    }

    // How large a system is held dense and how many frequencies are solved
    // at once, as RF 2.5D > Settings… sets them for the process: past the
    // limit held compressed and said so, a control's own limit over it,
    // Automatic's again at nought; a sweep's frequencies at once as the
    // memory allows, a frequency some 16 (nr^2 + nc^2) bytes, its system
    // factorized where it is.
    void theDenseLimitAndTheSweepMemoryAreTheSettings()
    {
        const auto automatic = qScopeGuard([] {
            rf::setDenseLimit(0);
            rf::setSweepMemory(0);
        });
        const rf::Stack stack = grounded(9.8, 100e-6);
        const QList<rf::Conductor> l{strip(0, 0, 3000, 100)};
        const rf::Mesh mesh = meshed(l, 4, 150e-6, 6);
        const QList<rf::FullWavePort> ends{edgePort(QPointF(0, 50)), edgePort(QPointF(3000, 50))};
        QCOMPARE(rf::denseLimit(), rf::automaticDenseLimit());
        rf::setDenseLimit(200);
        QCOMPARE(rf::denseLimit(), 200);
        const rf::FullWave held = rf::fullWaveOf(mesh, l, stack, ends, {10e9});
        QVERIFY2(held.ok() && held.compressed, qPrintable(why(held)));
        QVERIFY2(held.runs + held.cells > 200, qPrintable(QString::number(held.runs + held.cells)));
        QVERIFY2(says(held.lines, "past the 200 a dense matrix is set up for"), qPrintable(held.lines.join(" | ")));
        rf::FullWaveControl own;
        own.mostUnknowns = 100000;
        const rf::FullWave dense = rf::fullWaveOf(mesh, l, stack, ends, {10e9}, 1e-6, &own);
        QVERIFY2(dense.ok() && !dense.compressed, qPrintable(why(dense)));
        rf::setDenseLimit(0);
        QCOMPARE(rf::denseLimit(), rf::automaticDenseLimit());
        QVERIFY(!rf::fullWaveOf(mesh, l, stack, ends, {10e9}).compressed);
        // Four frequencies on eight threads: as many at once as 2.5, 0.5 and
        // (Automatic) many of its systems' memory allow.
        const double each = 16.0 * (double(dense.runs) * dense.runs + double(dense.cells) * dense.cells) + 1e6;
        rf::FullWaveControl eight;
        eight.threads = 8;
        const QList<double> fs{1e9, 2e9, 3e9, 4e9};
        const auto atATime = [&](double memory) {
            rf::setSweepMemory(memory);
            const rf::FullWave sweep = rf::fullWaveOf(mesh, l, stack, ends, fs, 1e-6, &eight);
            return sweep.ok() ? sweep.lines.filter(QStringLiteral("4 frequency(ies) from 1 to 4 GHz")).join(QString()) : why(sweep);
        };
        QString said = atATime(2.5 * each);
        QVERIFY2(said.contains(QLatin1String("2 at a time")), qPrintable(said));
        said = atATime(0.5 * each);
        QVERIFY2(said.contains(QLatin1String("1 at a time")), qPrintable(said));
        said = atATime(0);
        QVERIFY2(rf::automaticSweepMemory() > 4 * each && said.contains(QLatin1String("4 at a time")), qPrintable(said));
        // Automatic's: a quarter of the machine's memory, 1.5 GB at least.
        QCOMPARE(rf::sweepMemory(), rf::automaticSweepMemory());
        QCOMPARE(rf::automaticSweepMemory(), std::max(1.5e9, rf::physicalMemory() / 4));
    }

    // A dense sweep's time with each library there is (rf25_dense.h): a
    // microstrip of some 2000 runs (full: 4000) at 24 frequencies (full:
    // 48), as many at once as the threads allow - Eigen's side by side,
    // one thread each; OpenBLAS's taking turns on all of them; Accelerate's
    // its own way -, and the same one frequency at a time. Skipped unless
    // QUCS_RF25_BENCH is set.
    void benchmarkADenseSweep()
    {
        const QByteArray bench = qgetenv("QUCS_RF25_BENCH").trimmed().toLower();
        if (bench.isEmpty()) QSKIP("QUCS_RF25_BENCH not set");
        const bool full = bench == "full";
        const LuOverridesAway away;
        const rf::Stack stack = grounded(9.8, 254e-6);
        const double length = full ? 6000 : 4000;
        const QList<rf::Conductor> line = {strip(0, 0, length, 250)};
        const rf::Mesh mesh = meshed(line, 8, full ? 18e-6 : 25e-6);
        // (Held dense whatever its size.)
        rf::setDenseLimit(30000);
        const auto limitBack = qScopeGuard([] { rf::setDenseLimit(0); });
        QList<double> fs;
        for (int k = 0; k < (full ? 48 : 24); ++k) fs << 1e9 + k * 0.25e9;
        QList<rf::DenseLu> paths{rf::DenseLu::Eigen};
        if (rf::accelerateLuHere()) paths << rf::DenseLu::Accelerate;
        if (rf::openBlasLuHere()) paths << rf::DenseLu::OpenBlas;
        qInfo("OpenBLAS: %s", rf::openBlasLuHere() ? qPrintable(rf::openBlasLuAbout()) : "not in this build");
        // (One at a time: a sweep's memory that holds none, so one.)
        const auto memoryBack = qScopeGuard([] { rf::setSweepMemory(0); });
        for (const bool oneAtATime : {false, true}) {
            rf::setSweepMemory(oneAtATime ? 1 : 0);
            QString said;
            double eigen = 0;
            for (const rf::DenseLu lu : paths) {
                rf::setDenseLu(lu);
                rf::FullWaveControl control;
                std::atomic_int atOnce{0};
                control.atOnce = &atOnce;
                QElapsedTimer clock;
                clock.start();
                const rf::FullWave fw = rf::fullWaveOf(mesh, line, stack,
                                                       {edgePort(QPointF(0, 125), QString(), QPointF(-1, 0)),
                                                        edgePort(QPointF(length, 125), QString(), QPointF(1, 0))},
                                                       fs, 1e-6, &control);
                const double seconds = double(clock.nsecsElapsed()) * 1e-9;
                QVERIFY2(fw.ok() && !fw.compressed, qPrintable(why(fw)));
                if (lu == rf::DenseLu::Eigen) eigen = seconds;
                if (said.isEmpty())
                    said = QStringLiteral("%1 runs, %2 cells, %3 frequencies, %4 at once:").arg(fw.runs).arg(fw.cells).arg(fs.size())
                               .arg(atOnce.load());
                said += QStringLiteral(" %1 %2 s (%3x; fill %4, LU %5 s a frequency)").arg(rf::denseLuName(lu)).arg(seconds, 0, 'f', 2)
                            .arg(eigen / seconds, 0, 'f', 1).arg(fw.fillSeconds / fs.size(), 0, 'f', 3).arg(fw.luSeconds / fs.size(), 0, 'f', 3);
            }
            qInfo("%s", qPrintable(said));
        }
    }

    // Its system factorized by Accelerate's LAPACK where the build and the
    // macOS have it, by Eigen's elsewhere and as asked (rf25_dense.h): the
    // same S and currents to rounding either way, and whose LU it was and
    // what each frequency's fill and LU took said.
    void theSystemIsFactorizedAlikeEitherWay()
    {
        const LuOverridesAway away;
        const rf::Stack stack = grounded(9.8, 254e-6);
        const QList<rf::Conductor> line = {strip(0, 0, 2000, 250)};
        const QList<double> fs = slowBuild() ? QList<double>{1e9} : QList<double>{1e9, 5e9};
        const auto solve = [&stack, &line, &fs] {
            return rf::fullWaveOf(meshed(line, 2, 200e-6), line, stack,
                                  {edgePort(QPointF(0, 125), QString(), QPointF(-1, 0)), edgePort(QPointF(2000, 125), QString(), QPointF(1, 0))},
                                  fs);
        };
        rf::setDenseLu(rf::DenseLu::Eigen);
        const long long eigenBefore = rf::eigenLuCount();
        const rf::FullWave eigen = solve();
        QCOMPARE(rf::eigenLuCount() - eigenBefore, (long long)fs.size());
        rf::setDenseLu(rf::DenseLu::Automatic);
        const rf::FullWave automatic = solve();
        QVERIFY2(eigen.ok() && automatic.ok(), qPrintable(why(eigen) + why(automatic)));
        QVERIFY(!eigen.compressed && !automatic.compressed);
        QVERIFY(!eigen.accelerated && !eigen.openBlas);
        QCOMPARE(automatic.accelerated, rf::accelerateLuHere());
        // (OpenBLAS's where it is, unless a frequency has fewer than four
        //  threads and OpenBLAS cannot keep to one: Eigen's then.)
        if (rf::accelerateLuHere() || !rf::openBlasLuHere() || rf::openBlasSideBySide())
            QCOMPARE(automatic.openBlas, !rf::accelerateLuHere() && rf::openBlasLuHere());
        QVERIFY2(eigen.fillSeconds > 0 && eigen.luSeconds > 0 && automatic.fillSeconds > 0 && automatic.luSeconds > 0,
                 qPrintable(QStringLiteral("fill %1 and %2 s, LU %3 and %4 s").arg(eigen.fillSeconds).arg(automatic.fillSeconds)
                                .arg(eigen.luSeconds).arg(automatic.luSeconds)));
        double apart = 0, largest = 0, currentApart = 0, currentLargest = 0;
        for (int k = 0; k < fs.size(); ++k) {
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) {
                    apart = std::max(apart, std::abs(eigen.s.at(k).at(i).at(j) - automatic.s.at(k).at(i).at(j)));
                    largest = std::max(largest, std::abs(eigen.s.at(k).at(i).at(j)));
                }
            for (int q = 0; q < 2; ++q)
                for (int r = 0; r < eigen.currents.at(k).at(q).size(); ++r) {
                    currentApart = std::max(currentApart, std::abs(eigen.currents.at(k).at(q).at(r) - automatic.currents.at(k).at(q).at(r)));
                    currentLargest = std::max(currentLargest, std::abs(eigen.currents.at(k).at(q).at(r)));
                }
        }
        QVERIFY2(apart <= 1e-10 * largest, qPrintable(QStringLiteral("S %1 apart, of %2").arg(apart).arg(largest)));
        QVERIFY2(currentApart <= 1e-9 * currentLargest,
                 qPrintable(QStringLiteral("the currents %1 apart, of %2").arg(currentApart).arg(currentLargest)));
    }

    // A filter's shapes drawn touching - one of them with a slanted side,
    // the set gdstk's union alone leaves in two - solve as the outline drawn
    // whole: Z the same to a part in 1e7. The stub lost its line before,
    // S21 -17.2 dB against -0.04 at 2 GHz, passive and reciprocal and with
    // nothing said.
    void shapesDrawnTouchingSolveAsTheOutlineWhole()
    {
        const rf::Stack stack = grounded(2.2, 1.6e-3);
        rf::Processing how;
        how.dropSlivers = false;
        const QPolygonF pad({QPointF(-950, -1200), QPointF(-550, -1600), QPointF(1550, -1600), QPointF(1550, 0), QPointF(-950, 0)});
        QMap<QString, QList<QPolygonF>> drawn;
        drawn[QStringLiteral("M1")] = {QPolygonF(QRectF(0, 0, 3600, 3900)), QPolygonF(QRectF(1600, -2100, 2600, 2100)),
                                       QPolygonF(QRectF(2150, -5200, 100, 3100)), pad};
        QMap<QString, QList<QPolygonF>> whole;
        whole[QStringLiteral("M1")] = {QPolygonF({QPointF(-950, -1200), QPointF(-550, -1600), QPointF(1550, -1600), QPointF(1550, 0),
                                                  QPointF(1600, 0), QPointF(1600, -2100), QPointF(2150, -2100), QPointF(2150, -5200),
                                                  QPointF(2250, -5200), QPointF(2250, -2100), QPointF(4200, -2100), QPointF(4200, 0),
                                                  QPointF(3600, 0), QPointF(3600, 3900), QPointF(0, 3900), QPointF(0, 0), QPointF(-950, 0)})};
        rf::MeshSettings settings;
        settings.cellsAcross = 3;
        const QList<rf::FullWavePort> ports = {edgePort(QPointF(-950, -800), QString(), QPointF(-1, 0)),
                                               edgePort(QPointF(4200, -1050), QString(), QPointF(1, 0))};
        QList<rf::FullWave> solved;
        for (const auto* shapes : {&drawn, &whole}) {
            const rf::Processed done = rf::processShapes(*shapes, {}, how, stack);
            QCOMPARE(done.conductors.size(), 1);
            const rf::Mesh mesh = rf::meshOf(done.conductors, settings, stack, 3e9);
            QVERIFY2(mesh.ok() && mesh.warnings.isEmpty(), qPrintable((mesh.problems + mesh.warnings).join(" | ")));
            solved << rf::fullWaveOf(mesh, done.conductors, stack, ports, {2e9});
            QVERIFY2(solved.last().ok(), qPrintable(solved.last().problems.join(" | ")));
        }
        // (To 1e-7: the join moves the outline by the union's nanometre, which
        //  is 3e-9 of Z here; the stub cut off is all of it.)
        const Matrix2 a = zOf(solved.at(0), 0), b = zOf(solved.at(1), 0);
        QVERIFY2((a - b).norm() <= 1e-7 * b.norm(), qPrintable(QStringLiteral("|dZ| %1 of %2").arg((a - b).norm()).arg(b.norm())));
        // And its S21 is a through's, not a stub's cut off.
        const std::complex<double> s21 = 2.0 * a(1, 0) * 50.0 / ((a(0, 0) + 50.0) * (a(1, 1) + 50.0) - a(0, 1) * a(1, 0));
        QVERIFY2(std::abs(s21) > 0.9, qPrintable(QString::number(std::abs(s21))));
        // Unmerged, a line cut along a slant is still one line: its two
        // pieces meet along the slant, cell for cell, a through's S21 and
        // no warning.
        rf::Conductor left, right;
        left.layer = right.layer = QStringLiteral("M1");
        left.outline = QPolygonF({QPointF(0, 0), QPointF(10000, 0), QPointF(12000, 4000), QPointF(0, 4000)});
        right.outline = QPolygonF({QPointF(10000, 0), QPointF(30000, 0), QPointF(30000, 4000), QPointF(12000, 4000)});
        const QList<rf::FullWavePort> ends = {edgePort(QPointF(0, 2000), QString(), QPointF(-1, 0)),
                                              edgePort(QPointF(30000, 2000), QString(), QPointF(1, 0))};
        const rf::FullWave slant = rf::fullWaveOf(rf::meshOf({left, right}, settings, stack, 3e9), {left, right}, stack, ends, {2e9});
        QVERIFY2(slant.ok() && slant.warnings.isEmpty(), qPrintable((slant.problems + slant.warnings).join(" | ")));
        const Matrix2 zs = zOf(slant, 0);
        const std::complex<double> through = 2.0 * zs(1, 0) * 50.0 / ((zs(0, 0) + 50.0) * (zs(1, 1) + 50.0) - zs(0, 1) * zs(1, 0));
        QVERIFY2(std::abs(through) > 0.9, qPrintable(QString::number(std::abs(through))));
        // Two shapes over each other, unmerged: the mesh refuses them, as
        // overlapping - solved, they shared no cell's edge and the overlap
        // was meshed twice, warned of alone, until 18 November.
        const QList<rf::Conductor> overlapping = {strip(0, 0, 20000, 4000), strip(9000, 700, 21000, 3300)};
        const rf::Mesh apart = rf::meshOf(overlapping, settings, stack, 3e9);
        QVERIFY2(!apart.ok() && says(apart.problems, "2 shapes on M1 overlap"), qPrintable(apart.problems.join(" | ")));
    }


    // GMRES keeps its hold as the mesh is refined: a comb of 1 µm fingers in
    // 1 µm gaps, sixteen cells across them, held compressed, converges at
    // 100 GHz in a few dozen iterations - 1253 with the near field's
    // preconditioner reaching the touching cells alone, and on the
    // twelve-finger comb none at all past ten across.
    // Its bar is told how far GMRES has got. A
    // GMRES held near its limit says so; held short of its residual, every
    // frequency is still solved, and each says it is near, not exact.
    void gmresKeepsItsHoldAsTheMeshIsRefined()
    {
        if (slowBuild()) QSKIP("a compressed solve of 21 000 unknowns: Release only");
        const rf::Stack stack = grounded(4.1, 4e-6);
        QList<rf::Conductor> comb = {strip(0, -3, 7, 3), strip(0, 12, 7, 3)};
        for (int i = 0; i < 4; ++i) comb << (i % 2 == 0 ? strip(2 * i, 0, 1, 11) : strip(2 * i, 1, 1, 11));
        rf::MeshSettings how;
        how.cellsAcross = 16;
        const rf::Mesh mesh = rf::meshOf(comb, how, stack, 100e9);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        const QList<rf::FullWavePort> ports = {edgePort(QPointF(3.5, -3), QString(), QPointF(0, -1)),
                                               edgePort(QPointF(3.5, 15), QString(), QPointF(0, 1))};
        std::atomic_int iterations{0};
        std::atomic<double> residual{0};
        rf::FullWaveControl control;
        control.matrix = rf::FullWaveControl::Matrix::Compressed;
        control.gmresIterations = &iterations;
        control.gmresResidual = &residual;
        const rf::FullWave w = rf::fullWaveOf(mesh, comb, stack, ports, {100e9}, 1e-6, &control);
        QVERIFY2(w.ok() && w.compressed, qPrintable(w.problems.join(" | ")));
        qWarning("%lld cells: %d GMRES iterations at most, residual %.2g", mesh.cells.size(), w.iterations, w.residual);
        QVERIFY2(w.iterations > 0 && w.iterations <= 60, qPrintable(QString::number(w.iterations)));
        QVERIFY2(w.warnings.isEmpty(), qPrintable(w.warnings.join(" | ")));
        QVERIFY2(iterations.load() >= 1 && iterations.load() <= w.iterations && residual.load() > 0,
                 qPrintable(QStringLiteral("%1 %2").arg(iterations.load()).arg(residual.load())));
        // Its limit just past what it needs: said to be near it.
        rf::FullWaveControl tight;
        tight.matrix = rf::FullWaveControl::Matrix::Compressed;
        tight.mostIterations = w.iterations + 1;
        const rf::FullWave near = rf::fullWaveOf(mesh, comb, stack, ports, {100e9}, 1e-6, &tight);
        QVERIFY2(near.ok() && near.warnings.size() == 1 && near.warnings.first().contains(QStringLiteral("near its limit")),
                 qPrintable((near.problems + near.warnings).join(" | ")));
        // Short of it, at two frequencies: both solved, both said near.
        tight.mostIterations = std::max(1, w.iterations / 2);
        const rf::FullWave shortOf = rf::fullWaveOf(mesh, comb, stack, ports, {50e9, 100e9}, 1e-6, &tight);
        QVERIFY2(shortOf.ok() && shortOf.z.size() == 2, qPrintable(shortOf.problems.join(" | ")));
        QVERIFY2(shortOf.warnings.size() == 2 && shortOf.warnings.at(1).contains(QStringLiteral("stopped short of its residual")),
                 qPrintable(shortOf.warnings.join(" | ")));
        // And its S near the converged one's.
        const Matrix2 a = zOf(w, 0), b = zOf(shortOf, 1);
        QVERIFY2((a - b).norm() < 1e-3 * a.norm(), qPrintable(QStringLiteral("%1 of %2").arg((a - b).norm()).arg(a.norm())));
    }


    // A MOM comb of 1 µm metal in 1 µm gaps solved as its two faces holds the
    // charge on its side walls, which face each other across the gaps: 31.94
    // fF at six cells across, Palace's 31.8 within 0.5 % (the lumped 2D
    // capacitance it had before, 31.40), its rise from 1 to 100 GHz within
    // 1 % of Palace's 1.135. Without the walls it read 25.1 fF, 21 % under.
    // (The quasi-static solve and the thin limit are
    // the two functions after it: the three were one, past QtTest's 300 s on
    // CI's macOS 15 runner.) Not where Eigen's LU factorizes the near field
    // the compressed solve is preconditioned with - before macOS 26 (CI's
    // runner has 15), on Linux, or chosen: its fill took the process to
    // 6.7 GB on an M2 Ultra (3.7 by Accelerate's), and on CI's runner of
    // 7 GB, beside the other tests, it swapped for 800 s and more until
    // ctest's 900 s ended it, the tests beside it twice as slow.
    void theSideWallsChargeIsInAThickCombsCapacitance()
    {
        if (slowBuild()) QSKIP("compressed solves of 45 000 unknowns: Release only");
        if (!qucs_s::fem::acceleratedLu())
            QSKIP(qPrintable(QStringLiteral("Eigen's LU (%1): the near field's fill takes 6.7 GB")
                                 .arg(qucs_s::fem::acceleratedLuHindrance().isEmpty() ? QStringLiteral("chosen") : qucs_s::fem::acceleratedLuHindrance())));
        const QList<rf::Conductor> c = momComb();
        rf::MeshSettings how;
        how.cellsAcross = 6;
        const rf::Stack thick = combStack(1e-6, true);
        const rf::Mesh mesh = rf::meshOf(c, how, thick, 100e9);
        rf::FullWaveControl control;
        control.matrix = rf::FullWaveControl::Matrix::Compressed;
        const rf::FullWave w = rf::fullWaveOf(mesh, c, thick, combPorts(), {1e9, 100e9}, 1e-6, &control);
        QVERIFY2(w.ok(), qPrintable(w.problems.join(" | ")));
        const double c1 = combCapacitance(w, 0, 1e9), c100 = combCapacitance(w, 1, 100e9);
        qWarning("two faces: C %.3f fF at 1 GHz, %.3f at 100 GHz, the rise %.4f", c1 * 1e15, c100 * 1e15, c100 / c1);
        // (The more room the walls' tie has - wallBudget(), a 16th of the
        //  memory -, the more of the facing walls' panels it keeps, and the
        //  nearer its C to the 3D limit, some 32.8 fF - a Multiphysics 3D
        //  solve refined until it settled, the quasi-static solve's 32.53:
        //  31.94 in 512 MB, 32.37 in 4 GB.)
        QVERIFY2(c1 > 0.99 * 31.8e-15 && c1 < 1.01 * 32.8e-15, qPrintable(QString::number(c1 * 1e15)));
        if (rf::wallBudget() >= 4e9)
            QVERIFY2(std::abs(c1 / 32.8e-15 - 1) < 0.02, qPrintable(QStringLiteral("%1 fF in %2 GB").arg(c1 * 1e15).arg(rf::wallBudget() / 1e9)));
        QVERIFY2(std::abs(c100 / c1 - 1.135) < 0.01 * 1.135, qPrintable(QString::number(c100 / c1)));
        QVERIFY2(std::any_of(w.lines.begin(), w.lines.end(), [](const QString& l) { return l.contains(QStringLiteral("charge where a wall faces another's across a narrow gap")); }),
                 qPrintable(w.lines.join(" | ")));
    }

    // The same comb's quasi-static solve, the full wave's at 1 GHz within
    // 0.6 % (at three cells across). Its walls facing across the gaps are
    // cells of their own (rf25_static.h's facingWalls()), which hold the C
    // across them as the mesh is refined - 32.53, 32.49 and 32.56 fF at
    // three, four and six across -, and so are the full wave's, tied to
    // their edge cells' faces: 32.38 here. Spread over their edge cells by
    // area, as the quasi-static solve's once were, they read 32.12, 1.3 %
    // under.
    //
    // Which is right: Multiphysics 3D's electrostatics of the comb as drawn
    // (second order, the box eight times the metal's height out), its C
    // falling to its limit as the mesh is refined - 33.05, 32.92 fF at one
    // and two elements across a gap, the metal's micrometre in sixteen
    // layers (in thirty-two, 33.047 at one across); finer across the gaps,
    // 0.06 fF less again - reaches some 32.8 fF. The quasi-static 32.53 is
    // within 1 % of it, the full wave's 32.38 within 1.3 %; Palace's 31.8
    // is 3 % under it (the full wave's spread walls read 32.12 here and
    // 31.94 at six across, 2-3 % under).
    void aThickCombsQuasiStaticSolveIsItsFullWave()
    {
        if (slowBuild()) QSKIP("compressed solves of 45 000 unknowns: Release only");
        const QList<rf::Conductor> c = momComb();
        rf::MeshSettings coarse;
        coarse.cellsAcross = 3;
        const rf::Stack thick = combStack(1e-6, true);
        rf::FullWaveControl control;
        control.matrix = rf::FullWaveControl::Matrix::Compressed;
        const rf::Mesh mesh3 = rf::meshOf(c, coarse, thick, 100e9);
        const rf::FullWave w3 = rf::fullWaveOf(mesh3, c, thick, combPorts(), {1e9}, 1e-6, &control);
        // (Its 7,804 charges compressed: dense they took 38 s of the test's
        //  57, the same C to the fourth figure in 7.)
        rf::ExtractControl ec;
        ec.mostDense = 2000;
        const rf::Extraction e = rf::extract(mesh3, c, thick, 1e-6, {}, &ec);
        QVERIFY2(w3.ok() && e.ok() && e.c.size() == 2, qPrintable((w3.problems + e.problems).join(" | ")));
        qInfo("three across: quasi-static %.3f fF, full wave %.3f; the near field's P %.0f terms over %d cells",
              e.c.at(0).at(1) * 1e15, combCapacitance(w3, 0, 1e9) * 1e15, w3.nearTerms, w3.cells);
        QVERIFY2(std::abs(e.c.at(0).at(1) - combCapacitance(w3, 0, 1e9)) < 0.006 * e.c.at(0).at(1),
                 qPrintable(QStringLiteral("%1 against %2").arg(e.c.at(0).at(1)).arg(combCapacitance(w3, 0, 1e9))));
        // Its facing walls' panels tie its edge cells together in the near
        // field's P only where they are near: tied there between every two,
        // its 4700 cells' P held 2.62 million terms where it holds 0.40, the
        // LU filled in from them, and a comb beside 44 posts took 7.3 GB.
        QVERIFY2(w3.nearTerms > 0 && w3.nearTerms < 150.0 * w3.cells, qPrintable(QStringLiteral("%1 terms over %2 cells").arg(w3.nearTerms).arg(w3.cells)));
    }

    // In the thin limit the comb's two faces 0.01 µm apart are the sheet,
    // which never converged as two faces: within 0.1 % of it, and within 1 %
    // of Palace's 14.45 fF.
    void aThinCombsTwoFacesAreItsSheet()
    {
        if (slowBuild()) QSKIP("compressed solves of 45 000 unknowns: Release only");
        const QList<rf::Conductor> c = momComb();
        rf::MeshSettings how;
        how.cellsAcross = 6;
        rf::FullWaveControl control;
        control.matrix = rf::FullWaveControl::Matrix::Compressed;
        const rf::Stack film = combStack(0.01e-6, true), sheet = combStack(0, false);
        const rf::FullWave wf = rf::fullWaveOf(rf::meshOf(c, how, film, 100e9), c, film, combPorts(), {1e9}, 1e-6, &control);
        const rf::FullWave ws = rf::fullWaveOf(rf::meshOf(c, how, sheet, 100e9), c, sheet, combPorts(), {1e9}, 1e-6, &control);
        QVERIFY2(wf.ok() && ws.ok(), qPrintable((wf.problems + ws.problems).join(" | ")));
        const double cf = combCapacitance(wf, 0, 1e9), cs = combCapacitance(ws, 0, 1e9);
        qWarning("0.01 µm two faces %.3f fF, the sheet %.3f", cf * 1e15, cs * 1e15);
        // (14.73 fF with the edge's profile - the plan's phase 5 -, Palace's
        //  14.45 within 2.5 %: each cell's charge even read 14.365, and on a
        //  square plate that charge is 2.7 % under its limit at six across,
        //  where the profile's is 0.5 %.)
        QVERIFY2(std::abs(cf - cs) < 1e-3 * cs && std::abs(cf - 14.45e-15) < 0.025 * 14.45e-15,
                 qPrintable(QStringLiteral("%1 %2").arg(cf * 1e15).arg(cs * 1e15)));
        QVERIFY2(std::any_of(wf.lines.begin(), wf.lines.end(), [](const QString& l) { return l.contains(QStringLiteral("is solved as a sheet")); }),
                 qPrintable(wf.lines.join(" | ")));
    }

    // Two ports whose returns are tied to the same conductors hold at a low
    // frequency: a coplanar line's coplanar
    // ports at both its ends, or ports each returning through terminals on
    // both its grounds. Each port was a column against each return, every
    // column holding the signal's charge term - 10^12 Ohm at 1 Hz, in every
    // term alike - and tied as (B^T Z^-1 B)^-1 that inverse lost what lay
    // below it: C at 1 Hz 234 % off, at 10 Hz 10^13 times, two terminals'
    // 10^59, at 1 kHz 0.4 % dense and 5.5 % compressed, with nothing said.
    // Solved as each port's first column and its others less it, the
    // signal's term in the first alone, and tied as a Schur complement
    // (Context::basis): C at every frequency its megahertz one to the line's
    // own dispersion, and its quasi-static solve's with the grounds tied;
    // and a line shorted to both grounds at its middle, an inductance, its L
    // at 1 Hz its megahertz one (its ports through terminals: one conductor,
    // a coplanar port finds no return beside it), compressed too since 19
    // November.
    void twoPortsTiedToTheSameReturnsHoldAtALowFrequency()
    {
        const rf::Stack st = grounded(9.8, 200e-6, 0, 0, 5.8e7);
        const QString m1 = QStringLiteral("M1");
        const double l = 1000;
        const QList<rf::Conductor> cpw = {on(m1, 0, -50, l, 100), on(m1, 0, 100, l, 250), on(m1, 0, -350, l, 250)};
        // (Shorted: the line and its grounds one outline, joined across both
        //  gaps at its middle by 50 µm of metal.)
        rf::Conductor joined;
        joined.layer = m1;
        joined.outline = QPolygonF({QPointF(0, -350), QPointF(l, -350), QPointF(l, -100), QPointF(525, -100), QPointF(525, -50), QPointF(l, -50),
                                    QPointF(l, 50), QPointF(525, 50), QPointF(525, 100), QPointF(l, 100), QPointF(l, 350), QPointF(0, 350),
                                    QPointF(0, 100), QPointF(475, 100), QPointF(475, 50), QPointF(0, 50), QPointF(0, -50), QPointF(475, -50),
                                    QPointF(475, -100), QPointF(0, -100)});
        const QList<rf::Conductor> shorted{joined};
        const QList<double> fs{1, 100, 1e4, 1e6};
        const auto ports = [&](bool terminals) {
            QList<rf::FullWavePort> out = {edgePort(QPointF(0, 0), m1, QPointF(-1, 0)), edgePort(QPointF(l, 0), m1, QPointF(1, 0))};
            for (rf::FullWavePort& p : out) {
                if (!terminals) {
                    p.coplanar = true;
                    continue;
                }
                p.terminals = true;
                for (const double y : {150.0, -150.0}) {
                    rf::PortTerminal t;
                    t.name = y > 0 ? QStringLiteral("T") : QStringLiteral("U");
                    t.at = QPointF(p.at.x(), y);
                    t.metal = m1;
                    t.face = true;
                    t.facing = p.facing;
                    p.returns << t;
                }
            }
            return out;
        };
        // The open line's C against the quasi-static solve's, its grounds tied
        // - a node of their own, floating over the plane - and the signal
        // against them: what the tie is, whatever the frequency.
        double tiedC = 0;
        {
            const rf::Extraction e = rf::extract(meshed(cpw, 3, 100e-6), cpw, st);
            QVERIFY2(e.ok() && e.maxwell.size() == 3, qPrintable(e.problems.join(" | ")));
            Eigen::Matrix2d m;
            m(0, 0) = e.maxwell[0][0];
            m(0, 1) = m(1, 0) = e.maxwell[0][1] + e.maxwell[0][2];
            m(1, 1) = e.maxwell[1][1] + e.maxwell[1][2] + e.maxwell[2][1] + e.maxwell[2][2];
            const Eigen::Matrix2d inverse = m.inverse();
            tiedC = 1 / (inverse(0, 0) - 2 * inverse(0, 1) + inverse(1, 1));
        }
        for (const bool open : {true, false}) {
            const QList<rf::Conductor>& c = open ? cpw : shorted;
            const rf::Mesh mesh = meshed(c, 3, 100e-6);
            for (const bool terminals : {false, true}) {
                // (Shorted, its three strips one conductor: a coplanar port
                //  finds no return beside it, and says so.)
                if (!open && !terminals) continue;
                QList<rf::FullWave> w;
                for (const bool compressed : {false, true}) {
                    rf::FullWaveControl control;
                    control.matrix = compressed ? rf::FullWaveControl::Matrix::Compressed : rf::FullWaveControl::Matrix::Dense;
                    control.threads = 1;
                    w << rf::fullWaveOf(mesh, c, st, ports(terminals), fs, 1e-6, &control);
                    QVERIFY2(w.last().ok(), qPrintable(why(w.last())));
                    // (C of an open line, L of a shorted one, each term's at
                    //  every frequency against its megahertz one.)
                    const auto value = [open](Complex z, double f) { return open ? -1 / (2 * M_PI * f * z.imag()) : z.imag() / (2 * M_PI * f); };
                    // (Compressed and shorted, at 1 Hz - its charges' term
                    //  10^25 times its currents' - GMRES with the charges as
                    //  unknowns fell short and the eliminated system answered,
                    //  said; held since the near field is factorized as the
                    //  loop-tree basis's blocks - the floating structures of
                    //  19 November -, never falling short.)
                    const int from = 0;
                    QVERIFY2(!says(w.last().lines, "fell short of its residual"), qPrintable(w.last().lines.join(" | ")));
                    double worst = 0;
                    for (int k = from; k < fs.size(); ++k)
                        for (int i = 0; i < 2; ++i)
                            for (int j = 0; j < 2; ++j)
                                worst = std::max(worst, std::abs(value(w.last().z[k][i][j], fs[k]) / value(w.last().z.last()[i][j], fs.last()) - 1));
                    qWarning("%s, %s, %s: %s %.4f %s at 1 MHz, every term within %.2e of it from %g Hz", open ? "open" : "shorted at its middle",
                             terminals ? "two terminals" : "coplanar", compressed ? "compressed" : "dense", open ? "C11" : "L11",
                             value(w.last().z.last()[0][0], fs.last()) * (open ? 1e15 : 1e12), open ? "fF" : "pH", worst, fs.at(from));
                    QVERIFY2(worst < 1e-8, qPrintable(QString::number(worst)));
                    if (open) {
                        const double c11 = value(w.last().z.last()[0][0], fs.last());
                        qWarning("   C11 %.4f fF, the quasi-static solve's with its grounds tied %.4f (%+.2f %%)", c11 * 1e15, tiedC * 1e15, 100 * (c11 / tiedC - 1));
                        QVERIFY2(std::abs(c11 / tiedC - 1) < 2e-3, qPrintable(QStringLiteral("%1 against %2").arg(c11).arg(tiedC)));
                    }
                    // (Its returns alike, either side: half its current each.)
                    if (terminals)
                        QVERIFY2(says(w.last().lines, "current comes back 50.0 % through T, 50.0 % through U"), qPrintable(w.last().lines.join(" | ")));
                    for (int k = from; k < fs.size(); ++k) {
                        const Matrix2 zk = zOf(w.last(), k);
                        const double asymmetry = std::abs(zk(0, 1) - zk(1, 0)) / zk.cwiseAbs().maxCoeff();
                        QVERIFY2(asymmetry < 1e-6, qPrintable(QStringLiteral("%1 at %2 Hz").arg(asymmetry).arg(fs.at(k))));
                    }
                }
                // (Each frequency apart: one gap over the sweep is its 1 Hz
                //  terms', 10^6 times its megahertz ones.)
                for (int k = open ? 0 : 1; k < fs.size(); ++k) {
                    const double apart = gapOf({w.at(0).z.at(k)}, {w.at(1).z.at(k)});
                    QVERIFY2(apart < 1e-4, qPrintable(QStringLiteral("dense and compressed %1 apart at %2 Hz").arg(apart).arg(fs.at(k))));
                }
            }
        }
    }

    // A port's returns tied to each other elsewhere - grounds on vias to the
    // plane - carry a loop's current round between them besides the port's,
    // and the columns' currents were said as shares of its return: thousands
    // of times the port's current on each, or 78 % and 178 %. Their shares'
    // sizes past one are twice the least that loop's current can be
    // (returnsCirculating()); past a quarter of an ampere for each into the
    // port, said as such, the shares not.
    void aPortsReturnsCarryingALoopsCurrentAreNotSaidAsItsShares()
    {
        rf::FullWave w;
        w.frequencies = {1e9, 2e9};
        w.portNames = {QStringLiteral("P1"), QStringLiteral("P2")};
        w.returnsOf = {{{QStringLiteral("G1"), 4, rf::Complex(0.5, 0)}, {QStringLiteral("G2"), 4, rf::Complex(0.5, 0)}},
                       {{QStringLiteral("G1"), 4, rf::Complex(-0.78, 0)}, {QStringLiteral("G2"), 4, rf::Complex(1.78, 0)}}};
        QCOMPARE(rf::returnsCirculating(w.returnsOf.at(0)), 0.0);
        QVERIFY(std::abs(rf::returnsCirculating(w.returnsOf.at(1)) - 0.78) < 1e-12);
        const QStringList said = rf::returnSharesOf(w);
        QCOMPARE(said.size(), 2);
        QVERIFY2(said.at(0) == QStringLiteral("At 2 GHz P1's current comes back 50.0 % through G1, 50.0 % through G2."), qPrintable(said.at(0)));
        QVERIFY2(said.at(1).startsWith(QStringLiteral("At 2 GHz P2's returns carry at least 0.78 A round between them for each ampere into it"))
                     && said.at(1).contains(QStringLiteral("0.78 A on G1, 1.78 A on G2")) && !said.at(1).contains(QStringLiteral("%")),
                 qPrintable(said.at(1)));
    }

    // An edge port stands on the edge it drives:
    // the nearest edge was taken however far, so that a port 4
    // mm off a strip drove its face, one in its middle its whole 1000 µm
    // long side - faceWidths 1000 -, one facing the wrong way its other
    // end, and nothing was said. Off every shape, or on an edge facing
    // otherwise, it is refused; inside one, on none of its edges, it drives
    // the one cell nearest, said; on an edge, a thousandth of its length
    // off it, as before.
    void anEdgePortStandsOnTheEdgeItDrives()
    {
        const rf::Stack st = grounded(9.8, 100e-6);
        const QList<rf::Conductor> c{strip(0, 0, 1000, 50)};
        const rf::Mesh mesh = meshed(c, 4, 50e-6);
        const auto solve = [&](QPointF at, QPointF facing = QPointF()) {
            return rf::fullWaveOf(mesh, c, st, {edgePort(at, QString(), facing), edgePort(QPointF(1000, 25))}, {1e9});
        };
        const rf::FullWave on = solve(QPointF(0, 25));
        QVERIFY2(on.ok() && on.warnings.isEmpty(), qPrintable(why(on) + on.warnings.join(" | ")));
        QCOMPARE(on.faceWidths.value(0), 50.0);
        const rf::FullWave hair = solve(QPointF(0.01, 25));
        QVERIFY2(hair.ok() && hair.warnings.isEmpty() && gapOf(hair.z, on.z) == 0, qPrintable(why(hair) + hair.warnings.join(" | ")));
        const rf::FullWave off = solve(QPointF(-3000, 25));
        QVERIFY2(!off.ok() && says(off.problems, "is on no conductor: put it on the edge it is to drive") && off.problems.join(' ').contains(QStringLiteral("P1, at -3000, 25 µm")),
                 qPrintable(why(off)));
        const rf::FullWave wrong = solve(QPointF(0, 25), QPointF(1, 0));
        QVERIFY2(!wrong.ok() && says(wrong.problems, "is on an edge that does not face the way it is said to"), qPrintable(why(wrong)));
        const rf::FullWave inside = solve(QPointF(500, 25));
        QVERIFY2(inside.ok() && says(inside.warnings, "is inside a conductor, on none of its edges: it drives the one cell nearest"),
                 qPrintable(why(inside) + inside.warnings.join(" | ")));
        QVERIFY2(says(inside.portsSaid, "is on no face, and drives the one cell nearest"), qPrintable(inside.portsSaid.join(" | ")));
    }

    // Cells on a layer the stack has not, or on a dielectric, are said as
    // such: the full wave said "no two cells of the mesh share an edge...
    // mesh the layout more finely" where the quasi-static solve said which.
    void aCellOnALayerTheStackHasNotIsSaid()
    {
        const QList<rf::Conductor> c{strip(0, 0, 600, 50)};
        const rf::Mesh mesh = meshed(c, 4, 50e-6);
        rf::Stack none = grounded(4, 100e-6);
        none.layers.removeLast();
        const rf::FullWave w = rf::fullWaveOf(mesh, c, none, {edgePort(QPointF(0, 25)), edgePort(QPointF(600, 25))}, {1e9});
        QVERIFY2(!w.ok() && says(w.problems, "The stack has no layer M1, which the mesh has cells on"), qPrintable(why(w)));
        rf::Stack dielectric = grounded(4, 100e-6);
        dielectric.layers.last().kind = rf::Layer::Dielectric;
        dielectric.layers.last().thickness = 1e-6;
        const rf::FullWave d = rf::fullWaveOf(mesh, c, dielectric, {edgePort(QPointF(0, 25)), edgePort(QPointF(600, 25))}, {1e9});
        QVERIFY2(!d.ok() && says(d.problems, "M1 is a dielectric of the stack"), qPrintable(why(d)));
    }

    // And their Z's real parts, and S, at 1 Hz on longer lines: of two ports
    // whose returns are on the same two conductors, the current round both
    // ports' ties, along one ground and back along the other, is a loop of
    // the line's jwL - as a difference of the returns' two differences of
    // 10^12 Ohm each it was their rounding, a 2 mm line's Z at 1 Hz dense
    // with real parts as large as itself and S21 nought (on 18 November,
    // after its own fix). The loop a column of its own
    // (columnBasis()): Re Z within 10^-9 of |Z|, dense and compressed, and
    // dense S21 the line's through. (Compressed, S21 at 1 Hz wants Z11 - Z21
    // to 10^-11 of Z, past GMRES's residual: said, not held here.)
    void twoPortsTiedToTheSameReturnsHoldTheirRealPartsAtAHertz()
    {
        const rf::Stack st = grounded(9.8, 200e-6, 0, 0, 5.8e7);
        const QString m1 = QStringLiteral("M1");
        const QList<double> fs{1, 100};
        for (const double l : {2000.0, 4000.0})
            for (const bool compressed : {false, true}) {
                const QList<rf::Conductor> cpw = {on(m1, 0, -50, l, 100), on(m1, 0, 100, l, 250), on(m1, 0, -350, l, 250)};
                QList<rf::FullWavePort> ports = {edgePort(QPointF(0, 0), m1, QPointF(-1, 0)), edgePort(QPointF(l, 0), m1, QPointF(1, 0))};
                for (rf::FullWavePort& p : ports) p.coplanar = true;
                rf::FullWaveControl control;
                control.matrix = compressed ? rf::FullWaveControl::Matrix::Compressed : rf::FullWaveControl::Matrix::Dense;
                control.threads = 1;
                const rf::FullWave w = rf::fullWaveOf(meshed(cpw, 3, 100e-6), cpw, st, ports, fs, 1e-6, &control);
                QVERIFY2(w.ok(), qPrintable(why(w)));
                for (int k = 0; k < fs.size(); ++k) {
                    const Matrix2 z = zOf(w, k);
                    const double real = z.real().cwiseAbs().maxCoeff() / z.cwiseAbs().maxCoeff();
                    qWarning("%g µm, %s, %g Hz: Re Z within %.2e of |Z|, |S21| %.6f", l, compressed ? "compressed" : "dense", fs.at(k), real,
                             std::abs(w.s.at(k).at(1).at(0)));
                    QVERIFY2(real < 1e-9, qPrintable(QString::number(real)));
                    if (!compressed) QVERIFY2(std::abs(w.s.at(k).at(1).at(0)) > 0.999, qPrintable(QString::number(std::abs(w.s.at(k).at(1).at(0)))));
                }
            }
    }

    // Conductors that all float, compressed at a low frequency: a
    // ground-signal-signal-ground
    // line with no plane under it, every conductor floating, and a MIM's two
    // plates, neither on a via. The near field's LU, in the runs' own basis,
    // gave loops' currents that were the rounding of its cells' P / jw -
    // the line's GMRES lost at 10 kHz, its true residual 3.7 after 300
    // iterations and the eliminated system's no better in 3000; the MIM
    // short at 1 kHz and below, solved with its charges eliminated and said
    // to be past its limit. The near field now factorized as the loop-tree
    // basis's blocks (solveCompressed()): both converge with the charges as
    // unknowns of their own from 1 kHz down to 1 Hz, in as many iterations
    // at each - some 45 and 20 -, the line's Z the dense one's to 10^-6 and
    // the MIM's C to 10^-4 - the compressed matrix's own tolerance -, nothing
    // said of the low-frequency limit or of GMRES.
    void conductorsThatAllFloatConvergeCompressedAtAHertz()
    {
        const QList<double> fs{1e3, 1};
        const auto check = [](const char* what, const rf::FullWave& dense, const rf::FullWave& squeezed) -> QString {
            if (!dense.ok() || !squeezed.ok()) return why(dense) + why(squeezed);
            if (!says(squeezed.lines, "loops and a tree") || says(squeezed.lines, "fell short"))
                return QStringLiteral("%1: %2").arg(what, squeezed.lines.join(" | "));
            // (S at such frequencies said not to the digits, as of any line:
            //  Z's terms against the ports' reference; and a metal of no
            //  thickness with a conductivity, lossless here. Nothing else.)
            for (const QString& x : squeezed.warnings)
                if (!x.contains(QStringLiteral("S there is not to the digits")) && !x.contains(QStringLiteral("a conductivity but no thickness")))
                    return QStringLiteral("%1: %2").arg(what, x);
            for (const rf::FullWave* w : {&dense, &squeezed})
                if (says(w->warnings, "past its low-frequency limit") || says(w->warnings, "a coil may read as an open"))
                    return QStringLiteral("%1: %2").arg(what, w->warnings.join(" | "));
            return {};
        };
        {
            rf::Stack st = grounded(9.8, 200e-6, 0, 0, 5.8e7);
            st.layers.removeFirst();
            const double l = 1000;
            const QList<rf::Conductor> c = gssg(l);
            const rf::Mesh mesh = meshed(c, 3, 100e-6);
            QList<rf::FullWave> ways;
            for (const auto matrix : {rf::FullWaveControl::Matrix::Dense, rf::FullWaveControl::Matrix::Compressed}) {
                rf::FullWaveControl control;
                control.matrix = matrix;
                control.threads = 1;
                ways << rf::fullWaveOf(mesh, c, st, gssgPorts(l, false), fs, 1e-6, &control);
            }
            // (Some 45 iterations at each frequency and port.)
            qWarning("GSSG with no plane, compressed: at most %d iterations", ways.at(1).iterations);
            QVERIFY2(ways.at(1).iterations < 60, qPrintable(QString::number(ways.at(1).iterations)));
            const QString bad = check("GSSG", ways.at(0), ways.at(1));
            QVERIFY2(bad.isEmpty(), qPrintable(bad));
            for (int k = 0; k < fs.size(); ++k) {
                double most = 0, apart = 0;
                for (int i = 0; i < 4; ++i)
                    for (int j = 0; j < 4; ++j) {
                        most = std::max(most, std::abs(ways.at(0).z[k][i][j]));
                        apart = std::max(apart, std::abs(ways.at(1).z[k][i][j] - ways.at(0).z[k][i][j]));
                    }
                qWarning("GSSG with no plane at %g Hz: compressed Z within %.2e of dense", fs.at(k), apart / most);
                QVERIFY2(apart < 1e-6 * most, qPrintable(QStringLiteral("%1 Hz: %2").arg(fs.at(k)).arg(apart / most)));
            }
        }
        {
            rf::Stack st = grounded(4.1, 5e-6);
            rf::Layer gap;
            gap.kind = rf::Layer::Dielectric;
            gap.name = QStringLiteral("MIM");
            gap.tag = QStringLiteral("mim");
            gap.thickness = 40e-9;
            gap.epsr = 6.892;
            rf::Layer top = st.layers.at(2);
            top.name = QStringLiteral("M2");
            top.tag = QStringLiteral("m2");
            rf::Layer over;
            over.kind = rf::Layer::Dielectric;
            over.name = QStringLiteral("OX");
            over.tag = QStringLiteral("ox");
            over.thickness = 2e-6;
            over.epsr = 4.1;
            st.layers << gap << top << over;
            rf::Conductor plate = strip(0, 0, 10, 10);
            plate.layer = QStringLiteral("M2");
            const QList<rf::Conductor> both{strip(-0.6, -0.6, 11.2, 11.2), plate};
            rf::MeshSettings how;
            how.maximum = 1.25e-6;
            how.cellsAcross = 0;
            const rf::Mesh mesh = rf::meshOf(both, how, st, 1e9);
            QList<rf::FullWave> ways;
            for (const auto matrix : {rf::FullWaveControl::Matrix::Dense, rf::FullWaveControl::Matrix::Compressed}) {
                rf::FullWaveControl control;
                control.matrix = matrix;
                control.threads = 1;
                ways << rf::fullWaveOf(mesh, both, st, {internalPort(QPointF(5, 5), QStringLiteral("M2"), QStringLiteral("M1"))}, fs, 1e-6,
                                       &control);
            }
            // (Some 20.)
            qWarning("MIM, compressed: at most %d iterations", ways.at(1).iterations);
            QVERIFY2(ways.at(1).iterations < 30, qPrintable(QString::number(ways.at(1).iterations)));
            const QString bad = check("MIM", ways.at(0), ways.at(1));
            QVERIFY2(bad.isEmpty(), qPrintable(bad));
            for (int k = 0; k < fs.size(); ++k) {
                const auto capacitance = [&](const rf::FullWave& w) { return -1.0 / (2 * M_PI * fs.at(k) * w.z[k][0][0].imag()); };
                const double dense = capacitance(ways.at(0)), squeezed = capacitance(ways.at(1));
                qWarning("MIM at %g Hz: compressed %.6f fF, dense %.6f fF (%.2e)", fs.at(k), squeezed * 1e15, dense * 1e15, squeezed / dense - 1);
                QVERIFY2(std::abs(squeezed / dense - 1) < 1e-4, qPrintable(QStringLiteral("%1 Hz: %2 against %3").arg(fs.at(k)).arg(squeezed).arg(dense)));
            }
        }
    }

    // A sweep's near-field blocks kept from one frequency to the next on a
    // thread (rf25_fullwave.cpp's NearBlocks, the floating structures of 19
    // November): made to scale with the frequency by themselves, a lower
    // frequency takes a higher one's as they are. The floating line over a
    // decade and a half on one thread, from 1 kHz down to 1 Hz: factorized
    // at the first frequency alone, the rest on its blocks, in as many
    // iterations; its Z the same as factorized at every frequency, to
    // GMRES's residual; and on three threads, twice, the same to the bit.
    void aSweepKeepsItsNearFieldsBlocks()
    {
        rf::Stack st = grounded(9.8, 200e-6, 0, 0, 5.8e7);
        st.layers.removeFirst();
        const double l = 1000;
        const QList<rf::Conductor> c = gssg(l);
        const rf::Mesh mesh = meshed(c, 3, 100e-6);
        const QList<double> fs{1e3, 300, 100, 30, 10, 3, 1};
        QList<rf::FullWave> ways;
        for (const bool reuse : {true, false}) {
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.threads = 1;
            control.reuseNear = reuse;
            ways << rf::fullWaveOf(mesh, c, st, gssgPorts(l, false), fs, 1e-6, &control);
            QVERIFY2(ways.last().ok(), qPrintable(why(ways.last())));
            qWarning("%s: at most %d iterations", reuse ? "kept" : "made at each", ways.last().iterations);
            QVERIFY2(ways.last().iterations < 60, qPrintable(QString::number(ways.last().iterations)));
        }
        QVERIFY2(says(ways.at(0).lines, "Of the 7 frequencies solved with the charges as unknowns of their own, 6 were preconditioned")
                     && says(ways.at(0).lines, "1 factorized their own"),
                 qPrintable(ways.at(0).lines.join(" | ")));
        QVERIFY2(!says(ways.at(1).lines, "were preconditioned by the near field's blocks as a higher"), qPrintable(ways.at(1).lines.join(" | ")));
        for (int k = 0; k < fs.size(); ++k) {
            double most = 0, apart = 0;
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j) {
                    most = std::max(most, std::abs(ways.at(1).z[k][i][j]));
                    apart = std::max(apart, std::abs(ways.at(0).z[k][i][j] - ways.at(1).z[k][i][j]));
                }
            qWarning("%g Hz: kept within %.2e of made", fs.at(k), apart / most);
            QVERIFY2(apart < 1e-8 * most, qPrintable(QStringLiteral("%1 Hz: %2").arg(fs.at(k)).arg(apart / most)));
        }
        // The same sweep on three threads, twice: each thread's frequencies
        // dealt to it in turn (the highest to the first, and round), and the
        // blocks outgrown on iterations alone - which blocks each frequency
        // is solved on the sweep's and its threads', and Z the same to the
        // bit from one run to the next, whatever else the machine is doing.
        {
            QList<rf::FullWave> runs;
            for (int run = 0; run < 2; ++run) {
                rf::FullWaveControl control;
                control.matrix = rf::FullWaveControl::Matrix::Compressed;
                control.threads = 3;
                runs << rf::fullWaveOf(mesh, c, st, gssgPorts(l, false), fs, 1e-6, &control);
                QVERIFY2(runs.last().ok(), qPrintable(why(runs.last())));
                // (Three threads: three frequencies, two and two; four on
                //  a higher one's blocks.)
                QVERIFY2(says(runs.last().lines, "3 at a time") && says(runs.last().lines, "of their own, 4 were preconditioned"),
                         qPrintable(runs.last().lines.join(" | ")));
            }
            for (int k = 0; k < fs.size(); ++k)
                for (int i = 0; i < 4; ++i)
                    for (int j = 0; j < 4; ++j)
                        QVERIFY2(runs.at(0).z[k][i][j] == runs.at(1).z[k][i][j],
                                 qPrintable(QStringLiteral("%1 Hz, Z%2%3 apart from one run to the next").arg(fs.at(k)).arg(i + 1).arg(j + 1)));
        }
        // A line of 20 µm of copper, its loss and its jw L changing places
        // across the sweep: 10 MHz's blocks take 3 MHz 20 iterations where
        // its own take 13, each frequency's own 11 to 14. Given 16, 3 MHz on
        // 10 MHz's falls short, factorizes its own and is solved again - not
        // with its charges eliminated -, its Z the same as made at every
        // frequency.
        {
            const rf::Stack thick = grounded(9.8, 100e-6, 0, 20e-6, 5.8e7);
            const QList<rf::Conductor> line{strip(0, 0, 2000, 100)};
            const QList<double> down{1e7, 3e6, 1e6, 3e5, 1e5, 3e4, 1e4};
            QList<rf::FullWave> both;
            for (const bool reuse : {true, false}) {
                rf::FullWaveControl control;
                control.matrix = rf::FullWaveControl::Matrix::Compressed;
                control.threads = 1;
                control.reuseNear = reuse;
                control.augmentedMost = 16;
                both << rf::fullWaveOf(meshed(line, 4, 25e-6, 4), line, thick, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, down,
                                       1e-6, &control);
                QVERIFY2(both.last().ok(), qPrintable(why(both.last())));
                QVERIFY2(!says(both.last().lines, "fell short"), qPrintable(both.last().lines.join(" | ")));
                QVERIFY2(both.last().lines.filter(QStringLiteral("loops and a tree")).size() == down.size(),
                         qPrintable(both.last().lines.join(" | ")));
            }
            // (And with no limit on its iterations, 10 MHz's blocks outgrown
            //  at 3 MHz - 6 iterations past their 14, past kReuseShare -, a
            //  later frequency factorizing its own.)
            rf::FullWaveControl free;
            free.matrix = rf::FullWaveControl::Matrix::Compressed;
            free.threads = 1;
            const rf::FullWave outgrown = rf::fullWaveOf(meshed(line, 4, 25e-6, 4), line, thick, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))},
                                                         down, 1e-6, &free);
            const QStringList said = outgrown.lines.filter(QStringLiteral("were preconditioned by the near field's blocks"));
            qWarning("%s", qPrintable(said.join(' ')));
            QVERIFY2(outgrown.ok() && said.size() == 1 && !said.first().contains(QStringLiteral("; 1 factorized their own")),
                     qPrintable(outgrown.lines.join(" | ")));
            for (int k = 0; k < down.size(); ++k) {
                const Matrix2 kept = zOf(both.at(0), k), made = zOf(both.at(1), k);
                QVERIFY2((kept - made).cwiseAbs().maxCoeff() < 1e-8 * made.cwiseAbs().maxCoeff(),
                         qPrintable(QStringLiteral("%1 Hz: %2").arg(down.at(k)).arg((kept - made).cwiseAbs().maxCoeff() / made.cwiseAbs().maxCoeff())));
            }
        }
    }


    // A threaded sweep whose frequencies fall short with the charges as
    // unknowns of their own, the same to the bit from one run to the next.
    // Each thread skips them below a ratio of the charges' term it fell short
    // at itself (solveCompressed()), not one another thread has got to -
    // which, read from the sweep's record, made whether a frequency was
    // tried the threads' race. The open line of
    // aSolvePastItsLowFrequencyLimitSaysSo forced short (two iterations) on
    // three threads, its frequencies dealt in turn from the highest: 1 MHz
    // and 10 Hz on the first, 10 kHz and 1 Hz on the second, 1 kHz on the
    // third - three fall short, the two below them on their threads not
    // tried, and Z and every note the same twice over, and again with its
    // frequencies let begin one at a time.
    void aThreadedSweepThatFallsShortIsTheSameRunToRun()
    {
        const rf::Stack st = grounded(9.8, 100e-6, 0, 3e-6, 5.8e7);
        const QList<rf::Conductor> cs{strip(0, 0, 2000, 100)};
        const QList<double> fs{1, 10, 1e3, 1e4, 1e6};
        QList<rf::FullWave> runs;
        for (int run = 0; run < 2; ++run) {
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.threads = 3;
            control.augmentedMost = 2;
            runs << rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, fs, 1e-6,
                                   &control);
            const rf::FullWave& w = runs.last();
            QVERIFY2(w.ok() && says(w.lines, "3 at a time"), qPrintable(why(w) + w.lines.join(" | ")));
            const QStringList fell = w.lines.filter(QStringLiteral("so solved with them eliminated"));
            const QStringList skipped = w.lines.filter(QStringLiteral("fell short at a higher frequency of this sweep"));
            QVERIFY2(fell.size() == 3 && skipped.size() == 2, qPrintable(w.lines.join(" | ")));
            for (const char* f : {"At 1e+06 Hz", "At 1e+04 Hz", "At 1000 Hz"})
                QVERIFY2(fell.join(' ').contains(QLatin1String(f)), qPrintable(fell.join(" | ")));
            for (const char* f : {"At 10 Hz", "At 1 Hz"})
                QVERIFY2(skipped.join(' ').contains(QLatin1String(f)), qPrintable(skipped.join(" | ")));
        }
        // And a third, its frequencies let begin one at a time, each after
        // the last has ended, in whichever order the threads take them: the
        // same again - whether a frequency is tried is its own thread's, not
        // which of the others went first. (Read from one record for the
        // sweep, five orders in six of the first three left fewer short.)
        {
            std::atomic_int tokens{0}, done{0};
            rf::FullWaveControl control;
            control.matrix = rf::FullWaveControl::Matrix::Compressed;
            control.threads = 3;
            control.augmentedMost = 2;
            control.allowed = &tokens;
            control.done = &done;
            rf::FullWave gated;
            std::thread solving([&] {
                gated = rf::fullWaveOf(meshed(cs, 4, 100e-6, 4), cs, st, {edgePort(QPointF(0, 50)), edgePort(QPointF(2000, 50))}, fs, 1e-6,
                                       &control);
            });
            QElapsedTimer clock;
            clock.start();
            for (int k = 0; k < fs.size() && clock.elapsed() < 120000; ++k) {
                tokens = 1;
                while (done.load() <= k && clock.elapsed() < 120000) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            tokens = -1;
            solving.join();
            QVERIFY2(gated.ok(), qPrintable(why(gated)));
            runs << gated;
        }
        for (int r = 1; r < runs.size(); ++r) {
            QCOMPARE(runs.at(r).lines, runs.at(0).lines);
            QCOMPARE(runs.at(r).warnings, runs.at(0).warnings);
            for (int k = 0; k < fs.size(); ++k)
                for (int i = 0; i < 2; ++i)
                    for (int j = 0; j < 2; ++j)
                        QVERIFY2(runs.at(0).z[k][i][j] == runs.at(r).z[k][i][j],
                                 qPrintable(QStringLiteral("run %4: %1 Hz, Z%2%3 apart from the first").arg(fs.at(k)).arg(i + 1).arg(j + 1).arg(r + 1)));
        }
    }
};

QTEST_MAIN(TestRf25Fullwave)
#include "test_rf25_fullwave.moc"
