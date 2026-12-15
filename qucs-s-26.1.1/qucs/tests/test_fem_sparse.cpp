/*
 * The multiphysics solver's sparse direct factorizations (fem_sparse.h):
 * Accelerate's LU (macOS 26) and Cholesky where there are, MUMPS's and
 * STRUMPACK's where the build has them (each skipped, saying so, where it
 * has not), Eigen's elsewhere, below a size and when asked - each solving
 * what Eigen's does, a pattern changing between factorizations, a singular
 * matrix said, one singular to rounding too, the solver chosen and said.
 */
#include "fem_problem.h"
#include "fem_sparse.h"

#include <Eigen/SparseLU>

#include <QElapsedTimer>
#include <QtTest>

#include <algorithm>
#include <complex>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

using namespace qucs_s::fem;

namespace {

/// A convection-diffusion on an m by m grid, two unknowns a node coupled:
/// unsymmetric, as the semiconductors' are; \a shift on its diagonal.
template <typename Scalar> Eigen::SparseMatrix<Scalar> grid(int m, Scalar shift = Scalar(0), int extra = 0)
{
    const int n = 2 * m * m;
    std::vector<Eigen::Triplet<Scalar>> t;
    auto id = [m](int i, int j) { return i * m + j; };
    for (int i = 0; i < m; ++i)
        for (int j = 0; j < m; ++j)
            for (int c = 0; c < 2; ++c) {
                const int r = 2 * id(i, j) + c;
                t.emplace_back(r, r, Scalar(4.2 + c) + shift);
                t.emplace_back(r, 2 * id(i, j) + 1 - c, Scalar(0.3));
                if (i > 0) t.emplace_back(r, 2 * id(i - 1, j) + c, Scalar(-1.3));
                if (i < m - 1) t.emplace_back(r, 2 * id(i + 1, j) + c, Scalar(-0.7));
                if (j > 0) t.emplace_back(r, 2 * id(i, j - 1) + c, Scalar(-1.1));
                if (j < m - 1) t.emplace_back(r, 2 * id(i, j + 1) + c, Scalar(-0.9));
            }
    // (An entry the other's pattern has not: a far coupling, one way or the
    // other.)
    if (extra == 1) t.emplace_back(0, n - 1, Scalar(0.25));
    if (extra == 2) t.emplace_back(n - 1, 0, Scalar(0.25));
    Eigen::SparseMatrix<Scalar> a(n, n);
    a.setFromTriplets(t.begin(), t.end());
    a.makeCompressed();
    return a;
}

bool slowBuild()
{
    // (QUCS_TEST_SLOW: a slow build's path in any, to check it quickly.)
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

/// An m by m grid's Laplacian: \a floating, no value set anywhere (each
/// node's diagonal its neighbours' count: singular, the constant its null
/// vector - a potential left floating); else 4.01 on it (sound). \a scaled:
/// D A D, D from 1e-3 to 1e3 (a sound matrix badly scaled).
Eigen::SparseMatrix<double> laplacian(int m, bool floating, bool scaled = false)
{
    const int n = m * m;
    std::vector<Eigen::Triplet<double>> t;
    auto d = [scaled](int k) { return scaled ? std::pow(10.0, double(k % 7) - 3) : 1.0; };
    for (int i = 0; i < m; ++i)
        for (int j = 0; j < m; ++j) {
            const int p = i * m + j;
            int neighbours = 0;
            auto link = [&](int q) {
                t.emplace_back(p, q, -d(p) * d(q));
                ++neighbours;
            };
            if (i > 0) link(p - m);
            if (i < m - 1) link(p + m);
            if (j > 0) link(p - 1);
            if (j < m - 1) link(p + 1);
            t.emplace_back(p, p, (floating ? double(neighbours) : 4.01) * d(p) * d(p));
        }
    Eigen::SparseMatrix<double> a(n, n);
    a.setFromTriplets(t.begin(), t.end());
    a.makeCompressed();
    return a;
}

/// A Helmholtz operator on an m by m grid: the Laplacian less \a k2 (so
/// indefinite), a loss on its edge - complex symmetric, not Hermitian: a
/// full-wave system's kind.
Eigen::SparseMatrix<std::complex<double>> helmholtz(int m, double k2)
{
    using cd = std::complex<double>;
    const int n = m * m;
    std::vector<Eigen::Triplet<cd>> t;
    for (int i = 0; i < m; ++i)
        for (int j = 0; j < m; ++j) {
            const int p = i * m + j;
            const bool edge = i == 0 || j == 0 || i == m - 1 || j == m - 1;
            t.emplace_back(p, p, cd(4.0 - k2, edge ? 0.7 : 0.0));
            if (i > 0) t.emplace_back(p, p - m, cd(-1.0));
            if (i < m - 1) t.emplace_back(p, p + m, cd(-1.0));
            if (j > 0) t.emplace_back(p, p - 1, cd(-1.0));
            if (j < m - 1) t.emplace_back(p, p + 1, cd(-1.0));
        }
    Eigen::SparseMatrix<cd> a(n, n);
    a.setFromTriplets(t.begin(), t.end());
    a.makeCompressed();
    return a;
}

/// A 3D grid's operator, m by m by m, the 7-point Laplacian: 6.01 on its
/// diagonal (symmetric positive definite), or 6 less \a k2 with a loss on
/// its faces (\a complex: complex symmetric, indefinite - a full-wave
/// system's kind).
template <typename Scalar> Eigen::SparseMatrix<Scalar> grid3(int m, double k2 = -0.01)
{
    const int n = m * m * m;
    std::vector<Eigen::Triplet<Scalar>> t;
    t.reserve(std::size_t(n) * 7);
    auto id = [m](int i, int j, int k) { return (i * m + j) * m + k; };
    for (int i = 0; i < m; ++i)
        for (int j = 0; j < m; ++j)
            for (int k = 0; k < m; ++k) {
                const int p = id(i, j, k);
                const bool face = i == 0 || j == 0 || k == 0 || i == m - 1 || j == m - 1 || k == m - 1;
                Scalar d = Scalar(6.0 - k2);
                if constexpr (!std::is_same_v<Scalar, double>) d += Scalar(0, face ? 0.7 : 0.0);
                t.emplace_back(p, p, d);
                if (i > 0) t.emplace_back(p, id(i - 1, j, k), Scalar(-1));
                if (i < m - 1) t.emplace_back(p, id(i + 1, j, k), Scalar(-1));
                if (j > 0) t.emplace_back(p, id(i, j - 1, k), Scalar(-1));
                if (j < m - 1) t.emplace_back(p, id(i, j + 1, k), Scalar(-1));
                if (k > 0) t.emplace_back(p, id(i, j, k - 1), Scalar(-1));
                if (k < m - 1) t.emplace_back(p, id(i, j, k + 1), Scalar(-1));
            }
    Eigen::SparseMatrix<Scalar> a(n, n);
    a.setFromTriplets(t.begin(), t.end());
    a.makeCompressed();
    return a;
}

/// A library of the choice's: MUMPS's or STRUMPACK's.
struct Library {
    DirectSolver solver = DirectSolver::Mumps;
    Backend backend = Backend::Mumps;
    const char* fromVariable = "QUCS_FEM_MUMPS_FROM";
    QString hindrance;   // (empty: in this build)
};
Library library(int solver)
{
    Library l;
    l.solver = DirectSolver(solver);
    if (l.solver == DirectSolver::Strumpack) {
        l.backend = Backend::Strumpack;
        l.fromVariable = "QUCS_FEM_STRUMPACK_FROM";
        l.hindrance = strumpackHindrance();
    } else {
        l.hindrance = mumpsHindrance();
    }
    return l;
}

/// The choice put back at the end of a test, whatever happens in it.
struct ChoiceReset {
    ~ChoiceReset()
    {
        setDirectSolver(DirectSolver::Automatic);
        qunsetenv("QUCS_FEM_MUMPS_FROM");
        qunsetenv("QUCS_FEM_STRUMPACK_FROM");
    }
};

template <typename Scalar> double residual(const Eigen::SparseMatrix<Scalar>& a, const Eigen::Matrix<Scalar, Eigen::Dynamic, 1>& x,
                                           const Eigen::Matrix<Scalar, Eigen::Dynamic, 1>& b)
{
    return (a * x - b).norm() / b.norm();
}

} // namespace

class TestFemSparse : public QObject
{
    Q_OBJECT

private slots:
    void init()
    {
        qunsetenv("QUCS_FEM_SOLVER");
        qunsetenv("QUCS_FEM_ACCELERATE_FROM");
        qunsetenv("QUCS_FEM_MUMPS_FROM");
        qunsetenv("QUCS_FEM_STRUMPACK_FROM");
    }
    void cleanupTestCase() { init(); }

    // Its LU on each backend: a real and a complex system solved to 1e-12;
    // Accelerate's where there is one (macOS 15.5) from the size it is
    // asked from - 20 000 unknowns by default, Eigen's below -, Eigen's
    // when QUCS_FEM_SOLVER=eigen.
    void theLuOnEachBackend()
    {
        const ChoiceReset reset;   // (Accelerate chosen below: put back where a check fails too.)
        qInfo("Accelerate's LU here: %s (the direct solver: %s)", acceleratedLu() ? "yes" : "no", qPrintable(directSolverName()));
        // (By default from 20 000 unknowns: 3200 Eigen's.)
        QCOMPARE(acceleratedFrom(), 20000);
        {
            SparseLu<double> lu;
            lu.compute(grid<double>(40));
            QVERIFY(!lu.accelerated());
        }
        // One factorized many times with its pattern (a Newton's): from
        // 1000 unknowns - not one of many at once, Eigen's side by side.
        QCOMPARE(acceleratedFromOften(), 1000);
        for (const int m : {20, 30})   // (800 and 1800 unknowns)
            for (const bool atOnce : {false, true}) {
                SparseLu<double> lu;
                lu.setFactorizedOften(true);
                lu.setManyAtOnce(atOnce);
                const auto a = grid<double>(m);
                lu.compute(a);
                QCOMPARE(lu.info(), Eigen::Success);
                QCOMPARE(lu.accelerated(), acceleratedLu() && a.rows() >= 1000 && !atOnce);
                const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
                QVERIFY(residual(a, lu.solve(b), b) < 1e-12);
            }
        // Its threshold the others' too: QUCS_FEM_ACCELERATE_FROM over it,
        // Accelerate chosen from 0.
        for (const char* from : {"20000", "0", "chosen"}) {
            init();
            const bool chosen = QByteArray(from) == "chosen";
            if (chosen)
                setDirectSolver(DirectSolver::Accelerate);
            else
                qputenv("QUCS_FEM_ACCELERATE_FROM", from);
            const int expected = chosen ? 0 : QByteArray(from).toInt();
            QCOMPARE(acceleratedFromOften(), expected);
            for (const int m : {20, 30}) {
                SparseLu<double> lu;
                lu.setFactorizedOften(true);
                const auto a = grid<double>(m);
                lu.compute(a);
                QCOMPARE(lu.info(), Eigen::Success);
                QVERIFY2(lu.accelerated() == (acceleratedLu() && a.rows() >= expected),
                         qPrintable(QStringLiteral("%1, %2 unknowns").arg(QLatin1String(from)).arg(a.rows())));
                const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
                QVERIFY(residual(a, lu.solve(b), b) < 1e-12);
            }
            setDirectSolver(DirectSolver::Automatic);
        }
        for (const char* from : {"0", "100000", "eigen"}) {
            init();
            if (QByteArray(from) == "eigen") {
                qputenv("QUCS_FEM_SOLVER", "eigen");
                qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
            } else {
                qputenv("QUCS_FEM_ACCELERATE_FROM", from);
            }
            const bool accelerate = acceleratedLu() && QByteArray(from) == "0";
            {
                const auto a = grid<double>(40);
                SparseLu<double> lu;
                lu.analyzePattern(a);
                lu.factorize(a);
                QCOMPARE(lu.info(), Eigen::Success);
                QCOMPARE(lu.accelerated(), accelerate);
                const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
                const double r = residual(a, lu.solve(b), b);
                QVERIFY2(r < 1e-12, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(from)).arg(r)));
            }
            {
                using cd = std::complex<double>;
                const auto a = grid<cd>(40, cd(0.2, 1.7));
                SparseLu<cd> lu;
                lu.compute(a);
                QCOMPARE(lu.info(), Eigen::Success);
                QCOMPARE(lu.accelerated(), accelerate);
                const Eigen::VectorXcd b = Eigen::VectorXcd::Random(a.rows());
                const double r = residual(a, lu.solve(b), b);
                QVERIFY2(r < 1e-12, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(from)).arg(r)));
            }
        }
    }

    // One pattern, its values dominant on the diagonal and then weak there
    // (0.05 against the -1.3 beside it, under the pivot tolerance of a
    // tenth), as a k-epsilon flow's later Newton Jacobians are: each
    // factorized afresh, the weak values' solve asking for a workspace of
    // their own. Accelerate's SparseRefactor keeps the storage of the one
    // before, delayed pivots' with it, and a solve after values that
    // needed more of it stopped the program (SIGSEGV).
    void valuesThatPivotMoreAreFactorizedAfresh()
    {
        setDirectSolver(DirectSolver::Accelerate);
        const struct Reset {
            ~Reset() { setDirectSolver(DirectSolver::Automatic); }
        } reset;
        qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
        const auto strong = grid<double>(40), weak = grid<double>(40, -4.15);
        SparseLu<double> lu;
        lu.analyzePattern(strong);
        if (!lu.accelerated()) QSKIP("Accelerate's LU is not in this build or on this macOS");
        const Eigen::VectorXd rhs = Eigen::VectorXd::LinSpaced(strong.rows(), -1, 2);
        const int before = acceleratedLuFactorizationsMade();
        int made = 0;
        long workspace[2] = {0, 0};
        for (const auto* m : {&strong, &weak, &strong, &weak, &weak}) {
            lu.factorize(*m);
            ++made;
            QCOMPARE(lu.info(), Eigen::Success);
            QVERIFY(lu.accelerated());
            const double r = residual(*m, Eigen::VectorXd(lu.solve(rhs)), rhs);
            // (The weak values' residual some 1.5e-8: factorize's own check
            // is 1e-6.)
            QVERIFY2(r < 1e-6, qPrintable(QString::number(r)));
            QCOMPARE(acceleratedLuFactorizationsMade() - before, made);
            // (Each its own values' workspace, the weak values' the larger;
            // refactorized, the one before's.)
            long& kept = workspace[m == &weak ? 1 : 0];
            if (kept == 0) kept = lu.solveWorkspace();
            QCOMPARE(lu.solveWorkspace(), kept);
        }
        QVERIFY2(workspace[1] > workspace[0], qPrintable(QStringLiteral("%1 against %2").arg(workspace[1]).arg(workspace[0])));
        QCOMPARE(lu.analyses(), 1);
    }

    // Accelerate's factorizations of a pattern grown slow - over ten times
    // its quickest and 30 s (a k-epsilon flow's later Jacobians: 0.03 s at
    // first, then minutes each) - Eigen's LU factorizes it from the next
    // on, solved as well, where it is asked for (setEigenWhenSlow(): a 2D
    // flow's; a 3D model's Eigen LU is far slower). Here any after the
    // first is slow (QUCS_FEM_ACCELERATE_SLOW "0,0"); by default none of
    // these.
    void slowFactorizationsTurnToEigen_data()
    {
        QTest::addColumn<QByteArray>("slow");
        QTest::addColumn<bool>("asked");
        QTest::addColumn<bool>("turns");
        QTest::newRow("by default") << QByteArray() << true << false;
        QTest::newRow("any after the first") << QByteArray("0,0") << true << true;
        QTest::newRow("not asked for") << QByteArray("0,0") << false << false;
        QTest::newRow("NaN: the default") << QByteArray("0,nan") << true << false;
        QTest::newRow("no seconds: the default") << QByteArray("1") << true << false;
    }
    void slowFactorizationsTurnToEigen()
    {
        QFETCH(QByteArray, slow);
        QFETCH(bool, asked);
        QFETCH(bool, turns);
        setDirectSolver(DirectSolver::Accelerate);
        const struct Reset {
            ~Reset()
            {
                setDirectSolver(DirectSolver::Automatic);
                qunsetenv("QUCS_FEM_ACCELERATE_SLOW");
            }
        } reset;
        qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
        const auto strong = grid<double>(40), weak = grid<double>(40, -4.15);
        const Eigen::VectorXd rhs = Eigen::VectorXd::LinSpaced(strong.rows(), -1, 2);
        {
            qputenv("QUCS_FEM_ACCELERATE_SLOW", slow);
            SparseLu<double> lu;
            // (Off unless asked for.)
            if (asked) lu.setEigenWhenSlow(true);
            lu.analyzePattern(strong);
            if (!lu.accelerated()) QSKIP("Accelerate's LU is not in this build or on this macOS");
            const SolverUse before = solverUse();
            int i = 0;
            for (const auto* m : {&strong, &weak, &strong, &weak}) {
                lu.factorize(*m);
                QCOMPARE(lu.info(), Eigen::Success);
                // (Slow from the second; Eigen's from the third.)
                const bool eigen = turns && i >= 2;
                QVERIFY2(lu.accelerated() == !eigen, qPrintable(QStringLiteral("factorization %1").arg(i)));
                QCOMPARE(lu.backend(), eigen ? Backend::Eigen : Backend::Accelerate);
                const double r = residual(*m, Eigen::VectorXd(lu.solve(rhs)), rhs);
                QVERIFY2(r < 1e-6, qPrintable(QString::number(r)));
                ++i;
            }
            const SolverUse after = solverUse();
            QCOMPARE(after.accelerateLu - before.accelerateLu, (long long)(turns ? 2 : 4));
            QCOMPARE(after.eigenLu - before.eigenLu, (long long)(turns ? 2 : 0));
            // (Its pattern analysed again for Eigen's.)
            QCOMPARE(lu.analyses(), turns ? 2 : 1);
            // Analysed again, its quickest and its slowness forgotten:
            // Accelerate's again, and slow only from its own second.
            for (int again = 0; again < 2; ++again) {
                lu.analyzePattern(strong);
                for (const auto* m : {&strong, &weak}) {
                    lu.factorize(*m);
                    QCOMPARE(lu.info(), Eigen::Success);
                    QVERIFY2(lu.accelerated(), "analysed again");
                }
            }
        }
    }

    // The limits themselves, each factorization's seconds the test's: slow
    // past ten times the quickest so far - not the latest - and past 30 s
    // whatever the quickest.
    void theSlowLimits_data()
    {
        QTest::addColumn<QList<double>>("seconds");
        QTest::addColumn<int>("slowAt");   // -1: none
        QTest::newRow("under 30 s") << QList<double>{1, 29, 29} << -1;
        QTest::newRow("past 30 s") << QList<double>{1, 31} << 1;
        QTest::newRow("under ten times") << QList<double>{10, 99, 99} << -1;
        QTest::newRow("past ten times") << QList<double>{10, 101} << 1;
        QTest::newRow("the quickest, not the latest") << QList<double>{4, 3.5, 5, 39} << 3;
        QTest::newRow("the quickest, not the first") << QList<double>{4, 3.5, 39} << 2;
    }
    void theSlowLimits()
    {
        QFETCH(QList<double>, seconds);
        QFETCH(int, slowAt);
        setDirectSolver(DirectSolver::Accelerate);
        int at = 0;
        setAcceleratedLuSecondsForTests([&] { return at < seconds.size() ? seconds[at] : 0.0; });
        const struct Reset {
            ~Reset()
            {
                setDirectSolver(DirectSolver::Automatic);
                setAcceleratedLuSecondsForTests({});
            }
        } reset;
        qunsetenv("QUCS_FEM_ACCELERATE_SLOW");
        qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
        const auto a = grid<double>(20);
        SparseLu<double> lu;
        lu.setEigenWhenSlow(true);
        lu.analyzePattern(a);
        if (!lu.accelerated()) QSKIP("Accelerate's LU is not in this build or on this macOS");
        const Eigen::VectorXd rhs = Eigen::VectorXd::LinSpaced(a.rows(), -1, 2);
        for (at = 0; at <= seconds.size(); ++at) {
            lu.factorize(a);
            QCOMPARE(lu.info(), Eigen::Success);
            // (Eigen's from the one after the slow one.)
            const bool eigen = slowAt >= 0 && at > slowAt;
            QVERIFY2(lu.accelerated() == !eigen, qPrintable(QStringLiteral("factorization %1").arg(at)));
            QVERIFY(residual(a, Eigen::VectorXd(lu.solve(rhs)), rhs) < 1e-10);
        }
    }

    // Factorized again with another pattern - an entry more, then fewer
    // (a Newton's Jacobian whose entries come and go): solved as each is,
    // on each backend. Accelerate's refactorization wants the pattern
    // analysed: the union is analysed, a pattern within it factorized
    // there. Eigen's LU wants the pattern it analysed: another analysed
    // again. (Given another, Eigen's wrote past its arrays - a heap
    // overflow under CI's sanitizers, a SIGSEGV on macOS 15: the backend
    // where Accelerate's LU is not, never run on a Mac where it is.)
    void aPatternThatChanges_data()
    {
        QTest::addColumn<int>("backend");
        QTest::newRow("Eigen's") << int(DirectSolver::Eigen);
        QTest::newRow("the platform's") << int(DirectSolver::Automatic);
    }
    void aPatternThatChanges()
    {
        QFETCH(int, backend);
        setDirectSolver(DirectSolver(backend));
        const struct Reset {
            ~Reset() { setDirectSolver(DirectSolver::Automatic); }
        } reset;
        qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
        const auto a = grid<double>(30), b = grid<double>(30, 0.5, 1), c = grid<double>(30, 1.0, 2);
        SparseLu<double> lu;
        lu.analyzePattern(a);
        const Eigen::VectorXd rhs = Eigen::VectorXd::Random(a.rows());
        for (const auto* m : {&a, &b, &c, &b, &c, &a}) {
            lu.factorize(*m);
            QCOMPARE(lu.info(), Eigen::Success);
            const double r = residual(*m, lu.solve(rhs), rhs);
            QVERIFY2(r < 1e-12, qPrintable(QString::number(r)));
        }
        // (Analysed three times - a, a and b's union, and with c's; b, c and
        // a within it after -, Accelerate's and Eigen's alike. Analysed at
        // each change - five here -, an analysis was eight factorizations'
        // time; Eigen's was so till 2026-10-17.)
        QCOMPARE(lu.analyses(), 3);
        // Another of the same pattern - a problem made again, a sweep's next
        // point -: its analysis the cache's, none made.
        if (lu.accelerated()) {
            const int before = acceleratedAnalysesMade();
            SparseLu<double> again;
            again.analyzePattern(a);
            again.factorize(a);
            QCOMPARE(again.info(), Eigen::Success);
            QCOMPARE(acceleratedAnalysesMade(), before);
            QVERIFY(residual(a, again.solve(rhs), rhs) < 1e-12);
        } else if (lu.backend() == Backend::Eigen) {
            // Eigen's: COLAMD's ordering kept, as Accelerate's analysis is -
            // a second of a pattern takes none - and the answer to the bit
            // Eigen's own LU's, COLAMD's ordering made fresh.
            const auto e = grid<double>(26, 0.25, 1);
            const Eigen::VectorXd r = Eigen::VectorXd::LinSpaced(e.rows(), -1, 2);
            SparseLu<double> first, second;
            first.compute(e);
            const int made = colamdOrderingsMade();
            second.compute(e);
            QCOMPARE(second.info(), Eigen::Success);
            QCOMPARE(colamdOrderingsMade(), made);
            Eigen::SparseLU<Eigen::SparseMatrix<double>> own;
            own.compute(e);
            QCOMPARE(own.info(), Eigen::Success);
            const Eigen::VectorXd x = second.solve(r), y = own.solve(r);
            // (Exactly: QCOMPARE takes a double within a part in 1e12 of
            //  nought as nought, and another ordering's answer is 1e-14 off.)
            const double off = (x - y).cwiseAbs().maxCoeff();
            QVERIFY2(off == 0.0, qPrintable(QString::number(off)));
            QVERIFY(residual(e, x, r) < 1e-12);
        }
        // Another size: analysed again.
        const auto d = grid<double>(20);
        lu.factorize(d);
        QCOMPARE(lu.info(), Eigen::Success);
        const Eigen::VectorXd ones = Eigen::VectorXd::Ones(d.rows());
        QVERIFY(residual(d, lu.solve(ones), ones) < 1e-12);
    }

    // Analysed and factorized on several threads at once - a sweep's points
    // solved at once: Accelerate's symbolic LU at once on several threads
    // stopped the program (a SIGSEGV in libSparse); one analysis at a time,
    // each solved to 1e-12.
    void onThreadsAtOnce()
    {
        qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
        std::vector<double> worst(8, 1.0);
        std::vector<std::thread> pool;
        for (int k = 0; k < 8; ++k)
            pool.emplace_back([k, &worst] {
                double w = 0;
                for (int m : {30, 34, 30, 38}) {
                    const auto a = grid<double>(m, 0.1 * k);
                    SparseLu<double> lu;
                    lu.compute(a);
                    const Eigen::VectorXd b = Eigen::VectorXd::Ones(a.rows());
                    w = std::max(w, lu.info() == Eigen::Success ? residual(a, lu.solve(b), b) : 1.0);
                }
                worst[std::size_t(k)] = w;
            });
        for (std::thread& t : pool) t.join();
        for (double w : worst) QVERIFY2(w < 1e-12, qPrintable(QString::number(w)));
    }

    // A singular matrix: said (info, a message) - not a stop of the program
    // (Accelerate's parameter errors stop it without a callback).
    void aSingularMatrixIsSaid()
    {
        for (const char* from : {"0", "eigen"}) {
            init();
            if (QByteArray(from) == "eigen") qputenv("QUCS_FEM_SOLVER", "eigen");
            else qputenv("QUCS_FEM_ACCELERATE_FROM", from);
            auto a = grid<double>(20);
            // (A row and a column of noughts.)
            for (int j = 0; j < a.cols(); ++j)
                for (Eigen::SparseMatrix<double>::InnerIterator it(a, j); it; ++it)
                    if (it.row() == 7 || it.col() == 7) it.valueRef() = 0;
            SparseLu<double> lu;
            lu.compute(a);
            QVERIFY2(lu.info() != Eigen::Success, from);
            QVERIFY2(!lu.lastErrorMessage().empty(), from);
            // (Solved all the same: no number - Accelerate's had solved it
            // finite, a residual of 0.035, said factorized.)
            QVERIFY(!lu.solve(Eigen::VectorXd::Ones(a.rows())).allFinite());
            qInfo("singular, %s: %s", from, lu.lastErrorMessage().c_str());
        }
    }

    // One of many solved at once, each on a thread of its own (the array
    // scan's cells): Accelerate's LU from 50 000 unknowns, not 20 000 - its
    // LUs one after another slower below that than Eigen's on their threads
    // together (the update check of 48d5fa8, 4: a scan of 21k-unknown cells
    // three times so). The environment's size and the choice of
    // Accelerate over it.
    void manyAtOnceFromFiftyThousand()
    {
        init();
        QCOMPARE(acceleratedFromAtOnce(), 50000);
        const auto a = grid<double>(123);   // (30 258 unknowns)
        for (bool many : {false, true}) {
            SparseLu<double> lu;
            lu.setManyAtOnce(many);
            lu.compute(a);
            QCOMPARE(lu.info(), Eigen::Success);
            QCOMPARE(lu.accelerated(), acceleratedLu() && !many);
            const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
            QVERIFY(residual(a, lu.solve(b), b) < 1e-12);
        }
        qputenv("QUCS_FEM_ACCELERATE_FROM", "100");
        QCOMPARE(acceleratedFromAtOnce(), 100);
        init();
        setDirectSolver(DirectSolver::Accelerate);
        QCOMPARE(acceleratedFromAtOnce(), 0);
        setDirectSolver(DirectSolver::Automatic);
        QCOMPARE(acceleratedFromAtOnce(), 50000);
    }

    // The solver chosen (Multiphysics > Settings…) and the environment's
    // over it; each factorization counted by its solver, a step's said.
    void theSolverChosen()
    {
        init();
        setDirectSolver(DirectSolver::Eigen);
        QVERIFY(directSolver() == DirectSolver::Eigen);
        QVERIFY(!acceleratedLu() && !acceleratedCholesky());
        QCOMPARE(acceleratedFrom(), 20000);
        SolverUse before = solverUse();
        {
            // (Accelerate's size made 100 unknowns: Eigen's chosen still)
            qputenv("QUCS_FEM_ACCELERATE_FROM", "100");
            SparseLu<double> lu;
            lu.compute(grid<double>(10));
            QVERIFY(!lu.accelerated());
            qunsetenv("QUCS_FEM_ACCELERATE_FROM");
        }
        QCOMPARE(solverUseText(before, solverUse()), QStringLiteral("Eigen's LU"));
        setDirectSolver(DirectSolver::Accelerate);
        QCOMPARE(acceleratedFrom(), 0);
        QCOMPARE(acceleratedLu(), acceleratedLuHindrance().isEmpty());
        qInfo("Accelerate's LU here: %s", acceleratedLu() ? "yes" : qPrintable(acceleratedLuHindrance()));
        before = solverUse();
        {
            SparseLu<double> lu;
            lu.compute(grid<double>(10));   // (200: any size, asked)
            QCOMPARE(lu.accelerated(), acceleratedLu());
            SparseCholesky c;
            const auto a = laplacian(20, false);
            c.analyzePattern(a);
            c.factorize(a);
            QCOMPARE(c.info(), Eigen::Success);
        }
        const QString used = solverUseText(before, solverUse());
        QVERIFY2(used.contains(acceleratedLu() ? QStringLiteral("Accelerate's LU") : QStringLiteral("Eigen's LU")), qPrintable(used));
        if (accelerateInBuild()) QVERIFY2(used.contains(QStringLiteral("Accelerate's Cholesky")), qPrintable(used));
        // The environment over the choice, both ways.
        qputenv("QUCS_FEM_SOLVER", "eigen");
        QVERIFY(directSolver() == DirectSolver::Eigen && !acceleratedCholesky());
        setDirectSolver(DirectSolver::Eigen);
        qputenv("QUCS_FEM_SOLVER", "accelerate");
        QVERIFY(directSolver() == DirectSolver::Accelerate);
        QCOMPARE(acceleratedFrom(), 0);
        qputenv("QUCS_FEM_SOLVER", "auto");
        QVERIFY(directSolver() == DirectSolver::Automatic);
        QCOMPARE(acceleratedFrom(), 20000);
        init();
        setDirectSolver(DirectSolver::Automatic);
        QCOMPARE(solverUseText(solverUse(), solverUse()), QString());
    }

    // A matrix singular to rounding (a grid's Laplacian, no value set: a
    // potential left floating): its Cholesky refuses it, and so does an LU
    // asked to check (a PDE's, a linear system's), on either backend - an
    // LU not asked (a semiconductor's) solves it, as before; a linear system
    // says it singular rather than solve it (Eigen's LDLT had, 1e9 off), its
    // conjugate gradients stopping where they stall (an hour, before). A
    // sound one scaled from 1e-3 to 1e3 is solved by each.
    void singularToRounding()
    {
        // (A sanitized build: a grid of 50 - the 160's conjugate gradients
        // took 229 s there.)
        const int m = slowBuild() ? 50 : 160;
        const auto floating = laplacian(m, true), sound = laplacian(m, false, true);
        Eigen::VectorXd b = Eigen::VectorXd::Zero(floating.rows());
        b[17] = 1;   // (a charge: no solution, any constant added)
        for (DirectSolver solver : {DirectSolver::Eigen, DirectSolver::Accelerate, DirectSolver::Mumps, DirectSolver::Strumpack}) {
            init();
            // (MUMPS's and STRUMPACK's where the build has them, at every
            // size.)
            if (solver == DirectSolver::Mumps && !mumpsInBuild()) continue;
            if (solver == DirectSolver::Strumpack && !strumpackInBuild()) continue;
            qputenv("QUCS_FEM_MUMPS_FROM", "0");
            qputenv("QUCS_FEM_STRUMPACK_FROM", "0");
            setDirectSolver(solver);
            const char* which = solver == DirectSolver::Eigen        ? "Eigen"
                                : solver == DirectSolver::Accelerate ? "Accelerate"
                                : solver == DirectSolver::Mumps      ? "MUMPS"
                                                                     : "STRUMPACK";
            SparseCholesky c;
            c.analyzePattern(floating);
            c.factorize(floating);
            QVERIFY2(c.info() != Eigen::Success, which);
            if (c.singularToRounding()) QVERIFY2(QString::fromStdString(c.lastErrorMessage()).contains(QStringLiteral("singular to rounding")), which);
            c.factorize(sound);
            QVERIFY2(c.info() == Eigen::Success && !c.singularToRounding(), which);
            QVERIFY(residual(sound, c.solve(b), b) < 1e-10);
            SparseLu<double> checked;
            checked.setSingularChecked(true);
            checked.compute(floating);
            QVERIFY2(checked.info() != Eigen::Success, which);
            qInfo("%s: floating, %s", which, checked.lastErrorMessage().c_str());
            checked.compute(sound);
            QVERIFY2(checked.info() == Eigen::Success, which);
            QVERIFY(residual(sound, checked.solve(b), b) < 1e-10);
            SparseLu<double> unchecked;
            unchecked.compute(floating);
            if (solver == DirectSolver::Eigen || (solver == DirectSolver::Accelerate && !acceleratedLu()))
                QVERIFY2(unchecked.info() == Eigen::Success, which);
            // The linear system: said singular, not solved.
            detail::LinearSystem system;
            system.setPattern(m * m, [m](const std::function<void(const int*, int)>& element) {
                for (int i = 0; i < m; ++i)
                    for (int j = 0; j < m; ++j) {
                        const int p = i * m + j;
                        if (j + 1 < m) {
                            const int pair[2] = {p, p + 1};
                            element(pair, 2);
                        }
                        if (i + 1 < m) {
                            const int pair[2] = {p, p + m};
                            element(pair, 2);
                        }
                    }
            });
            for (int j = 0; j < floating.outerSize(); ++j)
                for (Eigen::SparseMatrix<double>::InnerIterator it(floating, j); it; ++it) system.add(int(it.row()), j, it.value());
            QString error;
            // (said by its Cholesky: no LU made after)
            const SolverUse before = solverUse();
            QVERIFY2(!system.factorize(true, QStringLiteral("auto"), 1e-6, QStringLiteral("Floating"), nullptr, &error), which);
            QVERIFY2(error.contains(QStringLiteral("the matrix is singular")), qPrintable(error));
            // (STRUMPACK's Cholesky its LU: that one alone.)
            const SolverUse after = solverUse();
            QVERIFY2(solver == DirectSolver::Strumpack ? solverUseText(before, after) == QStringLiteral("STRUMPACK's LU") && after.strumpackLu == before.strumpackLu + 1
                                                       : !solverUseText(before, after).contains(QStringLiteral("LU")),
                     qPrintable(solverUseText(before, after)));
            qInfo("%s: %s", which, qPrintable(error));
            // Singular and indefinite (the floating grid beside -1 on a
            // diagonal): its Cholesky fails by its sign, its LU says it.
            {
                detail::LinearSystem both;
                const int n = m * m;
                both.setPattern(2 * n, [m, n](const std::function<void(const int*, int)>& element) {
                    for (int i = 0; i < m; ++i)
                        for (int j = 0; j < m; ++j) {
                            const int p = i * m + j;
                            if (j + 1 < m) {
                                const int pair[2] = {p, p + 1};
                                element(pair, 2);
                            }
                            if (i + 1 < m) {
                                const int pair[2] = {p, p + m};
                                element(pair, 2);
                            }
                            const int one[1] = {n + p};
                            element(one, 1);
                        }
                });
                for (int j = 0; j < floating.outerSize(); ++j)
                    for (Eigen::SparseMatrix<double>::InnerIterator it(floating, j); it; ++it) both.add(int(it.row()), j, it.value());
                for (int k = 0; k < n; ++k) both.add(n + k, n + k, -1.0);
                QString why;
                QVERIFY2(!both.factorize(true, QStringLiteral("auto"), 1e-6, QStringLiteral("Indefinite"), nullptr, &why), which);
                QVERIFY2(why.contains(QStringLiteral("singular to rounding")), qPrintable(why));
            }
            // Its conjugate gradients: stopped where they stall.
            QElapsedTimer clock;
            clock.start();
            QStringList log;
            error.clear();
            if (system.factorize(true, QStringLiteral("iterative"), 1e-6, QStringLiteral("Floating"), &log, &error)) {
                Eigen::VectorXd x;
                QVERIFY(!system.solve(b, x, QStringLiteral("Floating"), &error));
                QVERIFY2(error.contains(QStringLiteral("stalled")), qPrintable(error));
            } else {
                QVERIFY2(error.contains(QStringLiteral("the matrix is singular")), qPrintable(error));
            }
            qInfo("%s, iterative: %s (%lld ms)", which, qPrintable(error), clock.elapsed());
            QVERIFY(clock.elapsed() < 60000);
        }
        init();
        setDirectSolver(DirectSolver::Automatic);
    }

    // Accelerate's LDLT keeps the last pattern's analysis, and takes it for
    // that pattern alone: a grid's operator, and the same numbered in
    // another order - as many unknowns, as many entries, another pattern -;
    // a band of each unknown and the next, and of each and the one after
    // - as many in each column too, in other rows -; two saddle points
    // whose lower triangles hold the same rows, one after another, in
    // other columns - only where each column starts tells them apart -;
    // each analysed for itself, each solved; each again, its own taken.
    // Real and complex.
    void anAnalysisIsKeptForItsPatternAlone()
    {
        if (!accelerateInBuild()) QSKIP("no Accelerate in this build");
        const ChoiceReset reset;
        setDirectSolver(DirectSolver::Accelerate);
        const int m = 30, n = m * m;
        Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, int> order(n);
        for (int i = 0; i < n; ++i) order.indices()[i] = int((std::int64_t(i) * 7919) % n);   // (7919 prime to 900)
        const Eigen::SparseMatrix<double> a = laplacian(m, false);
        Eigen::SparseMatrix<double> b;
        b = a.twistedBy(order);
        const Eigen::SparseMatrix<std::complex<double>> ac = helmholtz(m, 0.5);
        Eigen::SparseMatrix<std::complex<double>> bc;
        bc = ac.twistedBy(order);
        QCOMPARE(Eigen::SparseMatrix<double>(b.triangularView<Eigen::Lower>()).nonZeros(),
                 Eigen::SparseMatrix<double>(a.triangularView<Eigen::Lower>()).nonZeros());
        // (Each column's entry below the diagonal one row down, or two -
        //  the next to last's one.)
        const auto band = [&](int skip) {
            std::vector<Eigen::Triplet<double>> t;
            for (int j = 0; j < n; ++j) {
                t.emplace_back(j, j, 4.0);
                const int i = j + (j + skip < n ? skip : 1);
                if (i < n) {
                    t.emplace_back(i, j, -1.0);
                    t.emplace_back(j, i, -1.0);
                }
            }
            Eigen::SparseMatrix<double> m(n, n);
            m.setFromTriplets(t.begin(), t.end());
            return m;
        };
        const Eigen::SparseMatrix<double> c = band(1), d = band(2);
        const Eigen::SparseMatrix<std::complex<double>> cc = c.cast<std::complex<double>>(), dc = d.cast<std::complex<double>>();
        // (Blocks of four, their lower triangles' columns rows {0, 1, 3},
        //  {}, {2, 3}, {} - or {0, 1}, {3}, {2, 3}, {}: the same rows in the
        //  same order. A column whose diagonal is held starts at it; these
        //  hold no diagonal in their empty columns, nor at 1 and 3.)
        const auto saddle = [&](bool other) {
            std::vector<Eigen::Triplet<double>> t;
            const auto both = [&t](int i, int j, double v) {
                t.emplace_back(i, j, v);
                if (i != j) t.emplace_back(j, i, v);
            };
            for (int k = 0; k + 3 < n; k += 4) {
                both(k, k, 4.0);
                both(k + 1, k, 1.0);
                if (other) both(k + 3, k + 1, 1.0);
                else both(k + 3, k, 1.0);
                both(k + 2, k + 2, 4.0);
                both(k + 3, k + 2, 1.0);
            }
            Eigen::SparseMatrix<double> m(n, n);
            m.setFromTriplets(t.begin(), t.end());
            return m;
        };
        const Eigen::SparseMatrix<double> e = saddle(false), f = saddle(true);
        const Eigen::SparseMatrix<std::complex<double>> ec = e.cast<std::complex<double>>(), fc = f.cast<std::complex<double>>();
        {
            Eigen::SparseMatrix<double> le = e.triangularView<Eigen::Lower>(), lf = f.triangularView<Eigen::Lower>();
            le.makeCompressed();
            lf.makeCompressed();
            QCOMPARE(le.nonZeros(), lf.nonZeros());
            QVERIFY(std::equal(le.innerIndexPtr(), le.innerIndexPtr() + le.nonZeros(), lf.innerIndexPtr()));
            QVERIFY(!std::equal(le.outerIndexPtr(), le.outerIndexPtr() + n + 1, lf.outerIndexPtr()));
        }
        // (reused: -1 either - the first may meet what an earlier test left
        //  kept.)
        const auto solved = [](const auto& matrix, auto ldlt, int reused) {
            using Vector = Eigen::Matrix<typename std::decay_t<decltype(matrix)>::Scalar, Eigen::Dynamic, 1>;
            ldlt->compute(matrix);
            QVERIFY2(ldlt->info() == Eigen::Success, ldlt->lastErrorMessage().c_str());
            QCOMPARE(ldlt->name(), QStringLiteral("Accelerate's LDLT"));
            if (reused >= 0) QCOMPARE(ldlt->reusedAnalysis(), reused == 1);
            const Vector rhs = Vector::LinSpaced(matrix.rows(), 1, 2);
            QVERIFY(residual(matrix, Vector(ldlt->solve(rhs)), rhs) < 1e-12);
        };
        for (const int complex : {0, 1})
            for (const int pair : {0, 1, 2})
                for (const auto& [second, reused] : {std::pair{false, -1}, std::pair{false, 1}, std::pair{true, 0}, std::pair{true, 1}, std::pair{false, 0}}) {
                    if (complex == 0) {
                        SparseRealLdlt l;
                        solved(pair == 2 ? (second ? f : e) : pair == 1 ? (second ? d : c) : (second ? b : a), &l, reused);
                    } else {
                        SparseComplexLdlt l;
                        solved(pair == 2 ? (second ? fc : ec) : pair == 1 ? (second ? dc : cc) : (second ? bc : ac), &l, reused);
                    }
                    if (QTest::currentTestFailed()) return;
                }
    }

    // Its Cholesky: a symmetric positive definite matrix solved; one that is
    // not, refused - its caller then takes the LU.
    void theCholesky()
    {
        for (const char* from : {"0", "eigen"}) {
            init();
            if (QByteArray(from) == "eigen") qputenv("QUCS_FEM_SOLVER", "eigen");
            else qputenv("QUCS_FEM_ACCELERATE_FROM", from);
            const int m = 40, n = m * m;
            std::vector<Eigen::Triplet<double>> t;
            for (int i = 0; i < m; ++i)
                for (int j = 0; j < m; ++j) {
                    const int p = i * m + j;
                    t.emplace_back(p, p, 4.01);
                    if (i > 0) t.emplace_back(p, p - m, -1.0);
                    if (i < m - 1) t.emplace_back(p, p + m, -1.0);
                    if (j > 0) t.emplace_back(p, p - 1, -1.0);
                    if (j < m - 1) t.emplace_back(p, p + 1, -1.0);
                }
            Eigen::SparseMatrix<double> a(n, n);
            a.setFromTriplets(t.begin(), t.end());
            SparseCholesky c;
            c.analyzePattern(a);
            c.factorize(a);
            QCOMPARE(c.info(), Eigen::Success);
            const Eigen::VectorXd b = Eigen::VectorXd::Random(n);
            QVERIFY(residual(a, c.solve(b), b) < 1e-12);
            // (Its diagonal 3.9: indefinite.)
            Eigen::SparseMatrix<double> bad = a;
            for (int k = 0; k < n; ++k) bad.coeffRef(k, k) = k == n / 2 ? -3.9 : 4.01;
            c.factorize(bad);
            QVERIFY2(c.info() != Eigen::Success, from);
        }
    }

    // MUMPS's and STRUMPACK's LU, where the build has them (skipped, saying
    // why, where not): chosen, from its size up - every size here -, a real
    // and a complex system solved to 1e-12, several right-hand sides at
    // once, the factorizations counted and named; a pattern that changes
    // (an entry more, then fewer: analysed three times, as Accelerate's);
    // another size; a singular matrix said, its solve no number; below its
    // size Eigen's; one of many at once from 50 000.
    void eachLibrarysLu_data()
    {
        QTest::addColumn<int>("solver");
        QTest::newRow("MUMPS") << int(DirectSolver::Mumps);
        QTest::newRow("STRUMPACK") << int(DirectSolver::Strumpack);
    }
    void eachLibrarysLu()
    {
        QFETCH(int, solver);
        const Library lib = library(solver);
        if (!lib.hindrance.isEmpty()) QSKIP(qPrintable(lib.hindrance));
        const ChoiceReset reset;
        setDirectSolver(lib.solver);
        QCOMPARE(luBackend(), lib.backend);
        QCOMPARE(directSolverName(), backendName(lib.backend));
        QCOMPARE(backendFrom(lib.backend), 20000);
        QCOMPARE(backendFrom(lib.backend, true), 50000);
        qputenv(lib.fromVariable, "0");
        QCOMPARE(backendFrom(lib.backend), 0);
        const QString name = backendName(lib.backend) + QStringLiteral("'s LU");
        const SolverUse before = solverUse();
        {
            const auto a = grid<double>(40);
            SparseLu<double> lu;
            lu.compute(a);
            QVERIFY2(lu.info() == Eigen::Success, lu.lastErrorMessage().c_str());
            QCOMPARE(lu.backend(), lib.backend);
            QCOMPARE(lu.name(), name);
            QVERIFY(!lu.accelerated());
            const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
            const double r = residual(a, lu.solve(b), b);
            QVERIFY2(r < 1e-12, qPrintable(QString::number(r)));
            const Eigen::MatrixXd B = Eigen::MatrixXd::Random(a.rows(), 3);
            const Eigen::MatrixXd X = lu.solveMany(B);
            for (int c = 0; c < 3; ++c) {
                const Eigen::VectorXd x = X.col(c), bc = B.col(c);
                QVERIFY(residual(a, x, bc) < 1e-12);
            }
        }
        {
            using cd = std::complex<double>;
            const auto a = grid<cd>(40, cd(0.2, 1.7));
            SparseLu<cd> lu;
            lu.compute(a);
            QVERIFY2(lu.info() == Eigen::Success, lu.lastErrorMessage().c_str());
            QCOMPARE(lu.name(), name);
            const Eigen::VectorXcd b = Eigen::VectorXcd::Random(a.rows());
            const double r = residual(a, lu.solve(b), b);
            QVERIFY2(r < 1e-12, qPrintable(QString::number(r)));
        }
        QVERIFY2(solverUseText(before, solverUse()) == name, qPrintable(solverUseText(before, solverUse())));
        {
            const auto a = grid<double>(30), b = grid<double>(30, 0.5, 1), c = grid<double>(30, 1.0, 2);
            SparseLu<double> lu;
            lu.analyzePattern(a);
            const Eigen::VectorXd rhs = Eigen::VectorXd::Random(a.rows());
            for (const auto* m : {&a, &b, &c, &b, &c, &a}) {
                lu.factorize(*m);
                QVERIFY2(lu.info() == Eigen::Success, lu.lastErrorMessage().c_str());
                const double r = residual(*m, lu.solve(rhs), rhs);
                QVERIFY2(r < 1e-12, qPrintable(QString::number(r)));
            }
            QCOMPARE(lu.analyses(), 3);
            const auto d = grid<double>(20);
            lu.factorize(d);
            QCOMPARE(lu.info(), Eigen::Success);
            QCOMPARE(lu.backend(), lib.backend);
            const Eigen::VectorXd ones = Eigen::VectorXd::Ones(d.rows());
            QVERIFY(residual(d, lu.solve(ones), ones) < 1e-12);
        }
        {
            auto a = grid<double>(20);
            for (int j = 0; j < a.cols(); ++j)
                for (Eigen::SparseMatrix<double>::InnerIterator it(a, j); it; ++it)
                    if (it.row() == 7 || it.col() == 7) it.valueRef() = 0;
            SparseLu<double> lu;
            lu.compute(a);
            QVERIFY(lu.info() != Eigen::Success);
            QVERIFY(!lu.lastErrorMessage().empty());
            QVERIFY(!lu.solve(Eigen::VectorXd::Ones(a.rows())).allFinite());
            qInfo("singular, %s: %s", qPrintable(name), lu.lastErrorMessage().c_str());
        }
        // Below its size: Eigen's.
        qputenv(lib.fromVariable, "100000");
        {
            SparseLu<double> lu;
            lu.compute(grid<double>(40));
            QCOMPARE(lu.backend(), Backend::Eigen);
            QCOMPARE(lu.name(), QStringLiteral("Eigen's LU"));
        }
        // One of many at once: from 50 000 (30 258 unknowns: Eigen's).
        qunsetenv(lib.fromVariable);
        {
            const auto a = grid<double>(123);
            for (bool many : {false, true}) {
                SparseLu<double> lu;
                lu.setManyAtOnce(many);
                lu.compute(a);
                QCOMPARE(lu.info(), Eigen::Success);
                QCOMPARE(lu.backend(), many ? Backend::Eigen : lib.backend);
                const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
                QVERIFY(residual(a, lu.solve(b), b) < 1e-12);
            }
        }
    }

    // Their Cholesky: MUMPS's LDLT without pivoting - a matrix not positive
    // definite refused (a negative pivot), its caller taking an LU -, and
    // STRUMPACK's LU in its place - any matrix solved, positive definite or
    // not; a potential left floating refused by both (singular to
    // rounding); the factorization named and counted.
    void eachLibrarysCholesky_data()
    {
        eachLibrarysLu_data();
    }
    void eachLibrarysCholesky()
    {
        QFETCH(int, solver);
        const Library lib = library(solver);
        if (!lib.hindrance.isEmpty()) QSKIP(qPrintable(lib.hindrance));
        const ChoiceReset reset;
        setDirectSolver(lib.solver);
        qputenv(lib.fromVariable, "0");
        QCOMPARE(choleskyBackend(), lib.backend);
        QVERIFY(threadedCholesky());
        const auto a = laplacian(40, false);
        const SolverUse before = solverUse();
        SparseCholesky c;
        c.analyzePattern(a);
        c.factorize(a);
        QVERIFY2(c.info() == Eigen::Success, c.lastErrorMessage().c_str());
        QCOMPARE(c.backend(), lib.backend);
        QCOMPARE(c.name(), lib.backend == Backend::Mumps ? QStringLiteral("MUMPS's Cholesky") : QStringLiteral("STRUMPACK's LU"));
        const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
        QVERIFY(residual(a, c.solve(b), b) < 1e-12);
        const Eigen::MatrixXd B = Eigen::MatrixXd::Random(a.rows(), 4);
        const Eigen::MatrixXd X = c.solveMany(B);
        QVERIFY((Eigen::MatrixXd(a * X) - B).norm() / B.norm() < 1e-12);
        QVERIFY2(c.factorBytes() > 0, qPrintable(QString::number(c.factorBytes())));
        QCOMPARE(solverUseText(before, solverUse()), c.name());
        // Indefinite (one diagonal entry -3.9).
        Eigen::SparseMatrix<double> bad = a;
        bad.coeffRef(a.rows() / 2, a.rows() / 2) = -3.9;
        c.factorize(bad);
        if (lib.backend == Backend::Mumps) {
            QVERIFY(c.info() != Eigen::Success);
            QVERIFY(!c.singularToRounding());
            qInfo("indefinite: %s", c.lastErrorMessage().c_str());
        } else {
            QCOMPARE(c.info(), Eigen::Success);
            QVERIFY(residual(bad, c.solve(b), b) < 1e-10);
        }
        // Floating: singular to rounding.
        const auto floating = laplacian(40, true);
        c.analyzePattern(floating);
        c.factorize(floating);
        QVERIFY(c.info() != Eigen::Success);
        QVERIFY(c.singularToRounding());
        qInfo("floating: %s", c.lastErrorMessage().c_str());
        // And sound again.
        c.factorize(a);
        QCOMPARE(c.info(), Eigen::Success);
        QVERIFY(residual(a, c.solve(b), b) < 1e-12);
    }

    // A complex symmetric matrix, indefinite (a Helmholtz operator with a
    // loss on its edge, as a full-wave system with its PMLs): MUMPS's LDLT
    // where MUMPS is chosen - its factors' estimate, a memory limit under it
    // refused before it factorizes -, STRUMPACK's LU where it is; each
    // solving what Eigen's LU does.
    void aComplexSymmetricMatrix_data()
    {
        eachLibrarysLu_data();
    }
    void aComplexSymmetricMatrix()
    {
        QFETCH(int, solver);
        const Library lib = library(solver);
        if (!lib.hindrance.isEmpty()) QSKIP(qPrintable(lib.hindrance));
        const ChoiceReset reset;
        setDirectSolver(lib.solver);
        qputenv(lib.fromVariable, "0");
        const auto a = helmholtz(60, 0.5);
        const Eigen::VectorXcd b = Eigen::VectorXcd::Random(a.rows());
        Eigen::SparseLU<Eigen::SparseMatrix<std::complex<double>>> eigen(a);
        const Eigen::VectorXcd expected = eigen.solve(b);
        const SolverUse before = solverUse();
        SparseComplexLdlt l;
        l.compute(a);
        QVERIFY2(l.info() == Eigen::Success, l.lastErrorMessage().c_str());
        const bool mumps = lib.backend == Backend::Mumps;
        QCOMPARE(l.name(), mumps ? QStringLiteral("MUMPS's LDLT") : QStringLiteral("STRUMPACK's LU"));
        QVERIFY2(solverUseText(before, solverUse()) == (mumps ? QStringLiteral("MUMPS's LDLT") : QStringLiteral("STRUMPACK's LU")),
                 qPrintable(solverUseText(before, solverUse())));
        const Eigen::VectorXcd x = l.solve(b);
        QVERIFY(residual(a, x, b) < 1e-12);
        QVERIFY((x - expected).norm() / expected.norm() < 1e-10);
        const Eigen::MatrixXcd B = Eigen::MatrixXcd::Random(a.rows(), 3);
        QVERIFY((Eigen::MatrixXcd(a * l.solveMany(B)) - B).norm() / B.norm() < 1e-12);
        if (mumps) {
            QVERIFY(l.factorBytes() > 0);
            SparseComplexLdlt small;
            small.setMemoryLimit(1000);
            small.compute(a);
            QVERIFY(small.info() != Eigen::Success);
            QVERIFY2(QString::fromStdString(small.lastErrorMessage()).contains(QStringLiteral("past the limit")), small.lastErrorMessage().c_str());
            QVERIFY(!small.solve(b).allFinite());
        }
    }

    // On several threads at once (a sweep's points solved at once): the
    // library called one call at a time, each solved to 1e-12.
    void eachLibraryOnThreadsAtOnce_data()
    {
        eachLibrarysLu_data();
    }
    void eachLibraryOnThreadsAtOnce()
    {
        QFETCH(int, solver);
        const Library lib = library(solver);
        if (!lib.hindrance.isEmpty()) QSKIP(qPrintable(lib.hindrance));
        const ChoiceReset reset;
        setDirectSolver(lib.solver);
        qputenv(lib.fromVariable, "0");
        std::vector<double> worst(8, 1.0);
        std::vector<int> wrong(8, 0);
        std::vector<std::thread> pool;
        for (int k = 0; k < 8; ++k)
            pool.emplace_back([k, &worst, &wrong, &lib] {
                double w = 0;
                for (int m : {30, 34, 30, 38}) {
                    using cd = std::complex<double>;
                    const auto a = grid<cd>(m, cd(0.1 * k, 0.3));
                    SparseLu<cd> lu;
                    lu.compute(a);
                    if (lu.backend() != lib.backend) ++wrong[std::size_t(k)];
                    const Eigen::VectorXcd b = Eigen::VectorXcd::Ones(a.rows());
                    w = std::max(w, lu.info() == Eigen::Success ? residual(a, lu.solve(b), b) : 1.0);
                }
                worst[std::size_t(k)] = w;
            });
        for (std::thread& t : pool) t.join();
        for (double w : worst) QVERIFY2(w < 1e-12, qPrintable(QString::number(w)));
        for (int n : wrong) QCOMPARE(n, 0);
    }

    // Each backend's time against Eigen's (QUCS_FEM_BENCH set; skipped
    // else): a 2D grid's unsymmetric LU, a 3D Laplacian's Cholesky, a 3D
    // Helmholtz operator's complex symmetric factorization (an LDLT where
    // the backend has one, else an LU) - each analysed, factorized and
    // solved once, its residual checked. QUCS_FEM_BENCH=full adds the
    // larger sizes (a few hundred thousand unknowns: minutes on one thread);
    // OMP_NUM_THREADS the libraries' threads.
    //   QUCS_FEM_BENCH=1 ctest --test-dir build -R '^test_fem_sparse$' -V
    void benchmarkAgainstEigen()
    {
        const QByteArray asked = qgetenv("QUCS_FEM_BENCH");
        if (asked.isEmpty()) QSKIP("QUCS_FEM_BENCH not set");
        const bool full = asked == "full";
        const ChoiceReset reset;
        qputenv("QUCS_FEM_ACCELERATE_FROM", "0");
        qputenv("QUCS_FEM_MUMPS_FROM", "0");
        qputenv("QUCS_FEM_STRUMPACK_FROM", "0");
        std::vector<DirectSolver> solvers{DirectSolver::Eigen};
        if (accelerateInBuild()) solvers.push_back(DirectSolver::Accelerate);
        if (mumpsInBuild()) solvers.push_back(DirectSolver::Mumps);
        if (strumpackInBuild()) solvers.push_back(DirectSolver::Strumpack);
        qInfo("threads: %u hardware; OMP_NUM_THREADS %s", std::thread::hardware_concurrency(),
              qEnvironmentVariableIsSet("OMP_NUM_THREADS") ? qPrintable(qEnvironmentVariable("OMP_NUM_THREADS")) : "unset");
        auto report = [](const char* problem, int n, const QString& who, double seconds, double r) {
            qInfo("%-26s %8d unknowns  %-22s %9.3f s  residual %.1e", problem, n, qPrintable(who), seconds, r);
            QVERIFY2(r < 1e-8, qPrintable(QStringLiteral("%1, %2: %3").arg(QLatin1String(problem), who).arg(r)));
        };
        // (Eigen's single thread past these is minutes - QUCS_FEM_BENCH=full.)
        const std::vector<int> sizes2 = full ? std::vector<int>{50, 100, 160, 250, 350} : std::vector<int>{50, 100, 160};
        const std::vector<int> sizes3 = full ? std::vector<int>{20, 30, 40, 50, 60} : std::vector<int>{20, 30, 40};
        const std::vector<int> sizesW = full ? std::vector<int>{20, 30, 40, 50} : std::vector<int>{20, 30};
        for (int m : sizes2) {
            const auto a = grid<double>(m);
            const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
            for (DirectSolver solver : solvers) {
                setDirectSolver(solver);
                QElapsedTimer clock;
                clock.start();
                SparseLu<double> lu;
                lu.compute(a);
                const Eigen::VectorXd x = lu.solve(b);
                const double seconds = clock.nsecsElapsed() * 1e-9;
                report("2D LU (convection)", int(a.rows()), lu.name(), seconds, residual(a, x, b));
            }
        }
        for (int m : sizes3) {
            const auto a = grid3<double>(m);
            const Eigen::VectorXd b = Eigen::VectorXd::Random(a.rows());
            for (DirectSolver solver : solvers) {
                setDirectSolver(solver);
                QElapsedTimer clock;
                clock.start();
                SparseCholesky c;
                c.setOrdering(SparseCholesky::Ordering::Metis);
                c.analyzePattern(a);
                c.factorize(a);
                const Eigen::VectorXd x = c.solve(b);
                const double seconds = clock.nsecsElapsed() * 1e-9;
                report("3D Cholesky (Laplacian)", int(a.rows()), c.name(), seconds, residual(a, x, b));
            }
        }
        for (int m : sizesW) {
            using cd = std::complex<double>;
            const auto a = grid3<cd>(m, 1.5);
            const Eigen::VectorXcd b = Eigen::VectorXcd::Random(a.rows());
            for (DirectSolver solver : solvers) {
                setDirectSolver(solver);
                QElapsedTimer clock;
                clock.start();
                SparseComplexLdlt l;
                l.compute(a);
                const Eigen::VectorXcd x = l.solve(b);
                const double seconds = clock.nsecsElapsed() * 1e-9;
                report("3D complex symmetric", int(a.rows()), l.name(), seconds, residual(a, x, b));
            }
        }
    }

    // The choice of a library the build has not: Eigen's factorizes, and
    // why is said; where it has it, nothing is in its way. The environment
    // chooses them too; Automatic takes Accelerate's where there is, else
    // MUMPS's, else STRUMPACK's.
    void aLibraryNotInTheBuild()
    {
        const ChoiceReset reset;
        for (int solver : {int(DirectSolver::Mumps), int(DirectSolver::Strumpack)}) {
            init();
            const Library lib = library(solver);
            setDirectSolver(lib.solver);
            qputenv(lib.fromVariable, "0");
            const bool in = lib.hindrance.isEmpty();
            QCOMPARE(in, lib.solver == DirectSolver::Mumps ? mumpsInBuild() : strumpackInBuild());
            QCOMPARE(luBackend(), in ? lib.backend : Backend::Eigen);
            QCOMPARE(choleskyBackend(), in ? lib.backend : Backend::Eigen);
            SparseLu<double> lu;
            lu.compute(grid<double>(10));
            QCOMPARE(lu.info(), Eigen::Success);
            QCOMPARE(lu.backend(), in ? lib.backend : Backend::Eigen);
            qInfo("%s: %s", qPrintable(backendName(lib.backend)), in ? "in this build" : qPrintable(lib.hindrance));
        }
        qputenv("QUCS_FEM_SOLVER", "mumps");
        QVERIFY(directSolver() == DirectSolver::Mumps);
        qputenv("QUCS_FEM_SOLVER", "strumpack");
        QVERIFY(directSolver() == DirectSolver::Strumpack);
        qunsetenv("QUCS_FEM_SOLVER");
        const Backend automaticLu = acceleratedLuHindrance().isEmpty() ? Backend::Accelerate
                                    : mumpsInBuild()                   ? Backend::Mumps
                                    : strumpackInBuild()               ? Backend::Strumpack
                                                                       : Backend::Eigen;
        QCOMPARE(luBackendFor(DirectSolver::Automatic), automaticLu);
        const Backend automaticCholesky = accelerateInBuild() ? Backend::Accelerate
                                          : mumpsInBuild()    ? Backend::Mumps
                                          : strumpackInBuild() ? Backend::Strumpack
                                                               : Backend::Eigen;
        QCOMPARE(choleskyBackendFor(DirectSolver::Automatic), automaticCholesky);
        QCOMPARE(luBackendFor(DirectSolver::Eigen), Backend::Eigen);
        QCOMPARE(choleskyBackendFor(DirectSolver::Eigen), Backend::Eigen);
    }
};

QTEST_GUILESS_MAIN(TestFemSparse)
#include "test_fem_sparse.moc"
