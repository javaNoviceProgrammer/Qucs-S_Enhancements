/*
 * rf25_fast.h - a dense matrix of a method of moments held compressed, and
 *               solved by iteration: what lifts the full-wave solve past
 *               the few thousand unknowns a dense matrix holds
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * Acceleration: ACA or the adaptive integral method on a grid, GMRES with
 * a near-field preconditioner, the memory bound lifted from a few thousand
 * unknowns to a few hundred thousand.
 *
 * The matrices of the solve - the runs' partial inductances, the cells'
 * potential coefficients, the vias' couplings - are each a kernel between
 * places: smooth wherever the two are apart beside their own size, and
 * singular only where they meet. So:
 *
 *  - The places are split, again and again, into halves along the longest
 *    side of what they cover, down to clusters of a few dozen: a cluster
 *    tree (ClusterTree).
 *  - A pair of clusters further apart than the smaller is wide sees the
 *    kernel smooth across it, and its block of the matrix is of low rank:
 *    a sum of a few outer products, found by adaptive cross approximation
 *    (Bebendorf, Numer. Math. 86 (2000) 565) - a row and a column of the
 *    block at a time, each where the last left the most out, until the
 *    next adds less than the tolerance of what is held - and then cut to
 *    the fewest that keep the tolerance (a QR of each side and an SVD of
 *    the small core between them). Only those rows and columns of the
 *    kernel are computed, never the block.
 *  - The pairs that are near are kept dense, as the matrix had them.
 *
 * That is an H-matrix (Hackbusch, Computing 62 (1999) 89), here of one
 * level of blocks (HMatrix): its memory and the work of multiplying by it
 * grow as N log N where the dense matrix's grow as N^2. It is
 * kernel-independent - it needs the entries and nothing else - so the
 * stack's layered Green's functions, the closed forms of the near pairs and
 * the vias' corrections are all as the dense solve has them, and as the
 * tolerance goes to nought the answer is the dense solve's.
 *
 * A compressed matrix cannot be factorized, so the system is solved by
 * GMRES (Saad and Schultz, SIAM J. Sci. Stat. Comput. 7 (1986) 856): the
 * answer is built from the matrix's own products, restarted to bound its
 * memory, and preconditioned on the right so that its residual is the
 * system's own. The preconditioner is the caller's.
 */
#ifndef QUCS_RF25_FAST_H
#define QUCS_RF25_FAST_H

#include <Eigen/Dense>

#include <QList>
#include <QPair>
#include <QPointF>
#include <QRectF>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <functional>
#include <limits>
#include <vector>

namespace qucs_s::rf25 {

using Complex = std::complex<double>;
using VectorC = Eigen::VectorXcd;

/// \a job(t) on \a threads threads, t from nought, the caller's own the
/// first; back when all are done. (The compressed matrices' fill and
/// products, and the dense solve's fill, rf25_fullwave.cpp.)
void onThreads(int threads, const std::function<void(int)>& job);

/// For tests: the work the dense fill and the Green's functions' tables
/// share out among their threads (rf25_fullwave.cpp's sharedOut(),
/// rf25_wave.cpp's nodesOf()) dealt in turn - item i to thread i mod n -
/// rather than taken as the threads come free, so that every thread has its
/// share however late a loaded machine starts it. Off unless set.
void setSharesDealt(bool dealt);
bool sharesDealt();

/// An axis-aligned box, m: what an unknown of the solve covers.
struct Box {
    double lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
    /// The box from one corner to the other, whichever way round.
    static Box of(double x0, double y0, double z0, double x1, double y1, double z1);
    Box united(const Box& other) const;
    double centre(int axis) const { return 0.5 * (lo[axis] + hi[axis]); }
    double side(int axis) const { return hi[axis] - lo[axis]; }
    /// Its diagonal.
    double diameter() const;
    /// The shortest distance between a point of this and a point of
    /// \a other: nought where they touch or overlap.
    double distance(const Box& other) const;
};

/*!
 * \a items split into a binary tree of clusters: each node the items of a
 * stretch of order(), its two children the halves of it either side of
 * the middle item along the longest side its items' centres span, down to
 * leaves of \a leaf items or fewer. A node's box is all of its items'
 * boxes together, which is what admissibility is judged on.
 */
class ClusterTree
{
public:
    struct Node {
        int begin = 0, end = 0;     ///< its items: order()[begin, end)
        int child[2] = {-1, -1};
        Box box;
        bool leaf() const { return child[0] < 0; }
        int size() const { return end - begin; }
    };
    ClusterTree() = default;
    ClusterTree(const QList<Box>& items, int leaf);
    const std::vector<Node>& nodes() const { return a_nodes; }
    /// Each position of the tree, the item there.
    const std::vector<int>& order() const { return a_order; }
    int items() const { return int(a_order.size()); }

private:
    int split(int begin, int end, const QList<Box>& items, int leaf);
    std::vector<Node> a_nodes;
    std::vector<int> a_order;
};

/*!
 * A matrix between the items of two cluster trees - or of one, held as its
 * upper blocks where it is symmetric - each pair of clusters a block: low
 * rank, U V^T, where the pair is admissible (the smaller cluster no wider
 * than eta times their distance), and dense where the pair is two leaves
 * that are not. Indices are the items', not the trees' positions.
 */
template <typename T>
class HMatrixOf
{
public:
    using Scalar = T;
    using Vector = Eigen::Matrix<T, Eigen::Dynamic, 1>;
    using Matrix = Eigen::Matrix<T, Eigen::Dynamic, Eigen::Dynamic>;
    /// The entry of row item \a row and column item \a column.
    using Entry = std::function<T(int row, int column)>;
    struct Block {
        int row = 0, column = 0;    ///< nodes of the two trees
        bool lowRank = false;
        Matrix dense;     ///< rows x columns, where not low rank
        Matrix u, v;      ///< rows x k and columns x k, where it is
    };
    HMatrixOf() = default;
    /// The blocks of \a rows against \a columns (both kept by the caller,
    /// as long as this is); \a symmetric, of one tree against itself, its
    /// upper blocks alone.
    HMatrixOf(const ClusterTree* rows, const ClusterTree* columns, bool symmetric, double eta);

    /*!
     * Each block filled from \a entry: a low-rank one by adaptive cross
     * approximation to \a tolerance of its own size (Frobenius), then
     * recompressed; one whose rank would hold no less than its dense self
     * filled dense. \a entry must be safe on \a threads threads at once, and
     * a symmetric matrix's must be symmetric. False, unfilled, where
     * \a stop is set on the way.
     */
    bool fill(const Entry& entry, double tolerance, int threads = 1, const std::atomic_bool* stop = nullptr);

    /// y += scale H x, x and y by item.
    void multiply(const Vector& x, Vector& y, T scale = 1.0) const;
    /// y += scale H^T x.
    void multiplyTransposed(const Vector& x, Vector& y, T scale = 1.0) const;

    int rows() const { return a_rows != nullptr ? a_rows->items() : 0; }
    int columns() const { return a_columns != nullptr ? a_columns->items() : 0; }
    bool symmetric() const { return a_symmetric; }
    const std::vector<Block>& blocks() const { return a_blocks; }
    /// The trees its blocks' rows and columns are nodes of.
    const ClusterTree* rowTree() const { return a_rows; }
    const ClusterTree* columnTree() const { return a_columns; }
    /// What its blocks hold, bytes; and what the dense matrix would (a
    /// symmetric one's upper half).
    double bytes() const;
    double denseBytes() const;
    /// Before filling: what its dense blocks will hold, bytes - the part
    /// of its memory known before a rank is found - and how many entries
    /// its low-rank blocks span (rows plus columns, each), for a guess at
    /// the rest.
    double denseBlockBytes() const;
    double lowRankSpan() const;
    int largestRank() const;
    /// The low-rank blocks' ranks, averaged by the rows and columns they
    /// span.
    double meanRank() const;
    int lowRankBlocks() const;
    /// How many threads multiply() shares its blocks over (fill()'s).
    int threads() const { return a_threads; }

private:
    void build(int row, int column);
    void apply(const Vector& x, Vector& y, T scale, bool transposed) const;
    const ClusterTree* a_rows = nullptr;
    const ClusterTree* a_columns = nullptr;
    bool a_symmetric = false;
    double a_eta = 1;
    int a_threads = 1;
    std::vector<Block> a_blocks;
};

/// The full wave's and the loop's, complex; the charge solve's, real - its
/// potential coefficients are, and held as complex they took twice the
/// memory and the time (step 5's review).
using HMatrix = HMatrixOf<Complex>;
using HMatrixReal = HMatrixOf<double>;
extern template class HMatrixOf<Complex>;
extern template class HMatrixOf<double>;

/*!
 * An m x n block, rows \a rows and columns \a columns (items), as U V^T by
 * adaptive cross approximation with partial pivoting to \a tolerance, then
 * recompressed to the fewest outer products that keep it. False where the
 * rank reached \a most first (then the block is better dense). Public for
 * the tests.
 */
bool crossApproximation(const HMatrix::Entry& entry, const int* rows, int m, const int* columns, int n, double tolerance,
                        int most, Eigen::MatrixXcd* u, Eigen::MatrixXcd* v);
bool crossApproximation(const HMatrixReal::Entry& entry, const int* rows, int m, const int* columns, int n, double tolerance,
                        int most, Eigen::MatrixXd* u, Eigen::MatrixXd* v);

/*!
 * The pairs of \a a and \a b whose boxes are near: no further apart than
 * \a reach times the longer of the two's longest sides in the plane. Of
 * one list (\a b null), each pair once, the first no later than the
 * second. What a compressed solve's near field - its preconditioner - is
 * made of (the full-wave solve's, the loop's inductance). Given \a most,
 * past that many it stops, says so in \a over and gives none: a mesh of
 * nanometre slivers beside 15 µm runs made 259 million.
 */
QList<QPair<int, int>> nearPairs(const QList<Box>& a, const QList<Box>* b, double reach, qint64 most = 0, bool* over = nullptr);

/// What GMRES did.
struct Gmres {
    int iterations = 0;         ///< products with the matrix, the restarts' own residuals not counted
    double residual = 0;        ///< |b - A x| / |b| at the end
    bool converged = false;     ///< to the tolerance asked
    bool stopped = false;       ///< by the flag
    /// Stopped at its rounding (\a atRounding): its recurrence met the
    /// tolerance and the system's own residual, two restarts running, fell
    /// by less than half - what is left is the rounding of A x, which
    /// another restart does not take away.
    bool atRounding = false;
};

/// y = A x, of a vector to a vector.
using Operator = std::function<void(const VectorC& x, VectorC& y)>;

/*!
 * A x = b by restarted GMRES, preconditioned on the right by
 * \a precondition (y = M^-1 x; empty: none), from \a x as given to
 * |b - A x| <= \a tolerance |b|, \a restart vectors at a time and
 * \a most products in all. Orthogonalized twice by modified Gram-Schmidt;
 * the residual at each restart the system's own, not the recurrence's.
 * \a atRounding: it stops where that residual has stopped falling though
 * the recurrence met \a tolerance (Gmres::atRounding), where it restarted
 * at one product a time to \a most.
 */
Gmres gmres(const Operator& apply, const Operator& precondition, const VectorC& b, VectorC& x, double tolerance,
            int restart, int most, const std::atomic_bool* stop = nullptr,
            const std::function<void(int iterations, double residual)>& progress = {}, bool atRounding = false);

/// The machine's memory, bytes; nought where it cannot be told.
double physicalMemory();

/*!
 * Boxes - a conductor's edges', or its cells' - on a uniform grid, for what
 * is near a point: each box's index given once, the grid's squares taken
 * ring by ring outward from the point, until no box not yet given can be
 * near enough to matter, as the caller judges by the least distance one can
 * be. What the caller keeps of them - a least distance, a least size - is
 * then what every box would have given it: every box no farther from the
 * point than the distance \a enough last declined is given. The boxes
 * normalized (left no more than right, top than bottom), and no point NaN.
 * Not for two threads at once: each search marks what it has given.
 */
class BoxGrid
{
public:
    /// Unless \a indexed, each box read in turn, every time.
    BoxGrid(const std::vector<QRectF>& boxes, bool indexed) : a_boxes(boxes), a_indexed(indexed)
    {
        const int n = int(boxes.size());
        if (n == 0) return;
        a_x0 = a_y0 = std::numeric_limits<double>::infinity();
        double x1 = -a_x0, y1 = -a_y0;
        for (const QRectF& b : boxes) {
            a_x0 = std::min(a_x0, b.left());
            a_y0 = std::min(a_y0, b.top());
            x1 = std::max(x1, b.right());
            y1 = std::max(y1, b.bottom());
        }
        const double w = x1 - a_x0, h = y1 - a_y0;
        // (About a box a square, as near square as the boxes' extent is.)
        a_side = w * h > 0 ? std::sqrt(w * h / n) : std::max(w, h) / n;
        if (!(a_side > 0) || !std::isfinite(a_side)) a_side = 1;
        a_nx = squareOf(std::floor(w / a_side) + 1, 1, 2048);
        a_ny = squareOf(std::floor(h / a_side) + 1, 1, 2048);
        a_side = std::max({a_side, w / a_nx, h / a_ny});
        a_squares.resize(std::size_t(a_nx) * std::size_t(a_ny));
        for (int i = 0; i < n; ++i) {
            const QRectF& b = boxes.at(std::size_t(i));
            const int ix0 = column(b.left()), ix1 = column(b.right()), iy0 = row(b.top()), iy1 = row(b.bottom());
            for (int ix = ix0; ix <= ix1; ++ix)
                for (int iy = iy0; iy <= iy1; ++iy) a_squares[std::size_t(iy) * std::size_t(a_nx) + std::size_t(ix)].push_back(i);
        }
        a_seen.assign(std::size_t(n), 0);
    }

    /// Each box's index to \a visit, nearest squares first, until \a enough
    /// says so of the least distance any box not yet visited is from \a at
    /// (each square's boxes in the order they were given; no box twice).
    template <typename Visit, typename Enough> void near(QPointF at, Visit&& visit, Enough&& enough) const
    {
        if (a_boxes.empty()) return;
        if (!a_indexed) {
            for (int i = 0; i < int(a_boxes.size()); ++i) visit(i);
            return;
        }
        if (++a_stamp == 0) {
            std::fill(a_seen.begin(), a_seen.end(), 0u);
            a_stamp = 1;
        }
        const int cx = column(at.x()), cy = row(at.y());
        for (int r = 0;; ++r) {
            const int lx = cx - r, hx = cx + r, ly = cy - r, hy = cy + r;
            const auto square = [&](int ix, int iy) {
                if (ix < 0 || iy < 0 || ix >= a_nx || iy >= a_ny) return;
                for (const int i : a_squares[std::size_t(iy) * std::size_t(a_nx) + std::size_t(ix)]) {
                    if (a_seen[std::size_t(i)] == a_stamp) continue;
                    a_seen[std::size_t(i)] = a_stamp;
                    visit(i);
                }
            };
            if (r == 0) {
                square(cx, cy);
            } else {
                for (int ix = lx; ix <= hx; ++ix) {
                    square(ix, ly);
                    square(ix, hy);
                }
                for (int iy = ly + 1; iy < hy; ++iy) {
                    square(lx, iy);
                    square(hx, iy);
                }
            }
            // A box not yet visited lies past a side of the rings taken that
            // is not the grid's own edge (nothing lies beyond that): at
            // least so far from the point. (A square's width short of it, a
            // box by rounding in the next square.)
            // (The whole grid taken when no side is left - not when what is
            //  left is infinitely far, as from a point that is.)
            if (lx <= 0 && hx >= a_nx - 1 && ly <= 0 && hy >= a_ny - 1) return;
            double least = std::numeric_limits<double>::infinity();
            if (lx > 0) least = std::min(least, std::max(0.0, at.x() - (a_x0 + lx * a_side)));
            if (hx < a_nx - 1) least = std::min(least, std::max(0.0, a_x0 + (hx + 1) * a_side - at.x()));
            if (ly > 0) least = std::min(least, std::max(0.0, at.y() - (a_y0 + ly * a_side)));
            if (hy < a_ny - 1) least = std::min(least, std::max(0.0, a_y0 + (hy + 1) * a_side - at.y()));
            if (enough(std::max(0.0, least - 1e-9 * a_side))) return;
        }
    }

private:
    /// \a v between \a least and \a most, held there as a double before it
    /// is an int (a point 1e300 m off, or boxes 1e10 squares across, past
    /// what an int holds); \a least where it is NaN.
    static int squareOf(double v, int least, int most) { return v >= least ? (v < most ? int(v) : most) : least; }
    int column(double x) const { return squareOf(std::floor((x - a_x0) / a_side), 0, a_nx - 1); }
    int row(double y) const { return squareOf(std::floor((y - a_y0) / a_side), 0, a_ny - 1); }

    std::vector<QRectF> a_boxes;
    bool a_indexed = true;
    double a_x0 = 0, a_y0 = 0, a_side = 1;
    int a_nx = 1, a_ny = 1;
    std::vector<std::vector<int>> a_squares;
    mutable std::vector<unsigned> a_seen;
    mutable unsigned a_stamp = 0;
};

} // namespace qucs_s::rf25

#endif
