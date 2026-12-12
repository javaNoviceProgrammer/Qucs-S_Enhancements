/*
 * test_rf25_dielectric.cpp - a dielectric of an RF 2.5D stack that ends
 * (rf25/rf25_dielectric.h): the panel's
 * closed form against quadrature, a wall's potential against the Green's
 * function summed over it, and a plate's capacitance over a substrate that
 * ends - against the stack's own Green's function where it ends nowhere
 * near, and between what bounds it where it ends close.
 */
#include <QtTest>

#include "rf25/rf25_dielectric.h"
#include "rf25/rf25_fast.h"

#include <Eigen/Dense>

#include <atomic>
#include <cmath>
#include <random>

namespace rf = qucs_s::rf25;
using Point3 = std::array<double, 3>;

namespace {

/// The integral of 1/R over a parallelogram (\a c its corners, the fourth
/// opposite the second) by the midpoint rule on \a n by \a n.
double quadrature(const QList<Point3>& c, const Point3& at, int n = 400)
{
    const Point3 a = c[0], u{c[1][0] - a[0], c[1][1] - a[1], c[1][2] - a[2]}, v{c[3][0] - a[0], c[3][1] - a[1], c[3][2] - a[2]};
    const Point3 cr{u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    const double area = std::sqrt(cr[0] * cr[0] + cr[1] * cr[1] + cr[2] * cr[2]);
    double sum = 0;
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) {
            const double x = (i + 0.5) / n, y = (j + 0.5) / n;
            const double dx = a[0] + x * u[0] + y * v[0] - at[0], dy = a[1] + x * u[1] + y * v[1] - at[1],
                         dz = a[2] + x * u[2] + y * v[2] - at[2];
            sum += 1 / std::sqrt(dx * dx + dy * dy + dz * dz);
        }
    return sum * area / (double(n) * n);
}

/// A substrate of \a epsr, 100 µm on a ground plane; \a oxide (µm), an
/// oxide of 4 over it, the metal on that.
rf::Layers substrate(double epsr, double oxide = 0)
{
    rf::Layers l;
    l.groundBelow = true;
    rf::Layers::Slab s;
    s.z0 = 0;
    s.z1 = 100e-6;
    s.epsr = epsr;
    s.name = QStringLiteral("SUB");
    l.slabs << s;
    if (oxide > 0) {
        rf::Layers::Slab o;
        o.z0 = 100e-6;
        o.z1 = 100e-6 + oxide * 1e-6;
        o.epsr = 4;
        o.name = QStringLiteral("OX");
        l.slabs << o;
    }
    return l;
}

/// A square plate of \a w µm at \a z, in cells of \a cell µm.
QList<rf::ChargedCell> plate(double w, double z, double cell = 12.5)
{
    QList<rf::ChargedCell> cells;
    const int n = int(std::lround(w / cell));
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) {
            rf::ChargedCell c;
            c.rect = QRectF(i * cell * 1e-6, j * cell * 1e-6, cell * 1e-6, cell * 1e-6);
            c.z = z;
            cells << c;
        }
    return cells;
}

/// The potential coefficients of \a cells on \a layers, as the
/// quasi-static solve has them: the strongest images in closed form, the
/// rest at the cell.
Eigen::MatrixXd coefficients(const rf::Layers& layers, const QList<rf::ChargedCell>& cells)
{
    const int n = int(cells.size());
    Eigen::MatrixXd p(n, n);
    const rf::Green g(layers, cells.first().z);
    const QList<rf::Green::Image> terms = g.strongestTerms(12);
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) {
            const QRectF r = cells.at(j).rect;
            const QPointF at = cells.at(i).rect.center();
            const QList<Point3> c{{r.left(), r.top(), 0}, {r.right(), r.top(), 0}, {r.right(), r.bottom(), 0}, {r.left(), r.bottom(), 0}};
            double sum = 0;
            for (const rf::Green::Image& t : terms) sum += t.a * rf::polygonIntegral(c, {at.x(), at.y(), t.z});
            const double far = std::hypot(at.x() - r.center().x(), at.y() - r.center().y());
            p(i, j) = sum / (4 * M_PI * g.epsilon() * r.width() * r.height()) + g.beyondStrongest(std::max(far, 1e-12), int(terms.size()));
        }
    return p;
}

double capacitance(const Eigen::MatrixXd& p)
{
    const Eigen::VectorXd one = Eigen::VectorXd::Ones(p.rows());
    return one.dot(p.partialPivLu().solve(one));
}

/// The plate's capacitance with the substrate there only inside \a shapes
/// (µm), \a beyond beyond them; and what the correction said.
double ended(const rf::Layers& layers, const QList<rf::ChargedCell>& cells, const QList<QPolygonF>& shapes, double beyond,
             QStringList* said = nullptr)
{
    rf::Extent e;
    e.layer = QStringLiteral("SUB");
    e.shapes = shapes;
    e.beyond = beyond;
    QRectF around;
    for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
    const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
    const rf::DielectricCorrection d = rf::dielectricCorrection(plan, cells);
    if (said != nullptr) *said = plan.lines + d.lines + d.problems;
    if (!plan.ok() || !d.ok()) return 0;
    Eigen::MatrixXd p = coefficients(plan.background, cells);
    if (d.delta.size() > 0) p += d.delta;
    return capacitance(p);
}

QPolygonF square(double from, double to)
{
    return QPolygonF(QRectF(QPointF(from, from), QPointF(to, to)));
}

/// Whether this build is a sanitized one (QUCS_TEST_SLOW: its path in any).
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

} // namespace

/// How many random plans randomPlansAreGradedAsEveryEdgeWouldGradeThem()
/// grades both ways.
constexpr int kRandomPlans = 60;
/// aDielectricsEdgeUnderAPlateIsGradedAsTheMetalIsNear()'s panels.
constexpr int kPanelsUnderAPlate = 2256;

class TestRf25Dielectric : public QObject
{
    Q_OBJECT

private slots:
    // A plane polygon's integral of 1/R, Wilton's closed form, against the
    // midpoint rule: off it, on it, beside it, and a wall standing up.
    void aPolygonsIntegralIsItsClosedForm()
    {
        const QList<Point3> square{{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
        for (const Point3& at : QList<Point3>{{0.3, 0.4, 0.2}, {1.5, 0.2, 0.1}, {2, 3, 0.5}, {0.3, 0.4, 0.05}}) {
            const double closed = rf::polygonIntegral(square, at), sum = quadrature(square, at);
            QVERIFY2(std::abs(closed / sum - 1) < 2e-5, qPrintable(QStringLiteral("%1 against %2").arg(closed).arg(sum)));
        }
        // (On the polygon itself the midpoint rule converges slowly; its
        // own square's at its middle is 4 asinh(1) a.)
        QVERIFY(std::abs(rf::polygonIntegral(square, {0.5, 0.5, 0}) - 4 * std::asinh(1.0)) < 1e-12);
        const QList<Point3> wall{{0, 0, 0}, {1, 0.5, 0}, {1, 0.5, 0.7}, {0, 0, 0.7}};
        for (const Point3& at : QList<Point3>{{0.3, 0.6, 0.2}, {1.5, 0.2, 0.1}}) {
            const double closed = rf::polygonIntegral(wall, at), sum = quadrature(wall, at);
            QVERIFY2(std::abs(closed / sum - 1) < 2e-5, qPrintable(QStringLiteral("%1 against %2").arg(closed).arg(sum)));
        }
    }

    // A wall's potential near it - its direct path and its strong images
    // each whole, as vertical rectangles - against the Green's function
    // summed over it at sixty heights and sixty places along it: inside the
    // slab, at its interface (where the direct path and a reflection are one
    // term), beyond its height, and straight below it; in a slab of 4 under
    // air on a ground.
    void aWallsPotentialIsItsGreensFunctionSummedOverIt()
    {
        const rf::Layers layers = substrate(4);
        const QPointF a(0, 0), b(12.5e-6, 0);
        const double z0 = 85e-6, z1 = 100e-6;
        // (And straight below its middle, far: a Green's function across two
        // heights at no distance - Green::potential() is nought there.)
        for (const Point3& at : QList<Point3>{{6e-6, -3e-6, 92e-6}, {6e-6, -1e-6, 99e-6}, {6e-6, -8e-6, 100e-6}, {30e-6, -5e-6, 60e-6},
                                              {6e-6, -0.5e-6, 100e-6}, {6.25e-6, 0, 15e-6}}) {
            const double mine = rf::wallPotentialForTests(layers, 0, a, b, z0, z1, at);
            double sum = 0;
            for (int i = 0; i < 60; ++i) {
                const double zq = z0 + (i + 0.5) * (z1 - z0) / 60;
                const rf::Green g(layers, std::min(at[2], zq), std::max(at[2], zq));
                for (int j = 0; j < 60; ++j)
                    sum += g.potential(std::max(std::hypot(at[0] - (j + 0.5) * 12.5e-6 / 60, at[1]), 1e-12));
            }
            sum /= 3600;
            // (The last far: its charge at its middle, to some tenths of a per
            // cent - unguarded, nought.)
            const double within = at[2] < 50e-6 ? 1e-2 : 2e-4;
            QVERIFY2(std::abs(mine / sum - 1) < within,
                     qPrintable(QStringLiteral("at %1, %2, %3 µm: %4 against %5").arg(at[0] * 1e6).arg(at[1] * 1e6).arg(at[2] * 1e6).arg(mine).arg(sum)));
        }
    }

    // The normal field's Green's functions - each image signed by how its
    // path moves with the point's height - against the slope of the spectral
    // integral, which rests on no expansion, across a step of nanometres -
    // to 2e-4, and its table to 1e-5: a thin film of 28 between an oxide and air (a charge
    // on its faces, on either side), and a point under an oxide's interface
    // of a charge above it.
    void aNormalFieldIsItsPotentialsSlope()
    {
        rf::Layers t;
        const double zs[] = {0, 500e-6, 504.7e-6, 505.3e-6};
        const double er[] = {11.7, 3.9, 28};
        for (int i = 0; i < 3; ++i) {
            rf::Layers::Slab s;
            s.z0 = zs[i];
            s.z1 = zs[i + 1];
            s.epsr = er[i];
            s.name = QString::number(i);
            t.slabs << s;
        }
        const rf::Layers ox = substrate(9.8, 10);
        struct Case {
            const rf::Layers* layers;
            double zf, zs;
        };
        for (const Case& c : {Case{&t, 505.3e-6, 504.7e-6}, Case{&t, 504.7e-6, 505.3e-6}, Case{&t, 502e-6, 505.3e-6},
                              Case{&ox, 100e-6, 110e-6}, Case{&ox, 60e-6, 110e-6}, Case{&ox, 100e-6, 50e-6}}) {
            for (const double rho : {2e-6, 20e-6, 300e-6}) {
                const double d = std::min(1e-3 * std::hypot(rho, c.zf - c.zs), 2e-9);
                const auto potential = [&](double z) {
                    const rf::Green g(*c.layers, std::min(z, c.zs), std::max(z, c.zs));
                    return g.freeSpace(rho) + g.reflectedByIntegral(rho);
                };
                // (Both 2d below the face, where the slope is taken: under a
                // film's face that reflects 93 %, the field a few nanometres
                // down is some per cent from its value at the face.)
                const rf::Green f(*c.layers, c.zf - 2 * d, c.zs, -1);
                const double slope = -(potential(c.zf - d) - potential(c.zf - 3 * d)) / (2 * d);
                const double mine = f.normalFieldExact(rho);
                QVERIFY2(std::abs(mine / slope - 1) < 2e-4 && std::abs(f.normalField(rho) / mine - 1) < 1e-5,
                         qPrintable(QStringLiteral("%1 µm of a charge at %2, %3 µm off: %4 against %5, its table %6")
                                        .arg(c.zf * 1e6).arg(c.zs * 1e6).arg(rho * 1e6).arg(mine).arg(slope).arg(f.normalField(rho))));
            }
        }
        // Its table, against its images summed, over seven decades of
        // distance from a nanometre: within 1e-6 of the largest it is near
        // there, under the oxide's interface of a charge above it.
        {
            const rf::Green f(ox, 100e-6, 110e-6, -1);
            for (int k = 0; k <= 400; ++k) {
                const auto at = [](int j) { return 1e-9 * std::pow(1e7, j / 400.0); };
                double near = 0;
                for (int j = std::max(0, k - 3); j <= std::min(400, k + 3); ++j) near = std::max(near, std::abs(f.normalFieldExact(at(j))));
                QVERIFY2(std::abs(f.normalField(at(k)) - f.normalFieldExact(at(k))) < 1e-6 * near,
                         qPrintable(QStringLiteral("%1 µm: %2 against %3").arg(at(k) * 1e6).arg(f.normalField(at(k))).arg(f.normalFieldExact(at(k)))));
            }
        }
        // On the charge's own plane: the charge itself on the side asked for,
        // half the sheet's jump either way.
        const rf::Green below(ox, 100e-6, 100e-6, -1), above(ox, 100e-6, 100e-6, 1);
        QVERIFY(std::abs(below.strongestTerms(1).first().a) > 0 && std::abs(above.strongestTerms(1).first().a) > 0);
    }

    // The mean normal field between two parallel rectangles, in closed form,
    // against the midpoint rule over both: apart, overlapping, one inside the
    // other, side by side; in one plane, 2 pi their overlap. And a polygon's
    // solid angle against its own sum.
    void aRectanglePairsFieldIsItsClosedForm()
    {
        const auto quadrature4 = [](const QRectF& a, const QRectF& b, double w) {
            const int n = 40;
            double sum = 0;
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                    for (int k = 0; k < n; ++k)
                        for (int l = 0; l < n; ++l) {
                            const double dx = b.left() + (k + 0.5) * b.width() / n - a.left() - (i + 0.5) * a.width() / n;
                            const double dy = b.top() + (l + 0.5) * b.height() / n - a.top() - (j + 0.5) * a.height() / n;
                            const double r2 = dx * dx + dy * dy + w * w;
                            sum += w / (r2 * std::sqrt(r2));
                        }
            return sum * a.width() * a.height() * b.width() * b.height() / (double(n) * n * n * n);
        };
        struct Case {
            QRectF a, b;
            double w;
        };
        for (const Case& c : {Case{QRectF(0, 0, 1, 1), QRectF(0, 0, 1, 1), 0.5}, Case{QRectF(0, 0, 1, 2), QRectF(1.5, -1, 1, 1.3), 0.3},
                              Case{QRectF(0, 0, 1, 1), QRectF(0.2, 0.1, 0.5, 0.3), 1.0}, Case{QRectF(0, 0, 2, 1), QRectF(3, 0, 1, 1), 0.2}}) {
            const double closed = rf::rectanglePairField(c.a, c.b, c.w), sum = quadrature4(c.a, c.b, c.w);
            QVERIFY2(std::abs(closed / sum - 1) < 2e-3, qPrintable(QStringLiteral("%1 against %2").arg(closed).arg(sum)));
        }
        QVERIFY(std::abs(rf::rectanglePairField(QRectF(0, 0, 1, 1), QRectF(0.5, 0, 1, 1), 0) - 2 * M_PI * 0.5) < 1e-12);
        QVERIFY(std::abs(rf::rectanglePairField(QRectF(0, 0, 1, 1), QRectF(2, 0, 1, 1), 0)) < 1e-12);
        const QList<Point3> triangle{{0, 0, 0}, {1, 0, 0}, {0.3, 0.8, 0}};
        for (const Point3& at : QList<Point3>{{0.3, 0.3, 0.2}, {1.5, 0.2, 0.4}, {0.3, 0.3, 0}, {2, 2, 0}}) {
            double sum = 0;
            const int n = 600;
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    const double u = (i + 0.5) / n, v = (j + 0.5) / n;
                    if (u + v > 1) continue;
                    const double x = u * 1 + v * 0.3, y = v * 0.8;
                    const double r2 = (x - at[0]) * (x - at[0]) + (y - at[1]) * (y - at[1]) + at[2] * at[2];
                    sum += at[2] / (r2 * std::sqrt(r2));
                }
            sum *= 0.8 / (double(n) * n);
            const double closed = rf::solidAngle(triangle, at);
            const double want = at[2] > 0 ? sum : (at[0] < 1 ? 2 * M_PI : 0.0);
            QVERIFY2(std::abs(closed - want) < 2e-3 * std::max(want, 1.0), qPrintable(QStringLiteral("%1 against %2").arg(closed).arg(want)));
        }
    }

    // A plate of 20 µm on a film of 0.6 µm of 28 - over 4.7 µm of oxide and
    // 500 µm of silicon, and alone in air: the film there only inside a
    // square far wider than the box is its region whole, the stack's own
    // answer within 3 %. Its bound charge under the plate is all but 1/28 of
    // the plate's; what is left is what the fields between its two faces'
    // panels make of it. (Read as a difference of potentials at three
    // heights, the film under a coplanar line read more capacitance than the
    // film everywhere; averaged over four points rather than exactly, 8 %
    // high.)
    void aThinFilmIsItsStacksOwn()
    {
        // (Under the sanitizers not at all: the film on the oxide and the
        // silicon was 558 s sanitized here, and the film in air alone, all
        // that was left there from 14 November, still past QtTest's 900 s on
        // CI's sanitized Linux job - a region 0.6 µm thick panelled on both
        // its faces. A region's solve is still the other functions' there, a
        // stack of several slabs anOxideOverTheSubstratesFace's.)
        if (slowBuild()) QSKIP("a film's region 0.6 um thick: past QtTest's limit under the sanitizers on CI");
        for (const bool onOxide : {true, false}) {
            rf::Layers t;
            const QList<double> zs = onOxide ? QList<double>{0, 500e-6, 504.7e-6, 505.3e-6} : QList<double>{0, 10e-6, 10.6e-6};
            const QList<double> er = onOxide ? QList<double>{11.7, 3.9, 28} : QList<double>{1, 28};
            for (int i = 0; i + 1 < zs.size(); ++i) {
                rf::Layers::Slab s;
                s.z0 = zs.at(i);
                s.z1 = zs.at(i + 1);
                s.epsr = er.at(i);
                s.name = i + 2 == zs.size() ? QStringLiteral("SUB") : QString::number(i);
                t.slabs << s;
            }
            QList<rf::ChargedCell> cells;
            for (int i = 0; i < 8; ++i)
                for (int j = 0; j < 8; ++j) {
                    rf::ChargedCell c;
                    c.rect = QRectF(i * 2.5e-6, j * 2.5e-6, 2.5e-6, 2.5e-6);
                    c.z = zs.last();
                    cells << c;
                }
            const double whole = capacitance(coefficients(t, cells));
            rf::Layers air = t;
            air.slabs.last().epsr = 1;
            const double bare = capacitance(coefficients(air, cells));
            QStringList said;
            const double everywhere = ended(t, cells, {square(-1e6, 1e6)}, 1, &said);
            QVERIFY2(std::abs(everywhere / whole - 1) < 0.03 && everywhere > bare,
                     qPrintable(QStringLiteral("%1: %2 against %3 fF, air %4 | %5").arg(onOxide ? "on oxide" : "in air").arg(everywhere * 1e15)
                                    .arg(whole * 1e15).arg(bare * 1e15).arg(said.join(" | "))));
        }
    }

    // A plate on a mesa flush with it on one side and 60 µm wider on the
    // others, its panels too many for the most allowed: how fast they grow
    // away from the plate coarsened, not those next to it - the flush wall's
    // strips - within 1 % of the answer with room for all, and said; with
    // room for fewer than the plate's own cells, refused; flush all round,
    // with nothing it may coarsen, refused.
    void panelsNextToTheConductorsAreNotCoarsened()
    {
        const rf::Layers layers = substrate(9.8);
        const QList<rf::ChargedCell> cells = plate(100, 100e-6);
        QRectF around;
        for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(QPointF(-60, -60), QPointF(100, 160)))};
        e.beyond = 1;
        const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
        const auto solved = [&](int most, rf::DielectricCorrection* d) {
            *d = rf::dielectricCorrection(plan, cells, false, nullptr, most);
            if (!d->ok()) return 0.0;
            return capacitance(coefficients(plan.background, cells) + d->delta);
        };
        rf::DielectricCorrection all, fewer, none;
        const double full = solved(0, &all);
        QVERIFY2(full > 0 && !all.lines.join(' ').contains(QStringLiteral("grow by")), qPrintable(all.lines.join(" | ") + all.problems.join(" | ")));
        const double coarse = solved(int(0.8 * all.panels), &fewer);
        QVERIFY2(coarse > 0 && std::abs(coarse / full - 1) < 0.01 && fewer.panels < all.panels && fewer.lines.join(' ').contains(QStringLiteral("grow by")),
                 qPrintable(QStringLiteral("%1 against %2 fF in %3 and %4 panels | %5").arg(coarse * 1e15).arg(full * 1e15).arg(fewer.panels).arg(all.panels)
                                .arg(fewer.lines.join(" | ") + fewer.problems.join(" | "))));
        solved(int(cells.size()) / 2, &none);
        QVERIFY2(!none.ok() && none.problems.join(' ').contains(QStringLiteral("panels under a metal on the layer's face are its cells")),
                 qPrintable(none.problems.join(" | ")));
        // Flush all round, every panel next to the plate: with room for four
        // fifths of them, refused - coarsened, the strips along its edges grew
        // from 20 µm to 45 and its capacitance 5 %.
        e.shapes = {square(0, 100)};
        const rf::DielectricPlan flush = rf::dielectricPlan(layers, {e}, around);
        const rf::DielectricCorrection whole = rf::dielectricCorrection(flush, cells);
        QVERIFY2(whole.ok(), qPrintable(whole.problems.join(" | ")));
        // Its Green's functions counted as they are built, on every thread,
        // up to all of them, and then its panels' system said
        // (thousands of them built one after another with nothing said,
        // the tab at the stack's "20 of 20" through twenty minutes). The
        // answer is the one without the count to the last digit.
        // (Told by whichever thread built one: from the caller's alone, the
        //  count stood at nought where the helpers took every one, and this
        //  failed under ctest -j4 - the review of 6a962a9a. The work dealt in
        //  turn, the helpers surely build some, and say so.)
        {
            QList<QPair<int, int>> told;
            bool elsewhere = false;
            QThread* mine = QThread::currentThread();
            rf::setSharesDealt(true);
            const rf::DielectricCorrection counted = rf::dielectricCorrection(flush, cells, false, nullptr, 0, [&](int done, int all) {
                told << qMakePair(done, all);
                elsewhere = elsewhere || QThread::currentThread() != mine;
            });
            rf::setSharesDealt(false);
            QVERIFY(counted.ok() && counted.delta == whole.delta);
            QVERIFY2(told.size() >= 3, qPrintable(QString::number(told.size())));
            if (QThread::idealThreadCount() > 1) QVERIFY2(elsewhere, "told only from the caller's thread");
            const int all = told.first().second;
            QVERIFY(all > 1);
            QCOMPARE(told.at(told.size() - 2), qMakePair(all, all));
            QCOMPARE(told.last(), qMakePair(-1, all));
            for (int i = 0; i + 2 < told.size(); ++i) QVERIFY(told.at(i).first >= 1 && told.at(i).first <= all);
        }
        const rf::DielectricCorrection squeezed = rf::dielectricCorrection(flush, cells, false, nullptr, int(0.8 * whole.panels));
        QVERIFY2(!squeezed.ok() && squeezed.problems.join(' ').contains(QStringLiteral("coarsened as far as it goes")),
                 qPrintable(squeezed.lines.join(" | ") + squeezed.problems.join(" | ")));
    }

    // A plate of 100 µm on 100 µm of 9.8 over a ground: the substrate there
    // only inside a square far wider than the box round the plate is its
    // region whole - the stack's Green's function's answer to 0.5 %. A
    // mesa round it, ever narrower: its capacitance ever less, between the
    // air's and the whole substrate's. Beyond it 4 rather than air: more,
    // still within them. An edge on one side: between.
    void aSubstrateThatEndsIsSolvedByItsRegion()
    {
        const rf::Layers layers = substrate(9.8);
        const QList<rf::ChargedCell> cells = plate(100, 100e-6);
        const double whole = capacitance(coefficients(layers, cells));
        rf::Layers air = layers;
        air.slabs[0].epsr = 1;
        const double bare = capacitance(coefficients(air, cells));
        QStringList said;
        const double everywhere = ended(layers, cells, {square(-1e6, 1e6)}, 1, &said);
        QVERIFY2(std::abs(everywhere / whole - 1) < 5e-3, qPrintable(QStringLiteral("%1 against %2 fF | %3").arg(everywhere * 1e15).arg(whole * 1e15).arg(said.join(" | "))));
        QVERIFY2(said.join(' ').contains(QStringLiteral("SUB ends: eps_r 9.8 inside its shapes, 1 beyond them")), qPrintable(said.join(" | ")));
        double last = everywhere * 1.01;
        for (const double margin : {200.0, 60.0, 20.0, 5.0, 0.0}) {
            const double c = ended(layers, cells, {square(-margin, 100 + margin)}, 1, &said);
            QVERIFY2(c < last && c > bare && c < whole * 1.005,
                     qPrintable(QStringLiteral("a mesa %1 µm round it: %2 fF (the last %3, air %4, whole %5) | %6")
                                    .arg(margin).arg(c * 1e15).arg(last * 1e15).arg(bare * 1e15).arg(whole * 1e15).arg(said.join(" | "))));
            last = c;
        }
        const double flushAir = last;
        const double flushFour = ended(layers, cells, {square(0, 100)}, 4, &said);
        QVERIFY2(flushFour > flushAir && flushFour < whole, qPrintable(QStringLiteral("%1 fF beyond 4, %2 beyond air").arg(flushFour * 1e15).arg(flushAir * 1e15)));
        const double edge = ended(layers, cells, {QPolygonF(QRectF(-1e6, -1e6, 1e6 + 130, 2e6))}, 1, &said);
        QVERIFY2(edge < everywhere && edge > flushAir, qPrintable(QStringLiteral("an edge 30 µm off: %1 fF").arg(edge * 1e15)));
    }

    // A substrate cut aslant across the plate's cells: the panels under a
    // metal where a slanted side crosses it are triangles and pentagons, not
    // rectangles, and their fields are averaged over points of them - two of
    // a right triangle's four were on its long side, where its own field is
    // half what it is inside it, and the plate read -28 fF. Cut to a square
    // turned 45 degrees round it, half a diagonal d across, it is between the
    // squares inside and round that, and falls as d does; turned less, it is
    // the square's within a little. (Where it crosses the plate, its value
    // too: each sample weighed by the area of the panel it stands for - each
    // alike moved it 0.3 %, within the bounds.)
    void aSubstrateCutAslantIsBetweenTheSquaresInAndRoundIt()
    {
        const rf::Layers layers = substrate(9.8);
        const QList<rf::ChargedCell> cells = plate(100, 100e-6);
        rf::Layers air = layers;
        air.slabs[0].epsr = 1;
        const double bare = capacitance(coefficients(air, cells));
        const auto turned = [](double half, double degrees) {
            const double a = degrees * M_PI / 180, c = std::cos(a), s = std::sin(a);
            QPolygonF q;
            for (const QPointF v : {QPointF(-half, -half), QPointF(half, -half), QPointF(half, half), QPointF(-half, half)})
                q << QPointF(50 + c * v.x() - s * v.y(), 50 + s * v.x() + c * v.y());
            return q;
        };
        QStringList said;
        double last = 0;
        for (const double d : {120.0, 100.0, 95.0, 90.0, 75.0, 60.0}) {
            const double diamond = ended(layers, cells, {turned(d / std::sqrt(2.0), 45)}, 1, &said);
            const double inside = ended(layers, cells, {square(50 - d / 2, 50 + d / 2)}, 1, &said);
            const double round = ended(layers, cells, {square(50 - d, 50 + d)}, 1, &said);
            QVERIFY2(diamond > inside && diamond < round && diamond > bare && (last == 0 || diamond < last),
                     qPrintable(QStringLiteral("d %1 µm: %2 fF, the squares in and round it %3 and %4, the last %5 | %6")
                                    .arg(d).arg(diamond * 1e15).arg(inside * 1e15).arg(round * 1e15).arg(last * 1e15).arg(said.join(" | "))));
            last = diamond;
            const QMap<double, double> was{{100.0, 19.498e-15}, {95.0, 18.580e-15}, {60.0, 10.999e-15}};
            QVERIFY2(!was.contains(d) || std::abs(diamond / was.value(d) - 1) < 1e-3,
                     qPrintable(QStringLiteral("d %1 µm: %2 fF, not %3").arg(d).arg(diamond * 1e15, 0, 'f', 4).arg(was.value(d) * 1e15)));
        }
        const double straight = ended(layers, cells, {turned(80, 0)}, 1, &said);
        for (const double degrees : {1.0, 15.0, 30.0, 45.0}) {
            const double c = ended(layers, cells, {turned(80, degrees)}, 1, &said);
            QVERIFY2(std::abs(c / straight - 1) < 0.015,
                     qPrintable(QStringLiteral("turned %1 degrees: %2 fF, straight %3").arg(degrees).arg(c * 1e15).arg(straight * 1e15)));
        }
    }

    // Under a metal lid, the layer
    // that ends being the top one, the lid on it: its top is the lid's, with
    // no face of its own, as a bottom on the ground is the ground's. A plate
    // 50 µm under the lid, 50 µm over the ground, in 9.8: the layer over it
    // ending beyond everything is the stack as it is; cut to a mesa, between
    // that and air over the plate.
    void aLayerThatEndsUnderALid()
    {
        rf::Layers layers;
        layers.groundBelow = layers.groundAbove = true;
        rf::Layers::Slab low, top;
        low.z1 = top.z0 = 50e-6;
        top.z1 = 100e-6;
        low.epsr = top.epsr = 9.8;
        low.name = QStringLiteral("LOW");
        top.name = QStringLiteral("SUB");
        layers.slabs << low << top;
        // (Under the sanitizers the mesa alone, in cells of 25 µm: at 12.5
        // each of the three region solves under the lid is some 215
        // processor-seconds here, and the function went past QtTest's 900 s
        // on CI's runner. A layer ending on the ground, as the mirror's does,
        // is aSubstrateThatEndsIsSolvedByItsRegion's there.)
        const bool slow = slowBuild();
        const QList<rf::ChargedCell> cells = plate(100, 50e-6, slow ? 25 : 12.5);
        const double whole = capacitance(coefficients(layers, cells));
        rf::Layers air = layers;
        air.slabs[1].epsr = 1;
        const double bare = capacitance(coefficients(air, cells));
        QStringList said;
        if (!slow) {
            const double everywhere = ended(layers, cells, {square(-1e6, 1e6)}, 1, &said);
            QVERIFY2(std::abs(everywhere / whole - 1) < 5e-3,
                     qPrintable(QStringLiteral("%1 against %2 fF | %3").arg(everywhere * 1e15).arg(whole * 1e15).arg(said.join(" | "))));
        }
        const double mesa = ended(layers, cells, {square(-20, 120)}, 1, &said);
        QVERIFY2(mesa > bare && mesa < whole * 1.005,
                 qPrintable(QStringLiteral("a mesa: %1 fF (air %2, whole %3) | %4").arg(mesa * 1e15).arg(bare * 1e15).arg(whole * 1e15).arg(said.join(" | "))));
        if (slow) return;
        // And the lid is the ground's mirror: the plate midway, the layer
        // under it ending to the same mesa is the layer over it ending.
        rf::Layers mirrored = layers;
        mirrored.slabs[0].name = QStringLiteral("SUB");
        mirrored.slabs[1].name = QStringLiteral("TOP");
        const double below = ended(mirrored, cells, {square(-20, 120)}, 1, &said);
        QVERIFY2(std::abs(below / mesa - 1) < 1e-3,
                 qPrintable(QStringLiteral("ending under the plate %1 fF, over it %2 | %3").arg(below * 1e15).arg(mesa * 1e15).arg(said.join(" | "))));
    }

    // A plate of 300 µm on a mesa cut flush with it: at least the parallel
    // plate's eps A/h (Thomson's principle: the field straight down under
    // it alone), and its fringing no less than the plate in air has beyond
    // its own parallel plate's, a few per cent either way - the bound the
    // other way round to the region, tried and dropped, missed by half.
    void aPlateOnAMesaFlushWithItFringesAsInAir()
    {
        const rf::Layers layers = substrate(9.8);
        const QList<rf::ChargedCell> cells = plate(300, 100e-6);
        rf::Layers air = layers;
        air.slabs[0].epsr = 1;
        const double bare = capacitance(coefficients(air, cells));
        const double plateOnly = rf::kEps0 * 300e-6 * 300e-6 / 100e-6;
        QStringList said;
        const double flush = ended(layers, cells, {square(0, 300)}, 1, &said);
        const double parallel = 9.8 * plateOnly, fringe = bare - plateOnly;
        QVERIFY2(flush > parallel + 0.9 * fringe && flush < parallel + 1.5 * fringe,
                 qPrintable(QStringLiteral("%1 fF: the parallel plate %2, its fringe in air %3 | %4").arg(flush * 1e15).arg(parallel * 1e15).arg(fringe * 1e15).arg(said.join(" | "))));
    }

    // An oxide between the plate and the substrate's face: its region's face
    // an interface of two dielectrics and the metal not on it. Ending
    // nowhere near, within 2 % of the stack's own; a mesa ever narrower,
    // ever less.
    void anOxideOverTheSubstratesFace()
    {
        // (Under the sanitizers the thin oxide alone: the two are some 330
        // processor-seconds here, past QtTest's 900 s on CI's runner by the
        // rate of the functions before them there.)
        for (const double oxide : slowBuild() ? QList<double>{1.0} : QList<double>{1.0, 10.0}) {
            const rf::Layers layers = substrate(9.8, oxide);
            const QList<rf::ChargedCell> cells = plate(100, 100e-6 + oxide * 1e-6);
            const double whole = capacitance(coefficients(layers, cells));
            QStringList said;
            const double everywhere = ended(layers, cells, {square(-1e6, 1e6)}, 1, &said);
            // (Within 2 %: the stack's own answer moves 2 % from these cells
            // of 12.5 µm to 6.25, and the two meet as they are refined - 1.8,
            // 1.1 and 0.7 % apart at 12.5, 6.25 and 3.125 under 1 µm.)
            QVERIFY2(std::abs(everywhere / whole - 1) < 0.02,
                     qPrintable(QStringLiteral("under %1 µm of oxide: %2 against %3 fF | %4").arg(oxide).arg(everywhere * 1e15).arg(whole * 1e15).arg(said.join(" | "))));
            double last = whole * 1.02;
            for (const double margin : {60.0, 20.0, 0.0}) {
                const double c = ended(layers, cells, {square(-margin, 100 + margin)}, 1, &said);
                QVERIFY2(c < last, qPrintable(QStringLiteral("under %1 µm of oxide, a mesa %2 µm round it: %3 fF, the last %4").arg(oxide).arg(margin).arg(c * 1e15).arg(last * 1e15)));
                last = c;
            }
        }
    }

    // Two layers that end, one on the other: where both are, the lower's top
    // and the upper's bottom one face, each panel both bound charges there
    // (each its own, the face was panelled twice over, and alike the two
    // all but cancelled). A plate of 100 µm over a ground under 100 µm of
    // dielectric in two layers of 50 µm, ending to a mesa 20 µm round it,
    // the plate on top or between them:
    //  - alike, 9.8 both, and unlike, 9.8 under 4 - the upper to the same
    //    mesa or flush with the plate, the lower air or 2 beyond its shapes:
    //    what each face of its own reads, to 0.2 % (0.05 % here), in no more
    //    panels - fewer with the plate on the face, its cells there once -,
    //    and said;
    //  - ending nowhere near, the stack's own to 1 % - alike, the plate
    //    between them, the shared face's charge under it nought but the
    //    plate's own bound charge;
    //  - alike, the plate on top: one layer of 100 µm ended so, to 1 %.
    void twoLayersOneOnTheOtherShareTheirFace()
    {
        const auto stackOf = [](double lower, double upper) {
            rf::Layers l;
            l.groundBelow = true;
            rf::Layers::Slab a, b;
            a.z1 = b.z0 = 50e-6;
            b.z1 = 100e-6;
            a.epsr = lower;
            b.epsr = upper;
            a.name = QStringLiteral("LOW");
            b.name = QStringLiteral("UP");
            l.slabs << a << b;
            return l;
        };
        // The plate's capacitance with \a ends' layers ended to their shapes,
        // air beyond - the lower \a lowBeyond; its panels, and what was said.
        const auto solve = [](const rf::Layers& layers, const QList<rf::ChargedCell>& cells, const QList<QPair<QString, QPolygonF>>& ends,
                              int* panels, QStringList* said, double lowBeyond = 1) {
            QList<rf::Extent> extents;
            for (const auto& [layer, shape] : ends) {
                rf::Extent e;
                e.layer = layer;
                e.shapes = {shape};
                e.beyond = layer == QStringLiteral("LOW") ? lowBeyond : 1;
                extents << e;
            }
            QRectF around;
            for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
            const rf::DielectricPlan plan = rf::dielectricPlan(layers, extents, around);
            const rf::DielectricCorrection d = rf::dielectricCorrection(plan, cells);
            *said = plan.lines + d.lines + d.problems;
            *panels = d.panels;
            if (!plan.ok() || !d.ok()) return 0.0;
            Eigen::MatrixXd p = coefficients(plan.background, cells);
            if (d.delta.size() > 0) {
                // (A buried cell's own coefficients take its share too, the
                //  sum made symmetric - as the solve's.)
                for (int c = 0; c < d.buried.size(); ++c) p.col(c) *= d.buried.at(c);
                p = 0.5 * (p + p.transpose()).eval();
                p += d.delta;
            }
            return capacitance(p);
        };
        const QPolygonF mesa = square(-20, 120), narrower = square(0, 100), all = square(-1e6, 1e6);
        const QString low = QStringLiteral("LOW"), up = QStringLiteral("UP");
        const auto said = [](const QStringList& a, const QStringList& b) { return a.join(" | ") + " || " + b.join(" | "); };
        for (const double z : {100e-6, 50e-6}) {
            const QList<rf::ChargedCell> cells = plate(100, z, slowBuild() ? 25 : 12.5);
            // Shared and each its own, alike and unlike, the upper as wide
            // and narrower; and the lower 2 beyond its shapes, the
            // background unlike either side of the face.
            for (const double lowBeyond : {1.0, 2.0})
            for (const double upper : {9.8, 4.0})
                for (const QPolygonF& upShape : {mesa, narrower}) {
                    if (upper == 9.8 && upShape == narrower) continue;
                    if (lowBeyond != 1 && (upper == 9.8 || upShape == narrower)) continue;
                    int a = 0, b = 0;
                    QStringList sa, sb;
                    const double shared = solve(stackOf(9.8, upper), cells, {{low, mesa}, {up, upShape}}, &a, &sa, lowBeyond);
                    rf::setDielectricFacesShared(false);
                    const double apart = solve(stackOf(9.8, upper), cells, {{low, mesa}, {up, upShape}}, &b, &sb, lowBeyond);
                    rf::setDielectricFacesShared(true);
                    QVERIFY2(shared > 0 && apart > 0 && std::abs(shared / apart - 1) < 2e-3 && a <= b
                                 && sa.join(' ').contains(QStringLiteral("on a face two ended layers share"))
                                 && !sb.join(' ').contains(QStringLiteral("on a face two ended layers share")),
                             qPrintable(QStringLiteral("the plate at %1 µm, eps_r 9.8 (%9 beyond) under %2, the upper %3 µm across: %4 fF "
                                                       "in %5 panels shared, %6 in %7 each its own | %8")
                                            .arg(z * 1e6).arg(upper).arg(upShape.boundingRect().width()).arg(shared * 1e15).arg(a)
                                            .arg(apart * 1e15).arg(b).arg(said(sa, sb)).arg(lowBeyond)));
                    if (lowBeyond != 1) continue;
                    // (The plate on the shared face, its cells there once.)
                    if (z == 50e-6 && upShape == mesa)
                        QVERIFY2(a < b, qPrintable(QStringLiteral("%1 panels shared, %2 each its own").arg(a).arg(b)));
                    // Ending nowhere near: the stack's own.
                    if (upShape != mesa) continue;
                    const double everywhere = solve(stackOf(9.8, upper), cells, {{low, all}, {up, all}}, &a, &sa);
                    const double whole = capacitance(coefficients(stackOf(9.8, upper), cells));
                    QVERIFY2(std::abs(everywhere / whole - 1) < 0.01,
                             qPrintable(QStringLiteral("the plate at %1 µm, eps_r 9.8 under %2, ending nowhere near: %3 fF, the stack's "
                                                       "own %4 | %5")
                                            .arg(z * 1e6).arg(upper).arg(everywhere * 1e15).arg(whole * 1e15).arg(sa.join(" | "))));
                }
            // Lossy, at a frequency (atFrequency()): 9.8 with tan delta 0.02
            // and 0.1 S/m under 4 with 0.01, the plate between them - its
            // complex C shared what each face of its own reads, to 0.2 %.
            if (z < 100e-6) {
                rf::Layers lossy = stackOf(9.8, 4.0);
                lossy.slabs[0].tand = 0.02;
                lossy.slabs[0].sigma = 0.1;
                lossy.slabs[1].tand = 0.01;
                QList<rf::Extent> extents;
                for (const QString& layer : {low, up}) {
                    rf::Extent e;
                    e.layer = layer;
                    e.shapes = {mesa};
                    extents << e;
                }
                QRectF around;
                for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
                const rf::DielectricPlan plan = rf::dielectricPlan(lossy, extents, around);
                const Eigen::MatrixXcd p = coefficients(plan.background, cells).cast<std::complex<double>>();
                const Eigen::VectorXcd one = Eigen::VectorXcd::Ones(p.rows());
                std::complex<double> c[2];
                for (const bool shared : {true, false}) {
                    rf::setDielectricFacesShared(shared);
                    const rf::DielectricCorrection d = rf::dielectricCorrection(plan, cells, false, nullptr, 0, {}, true);
                    rf::setDielectricFacesShared(true);
                    QVERIFY2(d.ok() && d.lossy(), qPrintable(d.problems.join(" | ")));
                    const rf::ComplexCorrection at = d.atFrequency(1e9);
                    c[shared ? 0 : 1] = one.dot((p + at.delta).partialPivLu().solve(one));
                }
                QVERIFY2(std::abs(c[0] / c[1] - 1.0) < 2e-3 && c[0].imag() / c[0].real() < -1e-3,
                         qPrintable(QStringLiteral("lossy at 1 GHz: %1 %2j fF shared, %3 %4j each its own")
                                        .arg(c[0].real() * 1e15).arg(c[0].imag() * 1e15).arg(c[1].real() * 1e15).arg(c[1].imag() * 1e15)));
                continue;
            }
            // An upper layer thinner than the lower's smallest panel - 2 µm of
            // 4 over 50 of 9.8, the plate's 4 µm cells on it -: what each face
            // of its own reads, to 0.2 % (0.16 %). (Its shared face graded to
            // the finer of the two layers' smallest, the upper's, 2,980
            // panels; to the lower's alone, 2,168 and 0.12 %: this tells the
            // two apart by no answer.)
            if (z == 100e-6) {
                rf::Layers thin = stackOf(9.8, 4.0);
                thin.slabs[1].z1 = 52e-6;
                const QList<rf::ChargedCell> small = plate(40, 52e-6, 4);
                int a = 0, b = 0;
                QStringList sa, sb;
                const double shared = solve(thin, small, {{low, square(-10, 50)}, {up, square(-10, 50)}}, &a, &sa);
                rf::setDielectricFacesShared(false);
                const double apart = solve(thin, small, {{low, square(-10, 50)}, {up, square(-10, 50)}}, &b, &sb);
                rf::setDielectricFacesShared(true);
                QVERIFY2(shared > 0 && apart > 0 && std::abs(shared / apart - 1) < 2e-3,
                         qPrintable(QStringLiteral("2 µm over 50: %1 fF in %2 panels shared, %3 in %4 each its own | %5")
                                        .arg(shared * 1e15).arg(a).arg(apart * 1e15).arg(b).arg(said(sa, sb))));
            }
            // Alike, the plate on top: one layer of 100 µm.
            rf::Layers one;
            one.groundBelow = true;
            rf::Layers::Slab s;
            s.z1 = 100e-6;
            s.epsr = 9.8;
            s.name = low;
            one.slabs << s;
            int a = 0, b = 0;
            QStringList sa, sb;
            const double single = solve(one, cells, {{low, mesa}}, &a, &sa);
            const double two = solve(stackOf(9.8, 9.8), cells, {{low, mesa}, {up, mesa}}, &b, &sb);
            QVERIFY2(single > 0 && std::abs(two / single - 1) < 0.01,
                     qPrintable(QStringLiteral("two layers alike %1 fF, one %2 | %3").arg(two * 1e15).arg(single * 1e15).arg(said(sb, sa))));
        }
    }

    // The panels' grading reads the conductors' edges and cells near each
    // point by a grid of them, the nearer first, and stops where none
    // farther can change it: what it comes to is what reading every one in
    // turn would, to the bit - a disc of cells as a staircase, its cells of
    // two widths (ties as to which is nearest), a pad far off and a long
    // thin strip, under a dielectric ending across them, the panels far
    // from them graded by edges many squares away.
    void thePanelsGradingIsAsEveryEdgeWouldGiveIt()
    {
        const rf::Layers layers = substrate(9.8);
        QList<rf::ChargedCell> cells;
        const auto add = [&cells](double x, double y, double w, double h) {
            rf::ChargedCell c;
            c.rect = QRectF(x * 1e-6, y * 1e-6, w * 1e-6, h * 1e-6);
            c.z = 100e-6;
            cells << c;
        };
        double x = -40;
        for (int i = 0; x < 40; ++i) {
            const double w = i % 2 == 0 ? 4 : 6;
            for (double y = -40; y < 40; y += 5)
                if (std::hypot(x + w / 2, y + 2.5) < 30) add(x, y, w, 5);
            x += w;
        }
        add(250, 180, 20, 20);
        for (int k = 0; k < 20; ++k) add(-300 + 25 * k, -250, 25, 3);
        QRectF around;
        for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(QPointF(-20, -400), QPointF(400, 400)))};
        e.beyond = 1;
        const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
        const struct Reset {
            ~Reset() { rf::setDielectricPlanIndexed(true); }
        } reset;
        rf::setDielectricPlanIndexed(false);
        const rf::DielectricCorrection every = rf::dielectricCorrection(plan, cells);
        const qint64 everyRead = rf::dielectricLastPlanCount().read;
        rf::setDielectricPlanIndexed(true);
        const rf::DielectricCorrection near = rf::dielectricCorrection(plan, cells);
        const qint64 nearRead = rf::dielectricLastPlanCount().read;
        // (Every box read in turn indeed: many times what the grid reads.)
        QVERIFY2(everyRead > 2 * nearRead, qPrintable(QStringLiteral("%1 boxes read in turn, %2 by the grid").arg(everyRead).arg(nearRead)));
        QVERIFY2(every.ok() && every.panels > 0, qPrintable(every.problems.join(" | ")));
        QCOMPARE(near.panels, every.panels);
        QCOMPARE(near.lines, every.lines);
        QVERIFY(near.delta.rows() == every.delta.rows() && near.delta.cols() == every.delta.cols());
        // (Exactly: QCOMPARE takes doubles near nought as nought.)
        const double off = (near.delta - every.delta).cwiseAbs().maxCoeff();
        QVERIFY2(off == 0.0, qPrintable(QString::number(off)));
    }

    // So over random plans: blocks, lines and staircase rings of cells on a
    // micrometre's grid, of a few widths (ties as to which is nearest), on
    // or over a substrate, a dielectric's edges across and among them -
    // with the grid as with every box read in turn, every attempt of the
    // planning the same panels to the bit, and the same words.
    void randomPlansAreGradedAsEveryEdgeWouldGradeThem()
    {
        std::mt19937 random(20261212);
        // (Of the engine's own numbers, which every library gives alike.)
        const auto pick = [&random](int n) { return int(random() % unsigned(n)); };
        const struct Reset {
            ~Reset() { rf::setDielectricPlanIndexed(true); }
        } reset;
        // (Most refused, past a few hundred panels after all four of the
        // planning's attempts: its panels each time, without their solve.)
        const int most = 300;
        int solved = 0, refused = 0;
        const auto bothWays = [&](const rf::Layers& layers, const QList<rf::ChargedCell>& cells, const rf::Extent& e, const QString& which) {
            QRectF around;
            for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
            const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
            QVERIFY2(plan.ok(), qPrintable(which + plan.problems.join(" | ")));
            rf::setDielectricPlanIndexed(false);
            const rf::DielectricCorrection every = rf::dielectricCorrection(plan, cells, false, nullptr, most);
            const rf::DielectricPlanCount everyPlan = rf::dielectricLastPlanCount();
            rf::setDielectricPlanIndexed(true);
            const rf::DielectricCorrection near = rf::dielectricCorrection(plan, cells, false, nullptr, most);
            const rf::DielectricPlanCount nearPlan = rf::dielectricLastPlanCount();
            QVERIFY2(nearPlan.digest == everyPlan.digest && near.problems == every.problems,
                     qPrintable(which + QStringLiteral(", %1 cells: %2 (%3) by the grid, %4 (%5) by every box")
                                            .arg(cells.size())
                                            .arg(near.problems.join(" | "))
                                            .arg(nearPlan.digest, 16, 16)
                                            .arg(every.problems.join(" | "))
                                            .arg(everyPlan.digest, 16, 16)));
            (every.ok() ? solved : refused) += 1;
        };
        const auto cellsOf = [](const QList<QRectF>& um, double z) {
            QList<rf::ChargedCell> cells;
            for (const QRectF& r : um) {
                rf::ChargedCell c;
                c.rect = QRectF(r.x() * 1e-6, r.y() * 1e-6, r.width() * 1e-6, r.height() * 1e-6);
                c.z = z;
                cells << c;
            }
            return cells;
        };
        // First two laid out so: a field of 1 µm dots making the grid's
        // squares a few µm, beside it
        // - a line of cells 25 µm long, the nearest cell to points beside
        //   it not in their own squares;
        // - two lines 2 µm either side of x = 24 µm - a face's squares'
        //   centres there -, their cells 12 and 25 µm long, the line
        //   listed first on the one side and on the other: a tie as to
        //   which is nearest, the one in the point's own square the later.
        const rf::Layers onSubstrate = substrate(9.8);
        QList<QRectF> dots;
        for (int i = 0; i < 7; ++i)
            for (int j = 0; j < 20; ++j) dots << QRectF(40 + 3 * i, 3 * j, 1, 1);
        rf::Extent laidOut;
        laidOut.layer = QStringLiteral("SUB");
        laidOut.beyond = 1;
        {
            QList<QRectF> um = dots;
            for (int i = 0; i < 4; ++i) um << QRectF(-60 + 25 * i, 70, 25, 2);
            laidOut.shapes = {QPolygonF(QRectF(-64, 0, 128, 128))};
            bothWays(onSubstrate, cellsOf(um, 100e-6), laidOut, QStringLiteral("a line of long cells by dots"));
            if (QTest::currentTestFailed()) return;
        }
        for (const bool shortFirst : {true, false}) {
            QList<QRectF> um;
            for (const bool shortOnes : {shortFirst, !shortFirst})
                for (int i = 0; i < (shortOnes ? 8 : 4); ++i) um << (shortOnes ? QRectF(20, 12 * i, 2, 12) : QRectF(26, 25 * i, 2, 25));
            um << dots;
            laidOut.shapes = {QPolygonF(QRectF(0, 0, 64, 64))};
            bothWays(onSubstrate, cellsOf(um, 100e-6), laidOut, QStringLiteral("unlike lines either side, the %1 first").arg(shortFirst ? "short" : "long"));
            if (QTest::currentTestFailed()) return;
        }
        for (int round = 0; round < kRandomPlans; ++round) {
            const rf::Layers layers = substrate(9.8, pick(2) == 0 ? 0 : 3);
            const double z = layers.slabs.last().z1 + (pick(3) == 0 ? 5e-6 : 0);
            QList<rf::ChargedCell> cells;
            const auto add = [&cells, z](double x, double y, double w, double h) {
                rf::ChargedCell c;
                c.rect = QRectF(x * 1e-6, y * 1e-6, w * 1e-6, h * 1e-6);
                c.z = z;
                cells << c;
            };
            const double widths[] = {1, 2, 3, 4, 5, 8, 12, 25};
            // (Some plans a few tens of µm across: the grid's squares finer
            //  than the cells, the nearest not in the point's own.)
            const int span = pick(2) == 0 ? 150 : 20;
            for (int shape = 1 + pick(4); shape > 0; --shape) {
                const double x0 = pick(2 * span + 1) - span, y0 = pick(2 * span + 1) - span;
                switch (pick(4)) {
                case 0: {   // a block of cells
                    const double w = widths[pick(7)], h = widths[pick(7)];
                    for (int i = 0, n = 1 + pick(6); i < n; ++i)
                        for (int j = 0, m = 1 + pick(6); j < m; ++j) add(x0 + i * w, y0 + j * h, w, h);
                    break;
                }
                case 1: {   // a line along x or y
                    const double w = widths[pick(4)], l = widths[3 + pick(5)];
                    const bool alongX = pick(2) == 0;
                    for (int i = 0, n = 2 + pick(15); i < n; ++i) alongX ? add(x0 + i * l, y0, l, w) : add(x0, y0 + i * l, w, l);
                    break;
                }
                case 2: {   // two lines either side of a gap, their cells unlike (ties)
                    const double gap = 1 + pick(6), w = widths[pick(3)], a = widths[2 + pick(6)], b = widths[2 + pick(6)];
                    const bool leftFirst = pick(2) == 0;
                    for (int i = 0, n = 1 + pick(5); i < n; ++i)
                        for (const bool left : {leftFirst, !leftFirst}) left ? add(x0 - gap - w, y0 + i * a, w, a) : add(x0 + gap, y0 + i * b, w, b);
                    for (int i = 0, n = pick(30); i < n; ++i) add(x0 + pick(41) - 20, y0 - 30 - pick(20), 1, 1);   // dots
                    break;
                }
                default: {   // a staircase ring
                    const double radius = 8 + pick(40), wide = 1 + pick(4), w = widths[pick(4)];
                    for (double x = -radius - w; x < radius + w; x += w)
                        for (double y = -radius - w; y < radius + w; y += w) {
                            const double rr = std::hypot(x + w / 2, y + w / 2);
                            if (rr < radius && rr > radius - wide - w) add(x0 + x, y0 + y, w, w);
                        }
                    break;
                }
                }
            }
            // (Listed in no order: of two cells as near, the one the grid
            //  gives first now the earlier listed, now the later.)
            for (qsizetype i = cells.size() - 1; i > 0; --i) cells.swapItemsAt(i, pick(int(i) + 1));
            rf::Extent e;
            e.layer = QStringLiteral("SUB");
            const double ex = pick(2 * span + 1) - span, ey = pick(2 * span + 1) - span, reach = 8.0 * span / 3;
            // (A side of a power of two µm at times: the faces' squares'
            //  centres then on whole µm, as midway between cells.)
            const double side = std::exp2(3 + pick(5));
            e.shapes = {pick(2) == 0 ? QPolygonF(QRectF(ex, ey, side, side))
                                     : QPolygonF(QRectF(QPointF(ex, ey), QPointF(ex + 10 + pick(int(reach)), ey + 10 + pick(int(reach)))))};
            if (pick(2) == 0)
                e.shapes << QPolygonF(QRectF(QPointF(ex - reach / 2, ey + reach / 6), QPointF(ex - reach / 3 + pick(int(reach / 2)), ey + reach / 4 + pick(int(reach / 4)))));
            e.beyond = pick(2) == 0 ? 1 : 4;
            bothWays(layers, cells, e, QStringLiteral("plan %1").arg(round));
            if (QTest::currentTestFailed()) return;
        }
        QVERIFY2(refused > kRandomPlans / 2, qPrintable(QStringLiteral("%1 solved, %2 refused").arg(solved).arg(refused)));
    }

    // A dielectric's edge under a plate's middle, far from the plate's own
    // edges: the conductors there are as near as the plate is above it, and
    // its panels about the edge as fine as under the plate's edge would
    // be - not graded by how far the plate's edges are, as if the point
    // were beside the plate. (The count as the grading gives it now; read
    // as beside the plate, 2116.)
    void aDielectricsEdgeUnderAPlateIsGradedAsTheMetalIsNear()
    {
        const rf::Layers layers = substrate(9.8);
        // (A dot of 2 µm far off: the panels no coarser than that at the
        //  least, as they may be about the edge under the plate.)
        QList<rf::ChargedCell> cells = plate(400, 100e-6, 50);
        rf::ChargedCell dot;
        dot.rect = QRectF(-300e-6, -300e-6, 2e-6, 2e-6);
        dot.z = 100e-6;
        cells << dot;
        QRectF around;
        for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(QPointF(-100, -100), QPointF(200, 500)))};
        e.beyond = 1;
        const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
        const rf::DielectricCorrection c = rf::dielectricCorrection(plan, cells);
        QVERIFY2(c.ok(), qPrintable(c.problems.join(" | ")));
        QCOMPARE(c.panels, kPanelsUnderAPlate);
    }

    // Stopped as it plans - at each of many steps of it, a face's squares
    // graded, cut to the region, a wall's points walked -, the planning
    // goes not a step further, and no panel is made: "Stopped.".
    void aStopAsItPlansEndsThePlanningThere()
    {
        const rf::Layers layers = substrate(9.8, 3);
        QList<rf::ChargedCell> cells = plate(100, 103e-6);
        for (int k = 0; k < 12; ++k) {
            rf::ChargedCell c;
            c.rect = QRectF((150 + 4 * k) * 1e-6, (-40 + 3 * k) * 1e-6, 4e-6, 3e-6);
            c.z = 103e-6;
            cells << c;
        }
        QRectF around;
        for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(QPointF(-60, -60), QPointF(170, 160)))};
        e.beyond = 1;
        const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
        const rf::DielectricCorrection whole = rf::dielectricCorrection(plan, cells);
        QVERIFY2(whole.ok() && whole.panels > 0, qPrintable(whole.problems.join(" | ")));
        const qint64 steps = rf::dielectricLastPlanCount().steps;
        QVERIFY2(steps > 500, qPrintable(QString::number(steps)));
        const struct Reset {
            ~Reset() { rf::setDielectricPlanStoppedAt(-1); }
        } reset;
        for (int i = 1; i < 100; ++i) {
            const qint64 at = steps * i / 100;
            rf::setDielectricPlanStoppedAt(at);
            const rf::DielectricCorrection stopped = rf::dielectricCorrection(plan, cells);
            const qint64 taken = rf::dielectricLastPlanCount().steps;
            QVERIFY2(taken == at && stopped.panels == 0 && stopped.problems == QStringList{QStringLiteral("Stopped.")},
                     qPrintable(QStringLiteral("stopped at step %1 of %2: %3 steps taken, %4 panels; %5")
                                    .arg(at)
                                    .arg(steps)
                                    .arg(taken)
                                    .arg(stopped.panels)
                                    .arg(stopped.problems.join(" | "))));
        }
    }

    // Stopped before it begins, the planning of the panels is not done: no
    // panels, and said. (It planned them all first, then stopped at their
    // Green's functions: a fuzzed plan, graded about a ring 0.05 µm wide, a
    // stop at 30 s was heeded at 121 s.)
    void aStopEndsThePlanningOfThePanels()
    {
        const rf::Layers layers = substrate(9.8);
        const QList<rf::ChargedCell> cells = plate(100, 100e-6);
        QRectF around;
        for (const rf::ChargedCell& c : cells) around = around.united(c.rect);
        rf::Extent e;
        e.layer = QStringLiteral("SUB");
        e.shapes = {QPolygonF(QRectF(QPointF(-60, -60), QPointF(100, 160)))};
        e.beyond = 1;
        const rf::DielectricPlan plan = rf::dielectricPlan(layers, {e}, around);
        const rf::DielectricCorrection whole = rf::dielectricCorrection(plan, cells);
        QVERIFY2(whole.ok() && whole.panels > 0, qPrintable(whole.problems.join(" | ")));
        const std::atomic_bool stop{true};
        const rf::DielectricCorrection stopped = rf::dielectricCorrection(plan, cells, false, &stop);
        QVERIFY2(stopped.panels == 0 && stopped.problems == QStringList{QStringLiteral("Stopped.")},
                 qPrintable(QStringLiteral("%1 panels; %2").arg(stopped.panels).arg(stopped.problems.join(" | "))));
    }

    // What the plan says where there is nothing to do: no shape within the
    // box (as beyond its shapes there), the same permittivity beyond, a layer
    // that is no dielectric of the stack.
    void whatNeedsNoRegionIsSaid()
    {
        const rf::Layers layers = substrate(9.8);
        const QRectF around(0, 0, 100e-6, 100e-6);
        rf::Extent far;
        far.layer = QStringLiteral("SUB");
        far.shapes = {square(5000, 6000)};
        rf::DielectricPlan plan = rf::dielectricPlan(layers, {far}, around);
        QVERIFY2(plan.ok() && plan.isEmpty() && plan.lines.join(' ').contains(QStringLiteral("has no shape within")), qPrintable(plan.lines.join(" | ")));
        QCOMPARE(plan.background.slabs.first().epsr, 1.0);
        rf::Extent same = far;
        same.shapes = {square(0, 50)};
        same.beyond = 9.8;
        plan = rf::dielectricPlan(layers, {same}, around);
        QVERIFY(plan.ok() && plan.isEmpty() && plan.lines.join(' ').contains(QStringLiteral("nothing changes")));
        rf::Extent none = far;
        none.layer = QStringLiteral("M1");
        plan = rf::dielectricPlan(layers, {none}, around);
        QVERIFY(!plan.ok() && plan.problems.join(' ').contains(QStringLiteral("no dielectric of the stack")));
    }
};

QTEST_MAIN(TestRf25Dielectric)
#include "test_rf25_dielectric.moc"
