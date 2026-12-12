/*
 * test_rf25_fast.cpp - a matrix of a method of moments held compressed and
 * solved by iteration (rf25/rf25_fast.h), held to the dense matrix it
 * stands for: the cluster tree's halves; a block of two clusters apart as
 * its cross approximation to the tolerance asked, of low rank, nought where
 * it is nought; the H-matrix's products, both ways round and on several
 * threads, the dense matrix's to its tolerance in less memory; and GMRES
 * to its residual, preconditioned or not, restarted, and stopped.
 *
 * Acceleration: ACA, GMRES with a near-field preconditioner.
 */
#include <QtTest>

#include "rf25/rf25_fast.h"

#include <Eigen/Dense>

#include <atomic>
#include <cmath>
#include <complex>
#include <limits>
#include <numeric>
#include <random>
#include <set>

namespace rf = qucs_s::rf25;
using Complex = std::complex<double>;

namespace {

const Complex kJ(0, 1);

/// \a n points of a square \a side wide on a grid at height \a z, each a
/// little box: what a planar mesh's cells are to the tree.
QList<rf::Box> grid(int n, double side, double z, double x0 = 0, double y0 = 0)
{
    QList<rf::Box> out;
    const double step = side / n;
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) {
            const double x = x0 + (i + 0.5) * step, y = y0 + (j + 0.5) * step;
            out << rf::Box::of(x - step / 2, y - step / 2, z, x + step / 2, y + step / 2, z);
        }
    return out;
}

/// The retarded kernel between two boxes' centres, exp(-jkR)/R, smoothed
/// within a box of itself so that it stays finite.
Complex kernel(const rf::Box& a, const rf::Box& b, double k)
{
    const double dx = a.centre(0) - b.centre(0), dy = a.centre(1) - b.centre(1), dz = a.centre(2) - b.centre(2);
    const double r = std::sqrt(dx * dx + dy * dy + dz * dz + 0.25 * a.side(0) * b.side(0));
    return std::exp(-kJ * k * r) / r;
}

Eigen::MatrixXcd dense(const QList<rf::Box>& rows, const QList<rf::Box>& columns, double k)
{
    Eigen::MatrixXcd m(rows.size(), columns.size());
    for (int i = 0; i < rows.size(); ++i)
        for (int j = 0; j < columns.size(); ++j) m(i, j) = kernel(rows.at(i), columns.at(j), k);
    return m;
}

Eigen::VectorXcd randomVector(int n, unsigned seed)
{
    std::srand(seed);
    return Eigen::VectorXcd::Random(n);
}

} // namespace

class TestRf25Fast : public QObject
{
    Q_OBJECT

private slots:
    // A grid of boxes gives, nearest squares first, every box no farther
    // from the point than the distance it was last told to go on past, and
    // each once: against every box read in turn, over boxes of every kind -
    // lines along x and y, points, a few large, many alike - and points in,
    // on the edge of and far outside them, distances from nought to past
    // all.
    void aGridOfBoxesGivesEveryBoxWithinTheDistanceAsked()
    {
        std::mt19937_64 random(20261211);
        const auto uniform = [&random](double a, double b) { return std::uniform_real_distribution<double>(a, b)(random); };
        const auto distance = [](const QRectF& b, QPointF at) {
            const double dx = std::max({b.left() - at.x(), 0.0, at.x() - b.right()});
            const double dy = std::max({b.top() - at.y(), 0.0, at.y() - b.bottom()});
            return std::hypot(dx, dy);
        };
        for (int round = 0; round < 40; ++round) {
            std::vector<QRectF> boxes;
            const int n = round % 4 == 0 ? 1 + round / 4 : 50 + 40 * round;
            const double span = std::pow(10.0, uniform(-7, 2));
            for (int i = 0; i < n; ++i) {
                const double x = uniform(-span, span), y = uniform(-span, span);
                switch (i % 6) {
                case 0: boxes.emplace_back(x, y, uniform(0, span / 20), 0); break;   // along x
                case 1: boxes.emplace_back(x, y, 0, uniform(0, span / 20)); break;   // along y
                case 2: boxes.emplace_back(x, y, 0, 0); break;                       // a point
                case 3: boxes.emplace_back(x, y, uniform(0, span), uniform(0, span)); break;
                case 4: boxes.emplace_back(-span / 3, span / 4, span / 50, span / 50); break;   // alike
                default: boxes.emplace_back(x, y, uniform(0, span / 10), uniform(0, span / 10)); break;
                }
            }
            const rf::BoxGrid grid(boxes, true);
            for (int q = 0; q < 60; ++q) {
                const double reach = q % 5 == 0 ? 0.0 : q % 5 == 1 ? 10 * span : uniform(0, span);
                const QPointF at = q % 7 == 0 ? QPointF(boxes.at(std::size_t(q) % boxes.size()).left(), boxes.at(std::size_t(q) % boxes.size()).top())
                                   : q % 7 == 1 ? QPointF(uniform(-50, 50) * span, uniform(-50, 50) * span)
                                                : QPointF(uniform(-1.2, 1.2) * span, uniform(-1.2, 1.2) * span);
                std::vector<int> given(boxes.size(), 0);
                grid.near(
                    at, [&](int i) { ++given[std::size_t(i)]; },
                    [&](double least) { return least > reach; });
                for (std::size_t i = 0; i < boxes.size(); ++i) {
                    QVERIFY2(given[i] <= 1, qPrintable(QStringLiteral("round %1 point %2: box %3 given %4 times").arg(round).arg(q).arg(i).arg(given[i])));
                    if (distance(boxes[i], at) <= reach)
                        QVERIFY2(given[i] == 1, qPrintable(QStringLiteral("round %1 point %2: box %3, %4 away, within %5 and not given")
                                                               .arg(round).arg(q).arg(i).arg(distance(boxes[i], at)).arg(reach)));
                }
            }
        }
        // Told nothing is enough, every box once; with none, nothing.
        const std::vector<QRectF> few{QRectF(0, 0, 1, 1), QRectF(5, 5, 0, 0), QRectF(-3, 2, 4, 0)};
        int all = 0;
        rf::BoxGrid(few, true).near(QPointF(100, 100), [&](int) { ++all; }, [](double) { return false; });
        QCOMPARE(all, 3);
        int none = 0;
        rf::BoxGrid({}, true).near(QPointF(0, 0), [&](int) { ++none; }, [](double) { return false; });
        QCOMPARE(none, 0);
    }

    // Boxes 1e10 squares apart and a point 1e300 m off: the grid's squares
    // and a point's square held to the grid as doubles, never past what an
    // int holds, and every box still given. (Run sanitized: an int made of
    // such a double is undefined.)
    void aGridOfBoxesFarApartOrAPointFarOffIsHeld()
    {
        const std::vector<QRectF> apart{QRectF(0, 0, 1e-6, 1e-14), QRectF(1e6, 1e-14, 1e-6, 0)};
        const rf::BoxGrid grid(apart, true);
        for (const QPointF at : {QPointF(0, 0), QPointF(5e5, 0), QPointF(1e300, -1e300), QPointF(-1e300, 1e300),
                                 QPointF(std::numeric_limits<double>::infinity(), 0)}) {
            std::vector<int> given(apart.size(), 0);
            grid.near(at, [&](int i) { ++given[std::size_t(i)]; }, [](double) { return false; });
            QVERIFY2(given == std::vector<int>({1, 1}), qPrintable(QStringLiteral("(%1, %2)").arg(at.x()).arg(at.y())));
        }
        const std::vector<QRectF> huge{QRectF(-1e300, 0, 1e-300, 1), QRectF(1e300, 0, 0, 1), QRectF(0, -1e300, 1, 2e300)};
        int all = 0;
        rf::BoxGrid(huge, true).near(QPointF(3, 4), [&](int) { ++all; }, [](double) { return false; });
        QCOMPARE(all, 3);
    }

    // The tree: every item once, each node its children's two halves, its
    // box all of its items', leaves of the size asked or less; and a row of
    // points along x halved along x.
    void aClusterTreeHalvesItsItemsAlongTheirLongestSide()
    {
        const QList<rf::Box> items = grid(20, 1e-3, 0) + grid(10, 1e-3, 2e-4);
        const rf::ClusterTree tree(items, 16);
        QCOMPARE(tree.items(), int(items.size()));
        const std::vector<int>& order = tree.order();
        QCOMPARE(std::set<int>(order.begin(), order.end()).size(), std::size_t(items.size()));
        int leaves = 0;
        for (const rf::ClusterTree::Node& node : tree.nodes()) {
            for (int p = node.begin; p < node.end; ++p) {
                const rf::Box& b = items.at(order[std::size_t(p)]);
                for (int a = 0; a < 3; ++a) QVERIFY(node.box.lo[a] <= b.lo[a] && node.box.hi[a] >= b.hi[a]);
            }
            if (node.leaf()) {
                ++leaves;
                QVERIFY2(node.size() <= 16, qPrintable(QString::number(node.size())));
                continue;
            }
            const rf::ClusterTree::Node& left = tree.nodes()[std::size_t(node.child[0])];
            const rf::ClusterTree::Node& right = tree.nodes()[std::size_t(node.child[1])];
            QCOMPARE(left.begin, node.begin);
            QCOMPARE(left.end, right.begin);
            QCOMPARE(right.end, node.end);
            QVERIFY(std::abs(left.size() - right.size()) <= 1);
        }
        QVERIFY(leaves >= int(items.size()) / 16);
        QList<rf::Box> row;
        for (int i = 0; i < 64; ++i) row << rf::Box::of(i, 0, 0, i + 1, 1, 0);
        const rf::ClusterTree line(row, 8);
        const rf::ClusterTree::Node& first = line.nodes()[std::size_t(line.nodes().front().child[0])];
        QVERIFY2(first.box.hi[0] <= 32 + 1e-12, qPrintable(QString::number(first.box.hi[0])));
        // Items all at one place are one leaf however many.
        const rf::ClusterTree pile(QList<rf::Box>(40, rf::Box::of(0, 0, 0, 1, 1, 0)), 8);
        QCOMPARE(int(pile.nodes().size()), 1);
    }

    // Two clusters apart: the block of their kernel as its cross
    // approximation to the tolerance, the rank growing as the tolerance
    // tightens and staying far below the block's own; a block of nought as
    // no outer product at all; and a rank that would hold no less than the
    // block said so.
    void aCrossApproximationIsItsBlockToTheTolerance()
    {
        const QList<rf::Box> a = grid(12, 1e-3, 0), b = grid(12, 1e-3, 1e-4, 2.5e-3, 0.5e-3);
        const double k = 2 * M_PI / 10e-3;
        const Eigen::MatrixXcd exact = dense(a, b, k);
        const rf::HMatrix::Entry entry = [&a, &b, k](int i, int j) { return kernel(a.at(i), b.at(j), k); };
        std::vector<int> rows(a.size()), columns(b.size());
        for (int i = 0; i < a.size(); ++i) rows[std::size_t(i)] = i;
        for (int j = 0; j < b.size(); ++j) columns[std::size_t(j)] = j;
        int previous = 0;
        for (const double tolerance : {1e-3, 1e-6, 1e-9}) {
            Eigen::MatrixXcd u, v;
            QVERIFY(rf::crossApproximation(entry, rows.data(), int(rows.size()), columns.data(), int(columns.size()), tolerance,
                                           72, &u, &v));
            const double error = (exact - u * v.transpose()).norm() / exact.norm();
            qWarning("tolerance %g: rank %d, error %.3g", tolerance, int(u.cols()), error);
            QVERIFY2(error < 20 * tolerance, qPrintable(QStringLiteral("%1 at %2").arg(error).arg(tolerance)));
            QVERIFY(int(u.cols()) >= previous && int(u.cols()) < 40);
            previous = int(u.cols());
        }
        Eigen::MatrixXcd u, v;
        const rf::HMatrix::Entry nought = [](int, int) { return Complex(0, 0); };
        QVERIFY(rf::crossApproximation(nought, rows.data(), int(rows.size()), columns.data(), int(columns.size()), 1e-6, 72, &u,
                                       &v));
        QCOMPARE(int(u.cols()), 0);
        QVERIFY(!rf::crossApproximation(entry, rows.data(), int(rows.size()), columns.data(), int(columns.size()), 1e-12, 3, &u,
                                        &v));
    }

    // A real kernel - the static one, 1/R, the charge solve's - held real:
    // its product the complex matrix's of the same kernel to rounding, the
    // same blocks and ranks in half the memory; its cross approximation the
    // block's to the tolerance; and a real matrix's dense size half a
    // complex one's.
    void aRealHMatrixIsTheComplexOneInHalfTheMemory()
    {
        const QList<rf::Box> cells = grid(40, 3e-3, 0) + grid(16, 1e-3, 1e-4, 0.5e-3, 0.5e-3);
        const rf::ClusterTree tree(cells, 32);
        rf::HMatrixReal real(&tree, &tree, false, 1.0);
        rf::HMatrix complex(&tree, &tree, false, 1.0);
        QVERIFY(real.fill([&cells](int i, int j) { return kernel(cells.at(i), cells.at(j), 0).real(); }, 1e-6, 4));
        QVERIFY(complex.fill([&cells](int i, int j) { return kernel(cells.at(i), cells.at(j), 0); }, 1e-6, 4));
        QVERIFY(real.lowRankBlocks() > 0);
        QCOMPARE(real.lowRankBlocks(), complex.lowRankBlocks());
        QCOMPARE(real.largestRank(), complex.largestRank());
        QCOMPARE(real.bytes(), complex.bytes() / 2);
        QCOMPARE(real.denseBytes(), complex.denseBytes() / 2);
        QCOMPARE(rf::HMatrixReal(&tree, &tree, true, 1.0).denseBytes(), rf::HMatrix(&tree, &tree, true, 1.0).denseBytes() / 2);
        const Eigen::VectorXcd xc = randomVector(int(cells.size()), 11);
        const Eigen::VectorXd x = xc.real();
        Eigen::VectorXd y = Eigen::VectorXd::Zero(cells.size()), t = y;
        Eigen::VectorXcd yc = Eigen::VectorXcd::Zero(cells.size()), tc = yc;
        real.multiply(x, y);
        real.multiplyTransposed(x, t);
        complex.multiply(x.cast<Complex>(), yc);
        complex.multiplyTransposed(x.cast<Complex>(), tc);
        QVERIFY2((y - yc.real()).norm() < 1e-12 * y.norm() && yc.imag().norm() == 0, qPrintable(QString::number((y - yc.real()).norm() / y.norm())));
        QVERIFY2((t - tc.real()).norm() < 1e-12 * t.norm(), qPrintable(QString::number((t - tc.real()).norm() / t.norm())));
        const Eigen::MatrixXd exact = dense(cells, cells, 0).real();
        const double error = (y - exact * x).norm() / (exact * x).norm();
        qWarning("%d cells, real: %.0f of %.0f kB, rank %d, error %.3g", int(cells.size()), real.bytes() / 1024, real.denseBytes() / 1024,
                 real.largestRank(), error);
        QVERIFY2(error < 1e-5, qPrintable(QString::number(error)));
        // (Its scale, and += onto what is there.)
        Eigen::VectorXd twice = y;
        real.multiply(x, twice, 2.0);
        QVERIFY((twice - 3 * y).norm() < 1e-12 * y.norm());
        // (The block between two clusters apart, real.)
        const QList<rf::Box> a = grid(12, 1e-3, 0), b = grid(12, 1e-3, 1e-4, 2.5e-3, 0.5e-3);
        std::vector<int> rows(a.size()), columns(b.size());
        std::iota(rows.begin(), rows.end(), 0);
        std::iota(columns.begin(), columns.end(), 0);
        Eigen::MatrixXd u, v;
        QVERIFY(rf::crossApproximation(rf::HMatrixReal::Entry([&a, &b](int i, int j) { return kernel(a.at(i), b.at(j), 0).real(); }),
                                       rows.data(), int(rows.size()), columns.data(), int(columns.size()), 1e-6, 72, &u, &v));
        const Eigen::MatrixXd block = dense(a, b, 0).real();
        QVERIFY2((block - u * v.transpose()).norm() < 2e-5 * block.norm(), qPrintable(QString::number((block - u * v.transpose()).norm() / block.norm())));
    }

    // The whole matrix: a planar mesh's cells at two heights, the
    // symmetric H-matrix's product the dense one's to its tolerance, in a
    // part of the dense matrix's memory; the same on four threads; and a
    // matrix between two sets, both ways round.
    void anHMatrixMultipliesAsItsDenseMatrixDoes()
    {
        const QList<rf::Box> cells = grid(24, 2e-3, 0) + grid(12, 1e-3, 1e-4, 0.5e-3, 0.5e-3);
        const double k = 2 * M_PI / 20e-3;
        const rf::ClusterTree tree(cells, 32);
        rf::HMatrix h(&tree, &tree, true, 1.5);
        QVERIFY(h.lowRankBlocks() > 0);
        QVERIFY(h.denseBlockBytes() < h.denseBytes());
        QVERIFY(h.fill([&cells, k](int i, int j) { return kernel(cells.at(i), cells.at(j), k); }, 1e-6));
        const Eigen::MatrixXcd exact = dense(cells, cells, k);
        const Eigen::VectorXcd x = randomVector(int(cells.size()), 7);
        Eigen::VectorXcd y = Eigen::VectorXcd::Zero(cells.size()), t = Eigen::VectorXcd::Zero(cells.size());
        h.multiply(x, y);
        h.multiplyTransposed(x, t);
        const Eigen::VectorXcd want = exact * x;
        const double error = (y - want).norm() / want.norm();
        qWarning("%d cells: %.0f of %.0f kB, rank %d (mean %.1f), error %.3g", int(cells.size()), h.bytes() / 1024,
                 h.denseBytes() / 1024, h.largestRank(), h.meanRank(), error);
        QVERIFY2(error < 1e-5, qPrintable(QString::number(error)));
        QVERIFY2((t - y).norm() < 1e-14 * y.norm(), "a symmetric matrix's transpose is itself");
        // A larger grid, the far blocks most of it: a part of the dense
        // matrix's memory (its product taken row by row, the dense matrix
        // never made).
        const QList<rf::Box> many = grid(56, 4e-3, 0);
        const rf::ClusterTree large(many, 32);
        rf::HMatrix big(&large, &large, true, 1.5);
        QVERIFY(big.fill([&many, k](int i, int j) { return kernel(many.at(i), many.at(j), k); }, 1e-6, 4));
        const Eigen::VectorXcd xb = randomVector(int(many.size()), 19);
        Eigen::VectorXcd yb = Eigen::VectorXcd::Zero(many.size()), wb(many.size());
        big.multiply(xb, yb);
        for (int i = 0; i < many.size(); ++i) {
            Complex sum(0, 0);
            for (int j = 0; j < many.size(); ++j) sum += kernel(many.at(i), many.at(j), k) * xb[j];
            wb[i] = sum;
        }
        qWarning("%d cells: %.0f of %.0f kB, rank %d (mean %.1f), error %.3g", int(many.size()), big.bytes() / 1024,
                 big.denseBytes() / 1024, big.largestRank(), big.meanRank(), (yb - wb).norm() / wb.norm());
        QVERIFY2((yb - wb).norm() < 1e-5 * wb.norm(), qPrintable(QString::number((yb - wb).norm() / wb.norm())));
        QVERIFY2(big.bytes() < 0.35 * big.denseBytes(), qPrintable(QStringLiteral("%1 of %2").arg(big.bytes()).arg(big.denseBytes())));
        // scale, and += onto what is there
        Eigen::VectorXcd twice = y;
        h.multiply(x, twice, Complex(0, 2));
        QVERIFY((twice - (y + Complex(0, 2) * y)).norm() < 1e-12 * y.norm());
        // On four threads, the same to rounding.
        rf::HMatrix four(&tree, &tree, true, 1.5);
        QVERIFY(four.fill([&cells, k](int i, int j) { return kernel(cells.at(i), cells.at(j), k); }, 1e-6, 4));
        QCOMPARE(four.threads(), 4);
        Eigen::VectorXcd y4 = Eigen::VectorXcd::Zero(cells.size());
        four.multiply(x, y4);
        QVERIFY2((y4 - y).norm() < 1e-12 * y.norm(), qPrintable(QString::number((y4 - y).norm() / y.norm())));

        // Between two sets: the cells and a row of vias over them.
        QList<rf::Box> vias;
        for (int i = 0; i < 40; ++i) vias << rf::Box::of(i * 5e-5, 2.1e-3, 0, i * 5e-5 + 2e-5, 2.12e-3, 1e-4);
        const rf::ClusterTree viaTree(vias, 8);
        rf::HMatrix phi(&tree, &viaTree, false, 1.5);
        QVERIFY(phi.fill([&cells, &vias, k](int i, int j) { return kernel(cells.at(i), vias.at(j), k); }, 1e-6, 2));
        const Eigen::MatrixXcd across = dense(cells, vias, k);
        const Eigen::VectorXcd xv = randomVector(int(vias.size()), 3), xc = randomVector(int(cells.size()), 5);
        Eigen::VectorXcd yc = Eigen::VectorXcd::Zero(cells.size()), yv = Eigen::VectorXcd::Zero(vias.size());
        phi.multiply(xv, yc);
        phi.multiplyTransposed(xc, yv);
        QVERIFY2((yc - across * xv).norm() < 1e-5 * (across * xv).norm(), "the product");
        QVERIFY2((yv - across.transpose() * xc).norm() < 1e-5 * (across.transpose() * xc).norm(), "its transpose's");
        // Stopped before it is filled: false.
        std::atomic_bool stop{true};
        rf::HMatrix stopped(&tree, &tree, true, 1.5);
        QVERIFY(!stopped.fill([&cells, k](int i, int j) { return kernel(cells.at(i), cells.at(j), k); }, 1e-6, 1, &stop));
    }

    // GMRES: a complex system to its residual; in one step with the matrix
    // its own preconditioner; restarted every five vectors still there; a
    // right-hand side of nought, nought; stopped by its flag.
    void gmresSolvesToItsResidual()
    {
        const int n = 300;
        std::srand(11);
        Eigen::MatrixXcd a = Eigen::MatrixXcd::Random(n, n) / std::sqrt(double(n));
        a += Eigen::MatrixXcd::Identity(n, n) * Complex(2, 1);
        const Eigen::VectorXcd b = randomVector(n, 13);
        const rf::Operator apply = [&a](const Eigen::VectorXcd& x, Eigen::VectorXcd& y) { y = a * x; };
        Eigen::VectorXcd x;
        const rf::Gmres plain = rf::gmres(apply, {}, b, x, 1e-10, 100, 1000);
        QVERIFY(plain.converged);
        QVERIFY2((b - a * x).norm() <= 1.0001e-10 * b.norm(), qPrintable(QString::number((b - a * x).norm() / b.norm())));
        QVERIFY(plain.iterations > 5);
        const Eigen::PartialPivLU<Eigen::MatrixXcd> lu(a);
        const rf::Operator exact = [&lu](const Eigen::VectorXcd& v, Eigen::VectorXcd& y) { y = lu.solve(v); };
        Eigen::VectorXcd xe;
        const rf::Gmres preconditioned = rf::gmres(apply, exact, b, xe, 1e-10, 100, 1000);
        QVERIFY(preconditioned.converged);
        QVERIFY2(preconditioned.iterations <= 2, qPrintable(QString::number(preconditioned.iterations)));
        Eigen::VectorXcd xr;
        const rf::Gmres restarted = rf::gmres(apply, {}, b, xr, 1e-10, 5, 3000);
        QVERIFY(restarted.converged);
        QVERIFY((xr - x).norm() < 1e-8 * x.norm());
        Eigen::VectorXcd x0 = randomVector(n, 17);
        const rf::Gmres nothing = rf::gmres(apply, {}, Eigen::VectorXcd::Zero(n), x0, 1e-10, 100, 1000);
        QVERIFY(nothing.converged);
        QCOMPARE(x0.norm(), 0.0);
        std::atomic_bool stop{true};
        Eigen::VectorXcd xs;
        const rf::Gmres stopped = rf::gmres(apply, {}, b, xs, 1e-10, 100, 1000, &stop);
        QVERIFY(stopped.stopped && !stopped.converged);
        // Short of its iterations: not converged, and the residual it left.
        Eigen::VectorXcd xf;
        const rf::Gmres few = rf::gmres(apply, {}, b, xf, 1e-14, 100, 3);
        QVERIFY(!few.converged && few.iterations == 3 && few.residual > 1e-14);
    }

    void theMachinesMemoryIsKnown()
    {
        QVERIFY2(rf::physicalMemory() > 1e9, qPrintable(QString::number(rf::physicalMemory())));
    }
};

QTEST_MAIN(TestRf25Fast)
#include "test_rf25_fast.moc"
