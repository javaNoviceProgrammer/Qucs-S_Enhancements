/*
 * rf25_edge.h - the current across a metal's edge, solved in its
 *               cross-section: what a run along the edge loses
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * A metal solved as its two faces carries an
 * edge run's current on its face's strip and its half of the wall
 * (rf25_fullwave.cpp's wallsOf()), each part's current even across it. The
 * real current is not: it crowds to the corner as the edge's own field has
 * it, and loses more for it - a fifth to a third more on the lines tried.
 * How much more is solved here, once for each metal and frequency, in the
 * cross-section of its edge - the metal cut into
 * rectangles of uniform current graded toward its faces and its wall, the
 * mean of ln r between them in closed form, each rectangle's drop its own
 * resistance and every current's inductance, the drop alike across the
 * metal -, the edge's strip mirrored about its middle 20 thicknesses in
 * and about its mid-thickness. A band of it from the edge, a top face's
 * strip with its half of the wall, then loses what its rectangles do.
 */
#ifndef QUCS_RF25_EDGE_H
#define QUCS_RF25_EDGE_H

#include "rf25_mesh.h"

#include <QHash>
#include <QList>
#include <QRectF>

#include <complex>
#include <functional>
#include <memory>

namespace qucs_s::rf25 {

/// A metal's edge solved in its cross-section (solveEdge()): x in from the
/// edge, y up from the metal's middle to its top face (m); each
/// rectangle's current, of a whole metal's current of 1 A across its
/// strip's two edges and both faces.
struct EdgeSolution {
    double sigma = 0, thickness = 0, frequency = 0;
    double reach = 0;                    ///< m: how far in the strip runs before its mirror
    QList<QRectF> cells;                 ///< x, y: [0, reach] by [0, t/2]
    QList<std::complex<double>> current; ///< A
    bool ok() const { return !cells.isEmpty(); }
};

/// The edge of a metal \a thickness m thick of \a sigma S/m at \a frequency
/// Hz, solved; empty where any is nought or less.
EdgeSolution solveEdge(double sigma, double thickness, double frequency);

/// The same, made once for each metal and frequency and kept (on any
/// thread).
std::shared_ptr<const EdgeSolution> edgeSolution(double sigma, double thickness, double frequency);

/// A band of an edge's top half from \a from to \a to in from the edge
/// (m): its current, and its loss per metre - each rectangle's |I|^2
/// over its conductance, those cut by the band's sides in their share.
struct EdgeBand {
    std::complex<double> current;
    double loss = 0;                     ///< W/m
};
EdgeBand bandOf(const EdgeSolution& edge, double from, double to);

/*!
 * The band an edge run \a width (m) wide stands for: its face's strip from
 * the edge, and of its half of the wall the part beyond that strip, every
 * point nearer the wall than the face (x < t/2 - y) - in the share the
 * faces' own current leaves it, 1 - |sech(gamma t/2)|, the slab's current
 * at its middle over its faces': none at direct current, where each run is
 * its own column of the metal, and all of it many skin depths thick, where
 * the faces' current is in their skins and the wall's in its own.
 *
 * (The run carries all its half wall's current however narrow it is, its
 * wall a filament from the face to the middle. Its band its strip alone,
 * the band's resistance went as 1/w once the strip was narrower than the
 * skin depth and the wall's current did not fall with it: a strip of 3 µm
 * copper at 10 GHz read 28.0, 31.3 and 37.1 squares at 10, 16 and 30 cells
 * across, where its cross-section solved says 29.2.)
 */
EdgeBand edgeRunOf(const EdgeSolution& edge, double width);

/// That share, 1 - |sech(gamma t/2)|, of a metal \a thickness (m) thick of
/// \a sigma S/m at \a frequency Hz.
double edgeWallShare(double sigma, double thickness, double frequency);

/*!
 * A part of a cell's charge, where the charge is spread over more than the
 * cell: on a metal solved as its two
 * faces a cell at the metal's edge, where its wall faces another
 * conductor's across a narrow gap (wallGapsOf()'s, sixteen thicknesses at
 * most), is its face's rectangle and its half of that wall - from the face
 * to the metal's middle -, the charge shared by area: the full wave's. (The
 * quasi-static solve's walls are cells of their own, rf25_static.cpp's
 * facingWalls(): spread so, the C across a gap fell as the mesh was refined,
 * a wall's charge as dense as its face's edge.) There the walls hold
 * the field between them, which no face can; at an edge with nothing near
 * the faces' edge cells hold its corner's charge near enough - a microstrip
 * of 3 µm copper read Z0 1.53 % under the sheet's with them alone, where
 * Hammerstad and Jensen's thickness correction says 1.49, and 2.26 % with
 * charge on its walls as well. Each part a rectangle in its own plane (m): the
 * plane of the cells (0), a wall along x at y = \a at (1: its x and z), a
 * wall along y at x = \a at (2: its y and z); \a at across it, its centre,
 * and its share. A wall at any angle (3: a via's, the quasi-static solve's
 * viaWalls()) is its rectangle along the wall from its centre and in z,
 * \a at the way it runs (radians from x).
 */
struct ChargePart {
    int plane = 0;
    QRectF rect;
    double at = 0;
    double x = 0, y = 0, z = 0;
    double weight = 1;
};

/// The cells of \a thick's mesh at the edge of a metal solved as its two
/// faces whose wall faces another's across a narrow gap - both faces' -,
/// each with those sides (bit 0 its least y, 1 its most y, 2 its least x,
/// 3 its most x): wallGapsOf()'s pairs, a side with its own conductor
/// beyond it left out, and a turned cell (a strip's) too.
QHash<int, int> facingWallSides(const Thickened& thick, double micrometre);
/// Those cells (facingWallSides()), each with its
/// parts (its face first); \a zOf each cell's height
/// (m), \a micrometre how many metres the mesh's unit is.
QHash<int, QList<ChargePart>> wallCharges(const Thickened& thick, double micrometre, const std::function<double(int)>& zOf);
/// A cell as one part: its rectangle (m) at height \a z.
ChargePart wholeCell(const QRectF& rect, double z);
/// Part \a q's potential at (x, y, z) of a unit charge spread over it, as
/// rectanglePotential() has a cell's (its mean of 1/r): in q's own plane.
double partPotential(const ChargePart& q, double x, double y, double z);
/// The potential at \a at's parts of a unit charge spread over \a of's,
/// each by its share: the static part of a potential coefficient.
double partsPotential(const QList<ChargePart>& at, const QList<ChargePart>& of);
/// \a parts moved by (dx, dy) m.
QList<ChargePart> movedBy(const QList<ChargePart>& parts, double dx, double dy);

/// The sides of each of \a mesh's cells that are its conductor's edge - a
/// point just past the side's middle on no shape of its layer -: bit 0 its
/// least y, 1 its most y, 2 its least x, 3 its most x. Cells with none are
/// left out.
QHash<int, int> edgeSidesOf(const Mesh& mesh, const QList<Conductor>& conductors);

/*!
 * \a parts with each part in the plane spread as a charge at an edge is
 * (Z0's convergence, the plan's phase 5): the edge's field puts it as
 * d^-alpha from the edge - alpha a half at a sheet's edge, a third on a
 * face at a thick metal's right-angled corner -, where a cell's even
 * charge left the solve first order in the cells across (a thin coplanar
 * line 5.4 % over Palace's Z0 at six across, 1.3 % at 24). Each such part
 * becomes sub-rectangles graded toward its free \a sides, each with its
 * share of the density - of both edges' together where both are free -
 * by its share of the part's.
 */
QList<ChargePart> profiled(const QList<ChargePart>& parts, int sides, double alpha);

/// The cuts of [0, \a w] toward its free ends (\a low at 0, \a high at w),
/// graded as the square, and each piece's share of a density d^-alpha
/// from each free end: [(from, to), share].
QList<std::pair<std::pair<double, double>, double>> edgeProfile(double w, bool low, bool high, double alpha);

/// Tests: the edge's profile off (each cell's charge and each edge run's
/// current even across it, as before phase 5) or on (the default).
void setEdgeProfiles(bool on);
bool edgeProfiles();

/// Each cell's parts as both solvers take them: its walls where they face
/// another's across a narrow gap (wallCharges()), and its face spread as
/// the edge has it where a side is its conductor's edge (profiled(), a
/// half: a face of two is a sheet too, its edge a sheet's), unless another
/// conductor is over or under it nearer than the cell is wide. Of \a thick's mesh and
/// conductors; \a zOf each cell's height (m). Without \a walls, the faces
/// alone: the walls' charge is on cells of their own (the quasi-static
/// solve's, rf25_static.cpp's facingWalls()).
QHash<int, QList<ChargePart>> chargeParts(const Thickened& thick, double micrometre, const std::function<double(int)>& zOf,
                                          bool walls = true);

} // namespace qucs_s::rf25

#endif
