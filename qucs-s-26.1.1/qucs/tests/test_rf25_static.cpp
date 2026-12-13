/*
 * test_rf25_static.cpp - the quasi-static extraction (rf25/rf25_static.h):
 * the rectangle's closed form against a brute-force integral, a
 * parallel-plate capacitor, a microstrip's Z0 and eps_eff against
 * Hammerstad and Jensen's closed form of 1980, and a coupled pair's matrix.
 */
#include <QtTest>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QThread>
#include <QSet>
#include <QTemporaryDir>
#include <QTransform>

#include "rf25/rf25_dense.h"
#include "rf25/rf25_kept.h"
#include "rf25/rf25_layout.h"
#include "rf25/rf25_sparams.h"
#include "rf25/rf25_solve.h"
#include "rf25/rf25_static.h"
#include "rf25/rf25_model.h"
#include "layout.h"

#include <Eigen/Dense>

#include <atomic>
#include <cmath>

namespace rf = qucs_s::rf25;

namespace {

/// A stack of a substrate of \a epsr and \a height (m) on a ground plane,
/// with one metal on top of it and air above.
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

rf::Stack grounded(double epsr, double height)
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
    rf::Layer metal;
    metal.kind = rf::Layer::Metal;
    metal.name = QStringLiteral("M1");
    metal.tag = QStringLiteral("m1");
    metal.thickness = 0;
    s.layers << ground << sub << metal;
    return s;
}

/// A stack of two metals: a ground plane, \a lower m of substrate with M1
/// on it, \a gap m of \a epsr with M2 on that, and a via between them.
rf::Stack twoMetals(double epsr, double lower, double gap)
{
    rf::Stack s;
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
    s.layers << layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1)
             << layer(rf::Layer::Substrate, QStringLiteral("SUB"), lower, epsr)
             << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1)
             << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), gap, epsr)
             << via
             << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
    return s;
}

/// A stack of several dielectrics on a ground plane with one metal on
/// top: \a each is (epsr, thickness in m), from the bottom up.
rf::Stack layered(const QList<QPair<double, double>>& each)
{
    rf::Stack s;
    rf::Layer ground;
    ground.kind = rf::Layer::Ground;
    ground.name = QStringLiteral("GND");
    ground.tag = QStringLiteral("gnd");
    s.layers << ground;
    int n = 0;
    for (const auto& it : each) {
        rf::Layer d;
        d.kind = n == 0 ? rf::Layer::Substrate : rf::Layer::Dielectric;
        d.name = QStringLiteral("D%1").arg(++n);
        d.tag = d.name.toLower();
        d.thickness = it.second;
        d.epsr = it.first;
        s.layers << d;
    }
    rf::Layer metal;
    metal.kind = rf::Layer::Metal;
    metal.name = QStringLiteral("M1");
    metal.tag = QStringLiteral("m1");
    s.layers << metal;
    return s;
}

/// A centred stripline: a ground plane, \a b / 2 (m) of \a epsr, M1 on it,
/// \a b / 2 more of it, and a perfect metal lid \a gap (m) above that.
rf::Stack stripline(double epsr, double b, double gap = 0)
{
    rf::Stack s = layered({{epsr, b / 2}});
    rf::Layer upper;
    upper.kind = rf::Layer::Dielectric;
    upper.name = QStringLiteral("UP");
    upper.tag = QStringLiteral("up");
    upper.thickness = b / 2;
    upper.epsr = epsr;
    rf::Layer lid;
    lid.kind = rf::Layer::Cover;
    lid.name = QStringLiteral("LID");
    lid.tag = QStringLiteral("lid");
    lid.variant = QStringLiteral("perfect");
    lid.thickness = gap;
    s.layers << upper << lid;
    return s;
}

/// Bessel's K0(\a x), x above nought: its integral of exp(-x cosh t) over t,
/// by the trapezoid rule - exponentially accurate for an integrand so smooth
/// and flat at t = 0.
double besselK0(double x)
{
    const double end = std::acosh(std::max(1.0, 60.0 / x)) + 1;
    const int n = 4000;
    const double h = end / n;
    double sum = 0.5 * std::exp(-x);
    for (int i = 1; i <= n; ++i) sum += std::exp(-x * std::cosh(i * h));
    return sum * h;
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

/// The complete elliptic integral of the first kind of modulus \a k, by
/// the arithmetic-geometric mean: pi/2 over AGM(1, sqrt(1 - k^2)).
double ellipticK(double k)
{
    double a = 1, b = std::sqrt(1 - k * k);
    for (int i = 0; i < 60 && std::abs(a - b) > 1e-16 * a; ++i) {
        const double next = (a + b) / 2;
        b = std::sqrt(a * b);
        a = next;
    }
    return M_PI / (2 * a);
}

/// A conductor on M1: a rectangle in micrometres.
rf::Conductor strip(double x, double y, double w, double h, const QString& layer = QStringLiteral("M1"))
{
    rf::Conductor c;
    c.layer = layer;
    c.outline = QPolygonF(QRectF(x, y, w, h));
    return c;
}

/// Those conductors meshed with cells of \a cell micrometres.
rf::Mesh meshed(const QList<rf::Conductor>& conductors, double cell, bool edges = true)
{
    rf::MeshSettings how;
    how.maximum = cell * 1e-6;
    how.edges = edges;
    // (Of that size alone, as these were written; the tests of cells across
    // a conductor set their own.)
    how.cellsAcross = 0;
    return rf::meshOf(conductors, how, rf::Stack(), 0);
}

/// Hammerstad and Jensen's microstrip (IEEE MTT-S 1980), zero thickness:
/// its effective permittivity and characteristic impedance for a strip of
/// width \a w on a substrate \a h thick of \a epsr. They give it as good to
/// 0.01 % for Z0 in air and 0.2 % for eps_eff, and a 2D finite-difference
/// solve of the same cross-section agrees with it to 0.1 % and 0.2 %. The form this test held to before - "6.620,
/// 49.21" at W/h = 1 - was Hammerstad's of 1975, 0.7 % high in eps_eff.
QPair<double, double> hammerstadJensen(double w, double h, double epsr)
{
    const double u = w / h;
    const double a = 1 + std::log((std::pow(u, 4) + std::pow(u / 52, 2)) / (std::pow(u, 4) + 0.432)) / 49
                     + std::log(1 + std::pow(u / 18.1, 3)) / 18.7;
    const double b = 0.564 * std::pow((epsr - 0.9) / (epsr + 3), 0.053);
    const double eff = (epsr + 1) / 2 + (epsr - 1) / 2 * std::pow(1 + 10 / u, -a * b);
    const double f = 6 + (2 * M_PI - 6) * std::exp(-std::pow(30.666 / u, 0.7528));
    const double eta0 = 4e-7 * M_PI * rf::kLightSpeed;   // mu0 c0
    const double z01 = eta0 / (2 * M_PI) * std::log(f / u + std::sqrt(1 + 4 / (u * u)));
    return {eff, z01 / std::sqrt(eff)};
}

/// Hammerstad and Jensen's air line with its thickness correction: the
/// impedance of a strip \a w wide and \a t thick, \a h over a ground, in
/// vacuum.
double z01Thick(double w, double h, double t)
{
    const double eta0 = 4e-7 * M_PI * rf::kLightSpeed;
    double u = w / h;
    const double t1 = t / h;
    if (t1 > 0) {
        const double coth = 1 / std::tanh(std::sqrt(6.517 * u));
        u += t1 / M_PI * std::log(1 + 4 * M_E / (t1 * coth * coth));
    }
    const double f = 6 + (2 * M_PI - 6) * std::exp(-std::pow(30.666 / u, 0.7528));
    return eta0 / (2 * M_PI) * std::log(f / u + std::sqrt(1 + 4 / (u * u)));
}

/// Wheeler's incremental-inductance rule on it: R = (Rs/eta0) dZ01/dn, the
/// strip's every wall receding (its edges in, its faces in, its bottom up)
/// and, apart, the ground's (down). The strip's share and the ground's,
/// Ohm/m. A separate 2D solve of the whole thick perimeter puts this 0.4 to
/// 1.2 % above the exact value at W/h 0.3 to 3.
QPair<double, double> wheelerOnHammerstadJensen(double w, double h, double t, double rs, double rsGround)
{
    const double eta0 = 4e-7 * M_PI * rf::kLightSpeed, dn = 1e-10;
    const double base = z01Thick(w, h, t);
    const double strip = (z01Thick(w - 2 * dn, h + dn, t - 2 * dn) - base) / dn;
    const double ground = (z01Thick(w, h + dn, t) - base) / dn;
    return {rs / eta0 * strip, rsGround / eta0 * ground};
}

bool says(const QStringList& lines, const char* words)
{
    for (const QString& l : lines)
        if (l.contains(QLatin1String(words), Qt::CaseInsensitive)) return true;
    return false;
}

bool says(const QStringList& lines, const QString& words)
{
    return says(lines, words.toUtf8().constData());
}

/// A line over oxide on silicon: a ground, \a si m of silicon (11.9) of
/// \a sigma S/m, 2 µm of oxide (3.9), M1 on it as a sheet.
rf::Stack misStack(double sigma, double si)
{
    rf::Stack s = grounded(11.9, si);
    for (rf::Layer& l : s.layers)
        if (l.kind == rf::Layer::Substrate) {
            l.name = QStringLiteral("SI");
            l.sigma = sigma;
        }
    rf::Layer ox;
    ox.kind = rf::Layer::Dielectric;
    ox.name = QStringLiteral("OX");
    ox.tag = QStringLiteral("ox");
    ox.thickness = 2e-6;
    ox.epsr = 3.9;
    s.layers.insert(2, ox);
    return s;
}

/// A MIM's stack: an oxide 5 µm thick under M1, the MIM dielectric (6.892,
/// 40 nm) up to M2, and 2 µm of oxide over it.
rf::Stack mimStack()
{
    rf::Stack st = layered({{4.1, 5e-6}});
    rf::Layer gap;
    gap.kind = rf::Layer::Dielectric;
    gap.name = QStringLiteral("MIM");
    gap.tag = QStringLiteral("mim");
    gap.thickness = 40e-9;
    gap.epsr = 6.892;
    rf::Layer top;
    top.kind = rf::Layer::Metal;
    top.name = QStringLiteral("M2");
    top.tag = QStringLiteral("m2");
    rf::Layer over;
    over.kind = rf::Layer::Dielectric;
    over.name = QStringLiteral("OX");
    over.tag = QStringLiteral("ox");
    over.thickness = 2e-6;
    over.epsr = 4.1;
    st.layers << gap << top << over;
    return st;
}

} // namespace

class TestRf25Static : public QObject
{
    Q_OBJECT

private slots:
    // The potential of a uniformly charged rectangle, in closed form,
    // against the same thing integrated the slow way.
    void theRectanglesClosedFormIsTheIntegral()
    {
        const QRectF rect(0, 0, 3e-6, 1e-6);
        const QList<QPointF> points{QPointF(1.5e-6, 0.5e-6), QPointF(0, 0), QPointF(3e-6, 1e-6),
                                    QPointF(-2e-6, 0.5e-6),  QPointF(10e-6, 10e-6)};
        for (double z : {0.0, 0.3e-6, 2e-6}) {
            for (const QPointF& at : points) {
                // A midpoint sum over the rectangle, fine enough to settle.
                const int n = 400;
                double sum = 0;
                const double dx = rect.width() / n, dy = rect.height() / n;
                for (int i = 0; i < n; ++i)
                    for (int j = 0; j < n; ++j) {
                        const double x = rect.left() + (i + 0.5) * dx - at.x();
                        const double y = rect.top() + (j + 0.5) * dy - at.y();
                        sum += dx * dy / std::sqrt(x * x + y * y + z * z);
                    }
                const double brute = sum / (rect.width() * rect.height());
                const double closed = rf::rectanglePotential(rect, at, z);
                // (A point on the rectangle itself makes the sum converge
                // slowly, so it is held less tightly there.)
                const bool inside = rect.contains(at) || z == 0;
                QVERIFY2(std::abs(closed - brute) <= (inside ? 2e-3 : 1e-5) * std::abs(brute),
                         qPrintable(QStringLiteral("z %1, at (%2, %3): closed %4 vs %5 (%6 relative)")
                                        .arg(z).arg(at.x()).arg(at.y()).arg(closed).arg(brute)
                                        .arg(std::abs(closed - brute) / std::abs(brute))));
            }
        }
        // Far away it is a point charge: 1/r.
        const double far = rf::rectanglePotential(rect, QPointF(1000e-6, 0), 0);
        QVERIFY(std::abs(far - 1.0 / std::hypot(1000e-6 - 1.5e-6, 0.5e-6)) < 1e-4 * far);
        // A rectangle of no area has no potential.
        QCOMPARE(rf::rectanglePotential(QRectF(0, 0, 0, 1e-6), QPointF(1e-6, 0), 0), 0.0);
    }

    // The cells of the mesh grouped into the conductors they were cut
    // from, and what it refuses.
    void theCellsAreGroupedIntoConductors()
    {
        const QList<rf::Conductor> two{strip(0, 0, 20, 4), strip(40, 0, 20, 4)};
        const rf::Mesh mesh = meshed(two, 4);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        const QList<rf::Net> nets = rf::netsOf(mesh, two, grounded(4.0, 10e-6));
        QCOMPARE(nets.size(), 2);
        QCOMPARE(nets.at(0).name, QStringLiteral("M1"));
        QCOMPARE(nets.at(1).name, QStringLiteral("M1 #2"));
        QCOMPARE(nets.at(0).layers, QStringList{QStringLiteral("M1")});
        int all = 0;
        for (const rf::Net& n : nets) {
            QVERIFY(!n.cells.isEmpty());
            all += n.cells.size();
        }
        QCOMPARE(all, mesh.cells.size());

        // Nothing meshed is nothing to solve.
        rf::Mesh empty;
        QVERIFY(!rf::extract(empty, two, grounded(4.0, 10e-6)).ok());
        QVERIFY2(rf::extract(empty, two, grounded(4.0, 10e-6)).problems.first().contains(QStringLiteral("no cells")),
                 qPrintable(rf::extract(empty, two, grounded(4.0, 10e-6)).problems.join(" | ")));
    }

    // A plate over a ground plane: the parallel-plate value plus the
    // fringing a real solver finds, which is more, and less of it the
    // wider the plate is.
    // A metal solved as its two faces (its "Solved as"): a sheet at its
    // bottom and one at its top, the room between them the air over it,
    // joined by its walls. The walls hold field in the air across a narrow
    // gap - the recheck of 75ff6f9: a copper coplanar line's
    // eps_eff 2 to 3 % over QFEM's, of 3 µm of metal in 50 µm gaps.
    void aMetalSolvedAsItsTwoFacesHoldsItsWallsField()
    {
        rf::Stack sheet = grounded(9.8, 200e-6);
        sheet.layers.last().thickness = 3e-6;
        sheet.layers.last().sigma = 5.8e7;
        rf::Stack faces = sheet;
        faces.layers.last().twoSheets = true;
        // The line without its fences: the signal 100 µm, its
        // gaps 50, its grounds 250, four cells across.
        const QList<rf::Conductor> line{strip(0, -50, 1000, 100), strip(0, 100, 1000, 250), strip(0, -350, 1000, 250)};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        how.maximum = 100e-6;
        const rf::Mesh mesh = rf::meshOf(line, how, rf::Stack(), 0);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        const rf::Extraction es = rf::extract(mesh, line, sheet), ef = rf::extract(mesh, line, faces);
        QVERIFY2(es.ok() && ef.ok(), qPrintable((es.problems + ef.problems).join(" | ")));
        // Its nets the metal's, its top face theirs; said.
        QCOMPARE(ef.names, es.names);
        QCOMPARE(ef.names.size(), 3);
        QVERIFY2(ef.lines.join(' ').contains(QLatin1String("M1 is solved as its two faces")), qPrintable(ef.lines.join(" | ")));
        QVERIFY(!es.lines.join(' ').contains(QLatin1String("two faces")));
        QVERIFY2(ef.unknowns == 2 * es.unknowns, qPrintable(QStringLiteral("%1 and %2").arg(ef.unknowns).arg(es.unknowns)));
        QVERIFY(ef.perMetre.fromMiddle && es.perMetre.fromMiddle);
        // The coplanar line - the signal at a volt, the grounds at none -
        // per metre of its middle. The signal holds the least charge of
        // the three at a volt each.
        int s = 0;
        for (int i = 1; i < 3; ++i)
            if (es.c.at(i).at(i) < es.c.at(s).at(s)) s = i;
        const auto coplanar = [s](const rf::Extraction& e) {
            const double c = e.perMetre.maxwell.at(s).at(s), c0 = e.perMetre.maxwell0.at(s).at(s);
            return std::pair(c / c0, 1 / (rf::kLightSpeed * std::sqrt(c * c0)));
        };
        const auto [epsSheet, zSheet] = coplanar(es);
        const auto [epsFaces, zFaces] = coplanar(ef);
        // A 2D solve of the cross-section (by moments, and by finite
        // differences): the sheet's eps_eff 5.581 and 5.571, Z0 49.00 and
        // 48.81; the whole 3 µm, walls and top, 3.9 and 3.8 % lower in
        // eps_eff and 3.0 and 2.9 % in Z0; and two sheets on four cells
        // across 2.9 and 2.2 % - three quarters of it, and more as the
        // cells across are more (83 % at eight, 88 % at twenty).
        qWarning("the coplanar line per metre: eps_eff %.4f as a sheet, %.4f as its faces (%.2f %%); Z0 %.3f, %.3f (%.2f %%)",
                 epsSheet, epsFaces, 100 * (epsFaces / epsSheet - 1), zSheet, zFaces, 100 * (zFaces / zSheet - 1));
        QVERIFY2(std::abs(epsSheet / 5.576 - 1) < 0.005, qPrintable(QStringLiteral("eps_eff %1 as a sheet").arg(epsSheet)));
        QVERIFY2(100 * (1 - epsFaces / epsSheet) > 0.8 * 2.94 && 100 * (1 - epsFaces / epsSheet) < 3.94,
                 qPrintable(QStringLiteral("eps_eff %1 as its faces, %2 as a sheet").arg(epsFaces).arg(epsSheet)));
        QVERIFY2(100 * (1 - zFaces / zSheet) > 0.8 * 2.15 && 100 * (1 - zFaces / zSheet) < 2.99,
                 qPrintable(QStringLiteral("Z0 %1 as its faces, %2 as a sheet").arg(zFaces).arg(zSheet)));
        // Its resistance by Wheeler's rule is of the metal's own
        // rectangles either way - the top face is in them, not on them - and
        // how the charge crowds is of the metal's cells, both faces
        // together: as a sheet's, which the walls' field moves a little
        // (measured +1 %), where of either face alone it is half.
        const QList<QList<double>> rs = rf::resistancePerMetre(es, 10e9), rf2 = rf::resistancePerMetre(ef, 10e9);
        QVERIFY(!rs.isEmpty() && !rf2.isEmpty());
        QVERIFY2(std::abs(rf2.at(s).at(s) / rs.at(s).at(s) - 1) < 1e-9,
                 qPrintable(QStringLiteral("R' %1 Ohm/m as its faces, %2 as a sheet").arg(rf2.at(s).at(s)).arg(rs.at(s).at(s))));
        QCOMPARE(ef.perMetre.dcResistance, es.perMetre.dcResistance);
        const double crowd = ef.perMetre.crowding.at(s) / es.perMetre.crowding.at(s);
        const double whole = ef.crowding.at(s) / es.crowding.at(s);   // (of the whole, where the line is none)
        qWarning("the charge's crowding as its faces %.4f of the sheet's, of the whole %.4f", crowd, whole);
        QVERIFY2(crowd > 0.9 && crowd < 1.15 && whole > 0.9 && whole < 1.15,
                 qPrintable(QStringLiteral("%1 and %2 of the sheet's").arg(crowd).arg(whole)));
    }

    // The walls of a metal solved as its two faces, facing each other
    // across a gap as narrow as it is thick, hold the C across it as the
    // mesh is refined - cells of their own up each wall (facingWalls()).
    // Spread with their edge cells' charge over the face and its half of
    // the wall, a wall's charge was as dense as its face's edge, and the C
    // across the gap fell with every refinement: two strips 0.5 µm wide,
    // 0.49 thick and 0.5 apart read C12 per metre -17.735, -17.577 and
    // -17.409 pF/m at four, ten and sixteen cells across, 1.2, 2.1 and
    // 3.1 % under the value below.
    void aMetalsFacingWallsHoldTheCAcrossTheGapAsTheMeshIsRefined()
    {
        rf::Stack st = grounded(1, 2e-6);
        st.layers.last().thickness = 0.49e-6;
        st.layers.last().sigma = 5.8e7;
        st.layers.last().twoSheets = true;
        const QList<rf::Conductor> pair{strip(0, 0, 3, 0.5), strip(0, 1, 3, 0.5)};
        // A 2D solve of the cross-section by moments (each face and wall
        // in some 80 panels graded to the corners, over the ground's image),
        // charge on the faces and the facing walls - the outer walls, which
        // face nothing, none, as this solve has them: C11 30.984, C12
        // -17.959 pF/m (with them too, 31.485 and -18.147).
        const double c11 = 30.984e-12, c12 = -17.959e-12;
        for (const int across : {4, 10, 16}) {
            rf::MeshSettings how;
            how.cellsAcross = across;
            how.maximum = 100e-6;
            const rf::Mesh mesh = rf::meshOf(pair, how, rf::Stack(), 0);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            const rf::Extraction e = rf::extract(mesh, pair, st);
            QVERIFY2(e.ok() && e.perMetre.fromMiddle, qPrintable(e.problems.join(" | ")));
            QVERIFY2(says(e.lines, "facing across the narrow gaps hold their charge on cells of their own"), qPrintable(e.lines.join(" | ")));
            const auto& c = e.perMetre.maxwell;
            const QString said = QStringLiteral("%1 across: C11 %2, C12 %3 pF/m").arg(across).arg(c.at(0).at(0) * 1e12).arg(c.at(0).at(1) * 1e12);
            QVERIFY2(std::abs(c.at(0).at(1) / c12 - 1) < 2e-3 && std::abs(c.at(0).at(0) / c11 - 1) < 2e-3, qPrintable(said));
            // How the charge crowds - R where Wheeler's rule is not taken -,
            // over the same strips as sheets', of the cross-section and of
            // the whole: a wall's charge over its own area, half the sheet's
            // at every mesh (0.52, 0.51, 0.50; 0.59, 0.58, 0.58). Lumped with
            // its edge cell's column, which narrows as the wall does not, it
            // rose 1.8, 2.9 and 3.8 times the sheet's.
            rf::Stack sheet = st;
            sheet.layers.last().thickness = 0;
            sheet.layers.last().twoSheets = false;
            const rf::Extraction es = rf::extract(mesh, pair, sheet);
            QVERIFY2(es.ok() && es.perMetre.fromMiddle, qPrintable(es.problems.join(" | ")));
            const double crowd = e.perMetre.crowding.at(0) / es.perMetre.crowding.at(0), whole = e.crowding.at(0) / es.crowding.at(0);
            QVERIFY2(crowd > 0.47 && crowd < 0.55 && whole > 0.54 && whole < 0.62,
                     qPrintable(QStringLiteral("%1 across: the crowding %2 of the sheet's, of the whole %3").arg(across).arg(crowd).arg(whole)));
        }
    }

    // A curve's walls facing across a narrow gap hold their charge too - a
    // curve's cells clipped to it, their sides slanted. A disc of 32 µm in a
    // ring of 36 to 60 µm, 3 µm thick on 100 µm of eps_r 4 over a ground, as
    // the tab solves it: its C within 1.5 % of an axisymmetric 2D
    // finite-element solve's (21.54, 12.36 and 9.94 fF, refined to 0.2 µm
    // on the metal). Its walls paired along the layout's axes alone, it
    // stood none and read 3.2, 4.8 and 6.0 % low; and the walls stood only
    // where the drawn outline was not just beyond a cell's side - a curve's
    // cells up to its tolerance within it -, along 511 µm of the 804.
    void aCurvesWallsFacingAcrossANarrowGapHoldTheirCharge()
    {
        const QByteArray json = R"({"format": "qucs-s rf 2.5d 1", "tree": {"type": "rf_model", "tag": "model", "label": "Model", "children": [
            {"type": "rf_stack", "tag": "stack", "label": "Stack", "children": [
                {"type": "rf_ground", "tag": "gnd", "label": "Ground", "properties": {"kind": "perfect"}},
                {"type": "rf_substrate", "tag": "sub", "label": "Sub", "properties": {"epsr": "4", "sigma": "0", "tand": "0", "thickness": "100[um]"}},
                {"type": "rf_metal", "tag": "m1", "label": "M1", "properties": {"model": "faces", "sigma": "5.8e7", "thickness": "3[um]"}},
                {"type": "rf_cover", "tag": "cov", "label": "Cover", "properties": {"kind": "open"}}]},
            {"type": "rf_layout", "tag": "lay", "label": "Layout", "properties": {"unit": "1[um]"}, "children": [
                {"type": "rf_processing", "tag": "proc", "label": "Processing"},
                {"type": "rf_shapes", "tag": "shapes", "label": "Shapes", "children": [
                    {"type": "rf_shape", "tag": "disc", "label": "Disc", "properties": {"layer": "M1", "shape": "circle", "x": "0", "y": "0",
                        "radius": "32[um]"}},
                    {"type": "rf_shape", "tag": "ring", "label": "Ring", "properties": {"layer": "M1", "shape": "ring", "x": "0", "y": "0",
                        "radius": "60[um]", "inner_radius": "36[um]"}}]}]},
            {"type": "rf_ports", "tag": "ports", "label": "Ports"},
            {"type": "rf_mesh", "tag": "mesh", "label": "Mesh"},
            {"type": "rf_study", "tag": "study", "label": "Study", "properties": {"kind": "quasi_static", "from": "1[GHz]", "to": "1[GHz]",
                "points": "1"}}]}})";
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
        rf::SolveJob job;
        rf::SolveRequest quasi;
        quasi.solver = QStringLiteral("quasi_static");
        const rf::ModelSolution solved = rf::solveModel(job, *model, none, QString(), QDir::tempPath(), quasi);
        QVERIFY2(solved.extraction != nullptr && solved.extraction->ok(), qPrintable(solved.problem));
        const rf::Extraction& e = *solved.extraction;
        QVERIFY2(says(e.lines, "facing across the narrow gaps hold their charge on cells of their own"), qPrintable(e.lines.join(" | ")));
        // (The nets named by their layer: the ring the larger.)
        QCOMPARE(e.maxwell.size(), 2);
        const int ring = e.maxwell.at(0).at(0) > e.maxwell.at(1).at(1) ? 0 : 1, disc = 1 - ring;
        const double cRing = e.maxwell.at(ring).at(ring), cDisc = e.maxwell.at(disc).at(disc), mutual = -e.maxwell.at(ring).at(disc);
        const QString said = QStringLiteral("the ring %1, the disc %2, between them %3 fF").arg(cRing * 1e15).arg(cDisc * 1e15).arg(mutual * 1e15);
        QVERIFY2(std::abs(cRing / 21.54e-15 - 1) < 0.015 && std::abs(cDisc / 12.36e-15 - 1) < 0.015 && std::abs(mutual / 9.94e-15 - 1) < 0.015,
                 qPrintable(said));
        // Its facing walls the disc's edge and the ring's inner one, 3 µm
        // tall: 2 pi (32 + 36) 3 = 1,282 µm² within 5 % - not the ring's
        // outer edge, which faces nothing (a ray from a cell's side crossing
        // its own drawn outline, a curve's tolerance beyond it, took it for
        // one: 2,012), nor the walls only where the drawn outline was not
        // just beyond a side (1,134).
        QVERIFY(solved.mesh != nullptr && solved.processed != nullptr);
        const rf::Thickened thick = rf::thickened(model->solveStack(), solved.processed->conductors, *solved.mesh);
        QVERIFY(thick.any);
        const std::function<double(int)> zOf = [&thick](int c) {
            const QString& metal = thick.mesh.cells.at(c).layer;
            double z = 0;
            for (const rf::Layer& l : thick.stack.layers) {
                if (l.name == metal || l.tag == metal) return l.kind == rf::Layer::Metal ? z : -1.0;
                if (l.kind == rf::Layer::Dielectric || l.kind == rf::Layer::Substrate) z += l.thickness;
            }
            return -1.0;
        };
        const rf::ViaWalls walls = rf::facingWalls(thick, 1e-6, zOf, 0, std::numeric_limits<qsizetype>::max());
        double area = 0;
        for (const rf::MeshCell& c : walls.cells) area += c.area;
        QVERIFY2(std::abs(area / (2 * M_PI * (32 + 36) * 3) - 1) < 0.05, qPrintable(QStringLiteral("%1 µm² of facing walls").arg(area)));
    }

    // A pair's walls facing across a narrow gap, the pair turned 30 degrees
    // - slanted, meshed in parts along them -, hold the charge they hold
    // along the layout's axes: its C within 1 % of the pair's unturned.
    // (Paired along the axes alone, the turned pair's walls stood none.)
    void aTurnedPairsFacingWallsHoldTheirCharge()
    {
        rf::Stack st = grounded(4, 100e-6);
        st.layers.last().thickness = 3e-6;
        st.layers.last().sigma = 5.8e7;
        st.layers.last().twoSheets = true;
        QList<double> c11, c12;
        for (const double degrees : {0.0, 30.0}) {
            QTransform turn;
            turn.rotate(degrees);
            QList<rf::Conductor> pair{strip(0, 0, 300, 20), strip(0, 23.87, 300, 20)};
            for (rf::Conductor& c : pair) c.outline = turn.map(c.outline);
            rf::MeshSettings how;
            how.cellsAcross = 10;
            how.maximum = 100e-6;
            const rf::Mesh mesh = rf::meshOf(pair, how, rf::Stack(), 0);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            const rf::Extraction e = rf::extract(mesh, pair, st);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QVERIFY2(says(e.lines, "facing across the narrow gaps hold their charge on cells of their own"), qPrintable(e.lines.join(" | ")));
            c11 << e.maxwell.at(0).at(0);
            c12 << e.maxwell.at(0).at(1);
            if (degrees == 0) continue;
            // Its slanted walls' panels run the way the walls do, 30 degrees
            // from x - within half a degree, but for slivers under 0.1 µm
            // long: the mesh's corners slide up to its tolerance -, and are
            // sliced up thinner at the faces than between them. (C barely
            // tells either: panels turned 30 degrees off about their
            // middles kept C11 0.13 % and C12 0.21 % from the unturned
            // pair's, nearer than the right ones' 0.33 and 0.54 %.)
            const rf::Thickened thick = rf::thickened(st, pair, mesh);
            const std::function<double(int)> zOf = [&thick](int c) {
                const QString& metal = thick.mesh.cells.at(c).layer;
                double z = 0;
                for (const rf::Layer& l : thick.stack.layers) {
                    if (l.name == metal || l.tag == metal) return l.kind == rf::Layer::Metal ? z : -1.0;
                    if (l.kind == rf::Layer::Dielectric || l.kind == rf::Layer::Substrate) z += l.thickness;
                }
                return -1.0;
            };
            const rf::ViaWalls walls = rf::facingWalls(thick, 1e-6, zOf, 0, std::numeric_limits<qsizetype>::max());
            int slanted = 0;
            QMap<double, double> thickest, thinnest;   // (by a wall's middle's x: its slices' heights)
            for (auto it = walls.parts.cbegin(); it != walls.parts.cend(); ++it)
                for (const rf::ChargePart& p : it.value()) {
                    if (p.plane != 3) continue;
                    ++slanted;
                    const double off = std::remainder(p.at - M_PI / 6, M_PI);
                    QVERIFY2(p.rect.width() < 0.1e-6 || std::abs(off) < 0.5 * M_PI / 180, qPrintable(QStringLiteral("a panel at %1 degrees").arg(p.at * 180 / M_PI)));
                    const double key = std::round(p.x * 1e9);
                    thickest[key] = std::max(thickest.value(key, 0.0), p.rect.height());
                    thinnest[key] = std::min(thinnest.value(key, 1.0), p.rect.height());
                }
            QVERIFY2(slanted > 0, "no slanted panel");
            for (auto it = thickest.cbegin(); it != thickest.cend(); ++it)
                QVERIFY2(thinnest.value(it.key()) < 0.6 * it.value(),
                         qPrintable(QStringLiteral("slices %1 to %2 um up").arg(thinnest.value(it.key()) * 1e6).arg(it.value() * 1e6)));
        }
        QVERIFY2(std::abs(c11.at(1) / c11.at(0) - 1) < 0.01 && std::abs(c12.at(1) / c12.at(0) - 1) < 0.01,
                 qPrintable(QStringLiteral("C11 %1 and %2, C12 %3 and %4 fF")
                                .arg(c11.at(0) * 1e15).arg(c11.at(1) * 1e15).arg(c12.at(0) * 1e15).arg(c12.at(1) * 1e15)));
    }

    // A pair drawn as polygons and solved as the tab solves it: each a
    // strip, meshed along its centreline in cells of its own frame
    // (MeshCell::angle). Its walls facing across the gap hold their charge
    // however the pair is turned - C12 within 1 %: two straight strips 10
    // µm wide and 2 apart turned 45 degrees against the two along x, and
    // two mitred bends - along x, at 45 degrees, along y - against the
    // two turned 22.5 degrees, none of their runs then along an axis. The
    // walls of a strip's turned cells left out, the straight pair read C12
    // 13 % low and a spiral's turns as much, its self-resonance 6 % high;
    // those along an axis left out, the mitred pair along x 11 % low.
    void aTurnedStripPairsFacingWallsHoldTheirCharge()
    {
        const auto shape = [](const QString& tag, const QPolygonF& outline, double degrees) {
            QTransform turn;
            turn.rotate(degrees);
            QStringList points;
            for (const QPointF& p : turn.map(outline))
                points << QStringLiteral("[\"%1\", \"%2\"]").arg(p.x(), 0, 'g', 12).arg(p.y(), 0, 'g', 12);
            return QStringLiteral(R"({"type": "rf_shape", "tag": "%1", "label": "%1", "properties": {"layer": "M2", "shape": "polygon", "points": [%2]}})")
                .arg(tag, points.join(QStringLiteral(", ")));
        };
        // The pair \a a, \a b turned \a degrees: its smaller self C and its
        // C12; whether any of its cells is turned (a strip's), and any of
        // those runs along an axis.
        const auto solve = [&shape](const QPolygonF& a, const QPolygonF& b, double degrees, QList<double>* c11, QList<double>* c12,
                                    bool* anyTurned, bool* axisTurned) {
            const QString json = QStringLiteral(R"({"format": "qucs-s rf 2.5d 1", "tree": {"type": "rf_model", "tag": "model", "label": "Model", "children": [
            {"type": "rf_stack", "tag": "stack", "label": "Stack", "children": [
                {"type": "rf_ground", "tag": "gnd", "label": "Ground", "properties": {"kind": "perfect"}},
                {"type": "rf_substrate", "tag": "sub", "label": "Sub", "properties": {"epsr": "4", "sigma": "0", "tand": "0", "thickness": "12[um]"}},
                {"type": "rf_metal", "tag": "m2", "label": "M2", "properties": {"model": "faces", "sigma": "3e7", "thickness": "3[um]"}},
                {"type": "rf_cover", "tag": "cov", "label": "Cover", "properties": {"kind": "open"}}]},
            {"type": "rf_layout", "tag": "lay", "label": "Layout", "properties": {"unit": "1[um]"}, "children": [
                {"type": "rf_processing", "tag": "proc", "label": "Processing"},
                {"type": "rf_shapes", "tag": "shapes", "label": "Shapes", "children": [%1, %2]}]},
            {"type": "rf_ports", "tag": "ports", "label": "Ports"},
            {"type": "rf_mesh", "tag": "mesh", "label": "Mesh", "properties": {"cells_across": "8"}},
            {"type": "rf_study", "tag": "study", "label": "Study", "properties": {"kind": "quasi_static", "from": "1[GHz]", "to": "1[GHz]",
                "points": "1"}}]}})")
                                     .arg(shape(QStringLiteral("a"), a, degrees), shape(QStringLiteral("b"), b, degrees));
            QString error;
            const std::optional<rf::Model> model = rf::Model::fromJson(json.toUtf8(), &error);
            QVERIFY2(model.has_value(), qPrintable(error));
            qucs_s::layout::Layout none;
            qucs_s::layout::Cell top;
            top.name = QStringLiteral("TOP");
            none.cells << top;
            none.topCells << 0;
            none.byName.insert(top.name, 0);
            rf::SolveJob job;
            rf::SolveRequest quasi;
            quasi.solver = QStringLiteral("quasi_static");
            const rf::ModelSolution solved = rf::solveModel(job, *model, none, QString(), QDir::tempPath(), quasi);
            QVERIFY2(solved.extraction != nullptr && solved.extraction->ok(), qPrintable(solved.problem));
            const rf::Extraction& e = *solved.extraction;
            QVERIFY2(says(e.lines, "facing across the narrow gaps hold their charge on cells of their own"), qPrintable(e.lines.join(" | ")));
            QCOMPARE(e.maxwell.size(), 2);
            *c11 << std::min(e.maxwell.at(0).at(0), e.maxwell.at(1).at(1));   // (the nets in either order)
            *c12 << e.maxwell.at(0).at(1);
            QVERIFY(solved.mesh != nullptr);
            *anyTurned = *axisTurned = false;
            for (const rf::MeshCell& c : solved.mesh->cells) {
                if (!c.turned()) continue;
                *anyTurned = true;
                if (std::abs(std::sin(2 * c.angle)) < 1e-6) *axisTurned = true;
            }
        };
        const auto within = [](const QList<double>& c11, const QList<double>& c12) {
            return std::abs(c11.at(1) / c11.at(0) - 1) < 0.01 && std::abs(c12.at(1) / c12.at(0) - 1) < 0.01;
        };
        const auto said = [](const QList<double>& c11, const QList<double>& c12) {
            return QStringLiteral("C11 %1 and %2, C12 %3 and %4 fF").arg(c11.at(0) * 1e15).arg(c11.at(1) * 1e15).arg(c12.at(0) * 1e15).arg(c12.at(1) * 1e15);
        };
        bool anyTurned = false, axisTurned = false;
        // Straight: along x (no strip - a shape of x and y alone), then 45 degrees.
        QList<double> c11, c12;
        const QPolygonF a(QRectF(QPointF(-100, -11), QPointF(100, -1))), b(QRectF(QPointF(-100, 1), QPointF(100, 11)));
        solve(a, b, 0, &c11, &c12, &anyTurned, &axisTurned);
        if (QTest::currentTestFailed()) return;
        solve(a, b, 45, &c11, &c12, &anyTurned, &axisTurned);
        if (QTest::currentTestFailed()) return;
        QVERIFY2(anyTurned, "the straight pair at 45 degrees: no cell of a strip's frame");
        QVERIFY2(within(c11, c12), qPrintable(said(c11, c12)));
        // Mitred: the inner bend and the outer, 12 µm apart, each 10 wide.
        const double d = 12, t = std::tan(M_PI / 8) * d;
        const QPolygonF inner = rf::stripOutline(QPolygonF({QPointF(-100, 0), QPointF(0, 0), QPointF(30, 30), QPointF(30, 130)}), 10);
        const QPolygonF outer = rf::stripOutline(QPolygonF({QPointF(-100, -d), QPointF(t, -d), QPointF(30 + d, 30 - t), QPointF(30 + d, 130)}), 10);
        QList<double> m11, m12;
        solve(inner, outer, 0, &m11, &m12, &anyTurned, &axisTurned);
        if (QTest::currentTestFailed()) return;
        QVERIFY2(axisTurned, "the mitred pair along x: no cell of a strip's frame along an axis");
        solve(inner, outer, 22.5, &m11, &m12, &anyTurned, &axisTurned);
        if (QTest::currentTestFailed()) return;
        QVERIFY2(!axisTurned, "the mitred pair turned 22.5 degrees: a strip's cell along an axis");
        QVERIFY2(within(m11, m12), qPrintable(said(m11, m12)));
    }

    // A metal's walls facing across a narrow gap take what the solve leaves
    // once the vias' walls have theirs - a via's walls without room carry no
    // charge at all, where the facing walls' is still spread with their
    // edge cells' -, fewer slices up first, then none, each said. Two posts
    // 100 µm tall through a layer that ends, their pads 10 µm thick solved as
    // their faces 100 µm apart: given the room before the vias' walls, at a
    // dense limit 44 cells over the metals' 600 the facing walls kept their
    // 40 and the vias' walls had none, C11 23 % low.
    void aMetalsFacingWallsTakeWhatTheViasWallsLeave()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            return l;
        };
        rf::Stack stack;
        rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
        open.variant = QStringLiteral("open");
        rf::Layer pads = layer(rf::Layer::Metal, QStringLiteral("M1"), 10e-6, 1);
        pads.sigma = 5.8e7;
        pads.twoSheets = true;
        rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1);
        via.from = QStringLiteral("M1");
        via.to = QStringLiteral("M2");
        stack.layers << open << layer(rf::Layer::Substrate, QStringLiteral("SUB"), 100e-6, 1) << pads
                     << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), 100e-6, 4.1) << via << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
        const auto post = [](double x, double w) {
            return QList<rf::Conductor>{strip(x, 0, w, w), strip(x, 0, w, w, QStringLiteral("M2")), strip(x, 0, w, w, QStringLiteral("V1"))};
        };
        const QList<rf::Conductor> two = post(0, 100) + post(200, 100);
        const rf::Mesh mesh = meshed(two, 12.5);
        const auto endedWith = [&](int mostDense) {
            rf::ExtractControl ends;
            ends.mostDense = mostDense;
            rf::Extent over;
            over.layer = QStringLiteral("ILD");
            over.shapes = {QPolygonF(QRectF(-2000, -2000, 4300, 4100))};
            over.beyond = 1;
            ends.extents << over;
            return rf::extract(mesh, two, stack, 1e-6, {}, &ends);
        };
        const auto countIn = [](const QStringList& lines, const char* pattern) {
            for (const QString& l : lines)
                if (const QRegularExpressionMatch m = QRegularExpression(QLatin1String(pattern)).match(l); m.hasMatch()) return m.captured(1).toInt();
            return 0;
        };
        // Room for all.
        const rf::Extraction all = endedWith(100000);
        const int vias = countIn(all.lines, "(\\d+) panels in all"), facing = countIn(all.lines, "cells of their own, (\\d+) in all");
        QVERIFY2(all.ok() && vias > 0 && facing > 0, qPrintable((all.problems + all.lines).join(" | ")));
        const int metals = all.unknowns - vias - facing;
        // Half the facing walls' room: the vias' walls whole, the facing
        // walls fewer slices up.
        const rf::Extraction half = endedWith(metals + vias + facing / 2);
        QVERIFY2(half.ok() && countIn(half.lines, "(\\d+) panels in all") == vias && says(half.lines, "Fewer slices up than the mesh beside them asks")
                     && half.unknowns <= metals + vias + facing / 2,
                 qPrintable((half.problems + half.lines).join(" | ")));
        // Room for a cell: the vias' walls whole, the facing walls none -
        // their charge spread with their edge cells', said -, C11 near.
        const rf::Extraction one = endedWith(metals + vias + 1);
        QVERIFY2(one.ok() && one.unknowns == metals + vias && countIn(one.lines, "(\\d+) panels in all") == vias
                     && says(one.lines, "their charge is spread with their edge cells'"),
                 qPrintable((one.problems + one.lines).join(" | ")));
        for (const rf::Extraction* e : {&half, &one})
            QVERIFY2(std::abs(e->maxwell.at(0).at(0) / all.maxwell.at(0).at(0) - 1) < 0.02,
                     qPrintable(QStringLiteral("C11 %1 fF, with room for all %2").arg(e->maxwell.at(0).at(0) * 1e15).arg(all.maxwell.at(0).at(0) * 1e15)));
        // With no layer ending, the compressed bound's room - lowered to
        // reach it, and the solve held compressed: the facing walls fewer
        // slices up, then none, then the vias' walls coarser too, each said.
        // Uncounted, the vias' walls and the facing walls together passed the
        // bound, and the solve was refused once the Green's functions were
        // built; given the build's bound on them whatever the metals left,
        // the vias' walls alone did (1,304 cells at a bound of 952). Of the
        // same posts' C11 with room for all and no layer ending, dense.
        const rf::Extraction unended = rf::extract(mesh, two, stack, 1e-6);
        QVERIFY2(unended.ok() && unended.unknowns == all.unknowns, qPrintable((unended.problems + unended.lines).join(" | ")));
        const auto compressedWith = [&](int bound) {
            rf::ExtractControl ctl;
            ctl.mostDense = metals / 2;
            ctl.compressedBound = bound;
            return rf::extract(mesh, two, stack, 1e-6, {}, &ctl);
        };
        const rf::Extraction cHalf = compressedWith(metals + vias + facing / 2);
        QVERIFY2(cHalf.ok() && countIn(cHalf.lines, "(\\d+) panels in all") == vias && says(cHalf.lines, "Fewer slices up than the mesh beside them asks")
                     && says(cHalf.lines, "what the compressed bound of") && cHalf.unknowns <= metals + vias + facing / 2,
                 qPrintable((cHalf.problems + cHalf.lines).join(" | ")));
        const rf::Extraction cOne = compressedWith(metals + vias + 1);
        QVERIFY2(cOne.ok() && cOne.unknowns == metals + vias && countIn(cOne.lines, "(\\d+) panels in all") == vias
                     && says(cOne.lines, "their charge is spread with their edge cells'"),
                 qPrintable((cOne.problems + cOne.lines).join(" | ")));
        const rf::Extraction cVias = compressedWith(metals + vias / 2);
        const int coarser = countIn(cVias.lines, "(\\d+) panels in all");
        QVERIFY2(cVias.ok() && coarser > 0 && coarser <= vias / 2 && cVias.unknowns == metals + coarser
                     && says(cVias.lines, "Their panels are coarser than the mesh beside them")
                     // (The vias' own line, its parenthesis closing where the
                     //  facing walls' goes on to the vias' walls': that note
                     //  names the bound too, and met this with the vias'
                     //  reason not set, "the build's bound on them".)
                     && says(cVias.lines, QStringLiteral("what the compressed bound of %1 leaves beside the metals' %2)")
                                               .arg(metals + vias / 2)
                                               .arg(metals)),
                 qPrintable((cVias.problems + cVias.lines).join(" | ")));
        // Under the metals' own cells: refused before the Green's functions
        // are built, the bound named - before the nets' returns are listed,
        // which a refusal after the build has.
        {
            QElapsedTimer clock;
            clock.start();
            const rf::Extraction under = compressedWith(metals - 1);
            QVERIFY2(!under.ok() && says(under.problems, QStringLiteral("compressed (%1 at most)").arg(metals - 1)) && clock.elapsed() < 2000,
                     qPrintable(under.problems.join(" | ") + QStringLiteral(" in %1 ms").arg(clock.elapsed())));
            QVERIFY(under.returns.isEmpty());
        }
        for (const rf::Extraction* e : {&cHalf, &cOne, &cVias})
            QVERIFY2(std::abs(e->maxwell.at(0).at(0) / unended.maxwell.at(0).at(0) - 1) < 0.005,
                     qPrintable(QStringLiteral("compressed, C11 %1 fF, with room for all %2").arg(e->maxwell.at(0).at(0) * 1e15).arg(unended.maxwell.at(0).at(0) * 1e15)));
    }

    // Two conductors 250 nm thick, solved as their faces, 66 nm apart, the
    // room beside their walls filled from a 10 nm film over them of eps_r
    // 11.7 under 1 µm of oxide, on 1 µm of oxide with no ground: their C
    // across the gap is the film's. A 2D finite-element solve of the same
    // cross-section reads their odd mode's, (C11 - C12)/2, 513.0 pF/m, and
    // 238.4 with the film oxide - with no ground the odd mode, which holds
    // for any far boundary, where -C12 rises as it recedes. With the walls'
    // charge spread with their edge cells' it took the face's view of the
    // stack, the film lying on it: -C12 198.6 pF/m, 61 % low, and not even
    // rising with the film's eps_r - at 8.5 C12 came out positive, +0.64
    // pF/m. Their walls' cells of their own (facingWalls()) are where they
    // stand, in the room.
    void aFilmOverAMetalsFacingWallsIsTheirGapsPermittivity()
    {
        const auto stackOf = [](double film) {
            rf::Stack s = layered({{3.9, 1e-6}});
            s.layers[0].variant = QStringLiteral("open");
            s.layers.last().thickness = 0.25e-6;
            s.layers.last().sigma = 1e4;
            s.layers.last().twoSheets = true;
            rf::Layer d;
            d.kind = rf::Layer::Dielectric;
            d.name = QStringLiteral("FILM");
            d.tag = QStringLiteral("film");
            d.thickness = 10e-9;
            d.epsr = film;
            rf::Layer clad = d;
            clad.name = QStringLiteral("CLAD");
            clad.tag = QStringLiteral("clad");
            clad.thickness = 1e-6;
            clad.epsr = 3.9;
            s.layers << d << clad;
            return s;
        };
        const QList<rf::Conductor> sides{strip(-1.675, 0, 1.642, 5), strip(0.033, 0, 1.642, 5)};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        how.maximum = 0.5e-6;
        how.gaps = true;   // (as the tab meshes: its sides graded to the gap they face)
        const rf::Mesh mesh = rf::meshOf(sides, how, stackOf(11.7), 0);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        double last = 0;
        // (Each film's eps_r and its odd mode's exact C where known.)
        const QList<std::pair<double, double>> films{{3.9, 238.4e-12}, {6, 0}, {8.5, 0}, {11.7, 513.0e-12}};
        for (const auto& [film, exact] : films) {
            // (Under the sanitizers, some 20 s a solve: the two where it went
            //  wrong alone.)
            if (slowBuild() && film < 8) continue;
            const rf::Extraction e = rf::extract(mesh, sides, stackOf(film));
            QVERIFY2(e.ok() && e.perMetre.fromMiddle, qPrintable(e.problems.join(" | ")));
            const auto& c = e.perMetre.maxwell;
            const double odd = (c.at(0).at(0) - c.at(0).at(1)) / 2;
            const QString said = QStringLiteral("the film's eps_r %1: C11 %2, C12 %3 pF/m, the odd mode's %4")
                                     .arg(film).arg(c.at(0).at(0) * 1e12).arg(c.at(0).at(1) * 1e12).arg(odd * 1e12);
            QVERIFY2(c.at(0).at(1) < 0 && odd > last, qPrintable(said));
            if (exact > 0) QVERIFY2(std::abs(odd / exact - 1) < 0.005, qPrintable(said));
            last = odd;
        }
    }

    // A straight line drawn at an angle says so, where it was "not the same
    // along all of it": its values per metre
    // are of a line along x or y. Along x, they are there.
    void aLineDrawnAtAnAngleSaysItsValuesPerMetreAreOfAnAxis()
    {
        const rf::Stack stack = grounded(4, 100e-6);
        for (const double deg : {0.0, 30.0}) {
            const double a = deg * M_PI / 180, ca = std::cos(a), sa = std::sin(a);
            const auto rot = [&](double x, double y) { return QPointF(x * ca - y * sa, x * sa + y * ca); };
            rf::Conductor c;
            c.layer = QStringLiteral("M1");
            c.outline = QPolygonF(QList<QPointF>{rot(0, -50), rot(2000, -50), rot(2000, 50), rot(0, 50)});
            // (Its corners on a nanometre, as a GDS file's and the booleans'
            //  are: taken within 1e-6 of its sides' lengths, it was no
            //  rectangle - the review of e63dc3e4.)
            for (QPointF& p : c.outline) p = QPointF(std::round(p.x() * 1e3) / 1e3, std::round(p.y() * 1e3) / 1e3);
            rf::MeshSettings how;
            how.maximum = 100e-6;
            how.cellsAcross = 4;
            const rf::Mesh mesh = rf::meshOf({c}, how, stack, 0);
            const rf::Extraction e = rf::extract(mesh, {c}, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            if (deg == 0) QVERIFY2(e.perMetre.fromMiddle, qPrintable(e.perMetre.said));
            else QVERIFY2(!e.perMetre.fromMiddle && e.perMetre.said.contains(QStringLiteral("drawn at 30 degrees")), qPrintable(e.perMetre.said));
        }
    }

    // The charge past the dense limit, solved compressed (past 8,000 cells
    // the charge solve was refused). On one mesh, a coplanar line's, held
    // compressed - its dense
    // limit set to 200 cells - it is the dense solve's to 1e-4; past the
    // build's own 8,000, a coplanar sheet in air is its conformal map's
    // within 0.5 %; and a layer that ends, whose correction is between every
    // two cells, is refused compressed, by name.
    // A compressed charge solve that does not converge is said, and the
    // answer ends there - read on, every net's row of its empty matrix was
    // taken, and a coplanar line of faces over no ground crashed the
    // program. One that stalls short of GMRES's 1e-8 but within the 1e-6
    // its P is compressed to is taken, and said: as close as P is held.
    void aCompressedSolveThatComesToNothingIsSaidAndOneThatStallsIsTaken()
    {
        const rf::Stack stack = grounded(4, 100e-6);
        const QList<rf::Conductor> line{strip(0, -25, 600, 50), strip(0, 35, 600, 100), strip(0, -135, 600, 100)};
        const rf::Mesh mesh = meshed(line, 10);
        rf::ExtractControl held;
        held.mostDense = 200;
        const rf::Extraction whole = rf::extract(mesh, line, stack, 1e-6, {}, &held);
        QVERIFY2(whole.ok(), qPrintable(whole.problems.join(" | ")));
        const QRegularExpressionMatch at = QRegularExpression(QStringLiteral("GMRES at most (\\d+) iteration")).match(whole.lines.join(' '));
        QVERIFY2(at.hasMatch() && at.captured(1).toInt() > 3, qPrintable(whole.lines.join(" | ")));
        held.mostIterations = 1;
        const rf::Extraction none = rf::extract(mesh, line, stack, 1e-6, {}, &held);
        QVERIFY2(!none.ok() && says(none.problems, "did not converge") && none.c.isEmpty(), qPrintable(none.problems.join(" | ")));
        // Each of its two solves' coming to nothing ends it, the other solved:
        // the stack's alone, and the vacuum's alone after the stack's.
        held.mostVacuumIterations = 3000;
        const rf::Extraction stackAlone = rf::extract(mesh, line, stack, 1e-6, {}, &held);
        QVERIFY2(!stackAlone.ok() && says(stackAlone.problems, "did not converge") && stackAlone.maxwell.isEmpty() && stackAlone.c.isEmpty(),
                 qPrintable(stackAlone.problems.join(" | ")));
        held.mostIterations = 0;
        held.mostVacuumIterations = 1;
        const rf::Extraction vacuumAlone = rf::extract(mesh, line, stack, 1e-6, {}, &held);
        QVERIFY2(!vacuumAlone.ok() && says(vacuumAlone.problems, "did not converge") && vacuumAlone.maxwell.size() == 3
                     && vacuumAlone.maxwell0.isEmpty() && vacuumAlone.c.isEmpty(),
                 qPrintable(vacuumAlone.problems.join(" | ")));
        held.mostVacuumIterations = 0;
        // (An iteration short of converging: some four times its 1e-8.)
        held.mostIterations = at.captured(1).toInt() - 1;
        const rf::Extraction stalled = rf::extract(mesh, line, stack, 1e-6, {}, &held);
        QVERIFY2(stalled.ok() && says(stalled.lines, "GMRES stopped short of its residual"),
                 qPrintable((stalled.problems + stalled.lines).join(" | ")));
        double apart = 0, largest = 0;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) {
                apart = std::max(apart, std::abs(stalled.c.at(i).at(j) - whole.c.at(i).at(j)));
                largest = std::max(largest, std::abs(whole.c.at(i).at(j)));
            }
        QVERIFY2(apart < 1e-4 * largest, qPrintable(QStringLiteral("%1 apart, of %2").arg(apart).arg(largest)));
    }

    void theChargePastTheDenseLimitIsSolvedCompressed()
    {
        const rf::Stack stack = grounded(4, 100e-6);
        const QList<rf::Conductor> line{strip(0, -25, 600, 50), strip(0, 35, 600, 100), strip(0, -135, 600, 100)};
        const rf::Mesh mesh = meshed(line, 10);
        QVERIFY2(mesh.ok() && mesh.cells.size() > 400, qPrintable(QString::number(mesh.cells.size())));
        const rf::Extraction dense = rf::extract(mesh, line, stack);
        rf::ExtractControl held;
        held.mostDense = 200;
        const rf::Extraction compressed = rf::extract(mesh, line, stack, 1e-6, {}, &held);
        QVERIFY2(dense.ok() && compressed.ok(), qPrintable((dense.problems + compressed.problems).join(" | ")));
        QVERIFY2(says(compressed.lines, "solved compressed") && !says(dense.lines, "solved compressed"), qPrintable(compressed.lines.join(" | ")));
        // (Its cells' line says so too, where it gave the dense matrix it
        //  would have taken as the one solved - "a dense matrix of 692.0 MB
        //  to solve" beside "held in 129.0 MB".)
        QVERIFY2(says(compressed.lines, "a charge on each, held compressed") && !says(compressed.lines, "a dense matrix of"),
                 qPrintable(compressed.lines.join(" | ")));
        QVERIFY2(says(dense.lines, "a charge on each, a dense matrix of"), qPrintable(dense.lines.join(" | ")));
        double apart = 0, largest = 0;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) {
                apart = std::max(apart, std::abs(compressed.c.at(i).at(j) - dense.c.at(i).at(j)));
                largest = std::max(largest, std::abs(dense.c.at(i).at(j)));
            }
        QVERIFY2(apart < 1e-4 * largest, qPrintable(QStringLiteral("%1 apart, of %2").arg(apart).arg(largest)));
        // (Its near field's LU the preconditioner: 14 iterations on this
        //  mesh of 1,922 cells, where its diagonal alone took 32.)
        {
            const QRegularExpressionMatch at = QRegularExpression(QStringLiteral("GMRES at most (\\d+) iteration")).match(compressed.lines.join(' '));
            QVERIFY2(at.hasMatch() && at.captured(1).toInt() <= 20, qPrintable(compressed.lines.join(" | ")));
        }
        // (P held real, as it is: under half the dense matrix's 8 n^2 bytes
        //  on this mesh, where held complex it took as much as that; and the
        //  dense size said a real matrix's.)
        {
            const QRegularExpressionMatch at =
                QRegularExpression(QStringLiteral("P held in ([0-9.]+) MB where dense it would take ([0-9.]+) MB")).match(compressed.lines.join(' '));
            QVERIFY2(at.hasMatch(), qPrintable(compressed.lines.join(" | ")));
            const double held = at.captured(1).toDouble(), denseMb = at.captured(2).toDouble();
            const double real = 8.0 * double(mesh.cells.size()) * double(mesh.cells.size()) / (1024 * 1024);
            QVERIFY2(std::abs(denseMb / real - 1) < 0.01 && held < 0.6 * denseMb, qPrintable(compressed.lines.join(" | ")));
        }
        // (Its near field past a cap of pairs: held within a side - 18,810
        //  pairs of the 34,203, GMRES 17 iterations -, and past even half a
        //  side the diagonal alone - 32 -, said, and the answer the same.)
        {
            const QRegularExpressionMatch at = QRegularExpression(QStringLiteral("LU of (\\d+) pairs")).match(compressed.lines.join(' '));
            QVERIFY2(at.hasMatch(), qPrintable(compressed.lines.join(" | ")));
            const qint64 all = at.captured(1).toLongLong();
            QVERIFY2(!says(compressed.lines, "past its cap"), qPrintable(compressed.lines.join(" | ")));
            for (const qint64 cap : {all - 1, qint64(mesh.cells.size() / 2)}) {
                rf::ExtractControl capped = held;
                capped.mostNearPairs = cap;
                const rf::Extraction e = rf::extract(mesh, line, stack, 1e-6, {}, &capped);
                QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
                const bool diagonal = cap < mesh.cells.size();
                QVERIFY2(says(e.lines, diagonal ? "diagonal alone the preconditioner" : "held within 1 of a side"), qPrintable(e.lines.join(" | ")));
                double off = 0;
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) off = std::max(off, std::abs(e.c.at(i).at(j) - dense.c.at(i).at(j)));
                QVERIFY2(off < 1e-4 * largest, qPrintable(QStringLiteral("cap %1: %2 apart, of %3").arg(cap).arg(off).arg(largest)));
            }
            // (At its cap exactly: all its pairs, factored.)
            rf::ExtractControl atCap = held;
            atCap.mostNearPairs = all;
            const rf::Extraction e = rf::extract(mesh, line, stack, 1e-6, {}, &atCap);
            QVERIFY2(e.ok() && says(e.lines, QStringLiteral("LU of %1 pairs, some").arg(all)) && !says(e.lines, "past its"),
                     qPrintable((e.problems + e.lines).join(" | ")));
        }
        // (Its LU's fill estimated before it is made, and the pairs halved
        //  past a bound on it as past the cap of pairs - the cap bounds what
        //  the LU is given, not what it fills to (a near field under its cap
        //  whose LU crashed the app). 326,302 entries on this mesh of 1,922 cells and
        //  34,203 pairs, 155,140 within a side.)
        {
            const QRegularExpressionMatch at =
                QRegularExpression(QStringLiteral("LU of (\\d+) pairs, some (\\d+) entries estimated, (\\w+)'s LU")).match(compressed.lines.join(' '));
            QVERIFY2(at.hasMatch(), qPrintable(compressed.lines.join(" | ")));
            const qint64 pairs = at.captured(1).toLongLong(), fill = at.captured(2).toLongLong();
            // (Its L and U the pairs either side of the diagonal, the
            //  diagonal, and what fills in: 326,302 on this mesh, where the
            //  near field itself has 66,484 - the count along the
            //  elimination tree's paths, L's and U's both.)
            const qint64 n = mesh.cells.size();
            QVERIFY2(fill > 2 * pairs - n && fill < n * n && std::abs(double(fill) / 326302 - 1) < 0.1, qPrintable(compressed.lines.join(" | ")));
            for (const qint64 bound : {fill, fill - 1, n}) {
                rf::ExtractControl bounded = held;
                bounded.mostNearFill = bound;
                const rf::Extraction e = rf::extract(mesh, line, stack, 1e-6, {}, &bounded);
                QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
                const QString all = e.lines.join(" | ");
                if (bound == fill) {
                    QVERIFY2(!says(e.lines, "past its") && says(e.lines, QStringLiteral("LU of %1 pairs").arg(pairs)), qPrintable(all));
                    continue;
                }
                QVERIFY2(says(e.lines, QStringLiteral("LU past its bound of %1 entries").arg(bound)), qPrintable(all));
                QVERIFY2(says(e.lines, bound == n ? "diagonal alone the preconditioner" : "held within 1 of a side"), qPrintable(all));
                double off = 0;
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) off = std::max(off, std::abs(e.c.at(i).at(j) - dense.c.at(i).at(j)));
                QVERIFY2(off < 1e-4 * largest, qPrintable(QStringLiteral("bound %1: %2 apart, of %3").arg(bound).arg(off).arg(largest)));
            }
        }
        // (A quasi-static study's mesh is held compressed, so the tab's mesh
        //  is not refused past the dense limit either.)
        {
            rf::Model model = rf::Model::blank();
            rf::Node* study = model.root.child(QStringLiteral("rf_study"));
            QVERIFY(study != nullptr);
            study->props.insert(QStringLiteral("kind"), QStringLiteral("quasi_static"));
            const rf::MeshSettings tab = rf::tabMeshSettings(model, nullptr);
            QVERIFY(tab.chargeCompressed && !tab.compressed);
            // (Its mesh past the dense limit not refused, and said held
            //  compressed: a 300 µm plate in 2.5 µm cells, 14,400 of them.)
            rf::MeshSettings plate = tab;
            plate.maximum = 2.5e-6;
            plate.cellsAcross = 0;
            plate.edges = false;
            const rf::Mesh past = rf::meshOf({strip(0, 0, 300, 300)}, plate, stack, 0);
            QVERIFY2(past.ok() && past.cells.size() > 8000, qPrintable(QStringLiteral("%1: %2").arg(past.cells.size()).arg(past.problems.join(" | "))));
            QVERIFY2(says(past.lines, "past the dense limit (8000): held compressed"), qPrintable(past.lines.join(" | ")));
        }
        // (Past the build's own limit: the sheet in air, 2 µm gaps, its
        //  grounds 160 µm, against 4 eps0 K(k)/K(k') with its grounds finite -
        //  52.1345 pF/m.)
        if (slowBuild()) return;
        rf::Stack air = grounded(1, 100e-6);
        air.layers[0].variant = QStringLiteral("open");
        const QList<rf::Conductor> sheet{strip(0, -25, 1000, 50), strip(0, 27, 1000, 160), strip(0, -187, 1000, 160)};
        rf::MeshSettings how;
        how.cellsAcross = 16;
        how.maximum = 7e-6;
        how.gaps = true;
        how.compressed = true;
        const rf::Mesh fine = rf::meshOf(sheet, how, air, 0);
        QVERIFY2(fine.ok() && fine.cells.size() > 8000, qPrintable(QStringLiteral("%1 cells: %2").arg(fine.cells.size()).arg(fine.problems.join(" | "))));
        const rf::Extraction past = rf::extract(fine, sheet, air);
        QVERIFY2(past.ok() && says(past.lines, "solved compressed"), qPrintable((past.problems + past.lines).join(" | ")));
        int s = 0;
        for (int i = 1; i < 3; ++i)
            if (past.c.at(i).at(i) < past.c.at(s).at(s)) s = i;
        const double c = past.perMetre.maxwell.at(s).at(s);
        qWarning().noquote() << QStringLiteral("%1 cells: C %2 pF/m against the conformal map's 52.1345").arg(fine.cells.size()).arg(c * 1e12)
                             << past.lines.filter(QStringLiteral("compressed")).join(' ');
        QVERIFY2(std::abs(c / 52.1345e-12 - 1) < 0.005, qPrintable(QString::number(c * 1e12)));
        // (A layer that ends: refused compressed, by name.)
        rf::ExtractControl ends;
        ends.mostDense = 200;
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(-100, -300, 800, 600))};
        e.beyond = 1;
        ends.extents << e;
        const rf::Extraction ended = rf::extract(mesh, line, stack, 1e-6, {}, &ends);
        QVERIFY2(!ended.ok() && says(ended.problems, "SUB ends") && says(ended.problems, "fewer cells across"), qPrintable(ended.problems.join(" | ")));
    }

    // A via as tall as it is wide or taller carries charge on its walls, of
    // its net: a cube - two squares 100 µm across, 100 µm apart, joined by
    // a via as wide - reads the capacitance of the unit cube (Hwang and
    // Mascagni, J. Appl. Phys. 95(7), 2004: 0.6606785 of 4 pi eps0 a) to
    // half a per cent, where with its two squares alone it read 15.5 %
    // under, and turned 30 degrees reads the same. Two such posts through
    // a dielectric that ends, its one shape over everything, read what it
    // drawn everywhere does: a wall's cells are buried in it, their bound
    // charge with them. A via wider than it is tall is still a wire, no
    // charge on it - wide as its least width at any angle, of its hull: an
    // L 30 µm thick, its arms 100 long, is 92 across.
    void aViaAsTallAsItIsWideCarriesChargeOnItsWalls()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            return l;
        };
        const double a = 100e-6;
        const auto stackOf = [&](double gap, double epsr) {
            rf::Stack s;
            rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
            open.variant = QStringLiteral("open");
            rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1);
            via.from = QStringLiteral("M1");
            via.to = QStringLiteral("M2");
            s.layers << open << layer(rf::Layer::Substrate, QStringLiteral("SUB"), a, 1) << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1)
                     << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), gap, epsr) << via << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
            return s;
        };
        const auto post = [](double x) {
            return QList<rf::Conductor>{strip(x, 0, 100, 100), strip(x, 0, 100, 100, QStringLiteral("M2")), strip(x, 0, 100, 100, QStringLiteral("V1"))};
        };
        const QList<rf::Conductor> cube = post(0);
        const rf::Extraction e = rf::extract(meshed(cube, 12.5), cube, stackOf(a, 1));
        QVERIFY2(e.ok() && e.maxwell.size() == 1, qPrintable(e.problems.join(" | ")));
        QVERIFY2(says(e.lines, "1 via(s) of V1 are as tall as they are wide or taller: their walls carry charge"), qPrintable(e.lines.join(" | ")));
        const double exact = 0.6606785 * 4 * M_PI * rf::kEps0 * a;
        // (To half a per cent: its walls' panels about square, as the
        //  mesh's cells beside them - four up it always read 0.7 % under.)
        QVERIFY2(std::abs(e.maxwell.at(0).at(0) / exact - 1) < 0.005,
                 qPrintable(QStringLiteral("C %1 fF, the cube's %2").arg(e.maxwell.at(0).at(0) * 1e15).arg(exact * 1e15)));

        // Turned 30 degrees: the same cube. (Its box's narrower side taken
        // for its width read it wider than tall, and its walls none.)
        QList<rf::Conductor> turned = cube;
        QTransform turn;
        turn.translate(50, 50);
        turn.rotate(30);
        turn.translate(-50, -50);
        for (rf::Conductor& c : turned) c.outline = turn.map(c.outline);
        const rf::Extraction thirty = rf::extract(meshed(turned, 12.5), turned, stackOf(a, 1));
        QVERIFY2(thirty.ok() && std::abs(thirty.maxwell.at(0).at(0) / e.maxwell.at(0).at(0) - 1) < 2e-3,
                 qPrintable(QStringLiteral("C %1 fF turned, %2 square").arg(thirty.maxwell.value(0).value(0) * 1e15).arg(e.maxwell.at(0).at(0) * 1e15)));

        // The same via drawn with ten points a side - a round via's many
        // sides, its panels even lengths round it -: the same cube.
        QList<rf::Conductor> pointed = cube;
        QPolygonF many;
        for (int side = 0; side < 4; ++side)
            for (int k = 0; k < 10; ++k) {
                const double t = 10.0 * k;
                many << (side == 0 ? QPointF(t, 0) : side == 1 ? QPointF(100, t) : side == 2 ? QPointF(100 - t, 100) : QPointF(0, 100 - t));
            }
        pointed[2].outline = many;
        const rf::Extraction round = rf::extract(meshed(pointed, 12.5), pointed, stackOf(a, 1));
        QVERIFY2(round.ok() && std::abs(round.maxwell.at(0).at(0) / e.maxwell.at(0).at(0) - 1) < 2e-3,
                 qPrintable(QStringLiteral("C %1 fF, as a square %2").arg(round.maxwell.value(0).value(0) * 1e15).arg(e.maxwell.at(0).at(0) * 1e15)));

        // Two posts 100 µm apart through eps_r 4: ended over everything, as
        // it drawn everywhere.
        const QList<rf::Conductor> two = post(0) + post(200);
        const rf::Mesh mesh = meshed(two, 12.5);
        const rf::Extraction everywhere = rf::extract(mesh, two, stackOf(a, 4));
        rf::ExtractControl ends;
        rf::Extent over;
        over.layer = QStringLiteral("ILD");
        over.shapes = {QPolygonF(QRectF(-2000, -2000, 4300, 4100))};
        over.beyond = 1;
        ends.extents << over;
        const rf::Extraction ended = rf::extract(mesh, two, stackOf(a, 4), 1e-6, {}, &ends);
        QVERIFY2(everywhere.ok() && ended.ok(), qPrintable((everywhere.problems + ended.problems).join(" | ")));
        for (const auto& [i, j] : {std::pair(0, 0), std::pair(0, 1)}) {
            const double drawn = everywhere.maxwell.at(i).at(j), shape = ended.maxwell.at(i).at(j);
            QVERIFY2(std::abs(shape / drawn - 1) < 0.01, qPrintable(QStringLiteral("C%1%2 %3 fF ended over everything, %4 drawn everywhere")
                                                                     .arg(i + 1).arg(j + 1).arg(shape * 1e15).arg(drawn * 1e15)));
        }

        // The cube's via drawn as two, 40 and 60 µm tall, stacked through a
        // pad of their own size - a pillar under its cap -: each squat, the
        // column the cube's, its walls the cube's C. Through a plate (nine
        // times their area), each its own: none.
        const auto stackedOf = [&](double pad) {
            rf::Stack s;
            rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
            open.variant = QStringLiteral("open");
            rf::Layer lower = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1), upper = layer(rf::Layer::Via, QStringLiteral("V2"), 0, 1);
            lower.from = QStringLiteral("M1");
            lower.to = QStringLiteral("MP");
            upper.from = QStringLiteral("MP");
            upper.to = QStringLiteral("M2");
            s.layers << open << layer(rf::Layer::Substrate, QStringLiteral("SUB"), a, 1) << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1)
                     << layer(rf::Layer::Dielectric, QStringLiteral("ILD1"), 0.4 * a, 1) << lower << layer(rf::Layer::Metal, QStringLiteral("MP"), 0, 1)
                     << layer(rf::Layer::Dielectric, QStringLiteral("ILD2"), 0.6 * a, 1) << upper << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
            const QList<rf::Conductor> shapes = {strip(0, 0, 100, 100), strip(50 - pad / 2, 50 - pad / 2, pad, pad, QStringLiteral("MP")),
                                                 strip(0, 0, 100, 100, QStringLiteral("M2")), strip(0, 0, 100, 100, QStringLiteral("V1")),
                                                 strip(0, 0, 100, 100, QStringLiteral("V2"))};
            return rf::extract(meshed(shapes, 12.5), shapes, s);
        };
        const rf::Extraction stacked = stackedOf(100), plate = stackedOf(300);
        QVERIFY2(stacked.ok() && plate.ok(), qPrintable((stacked.problems + plate.problems).join(" | ")));
        QVERIFY2(says(stacked.lines, "2 via(s) of V1, V2 are as tall as they are wide or taller: their walls carry charge")
                     && says(stacked.lines, "2 of them are stacked on each other through pads no larger than themselves"),
                 qPrintable(stacked.lines.join(" | ")));
        QVERIFY2(std::abs(stacked.maxwell.at(0).at(0) / e.maxwell.at(0).at(0) - 1) < 5e-3,
                 qPrintable(QStringLiteral("C %1 fF stacked, %2 whole").arg(stacked.maxwell.at(0).at(0) * 1e15).arg(e.maxwell.at(0).at(0) * 1e15)));
        QVERIFY2(!says(plate.lines, "their walls carry charge"), qPrintable(plate.lines.join(" | ")));

        // A via wider than it is tall: none.
        const rf::Extraction squat = rf::extract(meshed(cube, 12.5), cube, stackOf(0.8 * a, 1));
        QVERIFY2(squat.ok() && !says(squat.lines, "their walls carry charge"), qPrintable(squat.lines.join(" | ")));

        // An L: its hull's least width 130/sqrt(2), 92 µm - its inner
        // corner, kept, made it 70. 80 µm tall, none; 95, walls.
        QList<rf::Conductor> ell = cube;
        ell[2].outline = QPolygonF({QPointF(0, 0), QPointF(100, 0), QPointF(100, 30), QPointF(30, 30), QPointF(30, 100), QPointF(0, 100)});
        const rf::Extraction lower = rf::extract(meshed(ell, 12.5), ell, stackOf(0.8 * a, 1));
        const rf::Extraction taller = rf::extract(meshed(ell, 12.5), ell, stackOf(0.95 * a, 1));
        QVERIFY2(lower.ok() && !says(lower.lines, "their walls carry charge"), qPrintable(lower.lines.join(" | ")));
        QVERIFY2(taller.ok() && says(taller.lines, "their walls carry charge"), qPrintable(taller.lines.join(" | ")));
    }

    // Past the dense limit, a via's walls are solved compressed with the
    // cells: their panels are unknowns of the charge solve, and the near
    // field's matrix, its preconditioner and GMRES were sized for the cells
    // alone - the walls' pairs written past it, a crash (SIGBUS, SIGSEGV)
    // every time (the review of e5e55fee: the cube at 60 across, and a
    // larger model of many vias). The cube and two posts, held to a dense limit of
    // 60 so that they are solved compressed: the dense answer, to 1e-4.
    void aViaWallsPastTheDenseLimitAreSolvedCompressed()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            return l;
        };
        const double a = 100e-6;
        rf::Stack s;
        rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
        open.variant = QStringLiteral("open");
        rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1);
        via.from = QStringLiteral("M1");
        via.to = QStringLiteral("M2");
        s.layers << open << layer(rf::Layer::Substrate, QStringLiteral("SUB"), a, 1) << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1)
                 << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), a, 4) << via << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
        const auto post = [](double x) {
            return QList<rf::Conductor>{strip(x, 0, 100, 100), strip(x, 0, 100, 100, QStringLiteral("M2")), strip(x, 0, 100, 100, QStringLiteral("V1"))};
        };
        for (const QList<rf::Conductor>& shapes : {post(0), post(0) + post(200)}) {
            const rf::Mesh mesh = meshed(shapes, 12.5);
            const rf::Extraction dense = rf::extract(mesh, shapes, s);
            QVERIFY2(dense.ok(), qPrintable(dense.problems.join(" | ")));
            // And with the near field past its cap of pairs, P's diagonal alone
            // its preconditioner: the walls' own entries in it too (the review
            // of 97c03a17 - left to the cells, the program ended there).
            for (const qint64 pairs : {qint64(0), qint64(1)}) {
                rf::ExtractControl held;
                held.mostDense = 60;
                held.mostNearPairs = pairs;
                const rf::Extraction compressed = rf::extract(mesh, shapes, s, 1e-6, {}, &held);
                QVERIFY2(compressed.ok(), qPrintable(compressed.problems.join(" | ")));
                QVERIFY2(says(compressed.lines, "their walls carry charge") && says(compressed.lines, "solved compressed")
                             && !says(dense.lines, "solved compressed") && (pairs == 0 || says(compressed.lines, "diagonal alone")),
                         qPrintable(compressed.lines.join(" | ")));
                QCOMPARE(compressed.unknowns, dense.unknowns);
                for (int i = 0; i < dense.maxwell.size(); ++i)
                    for (int j = 0; j < dense.maxwell.size(); ++j) {
                        const double d = dense.maxwell.at(i).at(j), c = compressed.maxwell.at(i).at(j);
                        QVERIFY2(std::abs(c - d) < 1e-4 * std::abs(dense.maxwell.at(i).at(i)),
                                 qPrintable(QStringLiteral("C%1%2 %3 fF compressed (pairs %5), %4 dense")
                                                .arg(i + 1).arg(j + 1).arg(c * 1e15).arg(d * 1e15).arg(pairs)));
                    }
            }
        }
    }

    // The vias' walls come within the cells the solve gives them: with a
    // layer that ends, what its dense limit leaves beside the metals' -
    // coarser, then none, said -, not counted against it and refused; and
    // past the build's own bound, every via's panels coarser alike, the
    // count within it (cut from the chords as made: a square's sides each
    // a whole share, seven round was eight), and as many as still fit once
    // coarser (132 posts 16 a post were 2112, four a post 528 - three up
    // fit). None is decided of the fewest as cut: a slot 20 by 100 µm is
    // six round at the fewest, not four.
    void aViaWallsComeWithinTheCellsTheSolveGivesThem()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            return l;
        };
        const auto stackOf = [&](double sub, double gap, double epsr) {
            rf::Stack s;
            rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
            open.variant = QStringLiteral("open");
            rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1);
            via.from = QStringLiteral("M1");
            via.to = QStringLiteral("M2");
            s.layers << open << layer(rf::Layer::Substrate, QStringLiteral("SUB"), sub, 1) << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1)
                     << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), gap, epsr) << via << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
            return s;
        };
        const auto post = [](double x, double y, double w) {
            return QList<rf::Conductor>{strip(x, y, w, w), strip(x, y, w, w, QStringLiteral("M2")), strip(x, y, w, w, QStringLiteral("V1"))};
        };
        const double a = 100e-6;
        const QList<rf::Conductor> two = post(0, 0, 100) + post(200, 0, 100);
        const rf::Mesh mesh = meshed(two, 12.5);
        const auto endedWith = [&](int mostDense) {
            rf::ExtractControl ends;
            ends.mostDense = mostDense;
            rf::Extent over;
            over.layer = QStringLiteral("ILD");
            over.shapes = {QPolygonF(QRectF(-2000, -2000, 4300, 4100))};
            over.beyond = 1;
            ends.extents << over;
            return rf::extract(mesh, two, stackOf(a, a, 4), 1e-6, {}, &ends);
        };
        // (The layer drawn everywhere: the build's bound, the mesh's panels.)
        const rf::Extraction whole = rf::extract(mesh, two, stackOf(a, a, 4));
        QVERIFY2(whole.ok() && says(whole.lines, "their walls carry charge") && !says(whole.lines, "coarser"), qPrintable(whole.lines.join(" | ")));
        // 400 metals' cells: 20 left for the walls.
        const rf::Extraction coarse = endedWith(420);
        QVERIFY2(coarse.ok() && coarse.unknowns <= 420 && says(coarse.lines, "coarser than the mesh beside them")
                     && says(coarse.lines, "dense limit of 420"),
                 qPrintable((coarse.problems + coarse.lines).join(" | ")));
        QVERIFY2(std::abs(coarse.maxwell.at(0).at(0) / whole.maxwell.at(0).at(0) - 1) < 0.02,
                 qPrintable(QStringLiteral("C11 %1 fF coarse, %2").arg(coarse.maxwell.at(0).at(0) * 1e15).arg(whole.maxwell.at(0).at(0) * 1e15)));
        // 5 left, fewer than four round each: none, said, and solved.
        const rf::Extraction none = endedWith(405);
        QVERIFY2(none.ok() && none.unknowns == 400 && says(none.lines, "their walls carry no charge"),
                 qPrintable((none.problems + none.lines).join(" | ")));

        // Two slots 20 by 100 µm, six round each at the fewest: ten left,
        // none and solved (four a via counted, they took twelve and were
        // refused); thirteen, twelve.
        const QList<rf::Conductor> slotted{strip(0, 0, 20, 100), strip(0, 0, 20, 100, QStringLiteral("M2")), strip(0, 0, 20, 100, QStringLiteral("V1")),
                                         strip(200, 0, 20, 100), strip(200, 0, 20, 100, QStringLiteral("M2")), strip(200, 0, 20, 100, QStringLiteral("V1"))};
        const rf::Mesh slotMesh = meshed(slotted, 12.5);
        const auto slotsWith = [&](int mostDense) {
            rf::ExtractControl ends;
            ends.mostDense = mostDense;
            rf::Extent over;
            over.layer = QStringLiteral("ILD");
            over.shapes = {QPolygonF(QRectF(-2000, -2000, 4300, 4100))};
            over.beyond = 1;
            ends.extents << over;
            return rf::extract(slotMesh, slotted, stackOf(a, a, 4), 1e-6, {}, &ends);
        };
        const int metals = slotsWith(1).unknowns;   // (refused, its walls none)
        QVERIFY(metals > 0);
        const rf::Extraction ten = slotsWith(metals + 10), thirteen = slotsWith(metals + 13);
        QVERIFY2(ten.ok() && ten.unknowns == metals && says(ten.lines, "would take 12 cells at the fewest"),
                 qPrintable((ten.problems + ten.lines).join(" | ")));
        QVERIFY2(thirteen.ok() && thirteen.unknowns == metals + 12 && says(thirteen.lines, "12 panels in all"),
                 qPrintable((thirteen.problems + thirteen.lines).join(" | ")));

        // 132 posts 20 µm across and tall, past the build's 2000: each
        // coarser alike, within it.
        QList<rf::Conductor> many;
        for (int i = 0; i < 132; ++i) many += post((i % 12) * 60.0, (i / 12) * 60.0, 20);
        const rf::Extraction e = rf::extract(meshed(many, 20), many, stackOf(20e-6, 20e-6, 1));
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        const QStringList said = e.lines.filter(QStringLiteral("132 via(s) of V1"));
        const QRegularExpressionMatch panels = QRegularExpression(QStringLiteral("(\\d+) panels in all")).match(said.value(0));
        QVERIFY2(panels.hasMatch() && panels.captured(1).toInt() <= 2000 && panels.captured(1).toInt() >= 1500
                     && said.first().contains(QStringLiteral("coarser")),
                 qPrintable(e.lines.join(" | ")));
    }

    // A lossy layer that ends loses inside its shapes, of a structure solved
    // whole too: G is tan delta eps dC/deps of the layer's own permittivity
    // there. The background's slab - beyond's - was nudged and counted
    // lossy, the shapes' own share not at all: two posts placed apart
    // across a diagonal (no uniform line) read G 0.54 of it with the layer
    // ended over everything, 0.89 ended round each post. Squat, their
    // metals inside the shapes: the local images moved with the layer too
    // (with them as they were, 2.7 % over).
    void aLossyLayerThatEndsLosesInsideItsShapes()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            return l;
        };
        const double a = 100e-6, tand = 0.01;
        const auto stackOf = [&](double epsr, double gap) {
            rf::Stack s;
            rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
            open.variant = QStringLiteral("open");
            rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1);
            via.from = QStringLiteral("M1");
            via.to = QStringLiteral("M2");
            rf::Layer ild = layer(rf::Layer::Dielectric, QStringLiteral("ILD"), gap, epsr);
            ild.tand = tand;
            s.layers << open << layer(rf::Layer::Substrate, QStringLiteral("SUB"), a, 1) << layer(rf::Layer::Metal, QStringLiteral("M1"), 0, 1)
                     << ild << via << layer(rf::Layer::Metal, QStringLiteral("M2"), 0, 1);
            return s;
        };
        const auto post = [](double x, double y) {
            return QList<rf::Conductor>{strip(x, y, 100, 100), strip(x, y, 100, 100, QStringLiteral("M2")), strip(x, y, 100, 100, QStringLiteral("V1"))};
        };
        const QList<rf::Conductor> two = post(0, 0) + post(200, 150);
        const rf::Mesh mesh = meshed(two, 12.5);
        const auto solved = [&](double epsr, const QList<QPolygonF>& shapes, double gap) {
            rf::ExtractControl ends;
            rf::Extent ex;
            ex.layer = QStringLiteral("ILD");
            ex.shapes = shapes;
            ex.beyond = 1;
            ends.extents << ex;
            return rf::extract(mesh, two, stackOf(epsr, gap), 1e-6, {}, shapes.isEmpty() ? nullptr : &ends);
        };
        const rf::Extraction drawn = solved(4, {}, a);
        const rf::Extraction over = solved(4, {QPolygonF(QRectF(-2000, -2000, 4300, 4100))}, a);
        // (Squat: no walls, the metals' cells inside the shapes.)
        const QList<QPolygonF> round{QPolygonF(QRectF(-20, -20, 140, 140)), QPolygonF(QRectF(180, 130, 140, 140))};
        const rf::Extraction each = solved(4, round, 0.8 * a), more = solved(4.04, round, 0.8 * a);
        QVERIFY2(drawn.ok() && over.ok() && each.ok() && more.ok(),
                 qPrintable((drawn.problems + over.problems + each.problems + more.problems).join(" | ")));
        for (const auto& [i, j] : {std::pair(0, 0), std::pair(0, 1)}) {
            // Ended over everything: as drawn everywhere, to what their C
            // differ by.
            QVERIFY2(std::abs(over.dielectricLoss.at(i).at(j) / drawn.dielectricLoss.at(i).at(j) - 1) < 0.02,
                     qPrintable(QStringLiteral("G%1%2 %3 ended over everything, %4 drawn everywhere")
                                    .arg(i + 1).arg(j + 1).arg(over.dielectricLoss.at(i).at(j)).arg(drawn.dielectricLoss.at(i).at(j))));
            // Ended round each: tan delta eps dC/deps, its own a per cent up.
            const double own = tand * 4 * (more.maxwell.at(i).at(j) - each.maxwell.at(i).at(j)) / 0.04;
            QVERIFY2(std::abs(each.dielectricLoss.at(i).at(j) / own - 1) < 0.01,
                     qPrintable(QStringLiteral("G%1%2 %3 ended round each, tan delta eps dC/deps %4")
                                    .arg(i + 1).arg(j + 1).arg(each.dielectricLoss.at(i).at(j)).arg(own)));
        }
    }

    // A layer that ends with none of its shapes near the conductors is
    // what it is beyond them there - and is solved so, not only said to
    // be. With no region of its own left to correct, the solve took the
    // stack as drawn, the layer everywhere: a laminate line far from a
    // die read the die's underfill, oxide and silicon over it, 39.3 Ohm
    // odd mode where they are air gives 50.8.
    void aLayerThatEndsFarFromTheConductorsIsWhatItIsBeyondItsShapes()
    {
        const QList<rf::Conductor> line{strip(0, 0, 400, 50)};
        const rf::Mesh mesh = meshed(line, 10);
        const rf::Extraction everywhere = rf::extract(mesh, line, grounded(4, 50e-6));
        const rf::Extraction air = rf::extract(mesh, line, grounded(1, 50e-6));
        rf::ExtractControl ends;
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(10000, 10000, 2, 2))};   // a speck 10 mm off
        e.beyond = 1;
        ends.extents << e;
        rf::Stack lossy = grounded(4, 50e-6);
        lossy.layers[1].tand = 0.05;   // (and none of its loss or conduction)
        lossy.layers[1].sigma = 10;
        const rf::Extraction speck = rf::extract(mesh, line, lossy, 1e-6, {}, &ends);
        QVERIFY2(everywhere.ok() && air.ok() && speck.ok(), qPrintable((everywhere.problems + air.problems + speck.problems).join(" | ")));
        QVERIFY2(says(speck.lines, "SUB has no shape within") && !says(speck.lines, "SUB conducts"), qPrintable(speck.lines.join(" | ")));
        const double c = speck.c.at(0).at(0), inAir = air.c.at(0).at(0), under = everywhere.c.at(0).at(0);
        QVERIFY2(std::abs(c / inAir - 1) < 1e-9 && under > 2 * inAir,
                 qPrintable(QStringLiteral("C %1 F, in air %2, the layer everywhere %3").arg(c).arg(inAir).arg(under)));
        QVERIFY2(std::abs(speck.c0.at(0).at(0) / air.c0.at(0).at(0) - 1) < 1e-9, qPrintable(QString::number(speck.c0.at(0).at(0))));
        QVERIFY2(!speck.dielectricLoss.isEmpty() && speck.dielectricLoss.at(0).at(0) == 0, qPrintable(QString::number(speck.dielectricLoss.value(0).value(0))));
    }

    // A metal solved as its two faces fills its thickness beside its walls
    // with a room of what is over it, "M1 (beside)" - a layer of its own
    // name, which the end of the layer it copies never reached: that layer
    // drawn over the whole plane in the metal's thickness, where beyond its
    // shapes it is air (the review of 2e549fec: a line far from a layer
    // drawn round something else read 47.2 Ohm, 50.8 with that layer air). A pair of 3 µm strips
    // 10 µm apart, solved as their faces, under 10 µm of eps_r 9.8 drawn only
    // as a speck 20 mm off: what they read with that layer as air.
    void aMetalsRoomBesideItsWallsEndsWithTheLayerItIsFilledWith()
    {
        const auto stackOf = [](double over) {
            rf::Stack s = grounded(4, 100e-6);
            s.layers.last().thickness = 3e-6;
            s.layers.last().sigma = 5.8e7;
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
        const rf::Mesh mesh = meshed(pair, 10);
        rf::ExtractControl ends;
        ends.extents << rf::Extent{QStringLiteral("OVER"), {QPolygonF(QRectF(20000, 20000, 2, 2))}, 1.0};   // a speck 20 mm off
        const rf::Extraction speck = rf::extract(mesh, pair, stackOf(9.8), 1e-6, {}, &ends);
        const rf::Extraction air = rf::extract(mesh, pair, stackOf(1));
        QVERIFY2(speck.ok() && air.ok(), qPrintable((speck.problems + air.problems).join(" | ")));
        QVERIFY2(says(speck.lines, "M1 is solved as its two faces"), qPrintable(speck.lines.join(" | ")));
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                QVERIFY2(std::abs(speck.c.at(i).at(j) - air.c.at(i).at(j)) < 1e-6 * air.c.at(i).at(i),
                         qPrintable(QStringLiteral("C%1%2 %3 fF, with the layer as air %4").arg(i + 1).arg(j + 1)
                                        .arg(speck.c.at(i).at(j) * 1e15).arg(air.c.at(i).at(j) * 1e15)));
    }

    void aPlateOverAGroundPlaneIsItsParallelPlateValuePlusFringing()
    {
        const double h = 10e-6;
        const rf::Stack stack = grounded(1.0, h);   // vacuum, so C0 and C are one
        struct Case {
            double side;   // µm
            double cell;
        };
        double previousExcess = 1e9;
        for (const Case& c : {Case{40, 5}, Case{80, 8}, Case{160, 16}}) {
            const QList<rf::Conductor> plate{strip(0, 0, c.side, c.side)};
            const rf::Mesh mesh = meshed(plate, c.cell);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            const rf::Extraction e = rf::extract(mesh, plate, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QCOMPARE(e.names.size(), 1);
            const double ideal = rf::kEps0 * std::pow(c.side * 1e-6, 2) / h;
            const double got = e.selfCapacitance(0);
            const double excess = got / ideal - 1;
            QVERIFY2(got > ideal, qPrintable(QStringLiteral("side %1 µm: %2 F vs the plate's %3 F").arg(c.side).arg(got).arg(ideal)));
            // What the edges add is one perimeter's worth of field, so it
            // is proportional to the height over the width - measured at
            // 4.7, 5.0 and 5.3 times h/a as the plate widens, the slow
            // drift being the logarithm the edge correction carries.
            const double perEdge = excess * (c.side * 1e-6) / h;
            QVERIFY2(perEdge > 4.0 && perEdge < 6.5,
                     qPrintable(QStringLiteral("side %1 µm: the edges add %2 of the plate's value, %3 times h/a")
                                    .arg(c.side).arg(excess).arg(perEdge)));
            // The wider the plate, the smaller the share the edges take.
            QVERIFY2(excess < previousExcess,
                     qPrintable(QStringLiteral("side %1 µm: fringing %2 of the plate's value, was %3")
                                    .arg(c.side).arg(excess).arg(previousExcess)));
            previousExcess = excess;
            // In vacuum there is nothing to tell C and C0 apart.
            QVERIFY(std::abs(e.c.at(0).at(0) - e.c0.at(0).at(0)) < 1e-12 * std::abs(e.c.at(0).at(0)));
        }
    }

    // A plate over a stack of several dielectrics: the parallel-plate
    // value of dielectrics in series, and the fringing above it. This is
    // the case where the images far down the stack carry real weight -
    // four slabs put four per cent of the potential past the strongest
    // sixty-four of them, where one slab puts a part in 1e11.
    void aPlateOverSeveralDielectricsIsTheirSeriesCapacitance()
    {
        const QList<QPair<double, double>> stack{{11.9, 4e-6}, {4.1, 2e-6}, {3.0, 2e-6}, {7.0, 2e-6}};
        double overEpsr = 0, height = 0;
        for (const auto& it : stack) {
            overEpsr += it.second / it.first;   // d/epsr, which is what adds in series
            height += it.second;
        }
        double previousExcess = 1e9;
        for (double side : {40.0, 80.0, 160.0}) {
            const QList<rf::Conductor> plate{strip(0, 0, side, side)};
            const rf::Mesh mesh = meshed(plate, side / 8);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            const rf::Extraction e = rf::extract(mesh, plate, layered(stack));
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            const double ideal = rf::kEps0 * std::pow(side * 1e-6, 2) / overEpsr;
            const double got = e.selfCapacitance(0);
            QVERIFY2(got > ideal, qPrintable(QStringLiteral("side %1 µm: %2 F vs the series value %3 F").arg(side).arg(got).arg(ideal)));
            // The same edge correction as over one dielectric, by the
            // whole height of the stack: measured at 4 to 6 times it.
            const double perEdge = (got / ideal - 1) * (side * 1e-6) / height;
            // Measured at 2.20, 2.10 and 1.94 as the plate widens - the
            // same edge correction as over one dielectric, with a smaller
            // constant because the fringing field runs through the top
            // layer rather than the series average. It is this that the
            // images far down the stack hold up: without them it reads
            // 2.27, 2.47, 4.81, rising where it should fall.
            QVERIFY2(perEdge > 1.5 && perEdge < 3.0,
                     qPrintable(QStringLiteral("side %1 µm: the edges add %2 of the series value, %3 times h/a")
                                    .arg(side).arg(got / ideal - 1).arg(perEdge)));
            QVERIFY(got / ideal - 1 < previousExcess);
            previousExcess = got / ideal - 1;
        }
    }

    // A microstrip's per-metre values, as the solver takes them - of its
    // middle cross-section, as if it ran on for ever - against Hammerstad
    // and Jensen's closed form at three widths: a narrow strip and both
    // branches of the older forms, so that one number agreeing is not taken
    // for a method that works. The same from a line of 400 µm and of 800,
    // which the whole over the length is not; and nearer the closed form
    // with twice the cells across.
    void aMicrostripsImpedanceIsThatOfTheClosedForm()
    {
        const double h = 100e-6, epsr = 9.8;
        const rf::Stack stack = grounded(epsr, h);
        const auto solve = [&](double w, double length, int across) {
            const QList<rf::Conductor> line{strip(0, 0, w, length)};
            rf::MeshSettings how;
            how.maximum = 40e-6;
            how.cellsAcross = across;
            return rf::extract(rf::meshOf(line, how, rf::Stack(), 0), line, stack);
        };
        rf::Extraction kept;
        double narrowZ0 = 0;
        for (const double w : {30.0, 100.0, 300.0}) {
            const rf::Extraction shortLine = solve(w, 400, 10), longLine = solve(w, 800, 10);
            QVERIFY2(shortLine.ok(), qPrintable(shortLine.problems.join(" | ")));
            QVERIFY2(longLine.ok(), qPrintable(longLine.problems.join(" | ")));
            QVERIFY2(longLine.perMetre.fromMiddle, qPrintable(longLine.perMetre.said));
            QVERIFY2(longLine.perMetre.said.contains(QStringLiteral("cross-section")), qPrintable(longLine.perMetre.said));
            const rf::LineParameters a = rf::lineParameters(shortLine, 0, 400e-6), b = rf::lineParameters(longLine, 0, 800e-6);
            QVERIFY2(a.ok() && b.ok(), qPrintable((a.problems + b.problems).join(" | ")));
            // The same per metre whatever the length: the ends are not in it.
            QVERIFY2(std::abs(a.c - b.c) <= 2e-3 * b.c && std::abs(a.c0 - b.c0) <= 2e-3 * b.c0,
                     qPrintable(QStringLiteral("W %1: C %2 and %3 pF/m, C0 %4 and %5 over 400 and 800 µm")
                                    .arg(w).arg(a.c * 1e12).arg(b.c * 1e12).arg(a.c0 * 1e12).arg(b.c0 * 1e12)));
            // Where the whole over the length has both ends' fringing in it,
            // and the more of it the shorter the line.
            const double whole400 = shortLine.selfCapacitance(0) / 400e-6, whole800 = longLine.selfCapacitance(0) / 800e-6;
            QVERIFY2(whole400 > whole800 && whole800 > 1.02 * b.c,
                     qPrintable(QStringLiteral("W %1: the whole over 400 µm %2, over 800 %3, per metre %4 pF/m")
                                    .arg(w).arg(whole400 * 1e12).arg(whole800 * 1e12).arg(b.c * 1e12)));
            const QPair<double, double> want = hammerstadJensen(w * 1e-6, h, epsr);
            qWarning("microstrip W/h = %.2f: C %.5g pF/m, C0 %.5g pF/m, eps_eff %.4f (H&J %.4f), Z0 %.3f ohm (H&J %.3f)",
                     w * 1e-6 / h, b.c * 1e12, b.c0 * 1e12, b.epsilonEff, want.first, b.z0, want.second);
            // Ten cells across: eps_eff within 0.5 % and Z0 within 1.5 % of
            // a closed form good to 0.2 % and 0.1 % - measured at 0.09, 0.21
            // and 0.07 % on eps_eff and 0.49, 0.79 and 1.0 % on Z0 for W/h
            // 0.3, 1 and 3, the error being of the cells across, first order
            // in their size. (It was 0.37 % at W/h = 1 until 1 November, and
            // square cells of 10 µm gave 0.8 %: these cells four times as
            // long were judged near or far by their area, and the far ones'
            // point charges cancelled part of the error by chance. Judged
            // by their longest side, they give what the square cells do.)
            QVERIFY2(std::abs(b.epsilonEff - want.first) <= 0.005 * want.first,
                     qPrintable(QStringLiteral("W/h %1: eps_eff %2 vs %3").arg(w * 1e-6 / h).arg(b.epsilonEff).arg(want.first)));
            QVERIFY2(std::abs(b.z0 - want.second) <= 0.015 * want.second,
                     qPrintable(QStringLiteral("W/h %1: Z0 %2 vs %3").arg(w * 1e-6 / h).arg(b.z0).arg(want.second)));
            // A wider line is a lower impedance.
            if (narrowZ0 > 0) QVERIFY2(b.z0 < narrowZ0, qPrintable(QStringLiteral("W %1: Z0 %2 after %3").arg(w).arg(b.z0).arg(narrowZ0)));
            narrowZ0 = b.z0;
            if (w == 100.0) kept = longLine;
        }
        // Twice the cells across the 50 Ohm strip, and nearer: the error is
        // the mesh's, and it halves as the cells do (0.79 % to 0.36 %).
        {
            const QPair<double, double> want = hammerstadJensen(100e-6, h, epsr);
            const rf::LineParameters coarse = rf::lineParameters(kept, 0, 800e-6);
            const rf::Extraction fine = solve(100, 800, 20);
            QVERIFY2(fine.ok(), qPrintable(fine.problems.join(" | ")));
            const rf::LineParameters lp = rf::lineParameters(fine, 0, 800e-6);
            qWarning("microstrip W/h = 1, 20 across: eps_eff %.4f, Z0 %.3f ohm", lp.epsilonEff, lp.z0);
            QVERIFY2(std::abs(lp.z0 - want.second) < 0.7 * std::abs(coarse.z0 - want.second),
                     qPrintable(QStringLiteral("Z0 %1 with 20 across, %2 with 10, %3 the closed form")
                                    .arg(lp.z0).arg(coarse.z0).arg(want.second)));
        }

        // And the line parameters say the same, by the relations the
        // multiphysics engine's lineparams uses.
        const rf::LineParameters lp = rf::lineParameters(kept, 0, 800e-6);
        QVERIFY2(lp.ok(), qPrintable(lp.problems.join(" | ")));
        QCOMPARE(lp.length, 800e-6);
        QVERIFY(lp.c > 0 && lp.c0 > 0);
        QVERIFY2(std::abs(lp.epsilonEff - lp.c / lp.c0) < 1e-12 * lp.epsilonEff, "eps_eff is C/C0");
        QVERIFY2(std::abs(lp.z0 - 1.0 / (rf::kLightSpeed * std::sqrt(lp.c * lp.c0))) < 1e-9 * lp.z0, "Z0 is 1/(c0 sqrt(C C0))");
        QVERIFY2(std::abs(lp.l - 1.0 / (rf::kLightSpeed * rf::kLightSpeed * lp.c0)) < 1e-9 * lp.l, "L is 1/(c0^2 C0)");
        QVERIFY2(std::abs(lp.nEff - std::sqrt(lp.epsilonEff)) < 1e-12, "n_eff is the root of eps_eff");
        QVERIFY2(std::abs(lp.velocity * lp.nEff - rf::kLightSpeed) < 1e-3, "v is c0 over n_eff");
        // A length of nothing, and a conductor that is not there.
        QVERIFY(!rf::lineParameters(kept, 0, 0).ok());
        QVERIFY(!rf::lineParameters(kept, 7, 1e-3).ok());
    }

    // The surface impedance of a slab, against the two limits it has in
    // closed form: a metal many skin depths thick, and one thin beside
    // one.
    void theSurfaceImpedanceIsThatOfASlab()
    {
        const double sigma = 5.8e7;   // copper
        constexpr double mu0 = 4e-7 * M_PI;
        for (double f : {1e6, 1e8, 1e10}) {
            const double depth = std::sqrt(2.0 / (2 * M_PI * f * mu0 * sigma));
            // Many skin depths thick: Rs tends to 1/(sigma delta), and
            // the reactance equals the resistance.
            const std::complex<double> thick = rf::surfaceImpedance(sigma, 60 * depth, f);
            QVERIFY2(std::abs(thick.real() - 1.0 / (sigma * depth)) <= 1e-6 / (sigma * depth),
                     qPrintable(QStringLiteral("f %1: %2 vs %3").arg(f).arg(thick.real()).arg(1.0 / (sigma * depth))));
            QVERIFY2(std::abs(thick.imag() - thick.real()) <= 1e-6 * thick.real(), "a thick metal's reactance is its resistance");
            // Thin beside one: it tends to the direct-current 1/(sigma t),
            // and its reactance falls away.
            const double t = depth / 100;
            const std::complex<double> thin = rf::surfaceImpedance(sigma, t, f);
            QVERIFY2(std::abs(thin.real() - 1.0 / (sigma * t)) <= 1e-3 / (sigma * t),
                     qPrintable(QStringLiteral("f %1: %2 vs %3").arg(f).arg(thin.real()).arg(1.0 / (sigma * t))));
            QVERIFY2(thin.imag() < 0.01 * thin.real(), "a thin metal is a resistance");
            // And between them it rises with frequency.
            QVERIFY(rf::surfaceImpedance(sigma, 1e-6, f).real() > 0);
            // Thick enough that cosh and sinh of it would both overflow a
            // double: the answer is still the 1/(sigma delta) it tends
            // to, and not the nothing that inf over inf gives.
            const std::complex<double> huge = rf::surfaceImpedance(sigma, 2000 * depth, f);
            QVERIFY2(std::isfinite(huge.real()) && std::isfinite(huge.imag()),
                     qPrintable(QStringLiteral("f %1: %2").arg(f).arg(huge.real())));
            QVERIFY2(std::abs(huge.real() - 1.0 / (sigma * depth)) <= 1e-9 / (sigma * depth),
                     qPrintable(QStringLiteral("f %1: %2 vs %3").arg(f).arg(huge.real()).arg(1.0 / (sigma * depth))));
        }
        // A metal that says no conductivity or no thickness is perfect.
        QCOMPARE(rf::surfaceImpedance(0, 1e-6, 1e9), std::complex<double>(0, 0));
        QCOMPARE(rf::surfaceImpedance(5.8e7, 0, 1e9), std::complex<double>(0, 0));
        QCOMPARE(rf::surfaceImpedance(5.8e7, 1e-6, 0), std::complex<double>(0, 0));
    }

    // A dielectric that conducts - a silicon substrate's few S/m - left out
    // of the quasi-static solve and said so, where it is no uniform line's
    // one such layer (aLineOverALayerThatConductsIsOfTheFrequency): its C and
    // G read as without it, and nothing said so. A pad is no uniform line;
    // a line over two layers that conduct is not taken, as yet.
    void aConductingDielectricIsSaidToBeLeftOut()
    {
        const QList<rf::Conductor> pad{strip(0, 0, 200, 200), strip(200, 90, 400, 20)};
        for (const double sigma : {0.0, 10.0}) {
            rf::Stack stack = grounded(11.9, 300e-6);
            for (rf::Layer& l : stack.layers)
                if (l.kind == rf::Layer::Substrate) l.sigma = sigma;
            const rf::Extraction e = rf::extract(meshed(pad, 50), pad, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QVERIFY(!e.perMetre.fromMiddle && !e.perMetre.conducting.on());
            const bool said = sigma > 0 ? says(e.warnings, "SUB conducts (10 S/m)") && says(e.lines, "left out of the quasi-static solve")
                                        : !says(e.warnings + e.lines, "conducts");
            QVERIFY2(said, qPrintable(QStringLiteral("at %1 S/m: %2").arg(sigma).arg(e.warnings.join(" | "))));
        }
        // A glass's 1e-14 S/m, its tangent 1e-11 at 1 MHz: left out with a
        // line, not warned of as silicon is, nor fitted.
        {
            rf::Stack glass = grounded(3.8, 300e-6);
            for (rf::Layer& l : glass.layers)
                if (l.kind == rf::Layer::Substrate) l.sigma = 1e-14;
            const QList<rf::Conductor> line{strip(0, -100, 600, 200)};
            const rf::Extraction e = rf::extract(meshed(line, 50), line, glass);
            QVERIFY2(e.ok() && !e.perMetre.conducting.on() && !says(e.warnings, "conducts") && says(e.lines, "SUB conducts (1e-14 S/m)"),
                     qPrintable((e.warnings + e.lines).join(" | ")));
        }
        rf::Stack two = misStack(10, 300e-6);
        for (rf::Layer& l : two.layers)
            if (l.name == QLatin1String("OX")) l.sigma = 1e-3;
        const QList<rf::Conductor> line{strip(0, -100, 600, 200)};
        const rf::Extraction e = rf::extract(meshed(line, 50), line, two);
        QVERIFY2(e.ok() && e.perMetre.fromMiddle && !e.perMetre.conducting.on(), qPrintable(e.problems.join(" | ")));
        QVERIFY2(says(e.warnings, "SI conducts") && says(e.warnings, "OX conducts") && says(e.warnings, "more than one layer that conducts"),
                 qPrintable(e.warnings.join(" | ")));
    }

    // A uniform line over a layer that conducts: its C and G per metre of
    // the frequency (Extraction::PerMetre::conducting), its cross-section
    // solved over that layer's permittivity and fitted as a Stieltjes
    // function of it, read at its complex permittivity. A strip 400 µm wide
    // over 2 µm of oxide on 10 µm of silicon of 10 S/m:
    // - far above its relaxation, its C the lossless solve's, and no loss;
    // - at direct current, the silicon a metal: its C a solve's with the
    //   silicon's permittivity a hundred million;
    // - between, a parallel-plate line's - the oxide's capacitance in series
    //   with the silicon's, its conductance across it (Hasegawa et al., IEEE
    //   Trans. MTT 19(11), 1971) -, each as a share of its direct current's.
    // Before, it read as without the silicon's conductivity at every
    // frequency, and a solution read back keeps it (format 6).
    void aLineOverALayerThatConductsIsOfTheFrequency()
    {
        const QList<rf::Conductor> wide{strip(0, -200, 600, 400)};
        const rf::Extraction e = rf::extract(meshed(wide, 20), wide, misStack(10, 10e-6));
        QVERIFY2(e.ok() && e.perMetre.fromMiddle, qPrintable(e.problems.join(" | ")));
        const rf::Extraction::PerMetre& pm = e.perMetre;
        QVERIFY2(pm.conducting.on() && pm.conducting.layer == QLatin1String("SI") && pm.conducting.solves == 11 && pm.conducting.misfit < 1e-3,
                 qPrintable(QStringLiteral("%1 solves, misfit %2").arg(pm.conducting.solves).arg(pm.conducting.misfit)));
        QVERIFY2(says(e.lines, "SI conducts (10 S/m): the line's C and G per metre are of the frequency") && !says(e.warnings, "conducts"),
                 qPrintable(e.lines.join(" | ")));
        const auto at = [&pm](double f) {
            QList<QList<double>> c, loss;
            pm.at(f, &c, &loss);
            return std::complex<double>(c.at(0).at(0), -loss.at(0).at(0));
        };
        const std::complex<double> high = at(1e14), low = at(1e3);
        QVERIFY2(std::abs(high.real() / pm.maxwell.at(0).at(0) - 1) < 1e-3 && -high.imag() < 1e-3 * high.real(),
                 qPrintable(QStringLiteral("%1 %2 against %3").arg(high.real()).arg(high.imag()).arg(pm.maxwell.at(0).at(0))));
        rf::Stack metal = misStack(0, 10e-6);
        for (rf::Layer& l : metal.layers)
            if (l.name == QLatin1String("SI")) l.epsr = 1e8;
        const rf::Extraction m = rf::extract(meshed(wide, 20), wide, metal);
        QVERIFY2(m.ok() && std::abs(low.real() / m.perMetre.maxwell.at(0).at(0) - 1) < 2e-3 && -low.imag() < 1e-3 * low.real(),
                 qPrintable(QStringLiteral("%1 against %2").arg(low.real()).arg(m.perMetre.maxwell.value(0).value(0))));
        for (const double f : {1e8, 1e9, 3e9, 1e10, 1e11}) {
            const std::complex<double> si(11.9, -10 / (2 * M_PI * f * rf::kEps0));
            const std::complex<double> plates = 1.0 / (1.0 + (10.0 * 3.9) / (2.0 * si));
            const std::complex<double> solved = at(f) / low;
            QVERIFY2(std::abs(solved - plates) < 0.03 * std::abs(plates),
                     qPrintable(QStringLiteral("at %1 Hz %2%3j of its direct current's, the plates %4%5j")
                                    .arg(f).arg(solved.real()).arg(solved.imag()).arg(plates.real()).arg(plates.imag())));
        }
        // At direct current itself, the silicon a metal.
        QVERIFY2(std::abs(pm.conducting.at(0).at(0).at(0) / low - 1.0) < 1e-6, "at direct current");
        // Its slowest wave the slow-wave mode's, at direct current, for the
        // quasi-static solve's limit (slowestVelocity()): its velocity as
        // solved 1.64 times as fast. Without a layer that conducts, that.
        {
            const double slowest = rf::slowestVelocity(e, 0, 600e-6), solved = rf::lineParameters(e, 0, 600e-6).velocity;
            const double dc = rf::kLightSpeed / std::sqrt(low.real() / pm.maxwell0.at(0).at(0));
            QVERIFY2(std::abs(slowest / dc - 1) < 1e-3 && slowest < 0.65 * solved,
                     qPrintable(QStringLiteral("%1 m/s, at direct current %2, as solved %3").arg(slowest).arg(dc).arg(solved)));
            rf::Extraction plain = e;
            plain.perMetre.conducting = {};
            QCOMPARE(rf::slowestVelocity(plain, 0, 600e-6), rf::lineParameters(plain, 0, 600e-6).velocity);
        }
        // The silicon's own loss tangent in its complex permittivity, not
        // counted again: far above its relaxation, its loss the loss
        // tangent's share alone, as a solve without its conductivity has it.
        {
            rf::Stack lossy = misStack(10, 10e-6), plain = misStack(0, 10e-6);
            for (rf::Stack* st : {&lossy, &plain})
                for (rf::Layer& l : st->layers)
                    if (l.name == QLatin1String("SI")) l.tand = 0.01;
            const rf::Extraction a = rf::extract(meshed(wide, 20), wide, lossy), b = rf::extract(meshed(wide, 20), wide, plain);
            QVERIFY(a.ok() && b.ok() && a.perMetre.conducting.on() && !b.perMetre.conducting.on());
            QList<QList<double>> c, loss;
            a.perMetre.at(1e14, &c, &loss);
            QVERIFY2(std::abs(loss.at(0).at(0) / b.perMetre.dielectricLoss.at(0).at(0) - 1) < 0.02,
                     qPrintable(QStringLiteral("%1 against %2 F/m").arg(loss.at(0).at(0)).arg(b.perMetre.dielectricLoss.at(0).at(0))));
            // And its loss tangent the silicon's share too: it read the
            // oxide's alone.
            QVERIFY2(std::abs(a.lossTangent.value(0) / b.lossTangent.value(0) - 1) < 0.02,
                     qPrintable(QStringLiteral("%1 against %2").arg(a.lossTangent.value(0)).arg(b.lossTangent.value(0))));
        }
        // A coplanar line, its grounds returns: the signal's C and G against
        // them of the frequency too (signalsOf()). With no ground under the
        // silicon, its images at a permittivity of a million do not settle -
        // both its faces reflect all -: no fit, the solve as it was, and why
        // said.
        {
            const QList<rf::Conductor> cpw{strip(0, -10, 600, 20), strip(0, 20, 600, 60), strip(0, -80, 600, 60)};
            const QList<rf::ReturnMark> marks{{QPointF(300, 50), QStringLiteral("M1")}, {QPointF(300, -50), QStringLiteral("M1")}};
            const rf::Extraction e = rf::extract(meshed(cpw, 5), cpw, misStack(10, 300e-6), 1e-6, marks);
            QVERIFY2(e.ok() && e.perMetre.fromMiddle && e.perMetre.conducting.on() && e.hasReturns(), qPrintable(e.problems.join(" | ")));
            // (The whole matrix far above its relaxation the lossless one's,
            //  between the nets too: each entry from its forms' fits.)
            QList<QList<double>> c, loss;
            e.perMetre.at(1e14, &c, &loss);
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    QVERIFY2(std::abs(c.at(i).at(j) - e.perMetre.maxwell.at(i).at(j)) < 2e-3 * e.perMetre.maxwell.at(i).at(i),
                             qPrintable(QStringLiteral("[%1][%2] %3 against %4").arg(i).arg(j).arg(c.at(i).at(j)).arg(e.perMetre.maxwell.at(i).at(j))));
            // Each term of the fit positive semidefinite, and so its G and C
            // at every frequency: fitted apart and polarized, a pole's
            // weights were no capacitance's - its least eigenvalue minus its
            // largest, the constant's -0.12 of it -, its G positive by chance.
            const auto least = [](const QList<QList<double>>& m) {
                Eigen::MatrixXd x(m.size(), m.size());
                for (int i = 0; i < m.size(); ++i)
                    for (int j = 0; j < m.size(); ++j) x(i, j) = m.at(i).at(j);
                const Eigen::VectorXd v = Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd>(x).eigenvalues();
                return v.minCoeff() / std::max(1e-300, v.cwiseAbs().maxCoeff());
            };
            const rf::Extraction::PerMetre::Conducting& fit = e.perMetre.conducting;
            QVERIFY2(least(fit.constant) > -1e-9, qPrintable(QString::number(least(fit.constant))));
            for (const QList<QList<double>>& w : fit.weights) QVERIFY2(least(w) > -1e-9, qPrintable(QString::number(least(w))));
            for (int k = 0; k <= 14; ++k) {
                const double f = std::pow(10.0, 4 + k * 0.5);
                QList<QList<double>> fc, fl;
                e.perMetre.at(f, &fc, &fl);
                QVERIFY2(least(fc) > 0 && least(fl) > 0, qPrintable(QStringLiteral("at %1 Hz: C %2, G %3").arg(f).arg(least(fc)).arg(least(fl))));
            }
            const int signal = int(e.signalNets().value(0, -1));
            rf::Extraction without = e;
            without.perMetre.conducting = {};
            const rf::LineParameters mid = rf::lineParameters(e, signal, 600e-6, 1e8), high = rf::lineParameters(e, signal, 600e-6, 1e14),
                                     lossless = rf::lineParameters(without, signal, 600e-6, 1e8);
            QVERIFY2(mid.problems.isEmpty() && high.problems.isEmpty() && lossless.problems.isEmpty(), qPrintable(mid.problems.join(" | ")));
            QVERIFY2(mid.c > 1.2 * lossless.c && mid.g > 0 && std::abs(high.c / lossless.c - 1) < 2e-3,
                     qPrintable(QStringLiteral("C %1 at 0.1 GHz, %2 far above, %3 without; G %4")
                                    .arg(mid.c).arg(high.c).arg(lossless.c).arg(mid.g)));
            rf::Stack open = misStack(10, 300e-6);
            open.layers.removeFirst();   // (the ground)
            const rf::Extraction o = rf::extract(meshed(cpw, 5), cpw, open, 1e-6, marks);
            QVERIFY2(o.ok() && o.perMetre.fromMiddle && !o.perMetre.conducting.on(), qPrintable(o.problems.join(" | ")));
            QVERIFY2(says(o.warnings, "SI conducts (10 S/m): its conductivity is left out of the quasi-static solve (the line's cross-section could not be solved over its permittivity"),
                     qPrintable(o.warnings.join(" | ")));
        }
        // Read back as solved.
        QTemporaryDir dir;
        rf::KeptSolution kept;
        kept.extraction = std::make_shared<rf::Extraction>(e);
        kept.solvedAt = QDateTime::currentDateTimeUtc();
        QString why;
        QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("m.solution")), kept, &why), qPrintable(why));
        const std::optional<rf::KeptSolution> back = rf::readSolution(dir.filePath(QStringLiteral("m.solution")), &why);
        QVERIFY2(back && back->extraction && back->extraction->perMetre.conducting.on(), qPrintable(why));
        QList<QList<double>> c, loss;
        back->extraction->perMetre.at(1e9, &c, &loss);
        QCOMPARE(std::complex<double>(c.at(0).at(0), -loss.at(0).at(0)), at(1e9));
    }

    // The current solve of a cross-section: a copper bar over a plane,
    // at direct current the resistance of its whole area, as the frequency
    // rises its current to its faces - R up, L down -; and a bar of copper
    // with a rail of a semiconductor beside it, one net, its R at direct
    // current both in parallel and its L the copper's own, the rail's
    // current next to none.
    void theCurrentSolveFindsWhereTheCurrentRuns()
    {
        const double sigma = 5.8e7;
        const auto bar = [](int net, double x0, double x1, double sigma) {
            rf::CurrentBox2D b;
            b.net = net;
            for (int i = 0; i <= 8; ++i) b.across << x0 + (x1 - x0) * i / 8;
            b.z0 = 10e-6;
            b.z1 = 12e-6;
            b.sigma = sigma;
            return b;
        };
        const QList<double> at{1e3, 1e8, 1e10, 1e11};
        const rf::CurrentSolve2D alone = rf::currentSolve2D({bar(0, 0, 10e-6, sigma)}, {0}, true, at, at.last());
        QCOMPARE(alone.frequencies.size(), at.size());
        const double dc = 1 / (sigma * 10e-6 * 2e-6);
        QVERIFY2(std::abs(alone.r.at(0).at(0).at(0) / dc - 1) < 1e-3, qPrintable(QString::number(alone.r.at(0).at(0).at(0))));
        for (int k = 1; k < at.size(); ++k)
            QVERIFY2(alone.r.at(k).at(0).at(0) > alone.r.at(k - 1).at(0).at(0) && alone.l.at(k).at(0).at(0) < alone.l.at(k - 1).at(0).at(0),
                     qPrintable(QStringLiteral("R %1, L %2 at %3 Hz").arg(alone.r.at(k).at(0).at(0)).arg(alone.l.at(k).at(0).at(0)).arg(at.at(k))));
        // (At 100 GHz the skin is 0.21 µm of the 2: some times the
        //  resistance at direct current.)
        QVERIFY2(alone.r.last().at(0).at(0) > 3 * dc, qPrintable(QString::number(alone.r.last().at(0).at(0) / dc)));
        // Its L at 1 kHz, its current even, over the ground's image:
        // mu0/(2 pi) ln(G/g), g the bar's own mean distance - Rosa's
        // closed form for a rectangle's (in Grover's "Inductance
        // Calculations") - and G its mean distance from its image, the
        // mean of ln r over the two rectangles by Gauss's points (in µm):
        // 0.42391 µH/m, the solve's 0.03 % under. Without the image it is
        // far from that; with each filament's partial inductances to its
        // near ones taken as of their middles alone, 0.23 % over.
        const auto lnSelf = [](double a, double b) {
            return std::log(std::hypot(a, b)) - a * a / (12 * b * b) * std::log1p(b * b / (a * a))
                   - b * b / (12 * a * a) * std::log1p(a * a / (b * b)) + 2 * a / (3 * b) * std::atan(b / a)
                   + 2 * b / (3 * a) * std::atan(a / b) - 25.0 / 12;
        };
        const auto lnBetween = [](double x0, double x1, double z0, double z1, double u0, double u1, double v0, double v1) {
            static const double g6[6] = {-0.9324695142031521, -0.6612093864662645, -0.2386191860831969,
                                         0.2386191860831969, 0.6612093864662645, 0.9324695142031521};
            static const double w6[6] = {0.1713244923791704, 0.3607615730481386, 0.4679139345726910,
                                         0.4679139345726910, 0.3607615730481386, 0.1713244923791704};
            // (Four panels of six each way.)
            const auto points = [&](double lo, double hi) {
                QList<std::pair<double, double>> at;
                for (int panel = 0; panel < 4; ++panel) {
                    const double a = lo + (hi - lo) * panel / 4, b = lo + (hi - lo) * (panel + 1) / 4;
                    for (int i = 0; i < 6; ++i) at.append({(a + b) / 2 + g6[i] * (b - a) / 2, w6[i] / 8});
                }
                return at;
            };
            const auto xs = points(x0, x1), zs = points(z0, z1), us = points(u0, u1), vs = points(v0, v1);
            double sum = 0;
            for (const auto& [x, wx] : xs)
                for (const auto& [z, wz] : zs)
                    for (const auto& [u, wu] : us)
                        for (const auto& [v, wv] : vs) sum += wx * wz * wu * wv * 0.5 * std::log((x - u) * (x - u) + (z - v) * (z - v));
            return sum;
        };
        const double image = 2e-7 * (lnBetween(0, 10, 10, 12, 0, 10, -12, -10) - lnSelf(10, 2));
        QVERIFY2(std::abs(alone.l.at(0).at(0).at(0) / image - 1) < 0.001,
                 qPrintable(QStringLiteral("%1 against %2 H/m").arg(alone.l.at(0).at(0).at(0)).arg(image)));
        const rf::CurrentSolve2D railed =
            rf::currentSolve2D({bar(0, 0, 10e-6, sigma), bar(0, 10e-6, 12e-6, 3000)}, {0}, true, at, at.last());
        const double both = 1 / (sigma * 10e-6 * 2e-6 + 3000 * 2e-6 * 2e-6);
        QVERIFY2(std::abs(railed.r.at(0).at(0).at(0) / both - 1) < 1e-3, qPrintable(QString::number(railed.r.at(0).at(0).at(0))));
        for (int k = 0; k < at.size(); ++k)
            QVERIFY2(std::abs(railed.l.at(k).at(0).at(0) / alone.l.at(k).at(0).at(0) - 1) < 1e-3,
                     qPrintable(QStringLiteral("%1 against %2 at %3 Hz").arg(railed.l.at(k).at(0).at(0)).arg(alone.l.at(k).at(0).at(0)).arg(at.at(k))));
        // Held to its most filaments: the bar cut coarser to come within 30 -
        // its R at direct current the same, of its area whatever its cut -,
        // and refused, and why, where even its coarsest is more than 2.
        QVERIFY(alone.filaments > 30);
        const rf::CurrentSolve2D coarse = rf::currentSolve2D({bar(0, 0, 10e-6, sigma)}, {0}, true, at, at.last(), 30);
        QVERIFY2(coarse.refused.isEmpty() && coarse.frequencies.size() == at.size() && coarse.filaments > 0 && coarse.filaments <= 30,
                 qPrintable(QStringLiteral("%1 filaments; %2").arg(coarse.filaments).arg(coarse.refused)));
        QVERIFY2(std::abs(coarse.r.at(0).at(0).at(0) / dc - 1) < 1e-3, qPrintable(QString::number(coarse.r.at(0).at(0).at(0))));
        const rf::CurrentSolve2D refused = rf::currentSolve2D({bar(0, 0, 10e-6, sigma)}, {0}, true, at, at.last(), 2);
        QVERIFY2(refused.frequencies.isEmpty() && refused.refused.contains(QStringLiteral("more than the 2 it may")), qPrintable(refused.refused));
        // Stopped: as far as it got, and nothing said - here after its fill
        // and its first frequency.
        int asked = 0;
        const rf::CurrentSolve2D stopped =
            rf::currentSolve2D({bar(0, 0, 10e-6, sigma)}, {0}, true, at, at.last(), 0, [&] { return ++asked > alone.filaments + 1; });
        QVERIFY2(stopped.frequencies.size() == 1 && stopped.refused.isEmpty(), qPrintable(QString::number(stopped.frequencies.size())));
        QCOMPARE(stopped.r.first(), alone.r.first());
    }

    // A line whose nets each join an aluminium electrode and a rail of a
    // doped semiconductor (3000 S/m) beside it, the rails 140 nm apart
    // across a slot: its charge crowds to the slot, on the rails, and its
    // current keeps to the aluminium. L and R by the current: the
    // aluminium's own, as the line without its rails gives them - not L as
    // 1/(c^2 C0), which the rails' charge put 2.7 times too low, nor R by
    // Wheeler's rule on the rails' crowding, 3 times too high. Said; and
    // kept with the solution.
    void aNetOfMetalsFarApartInConductivityTakesItsLAndRFromItsCurrent()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er, double sigma) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            l.sigma = sigma;
            return l;
        };
        rf::Layer ground = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1, 0);
        ground.variant = QStringLiteral("open");
        rf::Layer via = layer(rf::Layer::Via, QStringLiteral("V1"), 0, 1, 3.5e7);
        via.from = QStringLiteral("RAIL");
        via.to = QStringLiteral("AL");
        // (The aluminium as its two faces: its C0 of its thickness, as the
        //  current solve's L is - as a sheet its 1/(c^2 C0) is 17 % over.)
        rf::Layer al = layer(rf::Layer::Metal, QStringLiteral("AL"), 1e-6, 1, 3.5e7);
        al.twoSheets = true;
        rf::Stack stack;
        stack.layers << ground << layer(rf::Layer::Substrate, QStringLiteral("SUB"), 20e-6, 11.7, 0)
                     << layer(rf::Layer::Metal, QStringLiteral("RAIL"), 0.09e-6, 1, 3000)
                     << layer(rf::Layer::Dielectric, QStringLiteral("ILD"), 0.2e-6, 3.9, 0) << via << al;
        const double l = 200;
        // (Along x; the signal above the slot, the ground below it.)
        const QList<rf::Conductor> electrodes = {strip(0, 1.5, l, 10, QStringLiteral("AL")), strip(0, -21.5, l, 20, QStringLiteral("AL"))};
        QList<rf::Conductor> railed = electrodes;
        railed << strip(0, 0.07, l, 2, QStringLiteral("RAIL")) << strip(0, -2.07, l, 2, QStringLiteral("RAIL"))
               << strip(0, 1.6, l, 0.4, QStringLiteral("V1")) << strip(0, -2.0, l, 0.4, QStringLiteral("V1"));
        const QList<rf::ReturnMark> marks = {{QPointF(100, -10), QStringLiteral("AL")}};
        const auto solve = [&](const QList<rf::Conductor>& c) {
            rf::MeshSettings how;
            how.maximum = 20e-6;
            how.cellsAcross = 4;
            return rf::extract(rf::meshOf(c, how, rf::Stack(), 0), c, stack, 1e-6, marks);
        };
        const rf::Extraction bare = solve(electrodes), mixed = solve(railed);
        QVERIFY2(bare.ok() && bare.perMetre.fromMiddle && bare.perMetre.currentAt.isEmpty(), qPrintable(bare.problems.join(" | ") + bare.perMetre.said));
        QVERIFY2(mixed.ok() && mixed.perMetre.fromMiddle, qPrintable(mixed.problems.join(" | ") + mixed.perMetre.said));
        QCOMPARE(mixed.names.size(), 2);
        QCOMPARE(mixed.signalNets().size(), 1);
        QVERIFY2(!mixed.perMetre.currentAt.isEmpty(), qPrintable(mixed.lines.join(" | ")));
        QVERIFY2(says(mixed.lines, "joins metals of 3e+03 to 3.5e+07 S/m: its charge sits on both and its current runs in the better"),
                 qPrintable(mixed.lines.join(" | ")));
        const int signal = mixed.signalNets().first(), bareSignal = bare.signalNets().first();
        for (const double f : {10e9, 100e9}) {
            const rf::LineParameters with = rf::lineParameters(mixed, signal, l * 1e-6, f),
                                     without = rf::lineParameters(bare, bareSignal, l * 1e-6, f);
            QVERIFY2(with.ok() && without.ok(), qPrintable(with.problems.join(" | ") + without.problems.join(" | ")));
            // (The rails' charge: C some times the electrodes' alone.)
            QVERIFY2(with.c0 > 1.5 * without.c0, qPrintable(QStringLiteral("C0 %1 against %2").arg(with.c0).arg(without.c0)));
            // L the aluminium's: its external L, as 1/(c^2 C0) of the line
            // without its rails (456 nH/m in a 2D solve of the pair alone),
            // and its own inside it - some 15 % at 10 GHz, where its skin is
            // 0.85 µm of its 1, and 7 % at 100.
            QVERIFY2(with.l > 0.98 * without.l && with.l < (f < 50e9 ? 1.3 : 1.15) * without.l,
                     qPrintable(QStringLiteral("L %1 against %2 at %3 GHz (1/(c^2 C0) %4)")
                                    .arg(with.l).arg(without.l).arg(f / 1e9).arg(1 / (299792458.0 * 299792458.0 * with.c0))));
            QVERIFY2(with.r > 0.6 * without.r && with.r < 1.5 * without.r,
                     qPrintable(QStringLiteral("R %1 against %2 at %3 GHz").arg(with.r).arg(without.r).arg(f / 1e9)));
            QVERIFY2(std::abs(with.z0 - std::sqrt(with.l / with.c)) < 1e-9 * with.z0
                         && std::abs(with.nEff - 299792458.0 * std::sqrt(with.l * with.c)) < 1e-9 * with.nEff,
                     qPrintable(QStringLiteral("Z0 %1, n %2").arg(with.z0).arg(with.nEff)));
            // The coupled lines' L is the same.
            const qucs_s::fem::CoupledLines lines = rf::asCoupledLines(mixed, l * 1e-6, f);
            QVERIFY2(lines.error.isEmpty() && std::abs(lines.L[0][0] / with.l - 1) < 1e-9 && std::abs(lines.R[0][0] / with.r - 1) < 1e-9,
                     qPrintable(lines.error));
        }
        // Its rails drawn as sheets, of no thickness: not solved for its
        // current, and said so.
        {
            rf::Stack sheets = stack;
            for (rf::Layer& layer : sheets.layers)
                if (layer.name == QLatin1String("RAIL")) layer.thickness = 0;
            rf::MeshSettings how;
            how.maximum = 20e-6;
            how.cellsAcross = 4;
            const rf::Extraction thin = rf::extract(rf::meshOf(railed, how, rf::Stack(), 0), railed, sheets, 1e-6, marks);
            QVERIFY2(thin.ok() && thin.perMetre.currentAt.isEmpty(), qPrintable(thin.problems.join(" | ")));
            QVERIFY2(says(thin.warnings, "joins metals of 3e+03 to 3.5e+07 S/m: its charge sits on both and its current runs in the "
                                         "better, but its L and R per metre are of where the charge sits"),
                     qPrintable(thin.warnings.join(" | ")));
            QVERIFY2(!says(mixed.warnings, "joins metals of"), qPrintable(mixed.warnings.join(" | ")));
        }
        // Its current solve held to fewer filaments than its coarsest: of
        // where the charge sits, and said why - once, not with the thin
        // metal's reason too.
        {
            rf::MeshSettings how;
            how.maximum = 20e-6;
            how.cellsAcross = 4;
            rf::ExtractControl few;
            few.mostCurrentFilaments = 4;
            const rf::Extraction held = rf::extract(rf::meshOf(railed, how, rf::Stack(), 0), railed, stack, 1e-6, marks, &few);
            QVERIFY2(held.ok() && held.perMetre.currentAt.isEmpty(), qPrintable(held.problems.join(" | ")));
            QStringList joined;
            for (const QString& w : held.warnings)
                if (w.contains(QStringLiteral("joins metals of"))) joined << w;
            QVERIFY2(joined.size() == 1 && joined.first().contains(QStringLiteral("filaments at its coarsest, more than the 4 it may"))
                         && joined.first().contains(QStringLiteral("its L and R per metre are of where the charge sits")),
                     qPrintable(held.warnings.join(" | ")));
        }
        // Stopped as its current solve begins: stopped there, and said so,
        // as at any step - not its L and R said to be of where its charge
        // sits, nor solved to the end.
        {
            rf::MeshSettings how;
            how.maximum = 20e-6;
            how.cellsAcross = 4;
            std::atomic_bool stop{false};
            QList<rf::ExtractControl::Step> steps;
            rf::ExtractControl pressed;
            pressed.stop = &stop;
            pressed.began = [&](rf::ExtractControl::Step s) {
                steps << s;
                if (s == rf::ExtractControl::Current) stop = true;
            };
            const rf::Extraction cut = rf::extract(rf::meshOf(railed, how, rf::Stack(), 0), railed, stack, 1e-6, marks, &pressed);
            QVERIFY2(steps.contains(rf::ExtractControl::Current) && steps.last() == rf::ExtractControl::Current,
                     qPrintable(QString::number(steps.size())));
            QVERIFY2(cut.problems.contains(QStringLiteral("Stopped.")) && cut.perMetre.currentAt.isEmpty(),
                     qPrintable(cut.problems.join(" | ") + QStringLiteral(" / ") + cut.lines.join(" | ")));
            QVERIFY2(!says(cut.warnings, "joins metals of"), qPrintable(cut.warnings.join(" | ")));
            QVERIFY(rf::extractStepSaid(rf::ExtractControl::Current, 0, 0, 0).contains(QStringLiteral("where the current runs")));
        }
        // Kept with the solution, and read back as solved.
        QTemporaryDir dir;
        rf::KeptSolution kept;
        kept.extraction = std::make_shared<rf::Extraction>(mixed);
        kept.solvedAt = QDateTime::currentDateTimeUtc();
        QString why;
        QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("m.solution")), kept, &why), qPrintable(why));
        const std::optional<rf::KeptSolution> back = rf::readSolution(dir.filePath(QStringLiteral("m.solution")), &why);
        QVERIFY2(back && back->extraction, qPrintable(why));
        QCOMPARE(back->extraction->perMetre.currentAt, mixed.perMetre.currentAt);
        QCOMPARE(back->extraction->perMetre.currentL, mixed.perMetre.currentL);
        QCOMPARE(back->extraction->perMetre.currentR, mixed.perMetre.currentR);
        // A solution of format 9, before them, read as it was: the line
        // without its rails written, its four last items - none, an empty
        // string and three empty lists, 28 bytes - taken off.
        rf::KeptSolution plain;
        plain.extraction = std::make_shared<rf::Extraction>(bare);
        plain.solvedAt = QDateTime::currentDateTimeUtc();
        QVERIFY2(rf::writeSolution(dir.filePath(QStringLiteral("p.solution")), plain, &why), qPrintable(why));
        {
            QFile file(dir.filePath(QStringLiteral("p.solution")));
            QVERIFY(file.open(QIODevice::ReadOnly));
            QDataStream in(&file);
            in.setVersion(QDataStream::Qt_6_0);
            QByteArray magic(8, '\0');
            QCOMPARE(in.readRawData(magic.data(), 8), 8);
            quint32 format = 0;
            QByteArray model, layout, packed;
            qint32 cells = 0;
            QString by;
            QDateTime at;
            quint8 kind = 0;
            in >> format >> model >> layout >> cells >> by >> at >> kind >> packed;
            QVERIFY(in.status() == QDataStream::Ok && format >= 10u);
            QByteArray body = qUncompress(packed);
            body.chop(28);
            QByteArray bytes;
            {
                QDataStream out(&bytes, QIODevice::WriteOnly);
                out.setVersion(QDataStream::Qt_6_0);
                out.writeRawData(magic.constData(), 8);
                out << quint32(9) << model << layout << cells << by << at << kind << qCompress(body, 6);
            }
            QFile nine(dir.filePath(QStringLiteral("nine.solution")));
            QVERIFY(nine.open(QIODevice::WriteOnly) && nine.write(bytes) == bytes.size());
        }
        const std::optional<rf::KeptSolution> old = rf::readSolution(dir.filePath(QStringLiteral("nine.solution")), &why);
        QVERIFY2(old && old->extraction && old->extraction->perMetre.currentAt.isEmpty(), qPrintable(why));
        QCOMPARE(old->extraction->perMetre.maxwell0, bare.perMetre.maxwell0);
    }

    // R and G of a microstrip: the resistance from the surface impedance
    // and how the charge crowds, the conductance from the substrate's
    // loss tangent, and what the two make of the line.
    void aLinesResistanceAndConductanceAreThoseOfItsLosses()
    {
        const double w = 200.0, h = 100e-6, epsr = 9.8, tand = 0.002, sigma = 5.8e7, thick = 3e-6;
        rf::Stack stack = grounded(epsr, h);
        // Give the substrate its loss and the metal its conductivity.
        for (rf::Layer& l : stack.layers) {
            if (l.kind == rf::Layer::Substrate) l.tand = tand;
            if (l.kind == rf::Layer::Metal) {
                l.sigma = sigma;
                l.thickness = thick;
            }
        }
        const QList<rf::Conductor> line{strip(0, 0, w, 600)};
        const rf::Extraction e = rf::extract(meshed(line, 50), line, stack);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        QCOMPARE(e.crowding.size(), 1);
        QCOMPARE(e.lossTangent.size(), 1);
        QVERIFY2(e.crowding.first() > 0, "the charge crowds nowhere at all");
        // Nearly all of this line's field is in the substrate, so its
        // effective loss tangent is nearly the substrate's own.
        QVERIFY2(e.lossTangent.first() > 0.5 * tand && e.lossTangent.first() < tand,
                 qPrintable(QStringLiteral("%1 vs the substrate's %2").arg(e.lossTangent.first()).arg(tand)));
        // And so of a uniaxial substrate, its loss tangent the plane's both
        // ways: its loss is of the field along z as well. Only the plane's
        // share was counted, an eighth of it under this line - eps_z given
        // equal to eps_r, the same material, lost 88 % of its G.
        for (const double ez : {epsr, 2 * epsr}) {
            rf::Stack uni = stack;
            for (rf::Layer& l : uni.layers)
                if (l.kind == rf::Layer::Substrate) l.epsz = ez;
            const rf::Extraction u = rf::extract(meshed(line, 50), line, uni);
            QVERIFY2(u.ok() && u.lossTangent.size() == 1, qPrintable(u.problems.join(" | ")));
            if (ez == epsr)
                QVERIFY2(std::abs(u.lossTangent.first() / e.lossTangent.first() - 1) < 1e-4,
                         qPrintable(QStringLiteral("%1 against %2").arg(u.lossTangent.first()).arg(e.lossTangent.first())));
            else
                QVERIFY2(u.lossTangent.first() > 0.5 * tand && u.lossTangent.first() < tand,
                         qPrintable(QStringLiteral("eps_z %1: %2").arg(ez).arg(u.lossTangent.first())));
        }

        const double f = 10e9;
        const rf::LineParameters lp = rf::lineParameters(e, 0, 600e-6, f);
        QVERIFY2(lp.ok(), qPrintable(lp.problems.join(" | ")));
        QCOMPARE(lp.frequency, f);
        // The skin depth of copper at 10 GHz is 0.66 µm, so a 3 µm metal
        // is thick beside it and Rs is 1/(sigma delta) = 26 mOhm.
        QVERIFY2(std::abs(lp.skinDepth - 6.6e-7) < 2e-8, qPrintable(QString::number(lp.skinDepth)));
        QVERIFY2(std::abs(lp.surfaceResistance - 0.0261) < 1e-3, qPrintable(QString::number(lp.surfaceResistance)));
        // R is Wheeler's, of the strip's faces - both of them, so less than
        // the Rs/W of a current on one - and the ground, being perfect,
        // loses nothing.
        const QPair<double, double> wheeler = wheelerOnHammerstadJensen(w * 1e-6, h, thick, lp.surfaceResistance, 0);
        QVERIFY2(std::abs(lp.r - wheeler.first) < 0.03 * wheeler.first,
                 qPrintable(QStringLiteral("%1 vs Wheeler's %2 Ohm/m").arg(lp.r).arg(wheeler.first)));
        QCOMPARE(lp.rGround, 0.0);
        QVERIFY2(std::abs(lp.rDc - 1.0 / (sigma * w * 1e-6 * thick)) < 1e-9 * lp.rDc, qPrintable(QString::number(lp.rDc)));
        // G is w C tand, with the effective loss tangent.
        QVERIFY2(std::abs(lp.g - 2 * M_PI * f * lp.c * e.lossTangent.first()) <= 1e-9 * lp.g, "G is w C tand");
        // The characteristic impedance is near the lossless one, since a
        // good line loses little a wavelength, and the attenuation is
        // small and positive.
        QVERIFY2(std::abs(lp.zc.real() - lp.z0) < 0.05 * lp.z0,
                 qPrintable(QStringLiteral("%1 vs %2").arg(lp.zc.real()).arg(lp.z0)));
        QVERIFY(lp.zc.imag() < 0);   // (a lossy line's Zc lags)
        QVERIFY2(lp.alphaDb > 0 && lp.alphaDb < 500,
                 qPrintable(QStringLiteral("%1 dB/m").arg(lp.alphaDb)));
        // In decibels, which is 20/ln(10) of the nepers gamma carries.
        QVERIFY2(std::abs(lp.alphaDb - lp.gamma.real() * 20.0 / std::log(10.0)) <= 1e-9 * lp.alphaDb,
                 qPrintable(QStringLiteral("%1 dB/m vs %2 Np/m").arg(lp.alphaDb).arg(lp.gamma.real())));
        // Beta is near w/v of the lossless line.
        const double beta = 2 * M_PI * f / lp.velocity;
        QVERIFY2(std::abs(lp.gamma.imag() - beta) < 0.05 * beta,
                 qPrintable(QStringLiteral("%1 vs %2").arg(lp.gamma.imag()).arg(beta)));

        // At no frequency there is no R and no G, and the quasi-static
        // values stand alone.
        const rf::LineParameters quiet = rf::lineParameters(e, 0, 600e-6);
        QVERIFY(quiet.ok());
        QCOMPARE(quiet.r, 0.0);
        QCOMPARE(quiet.g, 0.0);
        QCOMPARE(quiet.frequency, 0.0);
        QCOMPARE(quiet.z0, lp.z0);
        // And none of what a frequency makes: zero, and not the nothing
        // that zero over zero gives, nor the infinity that a skin depth
        // of no frequency is.
        QCOMPARE(quiet.zc, std::complex<double>(0, 0));
        QCOMPARE(quiet.gamma, std::complex<double>(0, 0));
        QCOMPARE(quiet.alphaDb, 0.0);
        QVERIFY(quiet.skinDepth == 0.0);
        QVERIFY(quiet.surfaceResistance == 0.0);

        // A metal that says no conductivity loses nothing.
        rf::Stack perfect = grounded(epsr, h);
        const rf::Extraction pe = rf::extract(meshed(line, 50), line, perfect);
        QVERIFY(pe.ok());
        const rf::LineParameters plp = rf::lineParameters(pe, 0, 600e-6, f);
        QCOMPARE(plp.r, 0.0);
        QCOMPARE(plp.g, 0.0);
    }

    // Two lines side by side: the matrix is symmetric, the coupling is a
    // negative off-diagonal term, and it falls as they are moved apart.
    void twoLinesCoupleAndTheCouplingFallsWithTheGap()
    {
        const rf::Stack stack = grounded(4.1, 10e-6);
        double previous = 0;
        for (double gap : {5.0, 20.0, 80.0}) {
            const QList<rf::Conductor> pair{strip(0, 0, 20, 200), strip(20 + gap, 0, 20, 200)};
            const rf::Mesh mesh = meshed(pair, 10);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            const rf::Extraction e = rf::extract(mesh, pair, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QCOMPARE(e.names.size(), 2);
            // Symmetric, as a capacitance matrix must be - to what point
            // matching allows: each cell's potential is matched at its
            // centre, and the half-wide cells at the conductors' edges make
            // that a little asymmetric (1e-5 measured, at a gap of 5 µm).
            QVERIFY2(std::abs(e.c.at(0).at(1) - e.c.at(1).at(0)) <= 1e-4 * std::abs(e.c.at(0).at(1)),
                     qPrintable(QStringLiteral("gap %1: %2 vs %3").arg(gap).arg(e.c.at(0).at(1)).arg(e.c.at(1).at(0))));
            // Two of the same line, so the same self capacitance.
            QVERIFY2(std::abs(e.selfCapacitance(0) - e.selfCapacitance(1)) <= 1e-3 * std::abs(e.selfCapacitance(0)),
                     qPrintable(QStringLiteral("gap %1: %2 vs %3").arg(gap).arg(e.selfCapacitance(0)).arg(e.selfCapacitance(1))));
            // What a line's C is: the charge on it when it alone is at a
            // volt, which is the Maxwell matrix's own diagonal - not the
            // mutual matrix's, which is its capacitance to ground alone
            // and is smaller by the coupling. With one conductor the two
            // are the same number, so only a pair tells them apart.
            QVERIFY2(std::abs(e.selfCapacitance(0) - e.maxwell.at(0).at(0)) <= 1e-9 * std::abs(e.maxwell.at(0).at(0)),
                     qPrintable(QStringLiteral("gap %1: %2 vs the Maxwell diagonal %3")
                                    .arg(gap).arg(e.selfCapacitance(0)).arg(e.maxwell.at(0).at(0))));
            QVERIFY2(e.selfCapacitance(0) > e.c.at(0).at(0) * 1.001,
                     qPrintable(QStringLiteral("gap %1: %2 vs the capacitance to ground %3")
                                    .arg(gap).arg(e.selfCapacitance(0)).arg(e.c.at(0).at(0))));
            // The mutual term is a capacitance between them: positive, and
            // the Maxwell term it comes from is negative.
            const double mutual = e.c.at(0).at(1);
            QVERIFY2(mutual > 0, qPrintable(QStringLiteral("gap %1: mutual %2").arg(gap).arg(mutual)));
            QVERIFY(e.maxwell.at(0).at(1) < 0);
            if (previous > 0)
                QVERIFY2(mutual < previous,
                         qPrintable(QStringLiteral("gap %1 µm: mutual %2 F, was %3 F at the narrower gap").arg(gap).arg(mutual).arg(previous)));
            previous = mutual;
        }
    }

    // The charges solved by Accelerate's LAPACK where the build and the
    // macOS have it, by Eigen's elsewhere and as asked (rf25_dense.h): every
    // net at once, the same Maxwell matrices to rounding either way, one
    // factorization a solve.
    void theChargesAreSolvedAlikeEitherWay()
    {
        const LuOverridesAway away;
        const rf::Stack stack = grounded(4.1, 10e-6);
        const QList<rf::Conductor> three{strip(0, 0, 20, 200), strip(25, 0, 20, 200), strip(60, 0, 30, 200)};
        const rf::Mesh mesh = meshed(three, 10);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        rf::setDenseLu(rf::DenseLu::Eigen);
        const long long eigenBefore = rf::eigenLuCount(), acceleratedBefore = rf::accelerateLuCount(),
                        openBlasBefore = rf::openBlasLuCount();
        const rf::Extraction eigen = rf::extract(mesh, three, stack);
        QVERIFY2(eigen.ok(), qPrintable(eigen.problems.join(" | ")));
        QCOMPARE(rf::eigenLuCount() - eigenBefore, (long long)eigen.solves);
        QCOMPARE(rf::accelerateLuCount(), acceleratedBefore);
        QCOMPARE(rf::openBlasLuCount(), openBlasBefore);
        rf::setDenseLu(rf::DenseLu::Automatic);
        const long long eigenThen = rf::eigenLuCount();
        const rf::Extraction automatic = rf::extract(mesh, three, stack);
        QVERIFY2(automatic.ok(), qPrintable(automatic.problems.join(" | ")));
        QCOMPARE(automatic.solves, eigen.solves);
        const rf::DenseLu by = rf::denseLuInEffect();
        QCOMPARE(rf::accelerateLuCount() - acceleratedBefore, by == rf::DenseLu::Accelerate ? (long long)automatic.solves : 0LL);
        QCOMPARE(rf::openBlasLuCount() - openBlasBefore, by == rf::DenseLu::OpenBlas ? (long long)automatic.solves : 0LL);
        QCOMPARE(rf::eigenLuCount() - eigenThen, by == rf::DenseLu::Eigen ? (long long)automatic.solves : 0LL);
        QCOMPARE(eigen.names.size(), 3);
        double apart = 0, largest = 0;
        for (const auto& [a, b] : {std::pair(&eigen.maxwell, &automatic.maxwell), std::pair(&eigen.maxwell0, &automatic.maxwell0)})
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) {
                    apart = std::max(apart, std::abs(a->at(i).at(j) - b->at(i).at(j)));
                    largest = std::max(largest, std::abs(a->at(i).at(j)));
                }
        QVERIFY2(apart <= 1e-12 * largest, qPrintable(QStringLiteral("%1 F apart, of %2 F").arg(apart).arg(largest)));
        // The coefficients' diagonal's spread, taken before they are
        // factorized where they are.
        QVERIFY2(std::isfinite(eigen.conditionHint) && eigen.conditionHint >= 1 && automatic.conditionHint == eigen.conditionHint,
                 qPrintable(QStringLiteral("%1 and %2").arg(eigen.conditionHint).arg(automatic.conditionHint)));
    }

    // Two plates facing each other across a dielectric: the capacitance
    // between them is the parallel-plate value and the fringing, which is
    // what the cross-layer Green's function is for.
    void twoPlatesFacingEachOtherAreAParallelPlateCapacitor()
    {
        const double epsr = 4.2, gap = 1e-6;
        const rf::Stack stack = twoMetals(epsr, 50e-6, gap);
        double previousExcess = 1e9;
        for (double side : {10.0, 20.0, 40.0}) {
            const QList<rf::Conductor> plates{strip(0, 0, side, side),
                                              strip(0, 0, side, side, QStringLiteral("M2"))};
            const rf::Mesh mesh = meshed(plates, side / 5);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            const rf::Extraction e = rf::extract(mesh, plates, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QCOMPARE(e.names.size(), 2);
            QCOMPARE(e.names, (QStringList{QStringLiteral("M1"), QStringLiteral("M2")}));
            // The two plates are one above the other, so their mutual
            // term is the capacitor: the parallel-plate value and more,
            // and the more falls away as the plates widen.
            const double ideal = rf::kEps0 * epsr * std::pow(side * 1e-6, 2) / gap;
            const double mutual = e.c.at(0).at(1);
            QVERIFY2(mutual > ideal, qPrintable(QStringLiteral("side %1 µm: %2 F vs the plate's %3 F").arg(side).arg(mutual).arg(ideal)));
            const double excess = mutual / ideal - 1;
            QVERIFY2(excess < previousExcess,
                     qPrintable(QStringLiteral("side %1 µm: %2 over the plate's value, was %3").arg(side).arg(excess).arg(previousExcess)));
            previousExcess = excess;
            // Symmetric, and each plate's charge is mostly on the other.
            // Symmetric to a part in ten thousand, which is what
            // collocation gives: a coefficient is the charge spread over
            // one cell seen at another's centre, and that is only equal
            // both ways round for cells of a size - which the edge
            // refinement sees to it they are not. A Galerkin formulation
            // would be symmetric exactly, at the price of a second
            // integral for every pair. Measured at 3e-5 here, far below
            // the method's own per cent.
            // Symmetric to a part in ten thousand, which is what
            // collocation gives and not better: a coefficient is the
            // charge spread over one cell seen at another's centre, and
            // that is equal both ways round only for cells of a size.
            // Measured at 3e-5, and it is 3e-5 however the pairs are
            // keyed or the near test judged - the asymmetry is the
            // method's, not the bookkeeping's.
            QVERIFY2(std::abs(e.c.at(0).at(1) - e.c.at(1).at(0)) <= 1e-4 * std::abs(mutual),
                     qPrintable(QStringLiteral("side %1 µm: %2 vs %3").arg(side).arg(e.c.at(0).at(1)).arg(e.c.at(1).at(0))));
            QVERIFY2(mutual > 0.5 * e.selfCapacitance(0),
                     qPrintable(QStringLiteral("side %1 µm: mutual %2 of the plate's own %3").arg(side).arg(mutual).arg(e.selfCapacitance(0))));
        }
    }

    // A via joins what it lands on: two conductors on two metals become
    // one net, held at one potential, and carry no charge of their own.
    void aViaJoinsTwoMetalsIntoOneNet()
    {
        const rf::Stack stack = twoMetals(4.2, 20e-6, 1e-6);
        // An M1 pad, an M2 pad over part of it, and a via where they meet.
        const QList<rf::Conductor> apart{strip(0, 0, 20, 20), strip(10, 0, 20, 20, QStringLiteral("M2"))};
        const rf::Extraction two = rf::extract(meshed(apart, 5), apart, stack);
        QVERIFY2(two.ok(), qPrintable(two.problems.join(" | ")));
        QCOMPARE(two.names.size(), 2);

        QList<rf::Conductor> joined = apart;
        joined << strip(12, 2, 4, 4, QStringLiteral("V1"));
        const rf::Extraction one = rf::extract(meshed(joined, 5), joined, stack);
        QVERIFY2(one.ok(), qPrintable(one.problems.join(" | ")));
        QCOMPARE(one.names.size(), 1);
        QCOMPARE(one.names.first(), QStringLiteral("M1+M2"));
        // The via itself is no unknown: joining them cannot add cells.
        QVERIFY2(one.unknowns == two.unknowns,
                 qPrintable(QStringLiteral("%1 unknowns joined, %2 apart").arg(one.unknowns).arg(two.unknowns)));
        // Joining two conductors is adding up their matrix: the charge on
        // the joined net at a volt is every term of the two-net Maxwell
        // matrix together, because the cells and their coefficients are
        // the same and only the voltages they are held at changed. Far
        // less than the two apart, since neither screens the other any
        // more - that is what the negative off-diagonal terms were.
        double every = 0;
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) every += two.maxwell.at(i).at(j);
        QVERIFY2(std::abs(one.selfCapacitance(0) - every) <= 1e-9 * std::abs(every),
                 qPrintable(QStringLiteral("%1 joined vs %2 summed from the two apart").arg(one.selfCapacitance(0)).arg(every)));
        QVERIFY2(one.selfCapacitance(0) < two.selfCapacitance(0),
                 qPrintable(QStringLiteral("%1 joined vs %2 with the other grounded")
                                .arg(one.selfCapacitance(0)).arg(two.selfCapacitance(0))));
        // A via that lands on nothing joins nothing.
        QList<rf::Conductor> missed = apart;
        missed << strip(200, 200, 4, 4, QStringLiteral("V1"));
        QCOMPARE(rf::extract(meshed(missed, 5), missed, stack).names.size(), 2);
    }

    // Two lines crossing on two metals: they couple where they cross, and
    // the coupling grows as the layers are brought together.
    void linesOnTwoMetalsCoupleWhereTheyCross()
    {
        double previous = 0;
        for (double gap : {4.0, 2.0, 1.0}) {
            const rf::Stack stack = twoMetals(4.2, 30e-6, gap * 1e-6);
            const QList<rf::Conductor> cross{strip(0, 20, 60, 10), strip(25, 0, 10, 60, QStringLiteral("M2"))};
            const rf::Mesh mesh = meshed(cross, 10);
            const rf::Extraction e = rf::extract(mesh, cross, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QCOMPARE(e.names.size(), 2);
            const double mutual = e.c.at(0).at(1);
            QVERIFY2(mutual > 0, qPrintable(QStringLiteral("gap %1 µm: mutual %2").arg(gap).arg(mutual)));
            if (previous > 0)
                QVERIFY2(mutual > previous,
                         qPrintable(QStringLiteral("gap %1 µm: mutual %2 F, was %3 F at the wider gap").arg(gap).arg(mutual).arg(previous)));
            previous = mutual;
        }
    }

    // A metal lid (a cover's "A metal
    // lid" was refused). Between two perfect planes H apart, a unit charge's
    // potential is (1/(pi eps H)) sum sin(n pi z/H) sin(n pi z'/H) K0(n pi
    // rho/H) - written here independently - and the Green's function's
    // images are that, at one height and across two, near and far (where
    // the potential has died to nothing beside a free charge's). And a
    // centred stripline's C is Cohn's exact one (IEEE Trans. MTT 2(2),
    // 1954), Z0 = eta/4 K(k)/K(k'), k = sech(pi w / 2b), its eps_eff eps_r,
    // to 0.5 %, its lid in the stack's last dielectric's top or over a gap.
    // A sheet thick against how high it stands over its ground is warned
    // of, with Wheeler's correction as the size of what it leaves out
    // (laminate copper 15 µm thick on 60 µm, 120 µm wide,
    // read its C 7 % under a 3D solve's, and said nothing). 15 µm: 14.7 µm
    // wider, 12 %; 1 µm thin, and the 15 µm solved as its two faces: nothing.
    // A capacitance matrix that is no Maxwell matrix is said
    // (C12 positive, reported without a word): a mutual capacitance
    // above nought, and a row summing below it; a Maxwell one says nothing.
    // A MIM's plates, 40 nm apart, face each other cell for cell where they
    // overlap, so that its C hardly hangs on the cells
    // (52 % low at cells of 5 µm, 125 times its gap, 25 % at 2.5 µm,
    // the bottom plate's cells under the top's misaligned): a 10 µm square
    // over an 11.2 µm one, 6.892 between, within 1 % at 5, 2.5, 1.25 and
    // 0.625 µm, and said. Cells some 250 times the gap warned of; 125 times
    // not. And an 80 µm one, which the charge solve's bound kept from fine
    // cells, at 5 µm.
    void aMimsPlatesFaceEachOtherCellForCell()
    {
        const rf::Stack st = mimStack();
        const auto solved = [&st](double side, double cell, QStringList* warned = nullptr, QStringList* lines = nullptr) {
            rf::Conductor plate = strip(0, 0, side, side);
            plate.layer = QStringLiteral("M2");
            const QList<rf::Conductor> both{strip(-0.6, -0.6, side + 1.2, side + 1.2), plate};
            rf::MeshSettings how;
            how.maximum = cell * 1e-6;
            how.cellsAcross = 0;
            const rf::Mesh mesh = rf::meshOf(both, how, st, 1e9);
            if (warned != nullptr) *warned = mesh.warnings;
            if (lines != nullptr) *lines = mesh.lines;
            const rf::Extraction e = rf::extract(mesh, both, st);
            // (A Maxwell matrix: the check raises no false alarm on a plate
            //  nearly enclosed by the other - the review of f13694ea.)
            if (!rf::maxwellDoubts(e.maxwell, e.names).isEmpty()) return -1.0;
            return e.ok() ? -e.maxwell.at(0).at(1) : 0.0;
        };
        QStringList warned, lines;
        const double fine = solved(10, 0.625);
        for (const double cell : {5.0, 2.5, 1.25}) {
            const double c = solved(10, cell, &warned, &lines);
            QVERIFY2(std::abs(c / fine - 1) < 0.01, qPrintable(QStringLiteral("%1 fF at %2 µm cells, %3 at 0.625").arg(c * 1e15).arg(cell).arg(fine * 1e15)));
            QVERIFY2(warned.isEmpty(), qPrintable(warned.join(" | ")));
        }
        QVERIFY2(lines.join(' ').contains(QStringLiteral("cells are cut alike where they overlap")), qPrintable(lines.join(" | ")));
        // (The area term, 6.892 eps0 over 40 nm: the edges add a little.)
        const double area = 6.892 * 8.8541878128e-12 / 40e-9 * 100e-12;
        QVERIFY2(fine > area && fine < 1.03 * area, qPrintable(QStringLiteral("%1 fF, its area %2").arg(fine * 1e15).arg(area * 1e15)));
        const double big = solved(80, 5, &warned);
        QVERIFY2(std::abs(big / (64 * area) - 1) < 0.02, qPrintable(QStringLiteral("80 µm: %1 fF, its area %2").arg(big * 1e15).arg(64 * area * 1e15)));
        QVERIFY2(warned.isEmpty(), qPrintable(warned.join(" | ")));
        solved(80, 10, &warned);
        QVERIFY2(warned.join(' ').contains(QStringLiteral("times the gap")), qPrintable(warned.join(" | ")));

        const auto on2 = [](double x, double y, double w, double h) {
            rf::Conductor c = strip(x, y, w, h);
            c.layer = QStringLiteral("M2");
            return c;
        };
        // An octagonal plate's slanted parts, which nothing aligns: said, with
        // how coarse its cells are against the gap.
        {
            rf::Conductor octagon = on2(0, 0, 40, 40);
            octagon.outline = QPolygonF({QPointF(12, 0), QPointF(28, 0), QPointF(40, 12), QPointF(40, 28), QPointF(28, 40), QPointF(12, 40),
                                         QPointF(0, 28), QPointF(0, 12)});
            const QList<rf::Conductor> layout{strip(-1, -1, 42, 42), octagon};
            const auto said = [&](double cell) {
                rf::MeshSettings how;
                how.maximum = cell * 1e-6;
                how.cellsAcross = 0;
                return rf::meshOf(layout, how, st, 1e9).warnings.join(' ');
            };
            QVERIFY2(said(10).contains(QStringLiteral("cells cannot be aligned")) && said(10).contains(QStringLiteral("250 times the gap")), qPrintable(said(10)));
            // (At 50 times too: misaligned cells cost there what aligned ones
            //  do at 500 - the review of 2b157c78, where 150 times was asked.)
            QVERIFY2(said(2).contains(QStringLiteral("cells cannot be aligned")), qPrintable(said(2)));
        }

    }

    // Plates neither of which is a plate of the other (the review of
    // 26ff2805), cut at each other's edges. (Apart from the MIM's own checks:
    // the three were 21 s of that function's 80 here, past CI's limits; a slow
    // build takes 1.25 µm cells for the fine reference, not 0.625.)
    void platesNeitherAPlateOfTheOtherAreCutAtEachOther()
    {
        const rf::Stack st = mimStack();
        const auto on2 = [](double x, double y, double w, double h) {
            rf::Conductor c = strip(x, y, w, h);
            c.layer = QStringLiteral("M2");
            return c;
        };
        // (The review of
        // 26ff2805): a 10 µm plate over a 30 µm one, two over one bottom
        // plate, and a plate with its feed - each cut at the other's edges,
        // their C at 5 µm cells within 2 % of 0.625 µm's, where misaligned
        // they read low.
        rf::Conductor fed = on2(0, 0, 10, 10);
        fed.outline = QPolygonF({QPointF(0, 0), QPointF(10, 0), QPointF(10, 4), QPointF(30, 4), QPointF(30, 6), QPointF(10, 6), QPointF(10, 10), QPointF(0, 10)});
        const QList<QList<rf::Conductor>> layouts{{strip(-7.3, -8.1, 31, 29.3), on2(0, 0, 10, 10)},
                                                  {strip(-7.3, -8.1, 61, 29.3), on2(0, 0, 10, 10), on2(23.7, 0, 10, 10)},
                                                  {strip(-0.6, -0.6, 11.2, 11.2), fed}};
        for (const QList<rf::Conductor>& layout : layouts) {
            const auto c = [&](double cell, QStringList* said) {
                rf::MeshSettings how;
                how.maximum = cell * 1e-6;
                how.cellsAcross = 0;
                const rf::Mesh mesh = rf::meshOf(layout, how, st, 1e9);
                *said = mesh.lines + mesh.warnings;
                const rf::Extraction e = rf::extract(mesh, layout, st);
                double between = 0;
                for (int j = 1; j < int(e.maxwell.size()); ++j) between -= e.maxwell.at(0).at(j);
                return std::make_pair(e.ok() ? between : 0.0, int(mesh.cells.size()));
            };
            QStringList said;
            const auto atFine = c(slowBuild() ? 1.25 : 0.625, &said);
            const auto atCoarse = c(5, &said);
            qWarning("%d conductor(s): %g fF at 5 um, %d cells; %g at 0.625, %d cells", int(layout.size()), atCoarse.first * 1e15, atCoarse.second,
                     atFine.first * 1e15, atFine.second);
            QVERIFY2(std::abs(atCoarse.first / atFine.first - 1) < 0.02,
                     qPrintable(QStringLiteral("%1 fF at 5 µm cells, %2 at 0.625 | %3").arg(atCoarse.first * 1e15).arg(atFine.first * 1e15).arg(said.join(" | "))));
        }
    }

    // A line near a lower metal cut at its edges, not into a tartan. (Apart
    // from the MIM's checks: its 25 µm reference was 47 s of that function's
    // 80 here.)
    void aLineNearALowerMetalIsCutAtItsEdges()
    {
        // Ordinary layouts with a lower metal near: a coplanar line over a
        // ground 2 µm below, and three tracks over a shield, at 50 µm cells.
        // Shared lines across whole pieces made a tartan of each (the review
        // of f13694ea: 7976 cells where far it is 2076); left misaligned, the
        // signal over its ground read its C 32 % low, 0.638 pF against 0.931
        // at 25 µm cells (the review of 2b157c78). Cut at each other's edges,
        // the C at 50 µm cells is within 2 % of 25 µm's, on cells at most
        // three times the far case's.
        const auto cellsOf = [](double gap) {
            rf::Stack lower = layered({{4.1, 5e-6}});
            rf::Layer between;
            between.kind = rf::Layer::Dielectric;
            between.name = QStringLiteral("ILD");
            between.tag = QStringLiteral("ild");
            between.thickness = gap;
            between.epsr = 4.1;
            rf::Layer upper;
            upper.kind = rf::Layer::Metal;
            upper.name = QStringLiteral("M2");
            upper.tag = QStringLiteral("m2");
            lower.layers << between << upper;
            const auto on2 = [](double x, double y, double w, double h) {
                rf::Conductor c = strip(x, y, w, h);
                c.layer = QStringLiteral("M2");
                return c;
            };
            QList<rf::Conductor> cpw{strip(-500, -500, 2000, 1000), on2(0, -25, 1000, 50), on2(0, 55, 1000, 200), on2(0, -255, 1000, 200)};
            QList<rf::Conductor> shield{strip(-200, -200, 1400, 600), on2(0, 0, 1000, 20), on2(0, 90, 1000, 20), on2(0, 180, 1000, 20)};
            rf::MeshSettings how;
            how.maximum = 50e-6;
            // (Its C on a slow build not: its two extractions were 27 s here
            //  in Release, the meshes themselves milliseconds, and a smaller
            //  line left the two meshes alike, the check empty.)
            if (gap < 1e-5 && !slowBuild()) {
                double signal[2] = {0, 0};
                for (int k = 0; k < 2; ++k) {
                    rf::MeshSettings at = how;
                    at.maximum = (k == 0 ? 50e-6 : 25e-6);
                    const rf::Mesh mesh = rf::meshOf(cpw, at, lower, 1e9);
                    const rf::Extraction e = rf::extract(mesh, cpw, lower);
                    if (e.ok()) signal[k] = e.maxwell.at(1).at(1);
                }
                qWarning("the signal 2 µm over its ground: %g pF at 50 µm cells, %g at 25", signal[0] * 1e12, signal[1] * 1e12);
                if (!(signal[1] > 0) || std::abs(signal[0] / signal[1] - 1) > 0.02) return std::make_pair(-1, -1);
            }
            return std::make_pair(int(rf::meshOf(cpw, how, lower, 1e9).cells.size()), int(rf::meshOf(shield, how, lower, 1e9).cells.size()));
        };
        const auto nearby = cellsOf(2e-6), apart = cellsOf(200e-6), between = cellsOf(10e-6);
        // (A fifth of the cells apart: past the plates' rule - neither cut
        //  nor its lines shared, as far.)
        QCOMPARE(between, apart);
        qWarning("a coplanar line over a ground 2 µm down: %d cells (%d far); tracks over a shield: %d (%d far)", nearby.first, apart.first,
                 nearby.second, apart.second);
        QVERIFY2(nearby.first > 0, "the signal's C at 50 µm cells more than 2 % from 25 µm's");
        QVERIFY(nearby.first <= 3 * apart.first && nearby.second <= 3 * apart.second);
    }

    // A MIM's plates of real thickness, each solved as its two faces: the
    // lower plate's top face 40 nm under the upper plate, where the mesher
    // took it to be 0.45 µm over it - counting neither metal's room - and so
    // never aligned their cells: 52 % low at 5 µm cells, with a row of the
    // matrix summing below nought. As
    // sheets they were aligned all along.
    void aMimsPlatesSolvedAsTheirFacesFaceEachOtherCellForCell()
    {
        rf::Stack st = layered({{4.1, 5e-6}});
        for (rf::Layer& l : st.layers)
            if (l.kind == rf::Layer::Metal) l.thickness = 0.49e-6;
        rf::Layer gap;
        gap.kind = rf::Layer::Dielectric;
        gap.name = QStringLiteral("MIM");
        gap.tag = QStringLiteral("mim");
        gap.thickness = 40e-9;
        gap.epsr = 6.892;
        rf::Layer top;
        top.kind = rf::Layer::Metal;
        top.name = QStringLiteral("M2");
        top.tag = QStringLiteral("m2");
        top.thickness = 0.15e-6;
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
        const auto solved = [&](bool faces, double cell, QStringList* said) {
            rf::Stack s = st;
            for (rf::Layer& l : s.layers)
                if (l.kind == rf::Layer::Metal) l.twoSheets = faces;
            rf::MeshSettings how;
            how.maximum = cell * 1e-6;
            how.cellsAcross = 0;
            const rf::Mesh mesh = rf::meshOf(both, how, s, 1e9);
            const rf::Extraction e = rf::extract(mesh, both, s);
            *said = mesh.lines + mesh.warnings + rf::maxwellDoubts(e.maxwell, e.names);
            return e.ok() ? -e.maxwell.at(0).at(1) : 0.0;
        };
        const double area = 6.892 * 8.8541878128e-12 / 40e-9 * 100e-12;
        for (const bool faces : {true, false}) {
            QStringList said;
            const double fine = solved(faces, 0.625, &said);
            for (const double cell : {5.0, 2.5}) {
                const double c = solved(faces, cell, &said);
                qWarning("%s: %g fF at %g um cells, %g at 0.625", faces ? "faces" : "sheets", c * 1e15, cell, fine * 1e15);
                QVERIFY2(std::abs(c / fine - 1) < 0.02,
                         qPrintable(QStringLiteral("%1 fF at %2 µm cells, %3 at 0.625 | %4").arg(c * 1e15).arg(cell).arg(fine * 1e15).arg(said.join(" | "))));
                QVERIFY2(said.join(' ').contains(QStringLiteral("cells are cut alike where they overlap")), qPrintable(said.join(" | ")));
                QVERIFY2(!said.join(' ').contains(QStringLiteral("sums to")), qPrintable(said.join(" | ")));
            }
            QVERIFY2(fine > area && fine < 1.06 * area, qPrintable(QStringLiteral("%1 fF, its area %2").arg(fine * 1e15).arg(area * 1e15)));
        }
    }

    // A MIM on a deep stack - a substrate, a field oxide and a nitride under
    // the metals' oxides, a passivation over them, 1 nm of oxide under the
    // MIM's 39 nm - has hundreds of images, and its gap's reflections ten
    // and more deep, which set its plates' C, were past the 64 strongest
    // taken over a cell: each at the cell's centre, a point charge where
    // the charge is spread across 5 µm. Its C read 13 % high on 20 cells,
    // the default mesh of one across, where finer cells read it right
    // (172.7 fF against 152.6). Within a per
    // cent of 808 cells, as faces and as sheets.
    void aMimOnADeepStackIsRightOnCoarseCells()
    {
        rf::Stack st;
        const auto add = [&st](rf::Layer::Kind kind, const QString& name, double thickness, double epsr) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = epsr;
            st.layers << l;
        };
        add(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
        add(rf::Layer::Substrate, QStringLiteral("SUB"), 200e-6, 11.9);
        add(rf::Layer::Dielectric, QStringLiteral("FOX"), 0.4e-6, 3.95);
        add(rf::Layer::Dielectric, QStringLiteral("NIT"), 0.05e-6, 6.5);
        add(rf::Layer::Dielectric, QStringLiteral("ILD"), 2.6e-6, 4.1);
        add(rf::Layer::Metal, QStringLiteral("M1"), 0.49e-6, 1);
        add(rf::Layer::Dielectric, QStringLiteral("THIN"), 1e-9, 4.1);
        add(rf::Layer::Dielectric, QStringLiteral("MIM"), 39e-9, 6.892);
        add(rf::Layer::Metal, QStringLiteral("M2"), 0.15e-6, 1);
        add(rf::Layer::Dielectric, QStringLiteral("OX"), 4.96e-6, 4.1);
        add(rf::Layer::Dielectric, QStringLiteral("PAS"), 0.4e-6, 6.6);
        rf::Conductor plate = strip(0, 0, 10, 10);
        plate.layer = QStringLiteral("M2");
        const QList<rf::Conductor> both{strip(-0.6, -0.6, 11.2, 11.2), plate};
        const auto solved = [&](bool faces, double cell, int across, QStringList* said) {
            rf::Stack s = st;
            for (rf::Layer& l : s.layers)
                if (l.kind == rf::Layer::Metal) l.twoSheets = faces;
            rf::MeshSettings how;
            how.maximum = cell * 1e-6;
            how.cellsAcross = across;
            const rf::Mesh mesh = rf::meshOf(both, how, s, 1e9);
            const rf::Extraction e = rf::extract(mesh, both, s);
            *said = e.lines;
            return std::make_pair(e.ok() ? -e.maxwell.at(0).at(1) : 0.0, int(mesh.cells.size()));
        };
        // (A slow build its sheets alone, against 1.25 µm cells - eight times
        //  finer than the coarse one's still: the whole was 30 s here in
        //  Release, the stack's hundreds of images' tables the most of it.)
        for (const bool faces : slowBuild() ? QList<bool>{false} : QList<bool>{false, true}) {
            QStringList said;
            const auto fine = solved(faces, slowBuild() ? 1.25 : 0.625, 0, &said);
            const auto coarse = solved(faces, 4000, 1, &said);
            qWarning("%s: %g fF on %d cells, %g on %d", faces ? "faces" : "sheets", coarse.first * 1e15, coarse.second, fine.first * 1e15, fine.second);
            QVERIFY2(coarse.second <= 20, qPrintable(QString::number(coarse.second)));
            // (Within a per cent: -0.7 and -0.5 %. The images out to one side
            //  alone read -1.2 and +1.1 %; past the 64 strongest none, 172.7 fF
            //  on that stack.)
            QVERIFY2(std::abs(coarse.first / fine.first - 1) < 0.01,
                     qPrintable(QStringLiteral("%1 fF on %2 cells, %3 on %4 | %5").arg(coarse.first * 1e15).arg(coarse.second).arg(fine.first * 1e15)
                                    .arg(fine.second).arg(said.join(" | "))));
            // (Hundreds of images, past the 64 taken over every near cell.)
            static const QRegularExpression images(QStringLiteral("(\\d+) image\\(s\\) of the stack"));
            const QRegularExpressionMatch m = images.match(said.join(' '));
            QVERIFY2(m.hasMatch() && m.captured(1).toInt() > 200, qPrintable(said.join(" | ")));
        }
    }

    void aCapacitanceMatrixThatIsNoMaxwellMatrixIsSaid()
    {
        const QStringList names{QStringLiteral("A"), QStringLiteral("B")};
        QVERIFY(rf::maxwellDoubts({{2e-15, -1e-15}, {-1e-15, 2e-15}}, names).isEmpty());
        const QStringList positive = rf::maxwellDoubts({{2e-15, 0.5e-15}, {0.5e-15, 2e-15}}, names);
        QVERIFY2(positive.size() == 1 && positive.first().contains(QStringLiteral("mutual capacitance of A and B is +0.5 fF")),
                 qPrintable(positive.join(" | ")));
        const QStringList below = rf::maxwellDoubts({{1e-15, -2e-15}, {-2e-15, 3e-15}}, names);
        QVERIFY2(below.size() == 1 && below.first().contains(QStringLiteral("A's row sums to -1 fF")), qPrintable(below.join(" | ")));
        // (Within a part in 1e6 of the largest: rounding, not said.)
        QVERIFY(rf::maxwellDoubts({{2e-15, 1e-22}, {1e-22, 2e-15}}, names).isEmpty());
    }

    // Its figure the capacitance to the ground its conductors gain, each by
    // its length, in Hammerstad's microstrip widened by Wheeler's correction
    // for the thickness, in its two forms - over the ground's height where
    // the strip is wide beside it, over its own width where it is narrow
    // (its narrowest conductor's widening alone,
    // in the wide form alone, said "93 %" of a 4.3 µm line 204 µm up, which
    // is 9 % of its C, and five such warnings on an inductor that matches
    // its measurement). On a plane of symmetry, its strips as wide as the
    // whole's (its half was warned of, its whole not); and not where its
    // walls beside a narrow gap were said, which wants the same.
    void aThickSheetOverItsGroundIsWarnedOf()
    {
        const auto warned = [](const QList<rf::Conductor>& trace, double t, bool faces, double h = 60e-6, int axis = 0, double at = 0) {
            rf::Stack st = layered({{3.5, h}});
            for (rf::Layer& l : st.layers)
                if (l.kind == rf::Layer::Metal) {
                    l.thickness = t;
                    l.sigma = 5.8e7;
                    l.twoSheets = faces;
                }
            rf::MeshSettings how;
            how.maximum = 50e-6;
            how.symmetryAxis = axis;
            how.symmetryAt = at;
            return rf::meshOf(trace, how, st, 1e9).warnings.join(QLatin1Char(' '));
        };
        const QList<rf::Conductor> trace{strip(0, 0, 600, 120)};
        // (Laminate copper 15 µm thick on 60 µm: 6.9 %, where a 3D solve
        //  read its C 7 % over the sheet's.)
        const QString thick = warned(trace, 15e-6, false);
        QVERIFY2(thick.contains(QStringLiteral("M1 is 15 µm thick as a sheet 60 µm over the ground"))
                     && thick.contains(QStringLiteral("gives its conductors 7 % more capacitance to the ground than as sheets (its narrowest 120 µm across)")),
                 qPrintable(thick));
        QVERIFY2(!warned(trace, 1e-6, false).contains(QStringLiteral("Wheeler")), qPrintable(warned(trace, 1e-6, false)));
        // Thicker than twice its height, where Wheeler's log no longer holds:
        // said all the same, without a number (the review of 791a8ed2).
        QVERIFY2(warned(trace, 130e-6, false).contains(QStringLiteral("thicker than twice its height")), qPrintable(warned(trace, 130e-6, false)));
        QVERIFY2(!warned(trace, 15e-6, true).contains(QStringLiteral("Wheeler")), qPrintable(warned(trace, 15e-6, true)));

        // A line 4.344 µm wide and 2 µm thick, 203.7 µm up: 9 %, by the
        // narrow form.
        const QString narrow = warned({strip(0, 0, 200, 4.344)}, 2e-6, false, 203.7e-6);
        static const QRegularExpression figure(QStringLiteral("gives its conductors (\\d+) % more capacitance"));
        const QRegularExpressionMatch m = figure.match(narrow);
        QVERIFY2(m.hasMatch() && m.captured(1).toInt() >= 7 && m.captured(1).toInt() <= 11, qPrintable(narrow));

        // 8 µm thick: 4.4 % on the whole strip, not said; nor on its half
        // above a plane of symmetry along its middle, a strip half as wide
        // that alone would be 7 %.
        QVERIFY2(!warned(trace, 8e-6, false).contains(QStringLiteral("Wheeler")), qPrintable(warned(trace, 8e-6, false)));
        QVERIFY2(warned({strip(0, 60, 600, 60)}, 8e-6, false).contains(QStringLiteral("Wheeler")), "the half alone, with no plane, is said");
        const QString half = warned({strip(0, 60, 600, 60)}, 8e-6, false, 60e-6, 2, 60);
        QVERIFY2(!half.contains(QStringLiteral("Wheeler")), qPrintable(half));

        // A MIM's lower plate 2 µm thick on 5 µm - 8.6 % by itself -, its
        // upper plate 40 nm over it: its charge is the plates', not said.
        {
            const auto mim = [](bool upper) {
                rf::Stack st = layered({{4.1, 5e-6}});
                for (rf::Layer& l : st.layers)
                    if (l.kind == rf::Layer::Metal) l.thickness = 2e-6;
                rf::Layer gap;
                gap.kind = rf::Layer::Dielectric;
                gap.name = QStringLiteral("MIM");
                gap.tag = QStringLiteral("mim");
                gap.thickness = 40e-9;
                gap.epsr = 6.892;
                rf::Layer top;
                top.kind = rf::Layer::Metal;
                top.name = QStringLiteral("M2");
                top.tag = QStringLiteral("m2");
                st.layers << gap << top;
                rf::Conductor plate = strip(0, 0, 10, 10);
                plate.layer = QStringLiteral("M2");
                QList<rf::Conductor> both{strip(-0.6, -0.6, 11.2, 11.2)};
                if (upper) both << plate;
                rf::MeshSettings how;
                how.maximum = 2e-6;
                return rf::meshOf(both, how, st, 1e9).warnings.join(QLatin1Char(' '));
            };
            QVERIFY2(mim(false).contains(QStringLiteral("Wheeler")), qPrintable(mim(false)));
            QVERIFY2(!mim(true).contains(QStringLiteral("Wheeler")), qPrintable(mim(true)));
        }
        // An Automatic metal (a new metal's Solved as): two of the laminate
        // strips 300 µm apart are solved as their faces - 15 µm is past a
        // fortieth of the gap - and not warned of as sheets; one alone,
        // with no gap beside it, is a sheet and is (the review of d7afd2df).
        {
            const auto automatic = [](const QList<rf::Conductor>& trace) {
                rf::Stack st = layered({{3.5, 60e-6}});
                for (rf::Layer& l : st.layers)
                    if (l.kind == rf::Layer::Metal) {
                        l.thickness = 15e-6;
                        l.sigma = 5.8e7;
                        l.automatic = true;
                    }
                rf::MeshSettings how;
                how.maximum = 50e-6;
                return rf::meshOf(trace, how, st, 1e9).warnings.join(QLatin1Char(' '));
            };
            const QString pair = automatic({strip(0, 0, 600, 120), strip(0, 420, 600, 120)});
            QVERIFY2(!pair.contains(QStringLiteral("Wheeler")) && !pair.contains(QStringLiteral("beside gaps")), qPrintable(pair));
            QVERIFY2(automatic({strip(0, 0, 600, 120)}).contains(QStringLiteral("Wheeler")), qPrintable(automatic({strip(0, 0, 600, 120)})));
        }
        // Over a metal solved as its faces, its height is raised by that
        // metal's thickness, as the solvers have it: 30 µm, 10 µm of faces
        // and 30 µm more stand it 70 µm up, not 60 (the review of d7afd2df).
        // And a strip 2 µm over another metal is a plate of it at 50 µm cells
        // and at 10 - a tenth of its own height over the ground, not of the
        // cells: by the cells it was warned of at 10 µm.
        {
            const auto over = [](double lowerThickness, bool lowerFaces, double between, double cell, bool plane) {
                rf::Stack st;
                const auto add = [&st](rf::Layer::Kind kind, const QString& name, double thickness, double epsr) {
                    rf::Layer l;
                    l.kind = kind;
                    l.name = name;
                    l.tag = name.toLower();
                    l.thickness = thickness;
                    l.epsr = epsr;
                    l.sigma = 5.8e7;
                    st.layers << l;
                    return &st.layers.last();
                };
                add(rf::Layer::Ground, QStringLiteral("GND"), 0, 1);
                add(rf::Layer::Substrate, QStringLiteral("SUB"), 30e-6, 3.5);
                add(rf::Layer::Metal, QStringLiteral("M0"), lowerThickness, 1)->twoSheets = lowerFaces;
                add(rf::Layer::Dielectric, QStringLiteral("ILD"), between, 3.5);
                add(rf::Layer::Metal, QStringLiteral("M1"), 15e-6, 1);
                rf::Conductor below = strip(-100, -1000, 800, 400);
                below.layer = QStringLiteral("M0");
                if (plane) below.outline = QPolygonF(QRectF(-100, -140, 800, 400));
                rf::MeshSettings how;
                how.maximum = cell * 1e-6;
                return rf::meshOf({strip(0, 0, 600, 120), below}, how, st, 1e9).warnings.join(QLatin1Char(' '));
            };
            const QString raised = over(10e-6, true, 30e-6, 50, false);
            QVERIFY2(raised.contains(QStringLiteral("M1 is 15 µm thick as a sheet 70 µm over the ground")), qPrintable(raised));
            QVERIFY2(over(10e-6, false, 30e-6, 50, false).contains(QStringLiteral("M1 is 15 µm thick as a sheet 60 µm over the ground")),
                     qPrintable(over(10e-6, false, 30e-6, 50, false)));
            for (const double cell : {50.0, 10.0}) {
                const QString plate = over(0, false, 2e-6, cell, true);
                QVERIFY2(!plate.contains(QStringLiteral("M1 is 15 µm thick as a sheet")), qPrintable(QStringLiteral("%1 µm cells: %2").arg(cell).arg(plate)));
            }
            QVERIFY2(over(0, false, 2e-6, 10, false).contains(QStringLiteral("M1 is 15 µm thick as a sheet")), qPrintable(over(0, false, 2e-6, 10, false)));
        }
        // Two strips 20 µm apart, 15 µm thick: its walls beside the gap said,
        // and its thickness over the ground not again.
        const QString walls = warned({strip(0, 0, 600, 120), strip(0, 140, 600, 120)}, 15e-6, false);
        QVERIFY2(walls.contains(QStringLiteral("beside gaps as narrow as 20 µm")) && !walls.contains(QStringLiteral("Wheeler")), qPrintable(walls));
    }

    void aLidClosesTheStack()
    {
        const double H = 100e-6;
        rf::Layers plates;
        plates.groundBelow = plates.groundAbove = true;
        rf::Layers::Slab lower, upper;
        lower.z0 = 0;
        lower.z1 = upper.z0 = 0.4 * H;
        upper.z1 = H;
        plates.slabs << lower << upper;
        const auto series = [H](double rho, double z, double zs) {
            double sum = 0;
            for (int n = 1; n < 20000; ++n) {
                const double x = n * M_PI * rho / H;
                if (x > 700) break;
                sum += std::sin(n * M_PI * z / H) * std::sin(n * M_PI * zs / H) * besselK0(x);
            }
            return sum / (M_PI * rf::kEps0 * H);
        };
        for (const auto& [z, zs] : {std::pair{0.4 * H, 0.4 * H}, std::pair{0.7 * H, 0.4 * H}, std::pair{0.2 * H, 0.4 * H}}) {
            const rf::Green g(plates, z, zs);
            QVERIFY2(g.ok(), qPrintable(g.problems().join(" | ")));
            for (const double rho : {0.05 * H, 0.3 * H, H, 3 * H, 10 * H}) {
                const double exact = series(rho, z, zs), free = 1 / (4 * M_PI * rf::kEps0 * std::hypot(rho, z - zs));
                QVERIFY2(std::abs(g.potential(rho) - exact) < 1e-6 * free,
                         qPrintable(QStringLiteral("%1/%2 µm, rho %3 µm: %4 against %5 (of a free charge's %6)").arg(z * 1e6).arg(zs * 1e6)
                                        .arg(rho * 1e6).arg(g.potential(rho)).arg(exact).arg(free)));
            }
        }
        // On the lid itself: refused.
        QVERIFY(!rf::Green(plates, H, 0.4 * H).ok());

        // The stripline.
        const double epsr = 4, b = 200e-6, w = 100e-6, length = 2000e-6;
        const double k = 1 / std::cosh(M_PI * w / (2 * b)), kp = std::tanh(M_PI * w / (2 * b));
        const double z0 = 376.730313668 / std::sqrt(epsr) / 4 * ellipticK(k) / ellipticK(kp);
        const QList<rf::Conductor> line{strip(0, 0, length * 1e6, w * 1e6)};
        const rf::Mesh mesh = meshed(line, 25);
        for (const double gap : {0.0, 50e-6}) {
            const rf::Stack st = stripline(epsr, b, gap);
            const rf::Extraction e = rf::extract(mesh, line, st);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QVERIFY2(says(e.lines, "A perfect metal lid closes the stack at"), qPrintable(e.lines.join(" | ")));
            const rf::LineParameters lp = rf::lineParameters(e, 0, length);
            qWarning("stripline, lid over %g µm of air: Z0 %.4f Ohm (Cohn's %.4f), eps_eff %.5f", gap * 1e6, lp.z0, z0, lp.epsilonEff);
            if (gap == 0) {
                QVERIFY2(std::abs(lp.z0 / z0 - 1) < 0.005, qPrintable(QStringLiteral("Z0 %1 against Cohn's %2").arg(lp.z0).arg(z0)));
                QVERIFY2(std::abs(lp.epsilonEff / epsr - 1) < 1e-3, qPrintable(QString::number(lp.epsilonEff)));
            } else {
                // Over air, less than eps_r, and Z0 above the closed one's.
                QVERIFY(lp.epsilonEff < 0.99 * epsr && lp.z0 > z0);
            }
        }
        // Lossy, its G: all of the field in the one dielectric, w C tan
        // delta to the nudge's rounding (it read
        // -0.257 S/m against +7.1e-3).
        // A sheet, and copper 5 µm thick under 195 µm.
        for (const double t : {5e-6, 0.0}) {
            rf::Stack lossy = stripline(epsr, b);
            for (rf::Layer& l : lossy.layers) {
                if (l.kind == rf::Layer::Dielectric || l.kind == rf::Layer::Substrate) l.tand = 0.01;
                if (l.kind == rf::Layer::Metal) {
                    l.thickness = t;
                    l.sigma = 5.8e7;
                }
                if (l.name == QLatin1String("UP")) l.thickness = b / 2 - t;
            }
            const rf::Extraction e = rf::extract(mesh, line, lossy);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            const rf::LineParameters lp = rf::lineParameters(e, 0, length, 1e9);
            const double expected = 2 * M_PI * 1e9 * lp.c * 0.01;
            QVERIFY2(lp.ok() && std::abs(lp.g / expected - 1) < 1e-3,
                     qPrintable(QStringLiteral("metal %1 µm: G %2 S/m against w C tan delta %3 | %4").arg(t * 1e6).arg(lp.g)
                                    .arg(expected).arg(lp.problems.join(" | "))));
        }
    }

    // A box (side walls round the
    // layout, from the ground up to the lid). A strip 100 µm wide midway
    // between a ground and a lid 200 µm apart, in vacuum, its walls along it
    // 100 µm off each edge and those across it far: its C per metre, from two
    // lengths, is the channel's 2D one - written here independently, the
    // strip in pieces and the potential the rectangle's sine series - within
    // 0.5 % (34.09 against 34.19 pF/m); the walls 3 mm off, Cohn's
    // stripline's (33.13 against 33.21); and the walls' own share, the one
    // over the other, to 0.1 %. Walls without a lid, round no rectangle, and
    // a conductor beyond them, said.
    void aBoxsWallsAreItsImages()
    {
        const double b = 200e-6, w = 100e-6, z0 = b / 2;
        // The 2D reference: the channel's Green's function, pieces of the
        // strip each a uniform charge, its potential at each piece's middle.
        const auto channelOf = [&](double width, int pieces) {
            const double d = w / pieces, from = (width - w) / 2;
            Eigen::MatrixXd p(pieces, pieces);
            for (int i = 0; i < pieces; ++i)
                for (int j = 0; j < pieces; ++j) {
                    const double yi = from + (i + 0.5) * d, y0 = from + j * d, y1 = y0 + d;
                    double sum = 0;
                    for (int n = 1; n < 20000; ++n) {
                        const double kn = n * M_PI / width;
                        const double g = (1 - std::exp(-2 * kn * z0)) * (1 - std::exp(-2 * kn * (b - z0))) / (2 * kn * (1 - std::exp(-2 * kn * b)));
                        const double over = (std::cos(kn * y0) - std::cos(kn * y1)) / (kn * d);
                        sum += std::sin(kn * yi) * over * g;
                    }
                    p(i, j) = 2 * sum / (width * rf::kEps0);
                }
            const Eigen::VectorXd one = Eigen::VectorXd::Ones(pieces);
            return one.dot(p.partialPivLu().solve(one));
        };
        // (Pieces of uniform charge converge as one over their number, the
        //  edges' charge singular: 34.015, 34.100, 34.143, 34.165 pF/m for 40
        //  to 320 of them - so the two first, extrapolated, 34.186.)
        const auto channel = [&](double width) { return 2 * channelOf(width, 80) - channelOf(width, 40); };
        const auto boxed = [&](double width, double length) {
            rf::Stack st = stripline(1, b);
            rf::Layer& lid = st.layers.last();
            lid.walls = true;
            lid.box = QRectF(QPointF(-1000e-6, 50e-6 - width / 2), QPointF(3000e-6, 50e-6 + width / 2));
            const QList<rf::Conductor> line{strip(0, 0, length * 1e6, w * 1e6)};
            const rf::Extraction e = rf::extract(meshed(line, 25), line, st);
            return e;
        };
        QList<double> got, wanted;
        for (const double width : {300e-6, 6100e-6}) {
            const rf::Extraction a = boxed(width, 1000e-6), c = boxed(width, 2000e-6);
            QVERIFY2(a.ok() && c.ok(), qPrintable((a.problems + c.problems).join(" | ")));
            QVERIFY2(says(a.lines, "A box of"), qPrintable(a.lines.join(" | ")));
            QVERIFY2(!a.perMetre.fromMiddle, "a box's line read from its middle as a cross-section without end");
            const double perMetre = (c.selfCapacitance(0) - a.selfCapacitance(0)) / 1000e-6;
            const double want = width < 1e-3 ? channel(width) : 1.0 / (rf::kLightSpeed * (376.730313668 / 4 * ellipticK(1 / std::cosh(M_PI * w / (2 * b)))
                                                                                   / ellipticK(std::tanh(M_PI * w / (2 * b)))));
            qWarning("a box %g µm across: C %.5g pF/m, the reference %.5g", width * 1e6, perMetre * 1e12, want * 1e12);
            QVERIFY2(std::abs(perMetre / want - 1) < 0.005, qPrintable(QStringLiteral("%1 pF/m against %2").arg(perMetre * 1e12).arg(want * 1e12)));
            got << perMetre;
            wanted << want;
        }
        // The walls' own share, their channel over the open stripline: 2.89 %
        // against 2.93 % - the solve's 0.25 % low in both, as its stripline is.
        QVERIFY2(std::abs((got.at(0) / got.at(1)) / (wanted.at(0) / wanted.at(1)) - 1) < 1e-3,
                 qPrintable(QStringLiteral("the walls x%1, the reference's x%2").arg(got.at(0) / got.at(1)).arg(wanted.at(0) / wanted.at(1))));
        // Walls without a lid; a conductor beyond them.
        {
            rf::Model m = rf::Model::blank();
            rf::Node cover = m.make(QStringLiteral("rf_cover"));
            cover.props.insert(QStringLiteral("kind"), QStringLiteral("open"));
            cover.props.insert(QStringLiteral("walls"), QStringLiteral("true"));
            m.stackNode().children.push_back(cover);
            QVERIFY2(says(m.stack().problems, "Side walls want a metal lid"), qPrintable(m.stack().problems.join(" | ")));
            m.stackNode().children.back().props.insert(QStringLiteral("kind"), QStringLiteral("perfect"));
            m.stackNode().children.back().props.insert(QStringLiteral("box_x1"), QStringLiteral("0"));
            QVERIFY2(says(m.stack().problems, "stand round no rectangle"), qPrintable(m.stack().problems.join(" | ")));
            // Read, and kept round a file.
            m.stackNode().children.back().props.insert(QStringLiteral("box_x0"), QStringLiteral("-200[um]"));
            m.stackNode().children.back().props.insert(QStringLiteral("box_x1"), QStringLiteral("2[mm]"));
            const rf::Stack read = rf::Model::fromJson(m.toJson())->stack();
            QVERIFY2(!says(read.problems, "box"), qPrintable(read.problems.join(" | ")));
            QVERIFY(read.layers.last().walls);
            QVERIFY(std::abs(read.layers.last().box.left() + 200e-6) < 1e-15 && std::abs(read.layers.last().box.right() - 2e-3) < 1e-15
                    && std::abs(read.layers.last().box.bottom() - 1e-3) < 1e-15);
            QVERIFY(rf::layersOf(read).walls);
        }
        rf::Stack small = stripline(1, b);
        small.layers.last().walls = true;
        small.layers.last().box = QRectF(QPointF(-100e-6, -100e-6), QPointF(500e-6, 200e-6));
        const QList<rf::Conductor> longer{strip(0, 0, 1000, 100)};
        const rf::Extraction beyond = rf::extract(meshed(longer, 25), longer, small);
        QVERIFY2(!beyond.ok() && says(beyond.problems, "reaches beyond the box"), qPrintable(beyond.problems.join(" | ")));
        // Flush with a wall: shorted to it, refused (the review of a7684188:
        // QRectF::contains() let a cell on the wall through).
        small.layers.last().box = QRectF(QPointF(0, -100e-6), QPointF(2e-3, 200e-6));
        const rf::Extraction flush = rf::extract(meshed(longer, 25), longer, small);
        QVERIFY2(!flush.ok() && says(flush.problems, "touches the box's wall"), qPrintable(flush.problems.join(" | ")));
        // How far the images go: the stack's own static decay, kappa_1 - the
        // review's values, by its own shooting (pi/H units): one fill 1.000;
        // 100 µm of 10 under 500 µm of air 1.173; a suspended line, 1 mm of
        // air, 0.25 mm of 10, 1 mm of air, 0.566; 20 µm of air, 160 µm of
        // 100, 20 µm of air, 0.158 - where eight heights left 2 % out.
        const auto decay = [](const QList<QPair<double, double>>& each) {
            rf::Layers l;
            l.groundBelow = l.groundAbove = true;
            double z = 0;
            for (const auto& [er, t] : each) {
                rf::Layers::Slab s;
                s.z0 = z;
                s.z1 = z + t;
                s.epsr = er;
                l.slabs << s;
                z = s.z1;
            }
            return rf::staticDecay(l) * z / M_PI;
        };
        for (const auto& [each, want] : {std::pair{QList<QPair<double, double>>{{4, 200e-6}}, 1.000},
                                         std::pair{QList<QPair<double, double>>{{10, 100e-6}, {1, 500e-6}}, 1.173},
                                         std::pair{QList<QPair<double, double>>{{1, 1e-3}, {10, 0.25e-3}, {1, 1e-3}}, 0.566},
                                         std::pair{QList<QPair<double, double>>{{1, 20e-6}, {100, 160e-6}, {1, 20e-6}}, 0.158}}) {
            const double got = decay(each);
            QVERIFY2(std::abs(got - want) < 6e-4, qPrintable(QStringLiteral("%1 pi/H against %2").arg(got).arg(want)));
        }
        // And the solve takes it: a strip on 160 µm of 100 between 20 µm of air
        // each side reaches 25 / kappa_1, five times eight heights.
        {
            rf::Stack spread = layered({{1, 20e-6}, {100, 80e-6}});
            rf::Layer upper;
            upper.kind = rf::Layer::Dielectric;
            upper.name = QStringLiteral("UP");
            upper.tag = QStringLiteral("up");
            upper.thickness = 80e-6;
            upper.epsr = 100;
            rf::Layer lid;
            lid.kind = rf::Layer::Cover;
            lid.name = QStringLiteral("LID");
            lid.tag = QStringLiteral("lid");
            lid.variant = QStringLiteral("perfect");
            lid.thickness = 20e-6;
            lid.walls = true;
            lid.box = QRectF(QPointF(-1e-3, -1e-3), QPointF(2e-3, 1e-3));
            spread.layers << upper << lid;
            const QList<rf::Conductor> stub{strip(0, 0, 200, 50)};
            const rf::Extraction s = rf::extract(meshed(stub, 25), stub, spread);
            const double reach = 25 / rf::staticDecay(rf::layersOf(spread));
            QVERIFY2(s.ok() && reach > 30 * 200e-6 && s.lines.join(QLatin1Char(' ')).contains(QStringLiteral("out to %1 ").arg(reach * 1e6, 0, 'g', 4)),
                     qPrintable(s.lines.join(" | ") + s.problems.join(" | ")));
        }
        // A layer that ends, in a box: refused. Walls with no ground: said.
        small.layers.last().box = QRectF(QPointF(-1e-3, -1e-3), QPointF(2e-3, 1e-3));
        rf::ExtractControl ends;
        rf::Extent e;
        e.layer = QStringLiteral("UP");
        e.shapes = {QPolygonF(QRectF(-100, -100, 400, 300))};
        ends.extents << e;
        const rf::Extraction ended = rf::extract(meshed(longer, 25), longer, small, 1e-6, {}, &ends);
        QVERIFY2(!ended.ok() && says(ended.problems, "not solved in a box"), qPrintable(ended.problems.join(" | ")));
        rf::Stack floating = small;
        floating.layers[0].variant = QStringLiteral("open");
        QVERIFY2(says(rf::layersOf(floating).problems, "Side walls want a ground plane"), qPrintable(rf::layersOf(floating).problems.join(" | ")));
    }

    // What it will not answer: a layer that is
    // no metal, a stack with nothing to solve in, and a mesh too large for
    // a dense matrix.
    // The ground is read for what it is, not where the tree has it: a
    // plane under everything wherever it is put, none at all where it
    // says open, and a metal lid refused rather than read as air. It was
    // read by its place - refused after any slab as "above the stack" -
    // so the one order the solver took was the one the stack refused, and
    // "Open (no plane)" was solved as a perfect plane (and what came of mending it).
    void theGroundIsReadForWhatItIsNotWhereItIs()
    {
        // The blank model's stack - a substrate, an oxide, a metal, its own
        // ground taken out - with a ground put in at \a at (the end where
        // it is -1) and a cover.
        const auto with = [](int at, const QString& groundKind, const QString& coverKind) {
            rf::Model m = rf::Model::blank();
            rf::Node& stack = m.stackNode();
            stack.children.erase(stack.children.begin());   // (its ground)
            if (!coverKind.isEmpty()) {
                rf::Node cover = m.make(QStringLiteral("rf_cover"));
                cover.props.insert(QStringLiteral("kind"), coverKind);
                stack.children.push_back(cover);
            }
            rf::Node ground = m.make(QStringLiteral("rf_ground"));
            ground.label = QStringLiteral("GND");
            if (!groundKind.isEmpty()) ground.props.insert(QStringLiteral("kind"), groundKind);
            stack.children.insert(stack.children.begin() + (at < 0 ? int(stack.children.size()) : at), ground);
            return m.stack();
        };
        // Wherever it is, a plane below, and the stack whole.
        for (const int at : {0, 1, 2, 3, -1}) {
            const rf::Stack st = with(at, QString(), QStringLiteral("open"));
            QVERIFY2(st.ok(), qPrintable(QStringLiteral("at %1: ").arg(at) + st.problems.join(" | ")));
            const rf::Layers l = rf::layersOf(st);
            QVERIFY2(l.ok(), qPrintable(QStringLiteral("at %1: ").arg(at) + l.problems.join(" | ")));
            QVERIFY2(l.groundBelow, qPrintable(QStringLiteral("a ground at %1 was not taken as the plane below").arg(at)));
            QCOMPARE(l.slabs.size(), 2);
        }
        // Open is no plane, and a surface impedance is still one.
        QVERIFY(!rf::layersOf(with(0, QStringLiteral("open"), QString())).groundBelow);
        QVERIFY(rf::layersOf(with(0, QStringLiteral("impedance"), QString())).groundBelow);
        QVERIFY(rf::layersOf(with(0, QStringLiteral("perfect"), QString())).groundBelow);
        // A metal plane is a plane for the charge too, and is read with its
        // conductivity, for its share of the loss.
        QVERIFY(rf::layersOf(with(0, QStringLiteral("metal"), QString())).groundBelow);
        {
            rf::Model m = rf::Model::blank();
            rf::Node& ground = m.stackNode().children.front();
            ground.props.insert(QStringLiteral("kind"), QStringLiteral("metal"));
            ground.props.insert(QStringLiteral("sigma"), QStringLiteral("4.1e7"));
            const rf::Stack st = m.stack();
            QVERIFY2(st.ok(), qPrintable(st.problems.join(" | ")));
            QCOMPARE(st.layers.first().variant, QStringLiteral("metal"));
            QCOMPARE(st.layers.first().sigma, 4.1e7);
        }
        // A metal lid closes the stack, its gap of air (1 mm) a slab of its
        // own; an open cover is air.
        const rf::Layers lid = rf::layersOf(with(0, QString(), QStringLiteral("perfect")));
        QVERIFY2(lid.ok() && lid.groundAbove && lid.slabs.size() == 3, qPrintable(lid.problems.join(" | ")));
        QVERIFY(std::abs(lid.slabs.last().z1 - lid.slabs.last().z0 - 1e-3) < 1e-15 && lid.slabs.last().epsr == 1);
        QVERIFY(rf::layersOf(with(0, QString(), QStringLiteral("open"))).ok());
        QVERIFY(!rf::layersOf(with(0, QString(), QStringLiteral("open"))).groundAbove);
        {
            rf::Model m = rf::Model::blank();
            rf::Node cover = m.make(QStringLiteral("rf_cover"));
            cover.props.insert(QStringLiteral("kind"), QStringLiteral("perfect"));
            cover.props.insert(QStringLiteral("height"), QStringLiteral("-1[um]"));
            m.stackNode().children.push_back(cover);
            QVERIFY2(says(m.stack().problems, "height above the top is below nought"), qPrintable(m.stack().problems.join(" | ")));
        }

        // And the charge does not care where the tree put the ground: the
        // same capacitance to the last bit, first or last.
        const QList<rf::Conductor> line{strip(0, 0, 600, 40)};
        const rf::Mesh mesh = meshed(line, 40);
        const rf::Extraction first = rf::extract(mesh, line, with(0, QString(), QStringLiteral("open")));
        const rf::Extraction last = rf::extract(mesh, line, with(-1, QString(), QStringLiteral("open")));
        QVERIFY2(first.ok(), qPrintable(first.problems.join(" | ")));
        QVERIFY2(last.ok(), qPrintable(last.problems.join(" | ")));
        QCOMPARE(first.selfCapacitance(0), last.selfCapacitance(0));
        // Without the plane it holds far less: the charge has nothing near
        // to face. (It was the plane's capacitance however "open" it said.)
        const rf::Extraction open = rf::extract(mesh, line, with(0, QStringLiteral("open"), QString()));
        QVERIFY2(open.ok(), qPrintable(open.problems.join(" | ")));
        QVERIFY2(open.selfCapacitance(0) < 0.8 * first.selfCapacitance(0),
                 qPrintable(QStringLiteral("open %1 F vs a plane's %2 F").arg(open.selfCapacitance(0)).arg(first.selfCapacitance(0))));
    }

    // R by Wheeler's incremental-inductance rule on the line's own thick
    // cross-section, against the rule on Hammerstad and Jensen's thick air
    // line at three widths (the phase B check's F4): the same with twenty
    // cells across as with ten, where the crowding of a zero-thickness
    // sheet grew 10 % from 5 µm cells to 2.5; a metal ground's share
    // Wheeler's too; at a frequency whose skin depth dwarfs the metal, its
    // resistance at direct current; and a metal of no thickness the sheet's
    // crowding, said.
    void aLinesResistanceIsWheelersOnItsThickness()
    {
        const double h = 100e-6, t = 3e-6, sigma = 5.8e7, f = 10e9;
        const auto stackOf = [&](const QString& groundKind) {
            rf::Stack stack = grounded(9.8, h);
            for (rf::Layer& l : stack.layers) {
                if (l.kind == rf::Layer::Metal) {
                    l.sigma = sigma;
                    l.thickness = t;
                }
                if (l.kind == rf::Layer::Ground) {
                    l.variant = groundKind;
                    if (groundKind == QLatin1String("metal")) l.sigma = sigma;
                }
            }
            return stack;
        };
        // (Short, and its cells long along it: R is of the cross-section,
        // and the solve of the whole line - all this costs - wants no more.
        // Under the sanitizers 800 µm lines took five minutes. Four times
        // as long as it is wide, though, or its length is taken across.)
        const auto lengthOf = [](double w) { return std::max(200.0, 4 * w); };
        const auto solve = [&](double w, int across, const rf::Stack& stack) {
            const QList<rf::Conductor> line{strip(0, 0, w, lengthOf(w))};
            rf::MeshSettings how;
            how.maximum = 40e-6;
            how.cellsAcross = across;
            how.stretch = 40;
            return rf::extract(rf::meshOf(line, how, rf::Stack(), 0), line, stack);
        };
        const double rs = rf::surfaceImpedance(sigma, t, f).real();
        for (const double w : {30.0, 100.0, 300.0}) {
            const QPair<double, double> want = wheelerOnHammerstadJensen(w * 1e-6, h, t, rs, rs);
            const rf::Extraction ten = solve(w, 10, stackOf(QStringLiteral("perfect")));
            const rf::Extraction twenty = solve(w, 20, stackOf(QStringLiteral("perfect")));
            QVERIFY2(ten.ok() && twenty.ok(), qPrintable((ten.problems + twenty.problems).join(" | ")));
            QCOMPARE(ten.perMetre.wheeler.size(), 1);
            QVERIFY2(says(ten.lines, "Wheeler's rule"), qPrintable(ten.lines.join(" | ")));
            const double length = lengthOf(w) * 1e-6;
            const rf::LineParameters a = rf::lineParameters(ten, 0, length, f), b = rf::lineParameters(twenty, 0, length, f);
            QVERIFY2(a.ok() && b.ok(), qPrintable((a.problems + b.problems).join(" | ")));
            qWarning("W %.0f um: R %.1f (ten across), %.1f (twenty), Wheeler on H&J %.1f Ohm/m", w, a.r, b.r, want.first);
            // Within 3 % of the rule on the closed form - which is itself
            // 0.4 to 1.2 % above the exact - measured at -0.9, -0.6 and
            // -1.2 % for W 30, 100 and 300 (and within 0.2 % of the exact
            // solve of the whole perimeter: 616.2, 226.4, 80.5 Ohm/m).
            QVERIFY2(std::abs(a.r - want.first) < 0.03 * want.first,
                     qPrintable(QStringLiteral("W %1: R %2 vs %3").arg(w).arg(a.r).arg(want.first)));
            // Converged: twenty across within 1 % of ten (measured 0.1 % or
            // less).
            QVERIFY2(std::abs(b.r - a.r) < 0.01 * a.r, qPrintable(QStringLiteral("W %1: R %2 and %3").arg(w).arg(a.r).arg(b.r)));
            // A perfect ground loses nothing; a copper one its share, as
            // Wheeler's rule on the closed form has it: its factor times
            // copper's surface resistance - and, solved with a copper
            // ground at one width, that share added to the strip's.
            QCOMPARE(a.rGround, 0.0);
            // (A ground plane's copper is taken as deep: its bulk 1/(sigma
            // delta), not a 3 µm slab's.)
            const double rsBulk = std::sqrt(M_PI * f * 4e-7 * M_PI / sigma);
            const double copperShare = rsBulk * ten.perMetre.wheelerGround.at(0).at(0);
            qWarning("W %.0f um: the copper ground's %.2f Ohm/m, Wheeler on H&J %.2f", w, copperShare, want.second);
            QVERIFY2(std::abs(copperShare - want.second) < 0.03 * want.second,
                     qPrintable(QStringLiteral("W %1: ground %2 vs %3").arg(w).arg(copperShare).arg(want.second)));
            if (w == 100.0) {
                const rf::Extraction copper = solve(w, 10, stackOf(QStringLiteral("metal")));
                QVERIFY2(copper.ok(), qPrintable(copper.problems.join(" | ")));
                QCOMPARE(copper.groundKind, QStringLiteral("metal"));
                const rf::LineParameters c = rf::lineParameters(copper, 0, length, f);
                QVERIFY2(std::abs(c.rGround - copperShare) < 1e-9 * copperShare,
                         qPrintable(QStringLiteral("%1 vs %2").arg(c.rGround).arg(copperShare)));
                QVERIFY2(std::abs(c.r - (a.r + c.rGround)) < 1e-9 * c.r, "the ground's share added to the strip's");
            }
            // At 1 MHz the skin depth is 66 µm, twenty times the metal: the
            // current runs through all of it, and R is 1/(sigma w t).
            const rf::LineParameters dc = rf::lineParameters(ten, 0, length, 1e6);
            const double bar = 1.0 / (sigma * w * 1e-6 * t);
            QVERIFY2(std::abs(dc.r - bar) < 1e-9 * bar, qPrintable(QStringLiteral("W %1: %2 vs %3").arg(w).arg(dc.r).arg(bar)));
            QCOMPARE(dc.rDc, bar);
        }
        // A metal of no thickness: the sheet's crowding, and said why.
        rf::Stack sheet = stackOf(QStringLiteral("perfect"));
        for (rf::Layer& l : sheet.layers)
            if (l.kind == rf::Layer::Metal) l.thickness = 0;
        const rf::Extraction none = solve(100, 10, sheet);
        QVERIFY(none.ok());
        QVERIFY(none.perMetre.wheeler.isEmpty());
        QVERIFY2(says(none.lines, "has no thickness"), qPrintable(none.lines.join(" | ")));
        // Nor with no ground to return through.
        rf::Stack open = stackOf(QStringLiteral("perfect"));
        open.layers.removeFirst();
        const QList<rf::Conductor> pair{strip(0, 0, 100, 600), strip(150, 0, 100, 600)};
        rf::MeshSettings how;
        how.maximum = 40e-6;
        how.stretch = 40;
        const rf::Extraction lone = rf::extract(rf::meshOf(pair, how, rf::Stack(), 0), pair, open);
        QVERIFY(lone.ok() && lone.perMetre.wheeler.isEmpty());
        QVERIFY2(says(lone.lines, "With no ground and no return conductor, R"), qPrintable(lone.lines.join(" | ")));
    }

    // A metal's roughness raises its loss as Hammerstad and Bekkadal have
    // it - the node said so, and nothing read it: 1 + (2/pi) atan(1.4
    // (rms/delta)^2), nothing while the roughness is small beside the skin
    // depth, twice the loss at most. Of the metal's faces alone: the
    // ground's share, and the resistance at direct current, are not moved.
    void aMetalsRoughnessRaisesItsLoss()
    {
        const double sigma = 5.8e7, f = 10e9;
        const double depth = std::sqrt(2.0 / (2 * M_PI * f * 4e-7 * M_PI * sigma));
        QCOMPARE(rf::roughnessFactor(0, sigma, f), 1.0);
        QCOMPARE(rf::roughnessFactor(1e-6, sigma, 0), 1.0);
        QVERIFY(std::abs(rf::roughnessFactor(depth, sigma, f) - (1 + 2 / M_PI * std::atan(1.4))) < 1e-12);
        QVERIFY(rf::roughnessFactor(1e-4, sigma, f) > 1.999 && rf::roughnessFactor(1e-4, sigma, f) < 2);
        QVERIFY(rf::roughnessFactor(1e-9, sigma, f) < 1.0001);

        const auto stackOf = [&](double rms) {
            rf::Stack stack = grounded(9.8, 100e-6);
            for (rf::Layer& l : stack.layers) {
                if (l.kind == rf::Layer::Metal) {
                    l.sigma = sigma;
                    l.thickness = 3e-6;
                    l.roughness = rms;
                }
                if (l.kind == rf::Layer::Ground) {
                    l.variant = QStringLiteral("metal");
                    l.sigma = sigma;
                }
            }
            return stack;
        };
        const QList<rf::Conductor> line{strip(0, 0, 100, 400)};
        rf::MeshSettings how;
        how.maximum = 40e-6;
        how.stretch = 40;
        const rf::Mesh mesh = rf::meshOf(line, how, rf::Stack(), 0);
        const rf::Extraction smooth = rf::extract(mesh, line, stackOf(0)), rough = rf::extract(mesh, line, stackOf(1e-6));
        QVERIFY2(smooth.ok() && rough.ok(), qPrintable((smooth.problems + rough.problems).join(" | ")));
        const rf::LineParameters a = rf::lineParameters(smooth, 0, 400e-6, f), b = rf::lineParameters(rough, 0, 400e-6, f);
        const double k = rf::roughnessFactor(1e-6, sigma, f);
        QCOMPARE(a.roughnessFactor, 1.0);
        QVERIFY2(std::abs(b.roughnessFactor - k) < 1e-12, qPrintable(QString::number(b.roughnessFactor)));
        QVERIFY2(std::abs((b.r - b.rGround) - k * (a.r - a.rGround)) < 1e-9 * b.r,
                 qPrintable(QStringLiteral("rough %1, smooth %2, factor %3").arg(b.r - b.rGround).arg(a.r - a.rGround).arg(k)));
        QVERIFY2(std::abs(b.rGround - a.rGround) < 1e-12 * a.rGround, "the ground's share moved with the metal's roughness");
        QCOMPARE(b.rDc, a.rDc);
        QVERIFY(b.alphaDb > a.alphaDb);
    }

    // A coupled pair per metre, of its cross-section: its even and odd
    // impedances against independent 2D finite-difference values
    // for W/h 1, s/h 0.5 over eps_r 9.8 (59.5 and 37.4 Ohm), the same from
    // two lengths of it.
    void aCoupledPairsModesAreOfItsCrossSection()
    {
        const double h = 100e-6, epsr = 9.8;
        const rf::Stack stack = grounded(epsr, h);
        const auto solve = [&](double length) {
            const QList<rf::Conductor> pair{strip(0, 0, 100, length), strip(150, 0, 100, length)};
            rf::MeshSettings how;   // ten across, as the mesh's own default
            how.maximum = 40e-6;
            return rf::extract(rf::meshOf(pair, how, rf::Stack(), 0), pair, stack);
        };
        const rf::Extraction shortPair = solve(500), longPair = solve(1000);
        QVERIFY2(shortPair.ok() && longPair.ok(), qPrintable((shortPair.problems + longPair.problems).join(" | ")));
        QVERIFY2(longPair.perMetre.fromMiddle, qPrintable(longPair.perMetre.said));
        const qucs_s::fem::CoupledLines a = rf::asCoupledLines(shortPair, 500e-6), b = rf::asCoupledLines(longPair, 1000e-6);
        QVERIFY2(a.error.isEmpty() && b.error.isEmpty(), qPrintable(a.error + b.error));
        QCOMPARE(b.modes.size(), std::size_t(2));
        const auto mode = [](const qucs_s::fem::CoupledLines& l, const char* name) {
            for (const qucs_s::fem::LineMode& m : l.modes)
                if (m.name == QLatin1String(name)) return m.Z.real();
            return 0.0;
        };
        const double even = mode(b, "even"), odd = mode(b, "odd");
        qWarning("coupled pair W/h 1, s/h 0.5: Z_even %.3f ohm (2D 59.5), Z_odd %.3f ohm (2D 37.4)", even, odd);
        // Within 2 % and 3 % - measured at 59.71 and 37.69, 0.36 % and
        // 0.79 % high, the error the mesh's, as a single line's is.
        QVERIFY2(std::abs(even - 59.5) < 0.02 * 59.5, qPrintable(QStringLiteral("Z_even %1").arg(even)));
        QVERIFY2(std::abs(odd - 37.4) < 0.03 * 37.4, qPrintable(QStringLiteral("Z_odd %1").arg(odd)));
        // The same whatever its length: the ends are not in it.
        QVERIFY2(std::abs(mode(a, "even") - even) < 2e-3 * even && std::abs(mode(a, "odd") - odd) < 2e-3 * odd,
                 qPrintable(QStringLiteral("500 µm: %1 and %2, 1000 µm: %3 and %4")
                                .arg(mode(a, "even")).arg(mode(a, "odd")).arg(even).arg(odd)));
    }

    // One conductor and no ground is no line: a capacitance to infinity,
    // and no Z0 or S parameters made of it (the phase B check's F6).
    void aLoneConductorWithNoGroundIsNoLine()
    {
        rf::Stack open = grounded(9.8, 100e-6);
        open.layers.removeFirst();   // (the ground)
        rf::MeshSettings how;
        how.maximum = 40e-6;
        const QList<rf::Conductor> line{strip(0, 0, 100, 1000)};
        const rf::Extraction e = rf::extract(rf::meshOf(line, how, rf::Stack(), 0), line, open);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));   // its capacitance is an answer
        QVERIFY(!e.grounded);
        QVERIFY(e.selfCapacitance(0) > 0);
        const rf::LineParameters lp = rf::lineParameters(e, 0, 1e-3, 10e9);
        QVERIFY(!lp.ok());
        QVERIFY2(says(lp.problems, "no line"), qPrintable(lp.problems.join(" | ")));
        QVERIFY2(e.perMetre.said.contains(QStringLiteral("no values per metre")), qPrintable(e.perMetre.said));
        // Two of them with no ground: between them a line, said with what
        // a capacitance to infinity per metre is not.
        const QList<rf::Conductor> pair{strip(0, 0, 100, 1000), strip(150, 0, 100, 1000)};
        const rf::Extraction two = rf::extract(rf::meshOf(pair, how, rf::Stack(), 0), pair, open);
        QVERIFY2(two.ok(), qPrintable(two.problems.join(" | ")));
        QVERIFY2(two.perMetre.said.contains(QStringLiteral("With no ground")), qPrintable(two.perMetre.said));
        // And with the ground under it, the one strip is a line.
        const rf::Extraction grounded1 = rf::extract(rf::meshOf(line, how, rf::Stack(), 0), line, grounded(9.8, 100e-6));
        QVERIFY(grounded1.grounded);
        QVERIFY2(rf::lineParameters(grounded1, 0, 1e-3, 10e9).ok(), qPrintable(rf::lineParameters(grounded1, 0, 1e-3).problems.join(" | ")));
    }

    // What is no uniform line - a bend, a taper, a step, a tee - has no
    // cross-section to be of, and no values per metre: its capacitance
    // stands whole. (It was given a line, the whole over its length - a
    // tee's "Z0 31 Ohm".)
    void whatIsNoUniformLineIsSaidToBe()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        rf::MeshSettings how;
        how.maximum = 40e-6;
        how.cellsAcross = 3;   // (what is said does not want more, and clipped cells are dear)
        rf::Conductor ell;
        ell.layer = QStringLiteral("M1");
        ell.outline = QPolygonF({QPointF(0, 0), QPointF(600, 0), QPointF(600, 50), QPointF(50, 50),
                                 QPointF(50, 300), QPointF(0, 300)});
        rf::Conductor taper;
        taper.layer = QStringLiteral("M1");
        taper.outline = QPolygonF({QPointF(0, 0), QPointF(800, 20), QPointF(800, 80), QPointF(0, 100)});
        // A step: 40 µm wide, then 100 from 300 µm on - as broad overall
        // as its middle is, its middle's cells rectangles, and still no
        // line: only its cross-section a quarter of the way along says so.
        // (A step at the middle itself cuts the middle's cells into shapes
        // that are no rectangles, which says so first.)
        rf::Conductor step;
        step.layer = QStringLiteral("M1");
        step.outline = QPolygonF({QPointF(0, 30), QPointF(300, 30), QPointF(300, 0), QPointF(800, 0),
                                  QPointF(800, 100), QPointF(300, 100), QPointF(300, 70), QPointF(0, 70)});
        // A tee: a line with a stub at its middle, which crosses the middle
        // section - as broad there as anywhere.
        rf::Conductor tee;
        tee.layer = QStringLiteral("M1");
        tee.outline = QPolygonF({QPointF(0, 0), QPointF(800, 0), QPointF(800, 50), QPointF(425, 50), QPointF(425, 300),
                                 QPointF(375, 300), QPointF(375, 50), QPointF(0, 50)});
        for (const rf::Conductor& c : {ell, taper, step, tee}) {
            const rf::Extraction e = rf::extract(rf::meshOf({c}, how, rf::Stack(), 0), {c}, stack);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QVERIFY2(!e.perMetre.fromMiddle, qPrintable(e.perMetre.said));
            QVERIFY2(e.perMetre.said.contains(QStringLiteral("Not a uniform line"))
                         && e.perMetre.said.contains(QStringLiteral("no values per metre")),
                     qPrintable(e.perMetre.said));
            QVERIFY(e.selfCapacitance(0) > 0);
            const rf::LineParameters lp = rf::lineParameters(e, 0, 800e-6, 10e9);
            QVERIFY(!lp.ok());
            QVERIFY2(lp.problems.join(' ').contains(QStringLiteral("no uniform line"))
                         && lp.problems.join(' ').contains(QStringLiteral("full-wave")),
                     qPrintable(lp.problems.join(" | ")));
            QVERIFY(!(lp.z0 > 0));
        }
        // A trace with a pad of the metal over it on its end, joined by a
        // via: a flip chip's transition, its per-metre values said where its
        // metals were solved as their faces.
        {
            const rf::Stack two = twoMetals(4.1, 100e-6, 10e-6);
            rf::Conductor trace;
            trace.layer = QStringLiteral("M1");
            trace.outline = QPolygonF(QRectF(0, 0, 800, 100));
            rf::Conductor pad = trace, via = trace;
            pad.layer = QStringLiteral("M2");
            pad.outline = QPolygonF(QRectF(762, 35, 30, 30));
            via.layer = QStringLiteral("V1");
            via.outline = QPolygonF(QRectF(768, 41, 18, 18));
            const QList<rf::Conductor> joined{trace, pad, via};
            const rf::Extraction e = rf::extract(rf::meshOf(joined, how, two, 0), joined, two);
            QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
            QCOMPARE(int(e.names.size()), 1);
            QVERIFY2(!e.perMetre.fromMiddle && e.perMetre.said.contains(QStringLiteral("Not a uniform line")), qPrintable(e.perMetre.said));
            // (And the trace alone is a line still.)
            const rf::Extraction alone = rf::extract(rf::meshOf({trace}, how, two, 0), {trace}, two);
            QVERIFY2(alone.ok() && alone.perMetre.fromMiddle, qPrintable(alone.perMetre.said));
        }
    }

    // Shapes of one metal that touch are one piece of it, merged or not:
    // left unmerged, a stub touching its line was a second net, and the two
    // "coupled conductors" with modes.
    void touchingShapesAreOneNet()
    {
        const rf::Stack stack = grounded(9.8, 100e-6);
        rf::MeshSettings how;
        how.maximum = 100e-6;
        how.cellsAcross = 3;
        const QList<rf::Conductor> apart{strip(0, -50, 1000, 100), strip(450, 50, 100, 600)};
        rf::Conductor tee;
        tee.layer = QStringLiteral("M1");
        tee.outline = QPolygonF({QPointF(0, -50), QPointF(1000, -50), QPointF(1000, 50), QPointF(550, 50), QPointF(550, 650),
                                 QPointF(450, 650), QPointF(450, 50), QPointF(0, 50)});
        const rf::Extraction two = rf::extract(rf::meshOf(apart, how, rf::Stack(), 0), apart, stack);
        const rf::Extraction one = rf::extract(rf::meshOf({tee}, how, rf::Stack(), 0), {tee}, stack);
        QVERIFY2(two.ok() && one.ok(), qPrintable((two.problems + one.problems).join(" | ")));
        QCOMPARE(two.names.size(), 1);
        QVERIFY2(std::abs(two.selfCapacitance(0) - one.selfCapacitance(0)) < 1e-9 * one.selfCapacitance(0),
                 qPrintable(QStringLiteral("%1 %2").arg(two.selfCapacitance(0)).arg(one.selfCapacitance(0))));
        // Apart by a hair, they are two.
        const QList<rf::Conductor> gap{strip(0, -50, 1000, 100), strip(450, 51, 100, 600)};
        QCOMPARE(rf::extract(rf::meshOf(gap, how, rf::Stack(), 0), gap, stack).names.size(), 2);
    }

    // A GSSG with nothing under it:
    // its two signals are coupled lines against its two grounds -
    // the outermost of the four, there being no ground plane and none
    // marked - held at nought with infinity floating, as a reduction by
    // hand of the solve's partial capacitances: C of the signals
    // alone, M - (M1)(M1)'/(1'M1) of the Maxwell matrix per metre; L, R and
    // G beside it; a symmetric pair whose even and odd modes are the zero
    // thickness closed form's (even 2.500, 79.9 Ohm; odd 2.596, 41.4 Ohm);
    // and R by Wheeler's rule, the grounds what the current returns
    // through, settled as the mesh is refined where the sheet's crowding
    // grew (the odd mode at 50 GHz: 192 dB/m at six across, 228 at sixteen;
    // QFEM 148). The same of a piece shorter than it is wide. Marked, the
    // returns are those marked; over a plane, what a via joins to it.
    void aGssgsSignalsAreCoupledLinesAgainstItsGrounds()
    {
        rf::Stack open = grounded(12.4, 150e-6);
        for (rf::Layer& l : open.layers) {
            if (l.kind == rf::Layer::Ground) l.variant = QStringLiteral("open");
            if (l.kind == rf::Layer::Metal) {
                l.thickness = 2e-6;
                l.sigma = 4.1e7;
            }
        }
        const auto gssg = [](double l) {
            return QList<rf::Conductor>{strip(0, 25, l, 50), strip(0, -75, l, 50), strip(0, 110, l, 300), strip(0, -410, l, 300)};
        };
        const auto meshOf = [](const QList<rf::Conductor>& c, int across) {
            rf::MeshSettings how;
            how.maximum = 200e-6;
            how.cellsAcross = across;
            return rf::meshOf(c, how, rf::Stack(), 0);
        };
        const double l = 1000, f = 50e9;
        const QList<rf::Conductor> c = gssg(l);
        const rf::Mesh mesh = meshOf(c, 4);
        const rf::Extraction e = rf::extract(mesh, c, open);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        QVERIFY2(e.perMetre.fromMiddle, qPrintable(e.perMetre.said));
        // The grounds, which are the nets out past |y| = 100 µm.
        const QList<rf::Net> nets = rf::netsOf(mesh, c, open);
        QCOMPARE(e.returns.size(), nets.size());
        for (int i = 0; i < nets.size(); ++i)
            QCOMPARE(e.returns.at(i), std::abs(mesh.cells.at(nets.at(i).cells.first()).centre.y()) > 100);
        QVERIFY2(e.returnsSaid.contains(QStringLiteral("the outermost across the line"))
                     && e.returnsSaid.contains(QStringLiteral("held at nought with the ground")),
                 qPrintable(e.returnsSaid));
        // The signals' C: the hand reduction of the solve's own matrix.
        const rf::SignalLines lines = rf::signalsOf(e, l * 1e-6);
        QVERIFY2(lines.ok() && lines.nets == e.signalNets() && lines.nets.size() == 2, qPrintable(lines.problem));
        const int n = int(nets.size());
        Eigen::MatrixXd m(n, n);
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) m(i, j) = 0.5 * (e.perMetre.maxwell.at(i).at(j) + e.perMetre.maxwell.at(j).at(i));
        const Eigen::VectorXd m1 = m * Eigen::VectorXd::Ones(n);
        const Eigen::MatrixXd floating = m - m1 * m1.transpose() / m1.sum();
        for (int a = 0; a < 2; ++a)
            for (int b = 0; b < 2; ++b) {
                const double want = floating(lines.nets.at(a), lines.nets.at(b));
                QVERIFY2(std::abs(lines.c.at(a).at(b) - want) < 1e-9 * std::abs(floating(lines.nets.at(0), lines.nets.at(0))),
                         qPrintable(QStringLiteral("C%1%2 %3, by hand %4").arg(a + 1).arg(b + 1).arg(lines.c.at(a).at(b)).arg(want)));
            }
        // As coupled lines: the two signals by name, against the grounds.
        const auto modesOf = [&](const rf::Extraction& x, double length) {
            const qucs_s::fem::CoupledLines cl = rf::asCoupledLines(x, length * 1e-6, f);
            QHash<QString, qucs_s::fem::LineMode> out;
            for (const qucs_s::fem::LineMode& mode : cl.modes) out.insert(mode.name, mode);
            return std::make_pair(cl, out);
        };
        const auto [coupled, modes] = modesOf(e, l);
        QVERIFY2(coupled.error.isEmpty(), qPrintable(coupled.error));
        QVERIFY(coupled.symmetricPair);
        QCOMPARE(coupled.names, (QStringList{e.names.at(lines.nets.at(0)), e.names.at(lines.nets.at(1))}));
        QVERIFY(modes.contains(QStringLiteral("even")) && modes.contains(QStringLiteral("odd")));
        const qucs_s::fem::LineMode even = modes.value(QStringLiteral("even")), odd = modes.value(QStringLiteral("odd"));
        qWarning("GSSG on InP, four across: even n_eff %.4f, %.2f Ohm; odd %.4f, %.2f Ohm; at 50 GHz %.1f and %.1f dB/m",
                 even.nEff, even.Z.real(), odd.nEff, odd.Z.real(), even.alphaDb, odd.alphaDb);
        // The closed form's of a zero-thickness GSSG with grounds that run
        // on for ever: n_eff within 1 %, and Z within 10 % - the mesh's
        // error, four cells across (84.4 and 42.9 at six).
        QVERIFY2(std::abs(even.nEff / 2.500 - 1) < 0.01 && std::abs(odd.nEff / 2.596 - 1) < 0.01,
                 qPrintable(QStringLiteral("n_eff %1 and %2").arg(even.nEff).arg(odd.nEff)));
        QVERIFY2(std::abs(even.Z.real() / 79.9 - 1) < 0.1 && std::abs(odd.Z.real() / 41.4 - 1) < 0.1,
                 qPrintable(QStringLiteral("Z %1 and %2").arg(even.Z.real()).arg(odd.Z.real())));
        // R of Wheeler's rule against the grounds, and settled: the odd
        // mode's loss within 3 % from four cells across to six, and of
        // QFEM's 148 dB/m within 10 %.
        QVERIFY2(!e.perMetre.wheeler.isEmpty(), qPrintable(e.perMetre.said));
        const rf::Extraction finer = rf::extract(meshOf(c, 6), c, open);
        const qucs_s::fem::LineMode odd6 = modesOf(finer, l).second.value(QStringLiteral("odd"));
        QVERIFY2(std::abs(odd6.alphaDb / odd.alphaDb - 1) < 0.03 && std::abs(odd6.alphaDb / 148 - 1) < 0.1,
                 qPrintable(QStringLiteral("odd mode %1 dB/m at four across, %2 at six").arg(odd.alphaDb).arg(odd6.alphaDb)));
        // At direct current a signal's R is never less than its own and the
        // returns' its current comes back through, together: on 10 µm of
        // gold, where Wheeler's rule of a current on the faces gives less,
        // 48.8 and 4.1 Ohm/m.
        rf::Stack thick = open;
        for (rf::Layer& layer : thick.layers)
            if (layer.kind == rf::Layer::Metal) layer.thickness = 10e-6;
        const qucs_s::fem::CoupledLines dc = rf::asCoupledLines(rf::extract(mesh, c, thick), l * 1e-6, 1e3);
        const double own = 1 / (4.1e7 * 10e-6 * 50e-6), back = 1 / (4.1e7 * 10e-6 * 600e-6);
        QVERIFY2(std::abs(dc.R[0][0] / (own + back) - 1) < 1e-9 && std::abs(dc.R[1][1] / (own + back) - 1) < 1e-9,
                 qPrintable(QStringLiteral("R %1 and %2 Ohm/m at 1 kHz, against %3").arg(dc.R[0][0]).arg(dc.R[1][1]).arg(own + back)));
        // A piece shorter than it is wide - 500 µm of a line 820 across -
        // is the same line: along x, the way every net runs.
        const QList<rf::Conductor> shortOne = gssg(500);
        const rf::Extraction piece = rf::extract(meshOf(shortOne, 4), shortOne, open);
        QVERIFY2(piece.ok() && piece.perMetre.fromMiddle && std::abs(piece.perMetre.length - 500e-6) < 1e-12, qPrintable(piece.perMetre.said));
        QCOMPARE(piece.returns.count(true), 2);
        const qucs_s::fem::LineMode oddShort = modesOf(piece, 500).second.value(QStringLiteral("odd"));
        QVERIFY2(std::abs(oddShort.nEff / odd.nEff - 1) < 2e-3 && std::abs(oddShort.Z.real() / odd.Z.real() - 1) < 5e-3,
                 qPrintable(QStringLiteral("odd mode %1, %2 Ohm on 500 µm").arg(oddShort.nEff).arg(oddShort.Z.real())));
        // Marked: the one ground marked is the one return - the outermost
        // pair is the default only where none is marked - and a mark on no
        // conductor is said and left out.
        const QList<rf::ReturnMark> marks = {{QPointF(500, 300), QStringLiteral("M1")}, {QPointF(500, 1000), QString()}};
        const rf::Extraction marked = rf::extract(mesh, c, open, 1e-6, marks);
        QVERIFY2(marked.ok(), qPrintable(marked.problems.join(" | ")));
        QCOMPARE(marked.returns.count(true), 1);
        QVERIFY2(marked.returnsSaid.contains(QStringLiteral("marked as returns"))
                     && marked.returnsSaid.contains(QStringLiteral("500, 1000 µm is on no conductor, and is left out")),
                 qPrintable(marked.returnsSaid));
        QCOMPARE(rf::signalsOf(marked, l * 1e-6).nets.size(), 3);
        // A return is no line of its own; one signal is a line against the
        // returns, of its own C and L.
        const int ground = int(e.returns.indexOf(true));
        QVERIFY2(!rf::lineParameters(e, ground, l * 1e-6, f).ok(), "a return is no line");
        const QList<rf::Conductor> gsg = {strip(0, -25, l, 50), strip(0, 60, l, 300), strip(0, -360, l, 300)};
        const rf::Extraction cpw = rf::extract(meshOf(gsg, 4), gsg, open);
        QVERIFY2(cpw.ok() && cpw.signalNets().size() == 1, qPrintable(cpw.returnsSaid));
        const rf::LineParameters lp = rf::lineParameters(cpw, cpw.signalNets().first(), l * 1e-6, f);
        QVERIFY2(lp.ok() && lp.z0 > 30 && lp.z0 < 60 && lp.r > 0, qPrintable(lp.problems.join(" | ")));
        // (Of one signal, a ground asked after is not given the signal's line.)
        const rf::LineParameters asGround = rf::lineParameters(cpw, int(cpw.returns.indexOf(true)), l * 1e-6, f);
        QVERIFY2(!asGround.ok() && asGround.problems.join(' ').contains(QStringLiteral("is a return conductor")),
                 qPrintable(asGround.problems.join(" | ")));
        // Over a ground plane, the grounds a via joins to it are the returns,
        // and the signals' C the block of the Maxwell matrix that is theirs.
        rf::Stack plane = grounded(12.4, 150e-6);
        rf::Layer via;
        via.kind = rf::Layer::Via;
        via.name = QStringLiteral("V1");
        via.tag = QStringLiteral("v1");
        via.from = QStringLiteral("ground");
        via.to = QStringLiteral("M1");
        plane.layers << via;
        QList<rf::Conductor> fenced = c;
        fenced << strip(500, 200, 50, 50, QStringLiteral("V1")) << strip(500, -250, 50, 50, QStringLiteral("V1"));
        const rf::Mesh fencedMesh = meshOf(fenced, 4);
        const rf::Extraction gcpw = rf::extract(fencedMesh, fenced, plane);
        QVERIFY2(gcpw.ok() && gcpw.returns.count(true) == 2, qPrintable(gcpw.problems.join(" | ") + gcpw.returnsSaid));
        QVERIFY2(gcpw.returnsSaid.contains(QStringLiteral("joined to the ground plane by a via")), qPrintable(gcpw.returnsSaid));
        const rf::SignalLines over = rf::signalsOf(gcpw, l * 1e-6);
        QVERIFY2(over.ok(), qPrintable(over.problem));
        for (int a = 0; a < 2; ++a)
            for (int b = 0; b < 2; ++b) {
                const int i = over.nets.at(a), j = over.nets.at(b);
                QVERIFY(std::abs(over.c.at(a).at(b) - 0.5 * (gcpw.perMetre.maxwell.at(i).at(j) + gcpw.perMetre.maxwell.at(j).at(i)))
                        < 1e-12 * std::abs(over.c.at(0).at(0)));
            }
    }

    // A coplanar line - its signal 50 µm,
    // its gaps 6, its grounds 150 - on thin-film lithium niobate (Nelan et
    // al., Opt. Lett. 2022): 500 µm of Si, 4.7 µm of SiO2, 0.3 µm of LN at
    // εr 28, 0.5 µm of SiO2, nothing under it; a mesh of four
    // cells across and none longer than 25 µm. Its stack's Green's function
    // never finished (forty minutes and twelve gigabytes, then killed).
    //
    // Its capacitance per metre against two references of its own, of no
    // thickness as the sheet it is solved as: in vacuum, the conformal
    // mapping of a coplanar line with grounds of finite width - exact - and
    // on the stack, a spectral-domain solve of its cross-section (Galerkin,
    // Chebyshev functions with each edge's singularity on each strip; the
    // stack's reflection in closed form; 165.22 pF/m, εeff 4.0791 - the
    // same 40.5047 pF/m in vacuum as the conformal mapping to a part in a
    // million). The cells across a
    // gap of 6 µm between conductors of 50 and 150 µm were one of 3 µm on
    // one side and one of 9 on the other, and it came out 10 % under both;
    // graded down to a quarter of the gap it is a per cent from them.
    void aCoplanarLineOnThinFilmLithiumNiobate()
    {
        const auto layer = [](rf::Layer::Kind kind, const QString& name, double thickness, double er, double tand) {
            rf::Layer l;
            l.kind = kind;
            l.name = name;
            l.tag = name.toLower();
            l.thickness = thickness;
            l.epsr = er;
            l.tand = tand;
            return l;
        };
        rf::Stack s;
        rf::Layer open = layer(rf::Layer::Ground, QStringLiteral("GND"), 0, 1, 0);
        open.variant = QStringLiteral("open");
        rf::Layer au = layer(rf::Layer::Metal, QStringLiteral("Au"), 1e-6, 1, 0);
        au.sigma = 4.1e7;
        s.layers << open << layer(rf::Layer::Substrate, QStringLiteral("Si"), 500e-6, 11.7, 0.01)
                 << layer(rf::Layer::Dielectric, QStringLiteral("BOX"), 4.7e-6, 3.9, 0.001)
                 << layer(rf::Layer::Dielectric, QStringLiteral("LN"), 0.3e-6, 28, 0.004)
                 << layer(rf::Layer::Dielectric, QStringLiteral("SiO2"), 0.5e-6, 3.9, 0.001) << au;
        // (Under the sanitizers a quarter of its length: a uniform line's
        //  values are of its middle cross-section, whatever its length.)
        const double length = slowBuild() ? 250 : 1000;
        const QList<rf::Conductor> line{strip(0, -25, length, 50, QStringLiteral("Au")), strip(0, 31, length, 150, QStringLiteral("Au")),
                                        strip(0, -181, length, 150, QStringLiteral("Au"))};
        rf::MeshSettings how;
        how.cellsAcross = 4;
        how.maximum = 25e-6;
        how.gaps = true;   // (as the tab meshes a quasi-static study)
        const rf::Mesh mesh = rf::meshOf(line, how, rf::Stack(), 0);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        QVERIFY2(mesh.lines.join(' ').contains(QStringLiteral("face another conductor across a gap")), qPrintable(mesh.lines.join(" | ")));
        // What it is doing, as it goes: every step seen.
        std::atomic_int step{rf::ExtractControl::Starting}, done{0}, all{0}, images{0};
        rf::ExtractControl control;
        control.step = &step;
        control.done = &done;
        control.all = &all;
        control.images = &images;
        QSet<int> seen;
        QElapsedTimer t;
        t.start();
        rf::Extraction e;
        {
            std::atomic_bool over{false};
            QThread* worker = QThread::create([&] {
                e = rf::extract(mesh, line, s, 1e-6, {}, &control);
                over = true;
            });
            worker->start();
            while (!over.load()) {
                seen.insert(step.load());
                QThread::msleep(1);
            }
            worker->wait();
            delete worker;
        }
        const double seconds = t.elapsed() / 1000.0;
        QVERIFY2(e.ok(), qPrintable(e.problems.join(" | ")));
        QVERIFY2(e.perMetre.fromMiddle, qPrintable(e.perMetre.said));
        for (const int each : {int(rf::ExtractControl::Charge), int(rf::ExtractControl::CrossSection), int(rf::ExtractControl::Losses)})
            QVERIFY2(seen.contains(each), qPrintable(QStringLiteral("step %1 was not seen").arg(each)));
        QVERIFY2(images.load() > 0 && images.load() < 3000, qPrintable(QString::number(images.load())));
        int signal = 0;
        for (int i = 0; i < e.names.size(); ++i)
            if (!e.returns.value(i, false)) signal = i;
        const rf::LineParameters lp = rf::lineParameters(e, signal, length * 1e-6, 10e9);
        QVERIFY2(lp.problems.isEmpty(), qPrintable(lp.problems.join(" | ")));
        const double a = 25e-6, b = 31e-6, c = 181e-6;
        const double k = (a / b) * std::sqrt((1 - b * b / (c * c)) / (1 - a * a / (c * c)));
        const double conformal = 4 * rf::kEps0 * ellipticK(k) / ellipticK(std::sqrt(1 - k * k));
        const double spectral = 165.22e-12, spectralEps = 4.0791;
        qWarning("on thin-film lithium niobate, %lld cells in %.1f s: C %.2f pF/m (spectral %.2f), C0 %.3f (conformal %.3f), eps_eff "
                 "%.4f (%.4f), Z0 %.2f Ohm, G %.4g S/m",
                 (long long)mesh.cells.size(), seconds, lp.c * 1e12, spectral * 1e12, lp.c0 * 1e12, conformal * 1e12, lp.epsilonEff,
                 spectralEps, lp.z0, lp.g);
        QVERIFY2(std::abs(lp.c0 / conformal - 1) < 0.02, qPrintable(QStringLiteral("C0 %1 pF/m, the conformal mapping's %2").arg(lp.c0 * 1e12).arg(conformal * 1e12)));
        QVERIFY2(std::abs(lp.c / spectral - 1) < 0.02, qPrintable(QStringLiteral("C %1 pF/m, the spectral solve's 165.22").arg(lp.c * 1e12)));
        // (eps_eff +0.60 %, the images near a cell taken
        //  over it - +0.48 % before, taken at its centre;
        //  eight cells across read +0.76 %, and +0.66 % before,
        //  so that much is the sheets' and the mesh's, not the images'. Held
        //  to a band about its own +0.60 %, so that a drift is caught.)
        QVERIFY2(lp.epsilonEff / spectralEps - 1 > 0.003 && lp.epsilonEff / spectralEps - 1 < 0.009,
                 qPrintable(QStringLiteral("eps_eff %1, the spectral solve's 4.0791").arg(lp.epsilonEff)));
        // Its losses, each lossy layer solved again on the cross-section
        // alone: the whole line's is the cross-section's over its length,
        // and the whole is solved twice, with the stack and in vacuum.
        QVERIFY(lp.g > 0);
        QCOMPARE(e.solves, 2);
        for (int i = 0; i < e.names.size(); ++i)
            for (int j = 0; j < e.names.size(); ++j)
                QVERIFY2(std::abs(e.dielectricLoss.at(i).at(j) - e.perMetre.dielectricLoss.at(i).at(j) * length * 1e-6)
                             <= 1e-12 * std::abs(e.perMetre.dielectricLoss.at(i).at(j) * length * 1e-6),
                         "the whole line's loss is not its cross-section's over its length");
    }

    // A stop stops it, wherever it is: the tab's Stop let a quasi-static
    // solve go and it ran on regardless, held a core and gigabytes, and the
    // next solve ran beside it. Stopped while its Green's functions are
    // built - a stack that takes a while there, a mirror of forty films of
    // 0.1 and 0.2 µm, εr 28 and 3.9, on silicon - and as its matrix is
    // filled - a plain substrate, and a mesh fine enough that the filling
    // takes seconds: stopped in it, it ends at its next row, not when the
    // matrix is full.
    void anExtractionStopsWhenItIsStopped()
    {
        QList<QPair<double, double>> films{{11.7, 500e-6}};
        for (int i = 0; i < 20; ++i) films << QPair<double, double>{28, 0.1e-6} << QPair<double, double>{3.9, 0.2e-6};
        const QList<rf::Conductor> line{strip(0, -25, 1000, 50), strip(0, 31, 1000, 150), strip(0, -181, 1000, 150)};
        for (const int at : {int(rf::ExtractControl::Greens), int(rf::ExtractControl::Charge)}) {
            const bool greens = at == rf::ExtractControl::Greens;
            const rf::Stack s = greens ? layered(films) : grounded(9.8, 200e-6);
            rf::MeshSettings how;
            how.cellsAcross = greens ? 4 : 8;
            how.maximum = greens ? 25e-6 : 10e-6;
            const rf::Mesh mesh = rf::meshOf(line, how, rf::Stack(), 0);
            QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
            std::atomic_bool stop{false}, over{false};
            std::atomic_int step{rf::ExtractControl::Starting};
            rf::ExtractControl control;
            control.stop = &stop;
            control.step = &step;
            rf::Extraction e;
            QThread* worker = QThread::create([&] {
                e = rf::extract(mesh, line, s, 1e-6, {}, &control);
                over = true;
            });
            worker->start();
            QVERIFY2(QTest::qWaitFor([&] { return step.load() >= at || over.load(); }, 600000), "it never got there");
            QVERIFY2(!over.load() && step.load() == at, qPrintable(QStringLiteral("it was at step %1, not %2").arg(step.load()).arg(at)));
            QElapsedTimer t;
            t.start();
            stop = true;
            QVERIFY2(QTest::qWaitFor([&] { return over.load(); }, 60000), "a stopped extraction went on");
            worker->wait();
            delete worker;
            qWarning("stopped at step %d: it ended %lld ms later", at, (long long)t.elapsed());
            QVERIFY2(t.elapsed() < (slowBuild() ? 20000 : 500), qPrintable(QString::number(t.elapsed())));
            QVERIFY2(!e.ok() && e.problems.contains(QStringLiteral("Stopped.")), qPrintable(e.problems.join(" | ")));
        }
    }

    // Stopped as its dense matrix is filled - a third of the way, as the
    // test's own stop is set there -, the fill goes no further than the
    // columns its threads had in hand, and the extraction is stopped. (Its
    // fill now takes a tenth of a second on every core: a stop measured in
    // milliseconds could not tell one heeded from one not.)
    void aStopAsTheMatrixIsFilledEndsTheFillThere()
    {
        const QList<rf::Conductor> line{strip(0, -25, 1000, 50), strip(0, 31, 1000, 150), strip(0, -181, 1000, 150)};
        rf::MeshSettings how;
        how.cellsAcross = 8;
        how.maximum = 10e-6;
        const rf::Mesh mesh = rf::meshOf(line, how, rf::Stack(), 0);
        QVERIFY2(mesh.ok(), qPrintable(mesh.problems.join(" | ")));
        const int n = int(mesh.cells.size());
        for (const double share : {0.0, 1.0 / 3, 0.9}) {
            std::atomic_bool stop{false};
            std::atomic_int filled{0};
            rf::ExtractControl control;
            control.stop = &stop;
            control.fillStop = &stop;
            control.fillStoppedAt = int(share * n);
            control.filled = &filled;
            const rf::Extraction e = rf::extract(mesh, line, grounded(9.8, 200e-6), 1e-6, {}, &control);
            const int threads = std::max(1, QThread::idealThreadCount());
            QVERIFY2(!e.ok() && e.problems.contains(QStringLiteral("Stopped.")), qPrintable(e.problems.join(" | ")));
            QVERIFY2(filled.load() >= control.fillStoppedAt - threads && filled.load() <= control.fillStoppedAt + threads,
                     qPrintable(QStringLiteral("stopped at column %1 of %2: %3 filled").arg(control.fillStoppedAt).arg(n).arg(filled.load())));
        }
    }

    void whatItCannotSolveIsRefused()
    {
        // A conductor sent to a layer that is not a metal.
        const QList<rf::Conductor> onOxide{strip(0, 0, 20, 20, QStringLiteral("SUB"))};
        const rf::Extraction wrong = rf::extract(meshed(onOxide, 10), onOxide, grounded(4.1, 10e-6));
        QVERIFY(!wrong.ok());
        QVERIFY2(wrong.problems.first().contains(QStringLiteral("not a metal")), qPrintable(wrong.problems.join(" | ")));

        // A via down to the ground holds what it lands on at the ground's
        // potential: a return, said - once refused ("solve it full-wave") -
        // and no line of its own.
        rf::Stack drilled = grounded(4.1, 10e-6);
        rf::Layer hole;
        hole.kind = rf::Layer::Via;
        hole.name = QStringLiteral("V0");
        hole.from = QStringLiteral("ground");
        hole.to = QStringLiteral("M1");
        drilled.layers << hole;
        const QList<rf::Conductor> pad{strip(0, 0, 20, 20), strip(5, 5, 10, 10, QStringLiteral("V0"))};
        const rf::Extraction shorted = rf::extract(meshed(pad, 10), pad, drilled);
        QVERIFY2(shorted.ok(), qPrintable(shorted.problems.join(" | ")));
        QCOMPARE(shorted.returns, QList<bool>{true});
        QVERIFY2(says(shorted.lines, "joined to the ground plane by a via"), qPrintable(shorted.lines.join(" | ")));
        QVERIFY(!rf::lineParameters(shorted, 0, 20e-6).ok());

        // A layer the stack has not at all.
        const QList<rf::Conductor> nowhere{strip(0, 0, 20, 20, QStringLiteral("M9"))};
        const rf::Extraction none = rf::extract(meshed(nowhere, 10), nowhere, grounded(4.1, 10e-6));
        QVERIFY(!none.ok());
        QVERIFY2(none.problems.first().contains(QStringLiteral("no layer M9")), qPrintable(none.problems.join(" | ")));

        // A stack that reflects so strongly that its images never die
        // away is solved all the same - what the expansion prunes is put
        // back as one image carrying its charge - and what that cost is
        // said rather than passed over.
        const QList<rf::Conductor> onHard{strip(0, 0, 20, 20)};
        const rf::Extraction mirrored = rf::extract(meshed(onHard, 10), onHard, grounded(1000.0, 10e-6));
        QVERIFY2(mirrored.ok(), qPrintable(mirrored.problems.join(" | ")));
        QVERIFY2(says(mirrored.lines, "coarsened"), qPrintable(mirrored.lines.join(" | ")));

        // More cells than a dense matrix of this build may hold - said
        // before the stack's Green's functions are built for them, which
        // took an octagonal spiral of 88,000 cells five minutes before it
        // was refused.
        // (Past the compressed solve's own bound since the charge is held
        //  compressed past the dense one: a plate of some 50,000 cells.)
        const QList<rf::Conductor> big{strip(0, 0, 900, 900)};
        std::atomic_int step{-1};
        rf::ExtractControl watched;
        watched.step = &step;
        const rf::Extraction huge = rf::extract(meshed(big, 4, false), big, grounded(4.1, 10e-6), 1e-6, {}, &watched);
        QVERIFY(!huge.ok());
        QVERIFY2(huge.problems.first().contains(QStringLiteral("will solve the charge on, compressed")), qPrintable(huge.problems.join(" | ")));
        QCOMPARE(step.load(), int(rf::ExtractControl::Starting));
        // And the loop's inductance, after it, is said as itself, not as
        // "starting".
        QVERIFY2(rf::extractStepSaid(rf::ExtractControl::Loop, 0, 0, 0).contains(QStringLiteral("loop's inductance")),
                 qPrintable(rf::extractStepSaid(rf::ExtractControl::Loop, 0, 0, 0)));
    }
    // A line's values per metre, summed over copies of its middle out to 100
    // times the stack's height a cell's length apart, are summed one by one
    // only near: past 300 cells' sides, in groups by Simpson's rule.
    // One by one, a 10 nm square over 200 µm took 36 s
    // for its 36 cells, a nanometre's six minutes; three lines 0.2 µm wide a
    // third of their 9.9 s. The groups' values against every copy's: 4e-8
    // for the square, 5e-9 for the lines, and the same to the digit where
    // every copy is near. The square as a thin wire on the interface over a
    // ground - eps_eff (eps_r + 1)/2, a flat strip's radius a quarter of its
    // width: 2 pi eps0 eps_eff / ln(2h / r) - to 5 %.
    void aLinesValuesPerMetreAreQuickWhereItsCellsAreShort()
    {
        const rf::Stack stack = grounded(4, 200e-6);
        const rf::Conductor square = strip(0, 0, 0.01, 0.01);
        rf::MeshSettings how;
        how.maximum = 100e-6;
        how.cellsAcross = 3;
        const rf::Mesh mesh = rf::meshOf({square}, how, rf::Stack(), 0);
        QElapsedTimer clock;
        clock.start();
        const rf::Extraction e = rf::extract(mesh, {square}, stack);
        const qint64 ms = clock.elapsed();
        QVERIFY2(e.ok() && e.perMetre.fromMiddle, qPrintable(e.problems.join(" | ")));
        const double c = e.perMetre.maxwell.at(0).at(0);
        const double wire = 2 * M_PI * rf::kEps0 * 2.5 / std::log(2 * 200e-6 / 2.5e-9);
        qWarning("a 10 nm square over 200 µm: %.4f pF/m in %lld ms; a thin wire's %.4f pF/m", c * 1e12, ms, wire * 1e12);
        QVERIFY2(std::abs(c / wire - 1) < 0.05, qPrintable(QStringLiteral("%1 against %2").arg(c).arg(wire)));
        // (Every copy's, one by one: 11.91136455 pF/m.)
        QVERIFY2(std::abs(c / 11.91136455e-12 - 1) < 2e-7, qPrintable(QString::number(c * 1e12, 'g', 12)));
        if (!slowBuild()) QVERIFY2(ms < 2000, qPrintable(QStringLiteral("%1 ms").arg(ms)));
    }

    // A singular matrix is no answer: the same cells given twice - as two
    // overlapping shapes were meshed before the mesh refused them - gave a
    // capacitance of NaN said to be solved, a warning its only word.
    void aSingularMatrixIsNoAnswer()
    {
        const rf::Stack stack = grounded(4, 200e-6);
        const rf::Conductor s = strip(0, 0, 800, 40);
        rf::Mesh twice = meshed({s}, 40);
        QVERIFY(!twice.cells.isEmpty());
        twice.cells += twice.cells;
        const rf::Extraction e = rf::extract(twice, {s}, stack);
        QVERIFY2(!e.ok() && e.problems.join(' ').contains(QStringLiteral("came to nothing finite")), qPrintable(e.problems.join(" | ")));
    }

    // A stack whose images grow past what a number holds is refused, said
    // which layer reflects the most: twenty films of 0.1 and 0.2 µm, eps_r
    // 28 and 3.9, over silicon grew coefficients past a double's range,
    // paths of one length summed with alternating signs, and the potential
    // came out NaN - a capacitance of NaN said to be solved.
    // Ten such films, or forty of 6 and 3.9, solve.
    void aStackWhoseImagesGrowPastANumberIsRefused()
    {
        const auto films = [](int count, double high) {
            rf::Stack st = grounded(11.7, 500e-6);
            rf::Layer metal = st.layers.takeLast();
            for (int i = 0; i < count; ++i) {
                rf::Layer f;
                f.kind = rf::Layer::Dielectric;
                f.name = QStringLiteral("F%1").arg(i + 1);
                f.tag = QStringLiteral("f%1").arg(i + 1);
                f.thickness = i % 2 == 0 ? 0.1e-6 : 0.2e-6;
                f.epsr = i % 2 == 0 ? high : 3.9;
                st.layers << f;
            }
            st.layers << metal;
            return st;
        };
        const rf::Conductor s = strip(0, 0, 200, 20);
        const rf::Mesh mesh = meshed({s}, 20);
        for (const auto& [count, high] : QList<std::pair<int, double>>{{10, 28}, {40, 6}}) {
            const rf::Extraction e = rf::extract(mesh, {s}, films(count, high));
            QVERIFY2(e.ok() && std::isfinite(e.maxwell.at(0).at(0)), qPrintable(QStringLiteral("%1 of %2: ").arg(count).arg(high) + e.problems.join(" | ")));
        }
        const rf::Extraction grown = rf::extract(mesh, {s}, films(20, 28));
        QVERIFY2(!grown.ok() && grown.problems.join(' ').contains(QStringLiteral("grew past what a number holds"))
                     && grown.problems.join(' ').contains(QStringLiteral("F3")),
                 qPrintable(grown.problems.join(" | ")));
    }
};

QTEST_MAIN(TestRf25Static)
#include "test_rf25_static.moc"
