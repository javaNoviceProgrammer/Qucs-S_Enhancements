/*
 * rf25_dielectric.h - a dielectric of an RF 2.5D stack that ends: a layer
 *                     there only inside its shapes, something else beyond
 *                     them - the substrate at a chip's or a board's edge, a
 *                     trench, a dielectric under one part alone
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * Every Green's function of the solver is of a stack whose layers run on
 * for ever across the plane. A layer that ends is the stack's Green's
 * function and what the difference does: by the volume equivalence, the
 * stack as it is equals a background stack plus, where the two differ, a
 * polarization (eps - eps_background) E. Where the difference is one
 * permittivity throughout a region, that polarization is a charge on the
 * region's faces alone, sigma = (eps - eps_b) E_inside . n, which the
 * background's own Green's function carries - the faces on its interfaces
 * too, where the background's images give them their share of either side.
 *
 * So for each layer that ends:
 *
 *  - Its region: the background is the stack with the layer as it is
 *    beyond its shapes, everywhere, and the region its shapes, within a
 *    box round the conductors - grown by six heights of the stack, past
 *    which what a conductor's field polarizes is a part in some hundreds.
 *  - Its faces in panels: its top and bottom in rectangles graded from the
 *    conductors and the region's edges outward - across an edge by how far
 *    it is, along a straight one up to four times that, as the mesh
 *    stretches a line's cells -, cut to it and kept convex, where a metal
 *    lies on it that metal's cells; its walls in strips along each edge, in
 *    rows up its thickness that begin a quarter of the finest cell from a
 *    face a metal is near and grow by half. A face on a ground plane has
 *    none: its charge and its image are one. Where a region lies on another
 *    - a die's oxide on its silicon -, the lower's top and the upper's
 *    bottom are one face where both are, each panel's charge both bound
 *    charges there, read of the field below it and Gauss's law across it.
 *  - Each panel's charge from the field just inside it. A face's is its
 *    normal field, of Green's normal-field functions (rf25_green.h) - each
 *    image signed by how its path moves with the point's height -: of a
 *    rectangle near, averaged over the face's panel exactly for each strong
 *    image (rectanglePairField()), of another shape the solid angle it
 *    subtends at points of the panel, of a wall the line integrals along
 *    its images' edges, the rest from the images. A wall's is a one-sided
 *    difference of the potential across a step at its own height: of a
 *    panel near, its own closed form (Wilton, Rao, Glisson, Schaubert,
 *    Al-Bundak and Butler, IEEE Trans. AP 32 (1984) 276) for each of the
 *    strongest images of the background, the rest from its table; of one
 *    far, its charge at its middle.
 *
 * What the conductors see of it is a correction to their potential
 * coefficients, P = P_background + P_cb M^-1 T: T what their charges put on
 * the panels, M the panels' own system, P_cb what the panels' charges put on
 * the conductors - made once, static, for the quasi-static solve and for
 * the full-wave one's P alike.
 *
 * What it does not do: the polarization is the static one, so a full-wave
 * solve sees the layer's end in its charge and not in its current - true
 * while the region is small beside the wavelength in it. A layer that ends
 * keeps no loss tangent of its own inside or beyond its shapes but the
 * background's. A region is a layer's whole thickness.
 */
#ifndef QUCS_RF25_DIELECTRIC_H
#define QUCS_RF25_DIELECTRIC_H

#include "rf25_green.h"

#include <Eigen/Dense>

#include <QHash>
#include <QList>
#include <QPolygonF>
#include <QRectF>
#include <QString>
#include <QStringList>

#include <atomic>
#include <complex>
#include <functional>
#include <memory>

namespace qucs_s::rf25 {

/// \a polygon's integral of 1/R over itself from a point: the closed form
/// of Wilton et al. for a plane polygon - its corners \a corners (x, y, z
/// triples, m, in order round it), the point \a at (x, y, z). The polygon's
/// potential at the point is this times its charge density over 4 pi eps.
/// Exact anywhere, on the polygon itself too.
double polygonIntegral(const QList<std::array<double, 3>>& corners, const std::array<double, 3>& at);
/// The solid angle \a polygon subtends at \a at (the same arguments): the
/// integral of |d| / R^3 over it, d the point's distance from its plane -
/// its normal field over 4 pi eps per unit charge density. In its plane, 2
/// pi inside it, pi on an edge and nought outside: the side of a charged
/// sheet the point is on is the caller's to say.
double solidAngle(const QList<std::array<double, 3>>& corners, const std::array<double, 3>& at);

/// The integral over rectangle \a a of the integral over rectangle \a b
/// (parallel, axis-aligned, m) of w / R^3, R between their points and \a w
/// their planes' distance apart: a's mean normal field of b's even charge
/// times 4 pi eps a's area b's area. 2 pi their overlap where they share a
/// plane.
double rectanglePairField(const QRectF& a, const QRectF& b, double w);

/// A layer of the stack that ends: there only inside \a shapes (µm), and
/// of permittivity \a beyond outside them.
struct Extent {
    QString layer;               ///< a dielectric's or the substrate's name
    QList<QPolygonF> shapes;     ///< µm
    double beyond = 1;           ///< the relative permittivity beyond its shapes
};

/// One of a solve's charged cells, as the correction sees it.
struct ChargedCell {
    QRectF rect;                 ///< m: its box (a cell's charge is spread over it)
    double z = 0;                ///< m: the metal's height, as layersOf() has it
};

/*!
 * What a solve's stack and its ended layers come to: the background the
 * solve's own Green's functions are to be built of, and each region.
 */
struct DielectricPlan {
    Layers background;           ///< the stack with each ended layer as its background has it
    struct Region {
        QString layer;
        int slab = -1;           ///< its slab of the background
        double delta = 0;        ///< eps_r as it is less the background's, there
        /// The layer's loss tangent and conductivity (S/m), inside its shapes
        /// alone: the background's slab is what is beyond them, lossless.
        double tand = 0, sigma = 0;
        bool inside = true;      ///< the region is the layer's shapes
        QList<QPolygonF> outline;   ///< m, within the box
    };
    QList<Region> regions;
    QStringList beyondOnly;      ///< the layers with no shape within the box: the background's beyond, and no region
    QRectF box;                  ///< m: the conductors' box grown by the margin
    QStringList problems;
    QStringList lines;
    bool ok() const { return problems.isEmpty(); }
    bool isEmpty() const { return regions.isEmpty(); }
};

/// \a extents with each metal's room beside its walls ended as the layer
/// it is filled with (Thickened::filledBy, of thickened()): the room is a
/// layer of its own name, which that layer's end never reached - the layer
/// as drawn across the whole plane in the metal's thickness, where beyond
/// its shapes it is air (a line far from a layer drawn round something
/// else read 47.2 Ohm, 50.8 with that layer air). A room that has its own
/// end is left so.
QList<Extent> roomsEnded(const QList<Extent>& extents, const QHash<QString, QString>& filledBy);

/// \a layers (layersOf() of the stack) with \a extents, round conductors
/// whose box is \a around (m): the background and the regions.
DielectricPlan dielectricPlan(const Layers& layers, const QList<Extent>& extents, const QRectF& around);

/// The correction at one frequency where a region's layer is lossy or
/// conducts (DielectricCorrection::atFrequency()): complex, symmetric.
struct ComplexCorrection {
    Eigen::MatrixXcd delta;
    Eigen::MatrixXcd u, v;
    bool factored = false;
    /// y += delta x (dense or factored).
    void apply(const Eigen::VectorXcd& x, Eigen::VectorXcd& y) const;
    /// Its entry (i, j).
    std::complex<double> at(int i, int j) const;
};

/// What the conductors see of the plan's regions.
struct DielectricCorrection {
    /// Between the cells given, in their order, V/C: what the regions add to
    /// their potential coefficients - symmetric. Of the factors U V^T where
    /// it is held so (\a factored).
    Eigen::MatrixXd delta;
    Eigen::MatrixXd u, v;
    bool factored = false;
    int panels = 0;
    /// Each cell's charge as the field sees it where the cell is buried in a
    /// region - between its faces, within its shapes, as a via's wall's is:
    /// eps_r beyond over inside, the bound charge on the metal's face with
    /// it; 1 elsewhere. Its column of \a delta is of that, and the caller's
    /// own coefficients of its charge are to take it too, the sum then made
    /// symmetric. Empty where no cell is buried.
    QList<double> buried;
    /// Each buried cell's region, of the plan's; -1 where it is in none.
    /// Empty where no cell is buried.
    QList<int> buriedIn;
    /// Cell \a c's share of its charge the field sees (buried) at
    /// \a frequency: where its region is lossy or conducts and its panels
    /// are kept (atFrequency()), of its permittivity inside complex - the
    /// bound charge on the metal's face lagging as the dielectric's own
    /// does; buried's elsewhere.
    std::complex<double> buriedAt(int c, double frequency) const;
    QStringList lines;
    QStringList problems;
    bool ok() const { return problems.isEmpty(); }
    /// y += delta x (dense or factored).
    void apply(const Eigen::VectorXd& x, Eigen::VectorXd& y) const;
    /// Its entry (i, j).
    double at(int i, int j) const;
    /// Where a region's layer is lossy or conducts, and it was asked for
    /// (dielectricCorrection()'s \a frequencies): its panels' system with
    /// each panel's contrast taken out, to be solved again at a frequency
    /// with the contrast complex.
    struct Panels {
        Eigen::MatrixXd field;     ///< nb x nb: M = diag(overArea) - diag(contrast) field, a face of its own's
        Eigen::MatrixXd charge;    ///< nb x nc: T = diag(contrast) charge
        Eigen::MatrixXd onCells;   ///< nc x nb: the panels' potential at the cells
        Eigen::VectorXd overArea;  ///< 1/m^2
        QList<int> region;         ///< each panel's
        /// Each panel's region over it where its face is shared with that
        /// one's bottom, -1 none; the cell it lies on where it is shared, -1
        /// none, and over that cell's area (1/m^2) - dielectricCorrection()'s
        /// rowOf().
        QList<int> above, onCell;
        Eigen::VectorXd onCellOver;
        /// Each region's eps_r inside its shapes and beyond, its loss
        /// tangent and conductivity (S/m).
        QList<double> inside, beyond, tand, sigma;
    };
    std::shared_ptr<const Panels> kept;
    bool lossy() const { return kept != nullptr; }
    /// At \a frequency (Hz), each region's contrast eps0 eps_r (1 - j tan
    /// delta) - j sigma/omega less beyond's: what lossy() keeps solved again.
    ComplexCorrection atFrequency(double frequency) const;
    /// What atFrequency() takes while it solves (bytes): nothing where it
    /// is not lossy().
    double bytesAtFrequency() const;
};

/*!
 * The correction of \a plan for \a cells. \a factored: held as U V^T (a
 * compressed solve's many cells) rather than dense. \a stop is heeded.
 * \a mostPanels (0: dielectricMostPanels()) bounds the panels, how fast
 * they grow away from the conductors coarsened to keep within it - never
 * those next to them -, and past it refused.
 */
DielectricCorrection dielectricCorrection(const DielectricPlan& plan, const QList<ChargedCell>& cells, bool factored = false,
                                          const std::atomic_bool* stop = nullptr, int mostPanels = 0,
                                          const std::function<void(int, int)>& progress = {}, bool frequencies = false);
// (\a progress: how many of its Green's functions are built, of all; then
//  -1 of all while its panels' system is solved. \a frequencies: a lossy
//  or conducting region's panels kept for atFrequency().)

/// The most panels a correction sets up where its caller gives none (the
/// Mesh node's Most panels): 8000 (a dense system of half a gigabyte), or
/// what setDielectricMostPanels() set - 0 the build's again.
int dielectricMostPanels();
void setDielectricMostPanels(int most);
/// What a correction of \a panels for \a cells takes while it solves
/// (bytes): the dense system, as much again where a region is lossy and its
/// field is kept (\a lossy), what the panels and the cells put on each
/// other, and the correction itself - whole, or as its factors (\a
/// factored).
double dielectricPanelBytes(int panels, int cells, bool lossy = false, bool factored = false);

/// Tests: two regions one on the other each with a face of its own where
/// both are, as before their faces there were one (on unless set).
void setDielectricFacesShared(bool shared);
/// Tests: the panels' grading read against every edge of the conductors and
/// every cell, not their grid's near ones alone - what the grid must come
/// to, to the bit (on unless set).
void setDielectricPlanIndexed(bool indexed);
/// Tests: the planning of the panels stopped, as by its stop, once it has
/// taken \a steps steps - each point the panels are graded at (a face's
/// square, a wall's point), each square cut to its region (-1: never, as
/// unless set).
void setDielectricPlanStoppedAt(qint64 steps);
/// Tests: of the last correction's planning, how many steps it took (as
/// setDielectricPlanStoppedAt() counts them), how many of the conductors'
/// edges and cells it read grading its panels, and a digest of every
/// panel each of its attempts made - their kinds, regions and corners, to
/// the bit.
struct DielectricPlanCount {
    qint64 steps = 0, read = 0;
    quint64 digest = 0;
};
DielectricPlanCount dielectricLastPlanCount();

/// Tests: the potential at \a at of a unit charge spread over a wall from
/// \a from to \a to (m), \a z0 to \a z1, in slab \a slab of \a layers - as
/// the correction reads a wall near a point.
double wallPotentialForTests(const Layers& layers, int slab, QPointF from, QPointF to, double z0, double z1,
                             const std::array<double, 3>& at);

} // namespace qucs_s::rf25

#endif
