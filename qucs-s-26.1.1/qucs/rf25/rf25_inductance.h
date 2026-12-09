/*
 * rf25_inductance.h - the partial inductances of a layout, and the
 *                     inductance of a loop made of them: the magnetic
 *                     half of the quasi-static extraction
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * Partial inductances for L, the quasi-static extraction's last part.
 *
 * Why this is not the L the earlier rounds already answer. For a uniform
 * transmission line, L = 1/(c0^2 C0) is exact and comes free with the
 * charge solve - the magnetic problem of a line is the electric one of
 * the same cross-section in vacuum, turned about. An *inductor* is not a
 * uniform line: its current goes round a loop, the loop's own field
 * threads it, and no cross-section describes that. For it one needs the
 * current's path and the flux each piece of it puts through every other,
 * which is Ruehli's partial inductance (1972) and the L of PEEC.
 *
 * The method, briefly:
 *
 *  - A conductor is cut into straight runs of current - here the pairs of
 *    mesh cells that share an edge, which is exactly what the mesh has
 *    been counting as "the unknowns: where current flows" since phase A.
 *  - Between two parallel runs, the partial inductance is the double line
 *    integral of 1/r, which has a closed form in four terms. Between two
 *    orthogonal runs it is nothing, which is what makes an axis-aligned
 *    layout cheap: only x with x and y with y.
 *  - A run's own partial inductance is the same formula with the distance
 *    replaced by the geometric mean distance of its cross-section with
 *    itself. For a thin strip of width w that is w e^-3/2, and the
 *    formula then reproduces the textbook (mu0 l/2pi)(ln(2l/w) + 1/2)
 *    exactly - which is the anchor the tests hold it to.
 *  - The current itself is not assumed: it is solved for. Of all the
 *    currents that obey Kirchhoff's law and carry the terminal current,
 *    the one that flows is the one of least magnetic energy, so
 *
 *        minimise  1/2 I^T Lp I   subject to  A I = s
 *
 *    with A the node-branch incidence and s the injection. That is a
 *    saddle-point system in I and the node potentials, and its answer is
 *    where a current goes once its inductance outweighs its resistance -
 *    crowding to the short way round, which is the whole reason to solve
 *    rather than to guess. Then L = I^T Lp I / I_total^2.
 *  - At direct current it is the resistance that divides the current
 *    instead: minimise I^T R I subject to the same, which is the
 *    network's own nodal solve. Its loss is the loop's resistance at
 *    direct current - a different quantity from a line's R per metre -
 *    and its energy the inductance at direct current, beside the other.
 *    (The least-energy current's own loss was given as the resistance at
 *    direct current until a phase B check: on a bar ten
 *    cells across it was 29 % high, the crowding counted as resistance.)
 *
 * What it does not do: between the two, where R and wL are alike, the
 * current is neither; that wants (R + jwL) i = v solved at each
 * frequency, which is the next thing, and so does the current leaving
 * the inside of the metal. The thin-metal approximation of the rest of
 * the solver is kept: the cross-section's thickness enters the resistance
 * but not the geometric mean distance.
 */
#ifndef QUCS_RF25_INDUCTANCE_H
#define QUCS_RF25_INDUCTANCE_H

#include "rf25_mesh.h"
#include "rf25_static.h"

#include <QList>
#include <QLineF>
#include <QPointF>
#include <QString>
#include <QStringList>

#include <array>
#include <functional>
#include <atomic>

namespace qucs_s::rf25 {

/*!
 * One straight run of current: from \a from to \a to, the current spread
 * evenly over \a width across its own direction and \a thickness through
 * it. SI throughout.
 *
 * A run in the plane has from.z == to.z; a via is a run in z, which is
 * said by \a vertical with \a from and \a to then the same point and
 * \a z0, \a z1 the metals it joins.
 */
struct Filament {
    QPointF from, to;        ///< m, in the plane
    double z0 = 0, z1 = 0;   ///< m; a run in the plane has z0 == z1
    double width = 0;        ///< m, across its direction
    double thickness = 0;    ///< m
    double sigma = 0;        ///< S/m; 0: perfect
    /// Its metal's roughness (Layer::roughness, huray, nodule,
    /// surfaceRatio): what multiplies its surface impedance in the full wave
    /// (roughnessFactor()). Nought: smooth.
    double roughness = 0;
    double nodule = 0, surfaceRatio = 0;   ///< Huray's, where nodule > 0
    /// A run in the plane standing upright - a metal's side wall carrying
    /// current along its edge -: its breadth in z, m, its centre at z0, and
    /// its width in the plane nought. Nought: a run lying in the plane.
    double rise = 0;
    /// Its cross-section as a bar, m: its current even through a rectangle
    /// \a width by this - the loop inductance's runs, their metal's
    /// thickness. Nought: a sheet, as the full wave's runs are, the field of
    /// a metal's thickness there its surface impedance's and its faces'.
    double bar = 0;
    /// The radius of the round wire it stands for a share of, m - a bond
    /// wire's run or leg (Layer::wireRadius) -: the loop's solve gives it the
    /// wire's own inductance by its share, the wire's outside field and its
    /// internal mu0/8pi per length, as the full wave gives it the wire's
    /// impedance (roundWireImpedance()). Nought: none.
    double wireRadius = 0;

    /// Its length, m.
    double length() const;
    /// Its direction, a unit vector (x, y, z).
    void direction(double* x, double* y, double* z) const;
    /// Its middle, m.
    void middle(double* x, double* y, double* z) const;
    /// Its resistance at direct current, Ohm; 0 where it says no
    /// conductivity or no thickness.
    double resistance() const;
};

/*!
 * The geometric mean distance of a strip of width \a width with itself,
 * m: what a run's own partial inductance uses in place of a distance.
 *
 * w e^-3/2 for a thin strip, which is the standard result and the one
 * that makes the self partial inductance come out as the textbook's
 * (mu0 l/2pi)(ln(2l/w) + 1/2). Zero width gives nothing, which would be
 * an infinite inductance, so it is refused by the caller rather than
 * answered.
 *
 * With \a thickness, of a rectangle \a width by it - its current even
 * through it, a bar's -: Grover's exact form, 0.2235 (w + t) within half
 * a per cent at any aspect, and the strip's w e^-3/2 as the thickness goes
 * to nought. Taken as a strip, a wire as thick as it is wide read its loop
 * 22 % high.
 */
double selfDistance(double width, double thickness = 0);

/// How much of a wide slab's inside a conductor \a width by \a thickness
/// solved as its two faces holds (any unit, the same for both): the inside
/// its section's current has beyond the two faces' field - (mu0/2pi)
/// (ln g_faces - ln g_section) a metre, g the geometric mean distances of
/// the two faces' even current and of the solid section's - over the slab's
/// mu0 t/12w. One on a wide conductor, 0.17 on one as thick as it is wide;
/// nought where the two faces' field alone holds more than the section's
/// (one less than about twice as thick as it is wide). The faces' surface
/// impedance holds the slab's whole at a low frequency.
double facesInside(double width, double thickness);

/*!
 * The partial inductance between runs \a a and \a b, H.
 *
 * Nothing where they are orthogonal. Where they are parallel it is
 * (mu0/4pi) times the double line integral of 1/r, in the four-term
 * closed form, with the transverse distance averaged over both widths by
 * quadrature where they are near enough for it to matter and taken
 * between their middles where it is not. Where they are the same run it
 * is the self term, by selfDistance(). Two runs at any other angle - in
 * the plane, or one a via from the middle of one cell to the middle of
 * another not under it -: the cosine between them times
 * alignedInductance(), Neumann's.
 */
double partialInductance(const Filament& a, const Filament& b);

/*!
 * The partial inductance of runs \a a and \a b in the plane as though they
 * were parallel, H, and positive: partialInductance() of the two, where
 * they are parallel; else of the two each turned about its middle onto the
 * direction halfway between theirs (the one made to point as the other
 * does first). Neumann's formula is the cosine of the angle between two
 * straight runs times the double line integral of 1/r along them, and
 * this is the second of those - so that the full-wave solve's L is the
 * cosine times one kernel smooth in where the two runs are, whichever way
 * they point: what a compressed matrix of it wants, beside a dense one.
 * Of a run not in the plane and another at an angle to it, the double
 * integral itself, in closed form over their cross-sections.
 */
double alignedInductance(const Filament& a, const Filament& b);

/// The partial inductance matrix of \a runs, H: symmetric, and its
/// diagonal each run's own.
QList<QList<double>> partialInductances(const QList<Filament>& runs);

/*!
 * A loop of runs carrying the same current round it in turn: its
 * inductance, H.
 *
 * The sum of every pair's partial inductance, each with the sign of how
 * the two runs are directed - which for a closed loop is what Ruehli's
 * partial inductances add up to. The runs must be given in order round
 * the loop, each starting where the one before it ended.
 */
double loopInductance(const QList<Filament>& loop);

/// What an inductance extraction found.
struct Inductance {
    double l = 0;             ///< H: the loop's inductance, of the least-energy current
    double lDc = 0;           ///< H: the same of the current at direct current
    double rDc = 0;           ///< Ohm: its resistance at direct current
    /// Ohm: what any current through its runs loses at least, R at direct
    /// current's check (inductanceOf()); 0 where it is not made.
    double rDcLeast = 0;
    double q = 0;             ///< wL/R at the frequency asked for; 0 at none
    double frequency = 0;     ///< Hz, for q
    int branches = 0;         ///< the runs of current it solved for
    int nodes = 0;            ///< the cells they join
    /// Solved compressed, past the dense limit (loopDenseLimit()): L as
    /// H-matrices, GMRES's iterations and its residual at the end.
    bool compressed = false;
    int iterations = 0;
    double residual = 0;
    QList<double> current;    ///< each run's current, A, for the drawing
    QList<Filament> runs;     ///< the runs themselves, beside the currents
    QStringList problems;
    QStringList lines;        ///< what it did, for the panel
    bool ok() const { return problems.isEmpty() && l > 0; }
};

/*!
 * The outline edge of \a conductors a port at \a where drives, as
 * faceCells() finds it: the one nearest the point, of the shapes on
 * \a layer (any, where it is empty), whose outward normal points the way
 * \a facing does (within 45 degrees; any way, where it is nought). Its
 * ends in \a edge, its outward normal in \a outward and its layer in
 * \a onLayer, each where given. False where there is no such edge.
 */
bool faceEdge(const QList<Conductor>& conductors, QPointF where, const QString& layer, QPointF facing, QLineF* edge,
              QPointF* outward = nullptr, QString* onLayer = nullptr);

/*!
 * The stretches of \a conductors on \a layer beside \a face on its own
 * line, either side of it - below its first end, beyond its second -
 * whose shapes stand on the same side of it, \a outward pointing away
 * from them: what a coplanar port's grounds are, as the full-wave solve
 * finds them on the mesh. Given \a returns (a conductor's), only the
 * return conductors', any other passed over, as the solve passes a GSSG's
 * other signal. A side with none is a null line.
 */
std::array<QLineF, 2> besideEdges(const QList<Conductor>& conductors, const QLineF& face, QPointF outward,
                                  const QString& layer = QString(), const QList<bool>* returns = nullptr);

/// The whole side \a edge (an outline edge of a shape on \a layer, as
/// faceEdge() gives it) is part of: the edges before and after it that run
/// on along its line, the same way, with it. An outline with a corner on a
/// straight side - one not healed may have - splits it, and a port on the
/// piece its point is on was a port on part of the side, its feed as narrow
/// (the review of ab31ce64). faceCells() takes its face along it, and the
/// exports their ports.
QLineF wholeSideOf(const QList<Conductor>& conductors, const QLineF& edge, const QString& layer);

/// The face a port at \a where drives, as faceCells() takes it: the whole
/// side (wholeSideOf()) of the edge faceEdge() finds, the point on it; its
/// layer in \a onLayer, where given. A null line, and no layer, where there
/// is none.
QLineF portFace(const QList<Conductor>& conductors, QPointF where, const QString& layer, QPointF facing, QString* onLayer = nullptr);

/*!
 * The cells a port at \a where (the layout's units) drives: those of \a reached
 * with a side on the outline edge of the conductor the point lies on -
 * the whole face - or the one nearest it where the point is on no face
 * (portPlace(): within a thousandth of an edge's length of it).
 * \a onLine and \a alongLine, given, are a point of that edge and its
 * direction (nought where there is no face).
 *
 * \a layer, given, keeps to the conductors on that layer of the stack;
 * \a facing, given, to the edges whose outward normal points that way
 * (within 45 degrees) - a port at a corner then drives the face it says.
 */
QList<int> faceCells(const Mesh& mesh, const QList<Conductor>& conductors, const QList<int>& reached, QPointF where,
                     QPointF* onLine = nullptr, QPointF* alongLine = nullptr, const QString& layer = QString(),
                     QPointF facing = QPointF());

/*!
 * Where a port at \a where (the layout's units) stands against \a conductors
 * on \a layer (any, where it is empty), facing \a facing (any way, where it
 * is nought): on an edge facing that way - within a thousandth of the
 * edge's length of it, the face faceCells() drives -; on an edge, but
 * none facing that way; inside a shape, on none of its edges; or on no
 * shape at all. The nearest edge was taken however far: a port 4 mm off a
 * strip drove its face, one in the middle of a 1000 µm strip its whole
 * long side, one facing the wrong way its other end, and nothing said.
 * And, no facing given, on a corner: on two
 * edges facing ways apart by more than 45 degrees - an edge whose outside
 * is another shape of the layer none -, which of them it drives a guess:
 * a port at a strip's end's corner drove its long side, and nothing said.
 */
enum class PortPlace { OnEdge, FacingOtherWay, Inside, Outside, OnCorner };
PortPlace portPlace(const QList<Conductor>& conductors, QPointF where, const QString& layer = QString(),
                    QPointF facing = QPointF());
/// \a where, on no edge of a conductor on \a layer (any, empty) and inside
/// none, moved onto the nearest such edge where that is \a reach µm away or
/// less - \a moved, given, how far -, else where it was. For a port drawn
/// on an outline the processing moved: a circle's edge, its corners dropped
/// where they lay within the curves' tolerance of the line between their
/// neighbours, is up to that tolerance inside the circle drawn.
QPointF ontoNearestEdge(const QList<Conductor>& conductors, QPointF where, const QString& layer, double reach, double* moved = nullptr);

/// Where an edge port at \a place on \a layer stands, as a clause for why
/// it is not taken - "it is on a corner of a shape on M1, ..."; empty at
/// PortPlace::OnEdge. (The exports said every place as no edge facing its
/// way, a corner's too, where the solve said give it its facing.)
QString portPlaceSaid(PortPlace place, const QString& layer);

/*!
 * The mesh of \a conductors on \a stack solved for the current that goes
 * in at \a from and out at \a to (both in the layout's own units), and
 * the inductance and resistance of the loop it makes.
 *
 * \a micrometre is how many metres one unit of the cells is; \a frequency
 * (Hz) is only for the Q it reports.
 *
 * The terminals are the cells nearest the two points. What it will not
 * solve is said in problems() rather than answered: a mesh with no two
 * cells sharing an edge (nothing for current to flow through), terminals
 * that land on the same cell or in parts of the layout that are not
 * joined, and a mesh past what this build sets up even compressed. Past
 * loopDenseLimit() runs and cells L is held compressed - the full-wave
 * solve's H-matrices - and the system solved by GMRES, preconditioned by
 * the near field's LU; \a stop, given, is heeded there.
 */
/// How far a loop's solve has got, for what is said while it runs: its runs
/// and cells once it has them, and its GMRES's iteration and residual where
/// it is held compressed (eight minutes of "finding
/// the loop's inductance…" and nothing more).
struct LoopProgress {
    std::atomic_int runs{0}, cells{0}, iterations{0};
    std::atomic<double> residual{0};
    std::atomic_bool compressed{false};
};

Inductance inductanceOf(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, QPointF from, QPointF to,
                        double micrometre = 1e-6, double frequency = 0, const std::atomic_bool* stop = nullptr,
                        const QString& fromLayer = QString(), const QString& toLayer = QString(),
                        LoopProgress* progress = nullptr);
// (\a fromLayer and \a toLayer, given, are the metals the two ends are on:
//  where another conductor lies under the point too - a ground plate both
//  of a model's via ports start from -, the end is the face on this one.)

/// How many runs and cells a loop is solved dense up to: 3000, or RF 2.5D >
/// Settings…' dense limit where that is lower. Past it inductanceOf() holds
/// L compressed and solves by GMRES.
int loopDenseLimit();
/// Tests: that limit set (0: as above).
void setLoopDenseLimit(int runsAndCells);
/// Tests: what a compressed loop solve may take, bytes (0: half the
/// machine's memory). Past it, inductanceOf() refuses before it fills L or
/// factorizes its near field, and says what it would have taken.
void setLoopMemory(double bytes);
/// Tests: how many GMRES iterations a compressed loop solve may take (0:
/// 3000). Not converged by then, it is solved dense where that fits beside
/// what it holds, and refused, said, where it does not.
void setLoopMostIterations(int iterations);
/// Tests: \a hook called on the compressed loop's factorization's own thread
/// before it factorizes its near field (empty: none) - a test holds it
/// there to stop the solve while it factorizes.
void setLoopFactorizing(const std::function<void()>& hook);

/// The runs of current the mesh of \a conductors makes: the pairs of
/// cells that share an edge, and - unless not \a vias - the vias that join
/// one layer to another, each from the middle of the cell of one metal to
/// the middle of the cell of the other, a via's cells that land on the same
/// two cells one run. Public because it is what the tests count.
///
/// The cells' shared edges are found by their middles, to a nanometre:
/// \a clashes, given, is how many places more than two cells' edges, or two
/// of one cell's, came to the same middle there - cells under a nanometre
/// across, whose edges no current crosses. \a offMetal, given, is how many
/// via cells are over no cell of one of their two metals, and join nothing.
QList<Filament> runsOf(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, double micrometre = 1e-6,
                       QList<QPair<int, int>>* ends = nullptr, bool vias = true, int* clashes = nullptr, int* offMetal = nullptr);

} // namespace qucs_s::rf25

#endif
