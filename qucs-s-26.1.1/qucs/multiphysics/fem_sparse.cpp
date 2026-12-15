/*
 * fem_sparse.cpp - the multiphysics solver's sparse direct factorizations
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_sparse.h"
#include "fem_sparse_external.h"

#include <Eigen/SparseCholesky>
#include <Eigen/SparseLU>

#include <QByteArray>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <list>
#include <mutex>
#include <type_traits>
#include <vector>

#if defined(QUCS_ACCELERATE)
#include <Accelerate/Accelerate.h>
#endif

namespace qucs_s::fem {

namespace {

std::atomic<int> chosen{int(DirectSolver::Automatic)};
std::atomic<long long> usedAccelerateLu{0}, usedEigenLu{0}, usedAccelerateCholesky{0}, usedEigenCholesky{0}, usedIterative{0};
std::atomic<long long> usedMumpsLu{0}, usedMumpsLdlt{0}, usedMumpsCholesky{0}, usedStrumpackLu{0}, usedAccelerateLdlt{0};

/// Accelerate's LU in this build and on this macOS (26 and later - which
/// says 16.0 to a program built with an older SDK).
bool luHere()
{
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (__builtin_available(macOS 16.0, *)) return true;
#endif
    return false;
}

/// A factorization's check, each backend's after each factorization: one
/// solve of b = R⁻¹ b̂ (b̂ fixed, 0.5 to 1.5; R the inverses of the rows'
/// largest entries).
/// - Its backward error |b - A x| / (|A| |x| + |b|), max norms: Accelerate's
///   LU says a singular matrix factorized, a pivot of nought replaced, its
///   solves finite and wrong (a row and column of noughts: 0.028).
/// - The condition of R A C it shows (C likewise the columns', after R):
///   ‖R A C‖ ‖C⁻¹ x‖ / ‖b̂‖, a lower bound of it, free of the unknowns'
///   scales. A symmetric positive definite matrix singular to rounding - a
///   potential left floating - factorizes with a pivot of rounding's size,
///   and x is some 1e16 times b there: its Cholesky is said singular over
///   1e15. Not an LU's: the suite's semiconductors' Jacobians show 1e22 and
///   solve well (their carriers' exponentials), its waves' 1e16; what
///   leaves one singular their physics say.
struct Check {
    double backward = 0, condition = 0;
};
template <typename Scalar, typename Solve>
Check checkSolve(const Eigen::SparseMatrix<Scalar>& a, const Solve& solve, const char* kind)
{
    using Vector = Eigen::Matrix<Scalar, Eigen::Dynamic, 1>;
    using It = typename Eigen::SparseMatrix<Scalar>::InnerIterator;
    const int n = int(a.rows());
    Check out;
    if (n == 0) return out;
    std::vector<double> rowMax(static_cast<std::size_t>(n), 0.0), colMax(static_cast<std::size_t>(n), 0.0);
    for (int j = 0; j < a.outerSize(); ++j)
        for (It it(a, j); it; ++it) rowMax[std::size_t(it.row())] = std::max(rowMax[std::size_t(it.row())], double(std::abs(it.value())));
    for (int j = 0; j < a.outerSize(); ++j)
        for (It it(a, j); it; ++it)
            if (rowMax[std::size_t(it.row())] > 0)
                colMax[std::size_t(j)] = std::max(colMax[std::size_t(j)], double(std::abs(it.value())) / rowMax[std::size_t(it.row())]);
    Vector b(n);
    double bhatMax = 0;
    for (int k = 0; k < n; ++k) {
        const double bhat = 0.5 + std::fmod(0.6180339887 * (k + 1), 1.0);
        bhatMax = std::max(bhatMax, bhat);
        b[k] = Scalar(rowMax[std::size_t(k)] > 0 ? bhat * rowMax[std::size_t(k)] : bhat);
    }
    const Vector x = solve(b);
    if (!x.allFinite()) {
        out.backward = out.condition = std::numeric_limits<double>::infinity();
        return out;
    }
    Vector r = -b;
    std::vector<double> rowSum(static_cast<std::size_t>(n), 0.0), scaledSum(static_cast<std::size_t>(n), 0.0);
    for (int j = 0; j < a.outerSize(); ++j)
        for (It it(a, j); it; ++it) {
            const int i = int(it.row());
            r[i] += it.value() * x[j];
            rowSum[std::size_t(i)] += std::abs(it.value());
            if (rowMax[std::size_t(i)] > 0 && colMax[std::size_t(j)] > 0)
                scaledSum[std::size_t(i)] += std::abs(it.value()) / (rowMax[std::size_t(i)] * colMax[std::size_t(j)]);
        }
    double normA = 0, normScaled = 0, cx = 0;
    for (int i = 0; i < n; ++i) {
        normA = std::max(normA, rowSum[std::size_t(i)]);
        normScaled = std::max(normScaled, scaledSum[std::size_t(i)]);
        cx = std::max(cx, double(std::abs(x[i])) * (colMax[std::size_t(i)] > 0 ? colMax[std::size_t(i)] : 1.0));
    }
    const double denominator = normA * double(x.cwiseAbs().maxCoeff()) + double(b.cwiseAbs().maxCoeff());
    out.backward = denominator > 0 ? double(r.cwiseAbs().maxCoeff()) / denominator : 0.0;
    out.condition = normScaled * cx / bhatMax;
    // (QUCS_FEM_CHECK_LOG=<file>: each check's figures appended - to see
    // what a model's matrices are.)
    static const QByteArray logTo = qgetenv("QUCS_FEM_CHECK_LOG");
    if (!logTo.isEmpty()) {
        static std::mutex lock;
        std::lock_guard<std::mutex> one(lock);
        if (FILE* f = std::fopen(logTo.constData(), "a")) {
#if defined(__APPLE__)
            const char* who = getprogname();
#else
            const char* who = "-";
#endif
            std::fprintf(f, "%s %s %d %.3e %.3e\n", who, kind, n, out.condition, out.backward);
            std::fclose(f);
        }
    }
    return out;
}

/// Over this condition (scaled, a lower bound) a matrix is singular to
/// rounding: fewer than one digit of its solution left (QUCS_FEM_SINGULAR another).
double singularCondition()
{
    static const double limit = [] {
        bool ok = false;
        const double v = qgetenv("QUCS_FEM_SINGULAR").toDouble(&ok);
        return ok && v > 0 ? v : 1e15;
    }();
    return limit;
}

std::string checkText(const Check& c)
{
    char text[200];
    if (c.backward >= 1e-6)
        std::snprintf(text, sizeof text, "a solve with its factorization leaves a backward error of %.3g (a pivot of nought replaced)", c.backward);
    else
        std::snprintf(text, sizeof text, "singular to rounding: its condition, its rows and columns scaled, at least %.2g - no digit of a solution left", c.condition);
    return text;
}

#if defined(QUCS_ACCELERATE)
// Accelerate's parameter errors: told to the caller (without a callback it
// stops the program, __builtin_trap()).
thread_local std::string accelerateError;
void reportAccelerate(const char* message)
{
    accelerateError = message ? message : "";
}

SparseSymbolicFactorOptions symbolicOptions()
{
    SparseSymbolicFactorOptions o = _SparseDefaultSymbolicFactorOptions;
    o.reportError = reportAccelerate;
    return o;
}

/// Its pivot tolerance (threshold partial pivoting, 0 to 0.5): 0.1, an
/// order above Accelerate's default for "difficult matrices" - the
/// semiconductors' Jacobians span 30 decades; QUCS_FEM_PIVOT another.
double pivotTolerance()
{
    static const double tolerance = [] {
        bool ok = false;
        const double v = qgetenv("QUCS_FEM_PIVOT").toDouble(&ok);
        return ok && v >= 0 && v <= 0.5 ? v : 0.1;
    }();
    return tolerance;
}

/// The seconds past which a fresh factorization (Accelerate's LU) is
/// slow, its analysis's quickest having taken \a quickest: its values
/// pivot far more than the quickest's did. Ten times the quickest and at
/// least 30 s; QUCS_FEM_ACCELERATE_SLOW "ratio,seconds" others ("0,0": any
/// after the first).
double slowerThan(double quickest)
{
    double ratio = 10, seconds = 30;
    const QList<QByteArray> asked = qgetenv("QUCS_FEM_ACCELERATE_SLOW").split(',');
    if (asked.size() == 2) {
        bool rOk = false, sOk = false;
        const double r = asked[0].toDouble(&rOk), t = asked[1].toDouble(&sOk);
        if (rOk && sOk && r >= 0 && t >= 0) {
            ratio = r;
            seconds = t;
        }
    }
    return std::max(ratio * quickest, seconds);
}

std::string statusText(SparseStatus_t s)
{
    switch (s) {
    case SparseStatusOK: return "";
    case SparseFactorizationFailed: return "the factorization failed";
    case SparseMatrixIsSingular: return "the matrix is singular";
    case SparseInternalError: return "an internal error of the sparse solver";
    case SparseParameterError: return "a parameter error: " + accelerateError;
    default: return "the factorization failed (status " + std::to_string(int(s)) + ")";
    }
}
#endif

#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
/// LU analyses kept for the next matrix of the same pattern - a sweep's next
/// point, a problem made again: the symbolic factorization of a
/// 681 054-unknown system took 1.9 s of its 4.7 s solve. The last four, by
/// pattern (checked whole, not by its hash alone); a symbolic factorization
/// is reference counted - the cache and each user its own retain.
struct Analysed {
    bool complex = false;
    std::uint64_t hash = 0;
    std::vector<long> starts;
    std::vector<int> rows;
    SparseOpaqueSymbolicFactorization symbolic{};
};
std::mutex analysesLock;
std::atomic<int> analysesMade{0}, luFactorizationsMade{0};
// setAcceleratedLuSecondsForTests()'s.
std::function<double()> luSecondsForTests;
// One analysis at a time: Accelerate's symbolic LU on several threads at once
// stopped the program (a sweep's points solved at once, each analysing the
// same pattern: a SIGSEGV in libSparse). The others then find it kept.
std::mutex analysingLock;
// (Never destroyed: Accelerate's objects are not released at the program's
// end, after its own state may be gone.)
std::list<Analysed>& analyses()
{
    static auto* kept = new std::list<Analysed>();
    return *kept;
}

std::uint64_t patternHash(const std::vector<long>& starts, const std::vector<int>& rows)
{
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const void* data, std::size_t bytes) {
        const auto* b = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < bytes; ++i) h = (h ^ b[i]) * 1099511628211ull;
    };
    mix(starts.data(), starts.size() * sizeof(long));
    mix(rows.data(), rows.size() * sizeof(int));
    return h;
}

/// This pattern's analysis kept: retained into \a out.
bool findAnalysed(bool complex, std::uint64_t hash, const std::vector<long>& starts, const std::vector<int>& rows, SparseOpaqueSymbolicFactorization* out)
{
    std::lock_guard<std::mutex> lock(analysesLock);
    auto& list = analyses();
    for (auto it = list.begin(); it != list.end(); ++it)
        if (it->complex == complex && it->hash == hash && it->starts == starts && it->rows == rows) {
            *out = SparseRetain(it->symbolic);
            list.splice(list.begin(), list, it);
            return true;
        }
    return false;
}

void keepAnalysed(bool complex, std::uint64_t hash, const std::vector<long>& starts, const std::vector<int>& rows, SparseOpaqueSymbolicFactorization symbolic)
{
    std::lock_guard<std::mutex> lock(analysesLock);
    auto& list = analyses();
    list.push_front(Analysed{complex, hash, starts, rows, SparseRetain(symbolic)});
    while (list.size() > 4) {
        SparseCleanup(list.back().symbolic);
        list.pop_back();
    }
}
#endif

} // namespace

void setDirectSolver(DirectSolver solver)
{
    chosen = int(solver);
}

DirectSolver directSolver()
{
    // (read as each factorization is analysed)
    const QByteArray asked = qgetenv("QUCS_FEM_SOLVER").trimmed().toLower();
    if (asked == "eigen") return DirectSolver::Eigen;
    if (asked == "accelerate") return DirectSolver::Accelerate;
    if (asked == "mumps") return DirectSolver::Mumps;
    if (asked == "strumpack") return DirectSolver::Strumpack;
    if (asked == "auto" || asked == "automatic") return DirectSolver::Automatic;
    return DirectSolver(chosen.load());
}

bool mumpsInBuild()
{
    return external::mumpsInBuild();
}

bool strumpackInBuild()
{
    return external::strumpackInBuild();
}

QString mumpsHindrance()
{
    if (mumpsInBuild()) return QString();
    return QStringLiteral("this build has no MUMPS (CMake found none: QUCS_WITH_MUMPS, MUMPS_ROOT)");
}

QString strumpackHindrance()
{
    if (strumpackInBuild()) return QString();
    return QStringLiteral("this build has no STRUMPACK (CMake found none: QUCS_WITH_STRUMPACK, STRUMPACK_DIR)");
}

Backend luBackend()
{
    return luBackendFor(directSolver());
}

Backend choleskyBackend()
{
    return choleskyBackendFor(directSolver());
}

Backend luBackendFor(DirectSolver solver)
{
    switch (solver) {
    case DirectSolver::Eigen: return Backend::Eigen;
    case DirectSolver::Accelerate: return luHere() ? Backend::Accelerate : Backend::Eigen;
    case DirectSolver::Mumps: return mumpsInBuild() ? Backend::Mumps : Backend::Eigen;
    case DirectSolver::Strumpack: return strumpackInBuild() ? Backend::Strumpack : Backend::Eigen;
    case DirectSolver::Automatic: break;
    }
    if (luHere()) return Backend::Accelerate;
    if (mumpsInBuild()) return Backend::Mumps;
    if (strumpackInBuild()) return Backend::Strumpack;
    return Backend::Eigen;
}

Backend choleskyBackendFor(DirectSolver solver)
{
    const bool accelerate = accelerateInBuild();
    switch (solver) {
    case DirectSolver::Eigen: return Backend::Eigen;
    case DirectSolver::Accelerate: return accelerate ? Backend::Accelerate : Backend::Eigen;
    case DirectSolver::Mumps: return mumpsInBuild() ? Backend::Mumps : Backend::Eigen;
    case DirectSolver::Strumpack: return strumpackInBuild() ? Backend::Strumpack : Backend::Eigen;
    case DirectSolver::Automatic: break;
    }
    if (accelerate) return Backend::Accelerate;
    if (mumpsInBuild()) return Backend::Mumps;
    if (strumpackInBuild()) return Backend::Strumpack;
    return Backend::Eigen;
}

QString backendName(Backend backend)
{
    switch (backend) {
    case Backend::Accelerate: return QStringLiteral("Accelerate");
    case Backend::Mumps: return QStringLiteral("MUMPS");
    case Backend::Strumpack: return QStringLiteral("STRUMPACK");
    case Backend::Eigen: break;
    }
    return QStringLiteral("Eigen");
}

namespace {
/// An external library's size: the environment's (\a variable), else
/// \a single, or \a atOnce for one of many solved at once.
int externalFrom(const char* variable, bool many, int single, int atOnce)
{
    bool ok = false;
    const int from = qgetenv(variable).toInt(&ok);
    if (ok && from >= 0) return from;
    return many ? atOnce : single;
}
} // namespace

namespace {
/// COLAMD's orderings kept for the next matrix of the same pattern, as
/// Accelerate's analyses are (Analysed): Eigen's LU took COLAMD again at
/// each of a sweep's frequencies on one mesh - an RF 2.5D compressed solve
/// some eighth of its time - where the pattern, and so the ordering, was the
/// last one's. The last four, by pattern (checked whole, not by its hash
/// alone), and none past kOrderedMost indices in all - where no other
/// library is in the build every LU is Eigen's, a 3D model's of millions
/// of entries too, and eight such kept for the program's life were
/// hundreds of megabytes; the ordering COLAMD's own, so the factors the
/// same to the bit.
struct Ordered {
    std::uint64_t hash = 0;
    Eigen::Index rows = 0;
    std::vector<int> starts, inner, order;
};
/// The kept patterns' indices, starts and rows, at the most (128 MB).
constexpr std::size_t kOrderedMost = 32u << 20;
std::mutex orderedLock;
std::atomic<int> orderingsMade{0};
std::list<Ordered>& orderings()
{
    static auto* kept = new std::list<Ordered>();
    return *kept;
}

template <typename StorageIndex>
struct KeptColamdOrdering {
    using PermutationType = Eigen::PermutationMatrix<Eigen::Dynamic, Eigen::Dynamic, StorageIndex>;
    template <typename MatrixType>
    void operator()(const MatrixType& mat, PermutationType& perm)
    {
        // (Compressed, as COLAMD takes it: SparseLU's copy of what
        //  analyseEigen() gives it. One that is not is ordered, not kept.)
        if (!mat.isCompressed()) {
            Eigen::COLAMDOrdering<StorageIndex>()(mat, perm);
            ++orderingsMade;
            return;
        }
        const Eigen::Index n = mat.cols(), nnz = mat.nonZeros();
        std::vector<int> starts(mat.outerIndexPtr(), mat.outerIndexPtr() + n + 1);
        std::vector<int> inner(mat.innerIndexPtr(), mat.innerIndexPtr() + nnz);
        std::uint64_t h = 1469598103934665603ull ^ std::uint64_t(mat.rows());
        const auto mix = [&h](const std::vector<int>& v) {
            for (const int x : v) h = (h ^ std::uint64_t(std::uint32_t(x))) * 1099511628211ull;
        };
        mix(starts);
        mix(inner);
        {
            std::lock_guard<std::mutex> lock(orderedLock);
            auto& list = orderings();
            for (auto it = list.begin(); it != list.end(); ++it)
                if (it->hash == h && it->rows == mat.rows() && it->starts == starts && it->inner == inner) {
                    perm.resize(n);
                    for (Eigen::Index i = 0; i < n; ++i) perm.indices()(i) = StorageIndex(it->order[std::size_t(i)]);
                    list.splice(list.begin(), list, it);
                    return;
                }
        }
        Eigen::COLAMDOrdering<StorageIndex>()(mat, perm);
        ++orderingsMade;
        const auto sizeOf = [](const Ordered& o) { return o.starts.size() + o.inner.size() + o.order.size(); };
        Ordered kept{h, mat.rows(), std::move(starts), std::move(inner), std::vector<int>(std::size_t(n))};
        if (sizeOf(kept) > kOrderedMost / 2) return;
        for (Eigen::Index i = 0; i < n; ++i) kept.order[std::size_t(i)] = int(perm.indices()(i));
        std::lock_guard<std::mutex> lock(orderedLock);
        auto& list = orderings();
        list.push_front(std::move(kept));
        std::size_t held = 0;
        for (const Ordered& o : list) held += sizeOf(o);
        while (list.size() > 4 || held > kOrderedMost) {
            held -= sizeOf(list.back());
            list.pop_back();
        }
    }
};
} // namespace

int colamdOrderingsMade()
{
    return orderingsMade;
}

// (Measured on 9 November: a 2D grid's LU, where Eigen's and MUMPS's take the
// same time.)
int mumpsFrom(bool atOnce)
{
    return externalFrom("QUCS_FEM_MUMPS_FROM", atOnce, 20000, 50000);
}

int strumpackFrom(bool atOnce)
{
    return externalFrom("QUCS_FEM_STRUMPACK_FROM", atOnce, 20000, 50000);
}

int backendFrom(Backend backend, bool atOnce)
{
    switch (backend) {
    case Backend::Accelerate: return atOnce ? acceleratedFromAtOnce() : acceleratedFrom();
    case Backend::Mumps: return mumpsFrom(atOnce);
    case Backend::Strumpack: return strumpackFrom(atOnce);
    case Backend::Eigen: break;
    }
    return 0;
}

bool threadedCholesky()
{
    return choleskyBackend() != Backend::Eigen;
}

int acceleratedFrom()
{
    bool ok = false;
    const int from = qgetenv("QUCS_FEM_ACCELERATE_FROM").toInt(&ok);
    if (ok && from >= 0) return from;
    return directSolver() == DirectSolver::Accelerate ? 0 : 20000;
}

int acceleratedFromOften()
{
    bool ok = false;
    const int from = qgetenv("QUCS_FEM_ACCELERATE_FROM").toInt(&ok);
    if (ok && from >= 0) return from;
    return directSolver() == DirectSolver::Accelerate ? 0 : 1000;
}

int acceleratedFromAtOnce()
{
    bool ok = false;
    const int from = qgetenv("QUCS_FEM_ACCELERATE_FROM").toInt(&ok);
    if (ok && from >= 0) return from;
    return directSolver() == DirectSolver::Accelerate ? 0 : 50000;
}

bool acceleratedLu()
{
    return luBackend() == Backend::Accelerate;
}

bool acceleratedCholesky()
{
    return choleskyBackend() == Backend::Accelerate;
}

bool accelerateInBuild()
{
#if defined(QUCS_ACCELERATE)
    return true;
#else
    return false;
#endif
}

QString acceleratedLuHindrance()
{
#if !defined(QUCS_ACCELERATE)
    return QStringLiteral("this build has no Accelerate");
#elif !defined(QUCS_ACCELERATE_LU)
    return QStringLiteral("this build's SDK has no Accelerate LU (macOS 15.5's)");
#else
    if (!luHere()) return QStringLiteral("this macOS is older than 26 (Accelerate's LU on macOS 15 stopped the program in semiconductor solves)");
    return QString();
#endif
}

SolverUse solverUse()
{
    SolverUse u;
    u.accelerateLu = usedAccelerateLu;
    u.eigenLu = usedEigenLu;
    u.accelerateCholesky = usedAccelerateCholesky;
    u.eigenCholesky = usedEigenCholesky;
    u.iterative = usedIterative;
    u.mumpsLu = usedMumpsLu;
    u.mumpsLdlt = usedMumpsLdlt;
    u.mumpsCholesky = usedMumpsCholesky;
    u.strumpackLu = usedStrumpackLu;
    u.accelerateLdlt = usedAccelerateLdlt;
    return u;
}

void countIterative()
{
    ++usedIterative;
}

QString solverUseText(const SolverUse& before, const SolverUse& after)
{
    QStringList used;
    if (after.accelerateLu > before.accelerateLu) used << QStringLiteral("Accelerate's LU");
    if (after.accelerateCholesky > before.accelerateCholesky) used << QStringLiteral("Accelerate's Cholesky");
    if (after.accelerateLdlt > before.accelerateLdlt) used << QStringLiteral("Accelerate's LDLT");
    if (after.mumpsLu > before.mumpsLu) used << QStringLiteral("MUMPS's LU");
    if (after.mumpsLdlt > before.mumpsLdlt) used << QStringLiteral("MUMPS's LDLT");
    if (after.mumpsCholesky > before.mumpsCholesky) used << QStringLiteral("MUMPS's Cholesky");
    if (after.strumpackLu > before.strumpackLu) used << QStringLiteral("STRUMPACK's LU");
    if (after.eigenLu > before.eigenLu) used << QStringLiteral("Eigen's LU");
    if (after.eigenCholesky > before.eigenCholesky) used << QStringLiteral("Eigen's Cholesky (LDLT)");
    if (after.iterative > before.iterative) used << QStringLiteral("Eigen's conjugate gradients");
    return used.join(QLatin1String(", "));
}

int acceleratedAnalysesMade()
{
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    return analysesMade;
#else
    return 0;
#endif
}

void setAcceleratedLuSecondsForTests(std::function<double()> seconds)
{
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    luSecondsForTests = std::move(seconds);
#else
    Q_UNUSED(seconds)
#endif
}

int acceleratedLuFactorizationsMade()
{
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    return luFactorizationsMade;
#else
    return 0;
#endif
}

QString directSolverName()
{
    return backendName(luBackend());
}

namespace {
/// An external library's factorization of a square matrix.
template <typename Scalar> std::unique_ptr<external::Factorization<Scalar>> makeExternal(Backend backend, external::Kind kind)
{
    if (backend == Backend::Mumps) return external::makeMumps<Scalar>(kind);
    if (backend == Backend::Strumpack) return external::makeStrumpack<Scalar>();
    return nullptr;
}

/// \a b solved by \a f (NaNs where it cannot be).
template <typename Matrix> Matrix externalSolve(const external::Factorization<typename Matrix::Scalar>* f, bool factored, int n, const Matrix& b)
{
    Matrix x = b;
    if (!f || !factored || b.rows() != n || !f->solve(x.data(), int(x.cols())))
        x.setConstant(typename Matrix::Scalar(std::numeric_limits<double>::quiet_NaN()));
    return x;
}
} // namespace

// ---------------------------------------------------------------------- LU

#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
namespace {
template <typename Scalar> struct AccelerateTypes;
template <> struct AccelerateTypes<double> {
    using Matrix = SparseMatrix_Double;
    using Factorization = SparseOpaqueFactorization_Double;
    using Dense = DenseVector_Double;
    static Matrix matrix(SparseMatrixStructure s, double* v) { return Matrix{s, v}; }
    static Dense dense(int n, double* v) { return Dense{n, v}; }
    static DenseMatrix_Double denseMatrix(int rows, int cols, double* v) { return DenseMatrix_Double{rows, cols, rows, SparseAttributes_t{}, v}; }
};
template <> struct AccelerateTypes<std::complex<double>> {
    using Matrix = SparseMatrix_Complex_Double;
    using Factorization = SparseOpaqueFactorization_Complex_Double;
    using Dense = DenseVector_Complex_Double;
    static Matrix matrix(SparseMatrixStructure s, std::complex<double>* v)
    {
        SparseAttributesComplex_t a{};
        a.kind = SparseOrdinary;
        return Matrix{SparseMatrixStructureComplex{s.rowCount, s.columnCount, s.columnStarts, s.rowIndices, a, s.blockSize},
                      reinterpret_cast<__SPARSE_double_complex*>(v)};
    }
    static Dense dense(int n, std::complex<double>* v) { return Dense{n, reinterpret_cast<__SPARSE_double_complex*>(v)}; }
    static DenseMatrix_Complex_Double denseMatrix(int rows, int cols, std::complex<double>* v)
    {
        return DenseMatrix_Complex_Double{rows, cols, rows, SparseAttributesComplex_t{}, reinterpret_cast<__SPARSE_double_complex*>(v)};
    }
};
} // namespace
#endif

template <typename Scalar>
struct SparseLu<Scalar>::Impl {
    bool accelerate = false;
    bool conditionChecked = false;
    bool manyAtOnce = false;   // setManyAtOnce()
    bool often = false;        // setFactorizedOften()
    bool metis = false;        // setMetisOrdering()
    bool eigenWhenSlow = false; // setEigenWhenSlow()
    int analyses = 0;
    Eigen::ComputationInfo info = Eigen::InvalidInput;
    std::string error;
    std::unique_ptr<Eigen::SparseLU<Matrix, KeptColamdOrdering<typename Matrix::StorageIndex>>> eigen;
    // The pattern Eigen's analysed (P, its values nought), as Accelerate's
    // below: a matrix within it is factorized as P, its other entries
    // nought (eigenFilled); one with an entry outside it, P becomes their
    // union, analysed again. (Factorized in an analysis of another pattern,
    // Eigen wrote past its arrays - a heap overflow under CI's sanitizers,
    // a SIGSEGV on macOS 15; analysed again at each new pattern, a Newton
    // whose entries come and go - an avalanche's, 2264 times in 8500 - paid
    // an analysis each time.)
    Matrix eigenPattern, eigenFilled;
    /// \a m within P: eigenFilled P with \a m's values, true; else false.
    bool fillEigen(const Matrix& m)
    {
        if (!eigen || m.rows() != eigenPattern.rows() || m.cols() != eigenPattern.cols()) return false;
        eigenFilled = eigenPattern;
        const auto* starts = eigenFilled.outerIndexPtr();
        const auto* rows = eigenFilled.innerIndexPtr();
        Scalar* values = eigenFilled.valuePtr();
        for (int j = 0; j < m.outerSize(); ++j) {
            const auto* from = rows + starts[j];
            const auto* to = rows + starts[j + 1];
            for (typename Matrix::InnerIterator it(m, j); it; ++it) {
                const auto* at = std::lower_bound(from, to, typename Matrix::StorageIndex(it.row()));
                if (at == to || *at != it.row()) return false;
                values[at - rows] = it.value();
            }
        }
        return true;
    }
    /// P \a m's pattern - with the old P's when \a unite and of its size -,
    /// analysed.
    void analyseEigen(const Matrix& m, bool unite)
    {
        Matrix pattern = m;
        pattern.makeCompressed();
        std::fill(pattern.valuePtr(), pattern.valuePtr() + pattern.nonZeros(), Scalar(0));
        if (unite && eigen && eigenPattern.rows() == m.rows() && eigenPattern.cols() == m.cols()) {
            // (A sum's pattern is the union; its values nought.)
            Matrix both = eigenPattern + pattern;
            pattern = std::move(both);
            pattern.makeCompressed();
        }
        eigenPattern = std::move(pattern);
        eigen = std::make_unique<Eigen::SparseLU<Matrix, KeptColamdOrdering<typename Matrix::StorageIndex>>>();
        eigen->analyzePattern(eigenPattern);
        ++analyses;
    }
    // The pattern analysed (P: long column starts, int rows) - Accelerate's,
    // MUMPS's and STRUMPACK's - and the values in it. A matrix of another
    // pattern within P is factorized in P, its other entries nought; one
    // with an entry outside it, P becomes their union and is analysed again
    // - a Newton's Jacobian whose entries come and go (an avalanche's
    // ionization where the field is high) analysed 2264 times in 8500
    // factorizations, each analysis eight factorizations' time.
    std::vector<long> starts;
    std::vector<int> rows;
    std::vector<Scalar> values;
    int n = 0;
    /// \a a's values put in P (false: an entry of it outside P).
    bool scatter(const Matrix& a)
    {
        if (a.rows() != n || a.cols() != n) return false;
        values.assign(rows.size(), Scalar(0));
        for (int j = 0; j < n; ++j) {
            long k = starts[std::size_t(j)];
            const long end = starts[std::size_t(j) + 1];
            for (typename Matrix::InnerIterator it(a, j); it; ++it) {
                const int i = int(it.row());
                while (k < end && rows[std::size_t(k)] < i) ++k;
                if (k == end || rows[std::size_t(k)] != i) return false;
                values[std::size_t(k)] += it.value();
            }
        }
        return true;
    }
    /// P with \a a's pattern added.
    void unite(const Matrix& a)
    {
        std::vector<long> s(std::size_t(n) + 1, 0);
        std::vector<int> r;
        r.reserve(rows.size() + std::size_t(a.nonZeros()));
        for (int j = 0; j < n; ++j) {
            long k = starts[std::size_t(j)];
            const long end = starts[std::size_t(j) + 1];
            typename Matrix::InnerIterator it(a, j);
            while (k < end || it) {
                const int p = k < end ? rows[std::size_t(k)] : std::numeric_limits<int>::max();
                const int q = it ? int(it.row()) : std::numeric_limits<int>::max();
                const int i = std::min(p, q);
                if (r.empty() || std::size_t(s[std::size_t(j)]) == r.size() || r.back() != i) r.push_back(i);
                if (p == i) ++k;
                if (q == i) ++it;
            }
            s[std::size_t(j) + 1] = long(r.size());
        }
        starts = std::move(s);
        rows = std::move(r);
    }
    // MUMPS's or STRUMPACK's (library: which; Eigen's none), analysed at its
    // first factorization of P - with its values -, made again for each
    // analysis.
    Backend library = Backend::Eigen;
    std::unique_ptr<external::Factorization<Scalar>> ext;
    bool extFactored = false;
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    using T = AccelerateTypes<Scalar>;
    bool analysed = false, factored = false;
    // Its analysis's quickest factorization (s; negative: none yet), and
    // whether one since took slowerThan() it: Eigen's LU from the next.
    double quickest = -1;
    bool slow = false;
    SparseOpaqueSymbolicFactorization symbolic{};
    typename T::Factorization numeric{};
    SparseMatrixStructure structure() const
    {
        SparseAttributes_t a{};
        a.kind = SparseOrdinary;
        return SparseMatrixStructure{n, n, const_cast<long*>(starts.data()), const_cast<int*>(rows.data()), a, 1};
    }
    void release()
    {
        if (__builtin_available(macOS 15.5, *)) {
            if (factored) SparseCleanup(numeric);
            if (analysed) SparseCleanup(symbolic);
        }
        factored = analysed = false;
    }
    /// P analysed (Accelerate's symbolic factorization).
    void analyse()
    {
        ++analyses;
        release();
        accelerateError.clear();
        info = Eigen::Success;
        if (n == 0) return;
        if (__builtin_available(macOS 15.5, *)) {
            const bool complex = !std::is_same_v<Scalar, double>;
            // (An ordering of its own another analysis.)
            const std::uint64_t hash = patternHash(starts, rows) ^ (metis ? 0x9e3779b97f4a7c15ull : 0ull);
            std::lock_guard<std::mutex> one(analysingLock);
            if (findAnalysed(complex, hash, starts, rows, &symbolic)) {
                analysed = true;
                return;
            }
            SparseMatrixStructure st = structure();
            ++analysesMade;
            SparseSymbolicFactorOptions so = symbolicOptions();
            if (metis) so.orderMethod = SparseOrderMetis;
            if constexpr (std::is_same_v<Scalar, double>) {
                symbolic = SparseFactor(SparseFactorizationLU, st, so);
            } else {
                SparseAttributesComplex_t ac{};
                ac.kind = SparseOrdinary;
                symbolic = SparseFactor(SparseFactorizationLU, SparseMatrixStructureComplex{st.rowCount, st.columnCount, st.columnStarts, st.rowIndices, ac, 1},
                                        so);
            }
            analysed = symbolic.status == SparseStatusOK;
            if (!analysed) {
                error = statusText(symbolic.status);
                SparseCleanup(symbolic);
                info = Eigen::InvalidInput;
            } else {
                keepAnalysed(complex, hash, starts, rows, symbolic);
            }
        }
    }
#endif
    ~Impl()
    {
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
        if (accelerate) release();
#endif
    }
};

template <typename Scalar> SparseLu<Scalar>::SparseLu() : a_impl(std::make_unique<Impl>()) {}
template <typename Scalar> SparseLu<Scalar>::~SparseLu() = default;

template <typename Scalar> void SparseLu<Scalar>::analyzePattern(const Matrix& given)
{
    Impl& d = *a_impl;
    d.error.clear();
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (d.accelerate) d.release();
#endif
    const Backend backend = luBackend();
    const int from = backend == Backend::Accelerate && d.often && !d.manyAtOnce ? acceleratedFromOften() : backendFrom(backend, d.manyAtOnce);
    const bool large = given.rows() == given.cols() && given.rows() >= from;
    d.accelerate = backend == Backend::Accelerate && large;
    d.library = (backend == Backend::Mumps || backend == Backend::Strumpack) && large ? backend : Backend::Eigen;
    d.ext.reset();
    d.extFactored = false;
    if (d.library != Backend::Eigen) {
        // (P its pattern; analysed by the library at its first
        // factorization, with its values.)
        d.eigen.reset();
        d.n = int(given.rows());
        d.starts.assign(std::size_t(d.n) + 1, 0);
        d.rows.clear();
        d.unite(given);
        d.info = Eigen::Success;
        return;
    }
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (d.accelerate) {
        d.eigen.reset();
        d.n = int(given.rows());
        d.starts.assign(std::size_t(d.n) + 1, 0);
        d.rows.clear();
        d.unite(given);
        d.quickest = -1;
        d.slow = false;
        d.analyse();
        return;
    }
#endif
    d.analyseEigen(given, false);
    // (Its info() only after a factorization - asserted in a Debug build;
    // its analysis does not fail.)
    d.info = Eigen::Success;
}

template <typename Scalar> void SparseLu<Scalar>::factorize(const Matrix& given)
{
    Impl& d = *a_impl;
    d.error.clear();
    if (d.library != Backend::Eigen) {
        if (given.rows() != d.n || given.cols() != d.n) {
            analyzePattern(given);
            if (d.library == Backend::Eigen) {
                factorize(given);
                return;
            }
        }
        d.extFactored = false;
        if (d.n == 0) {
            d.info = Eigen::Success;
            return;
        }
        // A pattern within P factorized there; one outside it, P their union
        // analysed again.
        const bool within = d.scatter(given);
        if (!within) {
            d.unite(given);
            (void)d.scatter(given);
        }
        if (!within || !d.ext) {
            ++d.analyses;
            d.ext = makeExternal<Scalar>(d.library, external::Kind::General);
            if (!d.ext || !d.ext->analyse(d.n, d.starts, d.rows, d.values)) {
                d.info = Eigen::InvalidInput;
                d.error = d.ext ? d.ext->error() : std::string("no such library in this build");
                d.ext.reset();
                return;
            }
        }
        ++(d.library == Backend::Mumps ? usedMumpsLu : usedStrumpackLu);
        if (!d.ext->factorize(d.values)) {
            d.info = Eigen::NumericalIssue;
            d.error = d.ext->error();
            return;
        }
        d.extFactored = true;
        const Check check = checkSolve(
            given,
            [&d](const Vector& b) {
                return externalSolve<Vector>(d.ext.get(), true, d.n, b);
            },
            d.library == Backend::Mumps ? "mumps-lu" : "strumpack-lu");
        if (check.backward < 1e-6 && (!d.conditionChecked || check.condition < singularCondition())) {
            d.info = Eigen::Success;
        } else {
            d.info = Eigen::NumericalIssue;
            d.error = checkText(check);
        }
        return;
    }
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (d.accelerate && d.slow && d.eigenWhenSlow) {
        // Its factorizations grown slow: Eigen's from here on, its pattern
        // analysed again. (A k-epsilon channel's later Newton Jacobians, of
        // 297 071 unknowns: 0.1 s at first, then 13-37 s - minutes each
        // in other runs -, where Eigen's take 2.3 s. So the channel solved
        // in 340 s, where Eigen's LU alone took 540 s.)
        d.release();
        d.accelerate = false;
        d.slow = false;
        d.analyseEigen(given, false);
    }
    if (d.accelerate) {
        if (__builtin_available(macOS 15.5, *)) {
            if (d.n == 0 && given.rows() == 0) {
                d.info = Eigen::Success;
                return;
            }
            if (given.rows() != d.n || given.cols() != d.n) {
                analyzePattern(given);
                if (d.info != Eigen::Success || !d.accelerate) {
                    if (!d.accelerate) factorize(given);
                    return;
                }
            }
            if (!d.analysed || !d.scatter(given)) {
                d.unite(given);
                d.analyse();
                if (d.info != Eigen::Success) return;
                (void)d.scatter(given);
            }
            auto m = Impl::T::matrix(d.structure(), d.values.data());
            SparseNumericFactorOptions o = std::is_same_v<Scalar, double> ? _SparseDefaultNumericFactorOptions_Double
                                                                          : _SparseDefaultNumericFactorOptions_Complex_Double;
            o.pivotTolerance = pivotTolerance();
            accelerateError.clear();
            ++usedAccelerateLu;
            // Factorized afresh each time, never refactorized: SparseRefactor
            // reuses the storage of the factorization before, its delayed
            // pivots' with it, and values that need more of it than that one
            // had (a k-epsilon flow's later Newton Jacobians) stopped the
            // program in Accelerate's solve or in the refactorization itself
            // (SIGSEGV, in Release). Afresh took no longer there: some 1 s a
            // factorization of 61 269 unknowns either way.
            if (d.factored) {
                SparseCleanup(d.numeric);
                d.factored = false;
            }
            const auto began = std::chrono::steady_clock::now();
            d.numeric = SparseFactor(d.symbolic, m, o);
            const double took = luSecondsForTests ? luSecondsForTests()
                                                  : std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
            d.factored = true;
            ++luFactorizationsMade;
            if (d.numeric.status == SparseStatusOK) {
                if (d.quickest >= 0 && took > slowerThan(d.quickest)) d.slow = true;
                d.quickest = d.quickest >= 0 ? std::min(d.quickest, took) : took;
            }
            const Check check = d.numeric.status == SparseStatusOK ? checkSolve(
                                                                         given,
                                                                         [&d](const Vector& b) {
                                                                             Vector x(b.size()), in = b;
                                                                             if (__builtin_available(macOS 15.5, *))
                                                                                 SparseSolve(d.numeric, Impl::T::dense(d.n, in.data()),
                                                                                             Impl::T::dense(d.n, x.data()));
                                                                             return x;
                                                                         },
                                                                         "accelerate-lu")
                                                                   : Check{};
            if (d.numeric.status == SparseStatusOK && check.backward < 1e-6 && (!d.conditionChecked || check.condition < singularCondition())) {
                d.info = Eigen::Success;
            } else if (d.numeric.status == SparseStatusOK) {
                d.info = Eigen::NumericalIssue;
                d.error = checkText(check);
            } else {
                d.info = Eigen::NumericalIssue;
                d.error = statusText(d.numeric.status);
                // (A failed one is not refactored: made again next time.)
                SparseCleanup(d.numeric);
                d.factored = false;
            }
            return;
        }
    }
#endif
    if (!d.fillEigen(given)) {
        d.analyseEigen(given, true);
        d.fillEigen(given);
    }
    ++usedEigenLu;
    d.eigen->factorize(d.eigenFilled);
    d.info = d.eigen->info();
    if (d.info != Eigen::Success) {
        d.error = d.eigen->lastErrorMessage();
        return;
    }
    if (!d.conditionChecked) return;
    const Check check = checkSolve(given, [&d](const Vector& b) { return Vector(d.eigen->solve(b)); }, "eigen-lu");
    if (check.backward >= 1e-6 || check.condition >= singularCondition()) {
        d.info = Eigen::NumericalIssue;
        d.error = checkText(check);
    }
}

template <typename Scalar> void SparseLu<Scalar>::setMetisOrdering(bool on)
{
    a_impl->metis = on;
}

template <typename Scalar> void SparseLu<Scalar>::setEigenWhenSlow(bool on)
{
    a_impl->eigenWhenSlow = on;
}

template <typename Scalar> void SparseLu<Scalar>::setManyAtOnce(bool on)
{
    a_impl->manyAtOnce = on;
}

template <typename Scalar> void SparseLu<Scalar>::setFactorizedOften(bool on)
{
    a_impl->often = on;
}

template <typename Scalar> void SparseLu<Scalar>::setSingularChecked(bool on)
{
    a_impl->conditionChecked = on;
}

template <typename Scalar> Eigen::ComputationInfo SparseLu<Scalar>::info() const
{
    return a_impl->info;
}

template <typename Scalar> std::string SparseLu<Scalar>::lastErrorMessage() const
{
    return a_impl->error;
}

template <typename Scalar> bool SparseLu<Scalar>::accelerated() const
{
    return a_impl->accelerate;
}

template <typename Scalar> Backend SparseLu<Scalar>::backend() const
{
    return a_impl->accelerate ? Backend::Accelerate : a_impl->library;
}

template <typename Scalar> QString SparseLu<Scalar>::name() const
{
    return backendName(backend()) + QStringLiteral("'s LU");
}

template <typename Scalar> int SparseLu<Scalar>::analyses() const
{
    return a_impl->analyses;
}

template <typename Scalar> long SparseLu<Scalar>::solveWorkspace() const
{
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    const Impl& d = *a_impl;
    if (d.accelerate && d.factored) return long(d.numeric.solveWorkspaceRequiredStatic + d.numeric.solveWorkspaceRequiredPerRHS);
#endif
    return 0;
}

template <typename Scalar> typename SparseLu<Scalar>::Vector SparseLu<Scalar>::solve(const Vector& b) const
{
    const Impl& d = *a_impl;
    if (d.library != Backend::Eigen) return externalSolve<Vector>(d.ext.get(), d.extFactored && d.info == Eigen::Success, d.n, b);
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (d.accelerate) {
        if (__builtin_available(macOS 15.5, *)) {
            Vector x(b.size());
            if (d.n == 0 || !d.factored || b.size() != d.n || d.info != Eigen::Success) {
                x.setConstant(Scalar(std::numeric_limits<double>::quiet_NaN()));
                return x;
            }
            Vector in = b;
            SparseSolve(d.numeric, Impl::T::dense(d.n, in.data()), Impl::T::dense(d.n, x.data()));
            return x;
        }
    }
#endif
    // (Not after a failed factorization: Eigen's solve would read nothing
    // there - NaNs, which the callers say are not finite.)
    if (!d.eigen || d.info != Eigen::Success) return Vector::Constant(b.size(), Scalar(std::numeric_limits<double>::quiet_NaN()));
    return Vector(d.eigen->solve(b));
}

template <typename Scalar> typename SparseLu<Scalar>::DenseMatrix SparseLu<Scalar>::solveMany(const DenseMatrix& b) const
{
    const Impl& d = *a_impl;
    if (d.library != Backend::Eigen) return externalSolve<DenseMatrix>(d.ext.get(), d.extFactored && d.info == Eigen::Success, d.n, b);
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (d.accelerate) {
        if (__builtin_available(macOS 15.5, *)) {
            DenseMatrix x = b;
            if (d.n == 0 || !d.factored || b.rows() != d.n || d.info != Eigen::Success) {
                x.setConstant(Scalar(std::numeric_limits<double>::quiet_NaN()));
                return x;
            }
            if (x.cols() > 0) SparseSolve(d.numeric, Impl::T::denseMatrix(d.n, int(x.cols()), x.data()));
            return x;
        }
    }
#endif
    if (!d.eigen || d.info != Eigen::Success) return DenseMatrix::Constant(b.rows(), b.cols(), Scalar(std::numeric_limits<double>::quiet_NaN()));
    return DenseMatrix(d.eigen->solve(b));
}

template class SparseLu<double>;
template class SparseLu<std::complex<double>>;

// ------------------------------------------------- complex symmetric LDLT

#if defined(QUCS_ACCELERATE)
namespace {

/// The last complex LDLT's symbolic factorization (Accelerate's: its METIS
/// ordering and analysis) kept, by its matrix's pattern: a sweep's every
/// wavelength - the same mesh, the same pattern - one analysis (9 s of a
/// 956,000-unknown solve's 45), a model solved again the same. One kept,
/// a reference of its own (SparseRetain): each factorization made from it
/// holds one too. Its pattern kept whole, beside it, and compared whole:
/// another pattern of as many unknowns and entries is analysed anew. (By a
/// 64-bit digest of it, two that met in it would have shared an analysis
/// that is not the other's.)
struct KeptSymbolic {
    std::mutex lock;
    bool held = false;
    std::vector<long> starts;
    std::vector<int> rows;
    /// Whether \a starts and \a rows (\a n + 1 and \a nonZeros) are the
    /// kept pattern. Under the lock.
    bool isKept(const std::vector<long>& s, const int* r, long nonZeros) const
    {
        return held && s == starts && long(rows.size()) == nonZeros && std::equal(rows.begin(), rows.end(), r);
    }
    void keep(const std::vector<long>& s, const int* r, long nonZeros)
    {
        starts = s;
        rows.assign(r, r + nonZeros);
    }
    SparseOpaqueSymbolicFactorization symbolic{};
    ~KeptSymbolic()
    {
        if (held) SparseCleanup(symbolic);
    }
};

/// The complex LDLT's kept, or the real one's (SparseRealLdlt).
KeptSymbolic& keptLdltSymbolic(bool real = false)
{
    static KeptSymbolic kept, keptReal;
    return real ? keptReal : kept;
}

} // namespace
#endif

struct SparseComplexLdlt::Impl {
    bool accelerate = false;
    double limit = 0, bytes = 0;
    Eigen::ComputationInfo info = Eigen::InvalidInput;
    std::string error;
    std::unique_ptr<SparseLu<std::complex<double>>> lu;   // where Accelerate's LDLT is not
    // MUMPS's LDLT: its lower triangle's pattern and values.
    std::unique_ptr<external::Factorization<std::complex<double>>> mumps;
    int mumpsN = 0;
    bool mumpsFactored = false;
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    Matrix lower;
    std::vector<long> starts;
    int n = 0;
    bool analysed = false, factored = false;
    bool reusedAnalysis = false;
    SparseOpaqueSymbolicFactorization symbolic{};
    SparseOpaqueFactorization_Complex_Double numeric{};
    SparseMatrixStructureComplex structure()
    {
        SparseAttributesComplex_t a{};
        a.kind = SparseSymmetric;
        a.triangle = SparseLowerTriangle;
        return SparseMatrixStructureComplex{n, n, starts.data(), lower.innerIndexPtr(), a, 1};
    }
    void release()
    {
        if (factored) SparseCleanup(numeric);
        if (analysed) SparseCleanup(symbolic);
        factored = analysed = false;
    }
#endif
    ~Impl()
    {
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
        release();
#endif
    }
};

SparseComplexLdlt::SparseComplexLdlt() : a_impl(std::make_unique<Impl>()) {}
SparseComplexLdlt::~SparseComplexLdlt() = default;

void SparseComplexLdlt::compute(const Matrix& a)
{
    Impl& d = *a_impl;
    d.error.clear();
    d.accelerate = false;
    d.mumps.reset();
    d.mumpsFactored = false;
    d.bytes = 0;
    if (luBackend() == Backend::Mumps && a.rows() == a.cols() && a.rows() >= mumpsFrom()) {
        d.lu.reset();
        Matrix lower = a.triangularView<Eigen::Lower>();
        lower.makeCompressed();
        d.mumpsN = int(a.rows());
        d.info = Eigen::Success;
        d.mumps = external::makeMumps<std::complex<double>>(external::Kind::Symmetric);
        if (d.mumpsN == 0) return;
        const std::vector<long> starts(lower.outerIndexPtr(), lower.outerIndexPtr() + lower.cols() + 1);
        const std::vector<int> rows(lower.innerIndexPtr(), lower.innerIndexPtr() + lower.nonZeros());
        const std::vector<std::complex<double>> values(lower.valuePtr(), lower.valuePtr() + lower.nonZeros());
        if (!d.mumps->analyse(d.mumpsN, starts, rows, values)) {
            d.error = d.mumps->error();
            d.info = Eigen::InvalidInput;
            return;
        }
        d.bytes = d.mumps->bytes();
        if (d.limit > 0 && d.bytes > d.limit) {
            char text[160];
            std::snprintf(text, sizeof text, "its factors would take %.1f GB, past the limit of %.1f GB", d.bytes / 1073741824.0,
                          d.limit / 1073741824.0);
            d.error = text;
            d.info = Eigen::InvalidInput;
            return;
        }
        ++usedMumpsLdlt;
        if (!d.mumps->factorize(values)) {
            d.error = d.mumps->error();
            d.info = Eigen::NumericalIssue;
            return;
        }
        d.mumpsFactored = true;
        const Check check = checkSolve(
            a, [&d](const Vector& b) { return externalSolve<Vector>(d.mumps.get(), true, d.mumpsN, b); }, "mumps-ldlt");
        if (check.backward >= 1e-6) {
            d.info = Eigen::NumericalIssue;
            d.error = checkText(check);
        }
        return;
    }
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (acceleratedLu() && a.rows() == a.cols()) {
        if (__builtin_available(macOS 26.0, *)) {
            d.accelerate = true;
            d.lu.reset();
            d.release();
            d.lower = a.triangularView<Eigen::Lower>();
            d.lower.makeCompressed();
            d.n = int(a.rows());
            d.starts.assign(d.lower.outerIndexPtr(), d.lower.outerIndexPtr() + d.lower.cols() + 1);
            d.info = Eigen::Success;
            if (d.n == 0) return;
            accelerateError.clear();
            // The pattern's analysis kept from the last of the same pattern,
            // or made and kept.
            const long nonZeros = long(d.lower.nonZeros());
            KeptSymbolic& kept = keptLdltSymbolic();
            bool reused = false;
            {
                std::lock_guard<std::mutex> lock(kept.lock);
                if (kept.isKept(d.starts, d.lower.innerIndexPtr(), nonZeros)) {
                    d.symbolic = SparseRetain(kept.symbolic);
                    reused = true;
                }
            }
            if (!reused) {
                SparseSymbolicFactorOptions so = symbolicOptions();
                so.orderMethod = SparseOrderMetis;
                d.symbolic = SparseFactor(SparseFactorizationLDLT, d.structure(), so);
                if (d.symbolic.status == SparseStatusOK) {
                    std::lock_guard<std::mutex> lock(kept.lock);
                    if (kept.held) SparseCleanup(kept.symbolic);
                    kept.symbolic = SparseRetain(d.symbolic);
                    kept.held = true;
                    kept.keep(d.starts, d.lower.innerIndexPtr(), nonZeros);
                }
            }
            d.reusedAnalysis = reused;
            d.analysed = d.symbolic.status == SparseStatusOK;
            if (!d.analysed) {
                d.error = statusText(d.symbolic.status);
                SparseCleanup(d.symbolic);
                d.info = Eigen::InvalidInput;
                return;
            }
            // (Complex: twice a double's factor and workspace.)
            d.bytes = 2.0 * (double(d.symbolic.factorSize_Double) + double(d.symbolic.workspaceSize_Double));
            if (d.limit > 0 && d.bytes > d.limit) {
                char text[160];
                std::snprintf(text, sizeof text, "its factors would take %.1f GB, past the limit of %.1f GB", d.bytes / 1073741824.0,
                              d.limit / 1073741824.0);
                d.error = text;
                d.info = Eigen::InvalidInput;
                return;
            }
            SparseMatrix_Complex_Double m{d.structure(), reinterpret_cast<__SPARSE_double_complex*>(d.lower.valuePtr())};
            ++usedAccelerateLu;
            d.numeric = SparseFactor(d.symbolic, m);
            d.factored = d.numeric.status == SparseStatusOK;
            if (!d.factored) {
                d.error = statusText(d.numeric.status);
                SparseCleanup(d.numeric);
                d.info = Eigen::NumericalIssue;
            }
            return;
        }
    }
#endif
    d.lu = std::make_unique<SparseLu<std::complex<double>>>();
    d.lu->setMetisOrdering(true);
    d.lu->compute(a);
    d.info = d.lu->info();
    if (d.info != Eigen::Success) d.error = d.lu->lastErrorMessage();
}

bool SparseComplexLdlt::reusedAnalysis() const
{
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    return a_impl->accelerate && a_impl->reusedAnalysis;
#else
    return false;
#endif
}

Eigen::ComputationInfo SparseComplexLdlt::info() const
{
    return a_impl->info;
}

std::string SparseComplexLdlt::lastErrorMessage() const
{
    return a_impl->error;
}

SparseComplexLdlt::DenseMatrix SparseComplexLdlt::solveMany(const DenseMatrix& b) const
{
    const Impl& d = *a_impl;
    if (d.mumps) return externalSolve<DenseMatrix>(d.mumps.get(), d.mumpsFactored && d.info == Eigen::Success, d.mumpsN, b);
#if defined(QUCS_ACCELERATE) && defined(QUCS_ACCELERATE_LU)
    if (d.accelerate) {
        DenseMatrix x = b;
        if (d.n == 0 || !d.factored || b.rows() != d.n || d.info != Eigen::Success) {
            x.setConstant(std::complex<double>(std::numeric_limits<double>::quiet_NaN()));
            return x;
        }
        if (__builtin_available(macOS 26.0, *)) {
            if (x.cols() > 0)
                SparseSolve(d.numeric, DenseMatrix_Complex_Double{d.n, int(x.cols()), d.n, SparseAttributesComplex_t{},
                                                                  reinterpret_cast<__SPARSE_double_complex*>(x.data())});
        }
        return x;
    }
#endif
    if (!d.lu || d.info != Eigen::Success) return DenseMatrix::Constant(b.rows(), b.cols(), std::complex<double>(std::numeric_limits<double>::quiet_NaN()));
    return d.lu->solveMany(b);
}

SparseComplexLdlt::Vector SparseComplexLdlt::solve(const Vector& b) const
{
    DenseMatrix B = b;
    return solveMany(B).col(0);
}

void SparseComplexLdlt::setMemoryLimit(double bytes)
{
    a_impl->limit = bytes;
}

double SparseComplexLdlt::factorBytes() const
{
    return a_impl->bytes;
}

QString SparseComplexLdlt::name() const
{
    if (a_impl->accelerate) return QStringLiteral("Accelerate's LDLT");
    if (a_impl->mumps) return QStringLiteral("MUMPS's LDLT");
    return a_impl->lu ? a_impl->lu->name() : QStringLiteral("Eigen's LU");
}

// --------------------------------------------- real symmetric indefinite LDLT

struct SparseRealLdlt::Impl {
    Backend backend = Backend::Eigen;
    double limit = 0, bytes = 0;
    double analysisSeconds = 0, factorSeconds = 0;
    Eigen::ComputationInfo info = Eigen::InvalidInput;
    std::string error;
    bool reusedAnalysis = false;
    std::unique_ptr<SparseLu<double>> lu;   // Eigen's or STRUMPACK's
    std::unique_ptr<external::Factorization<double>> mumps;
    int mumpsN = 0;
    bool mumpsFactored = false;
#if defined(QUCS_ACCELERATE)
    Matrix lower;
    std::vector<long> starts;
    int n = 0;
    bool analysed = false, factored = false;
    SparseOpaqueSymbolicFactorization symbolic{};
    SparseOpaqueFactorization_Double numeric{};
    SparseMatrixStructure structure()
    {
        SparseAttributes_t a{};
        a.kind = SparseSymmetric;
        a.triangle = SparseLowerTriangle;
        return SparseMatrixStructure{n, n, starts.data(), lower.innerIndexPtr(), a, 1};
    }
    void release()
    {
        if (factored) SparseCleanup(numeric);
        if (analysed) SparseCleanup(symbolic);
        factored = analysed = false;
    }
#endif
    /// Past the memory limit: said, not factorized.
    bool pastLimit()
    {
        if (!(limit > 0) || bytes <= limit) return false;
        char text[160];
        std::snprintf(text, sizeof text, "its factors would take %.1f GB, past the limit of %.1f GB", bytes / 1073741824.0, limit / 1073741824.0);
        error = text;
        info = Eigen::InvalidInput;
        return true;
    }
    ~Impl()
    {
#if defined(QUCS_ACCELERATE)
        release();
#endif
    }
};

SparseRealLdlt::SparseRealLdlt() : a_impl(std::make_unique<Impl>()) {}
SparseRealLdlt::~SparseRealLdlt() = default;

void SparseRealLdlt::compute(const Matrix& a)
{
    Impl& d = *a_impl;
    d.error.clear();
    d.bytes = 0;
    d.analysisSeconds = d.factorSeconds = 0;
    d.reusedAnalysis = false;
    d.lu.reset();
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
    Clock::time_point started = Clock::now();
    d.mumps.reset();
    d.mumpsFactored = false;
#if defined(QUCS_ACCELERATE)
    d.release();
#endif
    if (a.rows() != a.cols()) {
        d.info = Eigen::InvalidInput;
        d.error = "the matrix is not square";
        return;
    }
    const Backend chosen = choleskyBackend();
    d.backend = a.rows() >= backendFrom(chosen) ? chosen : Backend::Eigen;
    if (d.backend == Backend::Mumps) {
        Matrix lower = a.triangularView<Eigen::Lower>();
        lower.makeCompressed();
        d.mumpsN = int(a.rows());
        d.info = Eigen::Success;
        d.mumps = external::makeMumps<double>(external::Kind::Symmetric);
        if (d.mumpsN == 0) return;
        const std::vector<long> starts(lower.outerIndexPtr(), lower.outerIndexPtr() + lower.cols() + 1);
        const std::vector<int> rows(lower.innerIndexPtr(), lower.innerIndexPtr() + lower.nonZeros());
        const std::vector<double> values(lower.valuePtr(), lower.valuePtr() + lower.nonZeros());
        if (!d.mumps || !d.mumps->analyse(d.mumpsN, starts, rows, values)) {
            d.error = d.mumps ? d.mumps->error() : std::string("no MUMPS in this build");
            d.info = Eigen::InvalidInput;
            return;
        }
        d.analysisSeconds = since(started);
        d.bytes = d.mumps->bytes();
        if (d.pastLimit()) return;
        ++usedMumpsLdlt;
        started = Clock::now();
        const bool factored = d.mumps->factorize(values);
        d.factorSeconds = since(started);
        if (!factored) {
            d.error = d.mumps->error();
            d.info = Eigen::NumericalIssue;
            return;
        }
        d.mumpsFactored = true;
        const Check check = checkSolve(
            a, [&d](const Eigen::VectorXd& b) { return externalSolve<Eigen::VectorXd>(d.mumps.get(), true, d.mumpsN, b); }, "mumps-ldlt-real");
        if (check.backward >= 1e-6) {
            d.info = Eigen::NumericalIssue;
            d.error = checkText(check);
        }
        return;
    }
#if defined(QUCS_ACCELERATE)
    if (d.backend == Backend::Accelerate) {
        d.lower = a.triangularView<Eigen::Lower>();
        d.lower.makeCompressed();
        d.n = int(a.rows());
        d.starts.assign(d.lower.outerIndexPtr(), d.lower.outerIndexPtr() + d.lower.cols() + 1);
        d.info = Eigen::Success;
        if (d.n == 0) return;
        accelerateError.clear();
        // The pattern's analysis kept from the last real LDLT of the same
        // pattern, or made and kept.
        const long nonZeros = long(d.lower.nonZeros());
        KeptSymbolic& kept = keptLdltSymbolic(true);
        {
            std::lock_guard<std::mutex> lock(kept.lock);
            if (kept.isKept(d.starts, d.lower.innerIndexPtr(), nonZeros)) {
                d.symbolic = SparseRetain(kept.symbolic);
                d.reusedAnalysis = true;
            }
        }
        if (!d.reusedAnalysis) {
            SparseSymbolicFactorOptions so = symbolicOptions();
            so.orderMethod = SparseOrderMetis;
            // (Its default LDLT, threshold partial pivoting: the supernodal
            // Bunch-Kaufman one, which pivots within a supernode alone, left a
            // coax's saddle point a backward error of 9e-6.)
            d.symbolic = SparseFactor(SparseFactorizationLDLT, d.structure(), so);
            if (d.symbolic.status == SparseStatusOK) {
                std::lock_guard<std::mutex> lock(kept.lock);
                if (kept.held) SparseCleanup(kept.symbolic);
                kept.symbolic = SparseRetain(d.symbolic);
                kept.held = true;
                kept.keep(d.starts, d.lower.innerIndexPtr(), nonZeros);
            }
        }
        d.analysed = d.symbolic.status == SparseStatusOK;
        d.analysisSeconds = since(started);
        if (!d.analysed) {
            d.error = statusText(d.symbolic.status);
            SparseCleanup(d.symbolic);
            d.info = Eigen::InvalidInput;
            return;
        }
        d.bytes = double(d.symbolic.factorSize_Double) + double(d.symbolic.workspaceSize_Double);
        if (d.pastLimit()) return;
        SparseMatrix_Double m{d.structure(), d.lower.valuePtr()};
        ++usedAccelerateLdlt;
        started = Clock::now();
        d.numeric = SparseFactor(d.symbolic, m);
        d.factorSeconds = since(started);
        d.factored = d.numeric.status == SparseStatusOK;
        if (!d.factored) {
            d.error = statusText(d.numeric.status);
            SparseCleanup(d.numeric);
            d.info = Eigen::NumericalIssue;
            return;
        }
        const Check check = checkSolve(a, [this](const Eigen::VectorXd& b) { return solve(b); }, "accelerate-ldlt");
        if (check.backward >= 1e-6) {
            d.info = Eigen::NumericalIssue;
            d.error = checkText(check);
        }
        return;
    }
#endif
    // (Eigen's sparse LDLT does not pivot - a saddle point's zero block
    // stops it -: an LU, Eigen's or STRUMPACK's.)
    d.backend = Backend::Eigen;
    d.lu = std::make_unique<SparseLu<double>>();
    d.lu->compute(a);
    d.factorSeconds = since(started);
    d.info = d.lu->info();
    if (d.info != Eigen::Success) d.error = d.lu->lastErrorMessage();
}

Eigen::ComputationInfo SparseRealLdlt::info() const
{
    return a_impl->info;
}

std::string SparseRealLdlt::lastErrorMessage() const
{
    return a_impl->error;
}

Eigen::MatrixXd SparseRealLdlt::solveMany(const Eigen::MatrixXd& b) const
{
    const Impl& d = *a_impl;
    if (d.mumps) return externalSolve<Eigen::MatrixXd>(d.mumps.get(), d.mumpsFactored && d.info == Eigen::Success, d.mumpsN, b);
#if defined(QUCS_ACCELERATE)
    if (d.backend == Backend::Accelerate) {
        Eigen::MatrixXd x = b;
        if (d.n == 0 || !d.factored || b.rows() != d.n || d.info != Eigen::Success) {
            if (d.n != 0 || b.rows() != 0) x.setConstant(std::numeric_limits<double>::quiet_NaN());
            return x;
        }
        if (x.cols() > 0) SparseSolve(d.numeric, DenseMatrix_Double{d.n, int(x.cols()), d.n, SparseAttributes_t{}, x.data()});
        return x;
    }
#endif
    if (!d.lu || d.info != Eigen::Success) return Eigen::MatrixXd::Constant(b.rows(), b.cols(), std::numeric_limits<double>::quiet_NaN());
    return d.lu->solveMany(b);
}

Eigen::VectorXd SparseRealLdlt::solve(const Eigen::VectorXd& b) const
{
    const Eigen::MatrixXd B = b;
    return solveMany(B).col(0);
}

QString SparseRealLdlt::name() const
{
    if (a_impl->backend == Backend::Accelerate) return QStringLiteral("Accelerate's LDLT");
    if (a_impl->mumps) return QStringLiteral("MUMPS's LDLT");
    return a_impl->lu ? a_impl->lu->name() : QStringLiteral("Eigen's LU");
}

Backend SparseRealLdlt::backend() const
{
    if (a_impl->lu) return a_impl->lu->backend();
    return a_impl->backend;
}

void SparseRealLdlt::setMemoryLimit(double bytes)
{
    a_impl->limit = bytes;
}

double SparseRealLdlt::factorBytes() const
{
    return a_impl->bytes;
}

double SparseRealLdlt::analysisSeconds() const
{
    return a_impl->analysisSeconds;
}

double SparseRealLdlt::factorSeconds() const
{
    return a_impl->factorSeconds;
}

bool SparseRealLdlt::reusedAnalysis() const
{
    return a_impl->backend == Backend::Accelerate && a_impl->reusedAnalysis;
}

// ---------------------------------------------------------------- Cholesky

struct SparseCholesky::Impl {
    bool accelerate = false;
    Ordering ordering = Ordering::Default;
    Eigen::ComputationInfo info = Eigen::InvalidInput;
    // Singular to rounding (not: not positive definite), and why.
    bool singular = false;
    std::string error;
    /// A factorization's check read: singular to rounding said.
    void judge(const Check& c)
    {
        if (c.backward < 1e-6 && c.condition < singularCondition()) return;
        info = Eigen::NumericalIssue;
        singular = true;
        error = checkText(c);
    }
    std::unique_ptr<Eigen::SimplicialLDLT<Matrix>> eigen;
    // MUMPS's (its lower triangle) or STRUMPACK's (the whole matrix): the
    // part given it - its pattern compared at each factorization, analysed
    // again where it changed -, made at the first factorization.
    Backend library = Backend::Eigen;
    std::unique_ptr<external::Factorization<double>> ext;
    Matrix part;
    bool extFactored = false;
    Matrix partOf(const Matrix& a) const
    {
        Matrix m = library == Backend::Mumps ? Matrix(a.triangularView<Eigen::Lower>()) : a;
        m.makeCompressed();
        return m;
    }
#if defined(QUCS_ACCELERATE)
    // (Its lower triangle's pattern, kept: the matrix is given whole.)
    Matrix lower;
    std::vector<long> starts;
    int n = 0;
    bool analysed = false, factored = false;
    SparseOpaqueSymbolicFactorization symbolic{};
    SparseOpaqueFactorization_Double numeric{};
    // (A block solve's scratch, kept: allocated a call, a time-domain
    // solve's thousands of steps took four times the factors' reading.)
    mutable std::vector<double> workspace;
    SparseMatrixStructure structure()
    {
        SparseAttributes_t a{};
        a.kind = SparseSymmetric;
        a.triangle = SparseLowerTriangle;
        return SparseMatrixStructure{n, n, starts.data(), lower.innerIndexPtr(), a, 1};
    }
    void release()
    {
        if (factored) SparseCleanup(numeric);
        if (analysed) SparseCleanup(symbolic);
        factored = analysed = false;
    }
#endif
    ~Impl()
    {
#if defined(QUCS_ACCELERATE)
        if (accelerate) release();
#endif
    }
};

SparseCholesky::SparseCholesky() : a_impl(std::make_unique<Impl>()) {}
SparseCholesky::~SparseCholesky() = default;

void SparseCholesky::setOrdering(Ordering ordering)
{
    a_impl->ordering = ordering;
}

void SparseCholesky::analyzePattern(const Matrix& a)
{
    Impl& d = *a_impl;
    const Backend backend = choleskyBackend();
    const bool large = a.rows() == a.cols() && a.rows() >= backendFrom(backend);
#if defined(QUCS_ACCELERATE)
    if (d.accelerate) d.release();
#endif
    d.accelerate = backend == Backend::Accelerate && large;
    d.library = (backend == Backend::Mumps || backend == Backend::Strumpack) && large ? backend : Backend::Eigen;
    d.ext.reset();
    d.extFactored = false;
    if (d.library != Backend::Eigen) {
        d.eigen.reset();
        d.part = d.partOf(a);
        d.info = Eigen::Success;
        return;
    }
#if defined(QUCS_ACCELERATE)
    if (d.accelerate) {
        d.release();
        d.lower = a.triangularView<Eigen::Lower>();
        d.lower.makeCompressed();
        d.n = int(a.rows());
        d.starts.assign(d.lower.outerIndexPtr(), d.lower.outerIndexPtr() + d.lower.cols() + 1);
        accelerateError.clear();
        if (d.n > 0) {
            SparseSymbolicFactorOptions o = symbolicOptions();
            if (d.ordering == Ordering::Metis) o.orderMethod = SparseOrderMetis;
            d.symbolic = SparseFactor(SparseFactorizationCholesky, d.structure(), o);
            d.analysed = d.symbolic.status == SparseStatusOK;
            if (!d.analysed) SparseCleanup(d.symbolic);
        }
        d.info = d.analysed || d.n == 0 ? Eigen::Success : Eigen::InvalidInput;
        return;
    }
#endif
    d.eigen = std::make_unique<Eigen::SimplicialLDLT<Matrix>>();
    d.eigen->analyzePattern(a);
    d.info = Eigen::Success;
}

void SparseCholesky::factorize(const Matrix& a)
{
    Impl& d = *a_impl;
    d.singular = false;
    d.error.clear();
    if (d.library != Backend::Eigen) {
        d.extFactored = false;
        Matrix part = d.partOf(a);
        const bool same = part.rows() == d.part.rows() && part.nonZeros() == d.part.nonZeros()
                          && std::equal(part.outerIndexPtr(), part.outerIndexPtr() + part.cols() + 1, d.part.outerIndexPtr())
                          && std::equal(part.innerIndexPtr(), part.innerIndexPtr() + part.nonZeros(), d.part.innerIndexPtr());
        if (!same) {
            // (Another pattern - or size -: the backend asked again.)
            analyzePattern(a);
            if (d.library == Backend::Eigen) {
                factorize(a);
                return;
            }
        }
        d.part = std::move(part);
        const int n = int(d.part.rows());
        if (n == 0) {
            d.info = Eigen::Success;
            return;
        }
        const std::vector<double> values(d.part.valuePtr(), d.part.valuePtr() + d.part.nonZeros());
        if (!d.ext) {
            d.ext = d.library == Backend::Mumps ? external::makeMumps<double>(external::Kind::PositiveDefinite) : external::makeStrumpack<double>();
            const std::vector<long> starts(d.part.outerIndexPtr(), d.part.outerIndexPtr() + n + 1);
            const std::vector<int> rows(d.part.innerIndexPtr(), d.part.innerIndexPtr() + d.part.nonZeros());
            if (!d.ext->analyse(n, starts, rows, values)) {
                d.info = Eigen::InvalidInput;
                d.error = d.ext->error();
                d.ext.reset();
                return;
            }
        }
        ++(d.library == Backend::Mumps ? usedMumpsCholesky : usedStrumpackLu);
        if (!d.ext->factorize(values)) {
            // (A pivot of nought: singular to rounding, said - an LU would
            // solve it, garbage. Else - not positive definite, MUMPS's -40 -
            // its LU checked in turn, as where Eigen's LDLT failed.)
            d.info = Eigen::NumericalIssue;
            d.singular = d.ext->singular();
            d.error = d.singular ? "singular to rounding: " + d.ext->error() : d.ext->error();
            return;
        }
        // (MUMPS's LDLT without pivoting: a negative pivot, not positive
        // definite - the caller takes an LU.)
        if (d.ext->negativePivots() > 0) {
            d.info = Eigen::NumericalIssue;
            d.error = "the matrix is not positive definite (" + std::to_string(d.ext->negativePivots()) + " negative pivots)";
            return;
        }
        d.extFactored = true;
        d.info = Eigen::Success;
        d.judge(checkSolve(
            a, [&d, n](const Eigen::VectorXd& b) { return externalSolve<Eigen::VectorXd>(d.ext.get(), true, n, b); },
            d.library == Backend::Mumps ? "mumps-cholesky" : "strumpack-lu"));
        if (d.info != Eigen::Success) d.extFactored = false;
        return;
    }
#if defined(QUCS_ACCELERATE)
    if (d.accelerate) {
        if (d.n == 0) {
            d.info = Eigen::Success;
            return;
        }
        if (!d.analysed) {
            d.info = Eigen::InvalidInput;
            return;
        }
        // (Its lower triangle's values; its pattern another than the one
        // analysed: analysed again.)
        Matrix lower = a.triangularView<Eigen::Lower>();
        lower.makeCompressed();
        if (lower.nonZeros() != d.lower.nonZeros() || !std::equal(d.starts.begin(), d.starts.end(), lower.outerIndexPtr())
            || !std::equal(d.lower.innerIndexPtr(), d.lower.innerIndexPtr() + d.lower.nonZeros(), lower.innerIndexPtr())) {
            analyzePattern(a);
            if (d.info != Eigen::Success || d.n == 0) return;
        }
        d.lower = std::move(lower);
        d.starts.assign(d.lower.outerIndexPtr(), d.lower.outerIndexPtr() + d.lower.cols() + 1);
        SparseMatrix_Double m{d.structure(), d.lower.valuePtr()};
        accelerateError.clear();
        ++usedAccelerateCholesky;
        if (d.factored) {
            SparseRefactor(m, &d.numeric);
        } else {
            d.numeric = SparseFactor(d.symbolic, m);
            d.factored = true;
        }
        // (Not positive definite: a pivot of nought or less, said as Eigen's
        // LDLT would be read - the caller takes an LU. Nor singular to
        // rounding: then too, its LU checked in turn.)
        d.info = d.numeric.status == SparseStatusOK ? Eigen::Success : Eigen::NumericalIssue;
        if (d.info == Eigen::Success) {
            const Check check = checkSolve(
                a,
                [&d](const Eigen::VectorXd& b) {
                    Eigen::VectorXd x(b.size()), in = b;
                    SparseSolve(d.numeric, DenseVector_Double{d.n, in.data()}, DenseVector_Double{d.n, x.data()});
                    return x;
                },
                "accelerate-cholesky");
            d.judge(check);
        }
        if (d.info != Eigen::Success) {
            SparseCleanup(d.numeric);
            d.factored = false;
        }
        return;
    }
#endif
    if (!d.eigen) {
        d.eigen = std::make_unique<Eigen::SimplicialLDLT<Matrix>>();
        d.eigen->analyzePattern(a);
    }
    ++usedEigenCholesky;
    d.eigen->factorize(a);
    d.info = d.eigen->info();
    // (A Cholesky of a matrix not positive definite: a pivot of 0 or less.
    // Nor singular to rounding.)
    if (d.info == Eigen::Success && !(d.eigen->vectorD().array() > 0).all()) d.info = Eigen::NumericalIssue;
    if (d.info == Eigen::Success) d.judge(checkSolve(a, [&d](const Eigen::VectorXd& b) { return Eigen::VectorXd(d.eigen->solve(b)); }, "eigen-ldlt"));
}

bool SparseCholesky::singularToRounding() const
{
    return a_impl->singular;
}

std::string SparseCholesky::lastErrorMessage() const
{
    return a_impl->error;
}

Eigen::ComputationInfo SparseCholesky::info() const
{
    return a_impl->info;
}

Eigen::VectorXd SparseCholesky::solve(const Eigen::VectorXd& b) const
{
    Impl& d = *a_impl;
    if (d.library != Backend::Eigen) return externalSolve<Eigen::VectorXd>(d.ext.get(), d.extFactored, int(d.part.rows()), b);
#if defined(QUCS_ACCELERATE)
    if (d.accelerate) {
        Eigen::VectorXd x(b.size());
        if (d.n == 0 || !d.factored || b.size() != d.n) {
            x.setConstant(std::numeric_limits<double>::quiet_NaN());
            return x;
        }
        Eigen::VectorXd in = b;
        SparseSolve(d.numeric, DenseVector_Double{d.n, in.data()}, DenseVector_Double{d.n, x.data()});
        return x;
    }
#endif
    if (!d.eigen || d.info != Eigen::Success) return Eigen::VectorXd::Constant(b.size(), std::numeric_limits<double>::quiet_NaN());
    return Eigen::VectorXd(d.eigen->solve(b));
}

Eigen::MatrixXd SparseCholesky::solveMany(const Eigen::MatrixXd& b) const
{
    Impl& d = *a_impl;
    if (d.library != Backend::Eigen) return externalSolve<Eigen::MatrixXd>(d.ext.get(), d.extFactored, int(d.part.rows()), b);
#if defined(QUCS_ACCELERATE)
    if (d.accelerate) {
        Eigen::MatrixXd x = b;
        if (d.n == 0 || !d.factored || b.rows() != d.n) {
            x.setConstant(std::numeric_limits<double>::quiet_NaN());
            return x;
        }
        if (x.cols() > 0) {
            const std::size_t bytes = d.numeric.solveWorkspaceRequiredStatic + std::size_t(x.cols()) * d.numeric.solveWorkspaceRequiredPerRHS;
            if (d.workspace.size() * sizeof(double) < bytes) d.workspace.assign(bytes / sizeof(double) + 1, 0.0);
            SparseSolve(d.numeric, DenseMatrix_Double{d.n, int(x.cols()), d.n, SparseAttributes_t{}, x.data()}, d.workspace.data());
        }
        return x;
    }
#endif
    if (!d.eigen || d.info != Eigen::Success) return Eigen::MatrixXd::Constant(b.rows(), b.cols(), std::numeric_limits<double>::quiet_NaN());
    return Eigen::MatrixXd(d.eigen->solve(b));
}

double SparseCholesky::factorBytes() const
{
    if (a_impl->ext) return a_impl->ext->bytes();
#if defined(QUCS_ACCELERATE)
    const Impl& d = *a_impl;
    if (d.accelerate && d.analysed) return double(d.symbolic.factorSize_Double) + double(d.symbolic.workspaceSize_Double);
#endif
    return 0;
}

Backend SparseCholesky::backend() const
{
    return a_impl->accelerate ? Backend::Accelerate : a_impl->library;
}

QString SparseCholesky::name() const
{
    if (a_impl->library == Backend::Mumps) return QStringLiteral("MUMPS's Cholesky");
    if (a_impl->library == Backend::Strumpack) return QStringLiteral("STRUMPACK's LU");
    return a_impl->accelerate ? QStringLiteral("Accelerate's Cholesky") : QStringLiteral("Eigen's LDLT");
}

} // namespace qucs_s::fem
