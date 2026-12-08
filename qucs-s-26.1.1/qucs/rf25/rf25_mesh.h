/*
 * rf25_mesh.h - the cells an RF 2.5D model's conductors are divided into,
 *               and what they would cost to solve
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * It divides the processed shapes into cells and counts what a solver
 * would have to hold - the panel shows the unknown count before solving and
 * refuses what it cannot hold - but it computes no fields: the basis
 * functions, the Green's functions and the matrix are the solvers'.
 *
 * The cells are axis-aligned squares cut against each conductor, which is
 * the rooftop mesh a planar layout wants: exact on the rectangles a layout
 * is mostly drawn with, and cut to the outline elsewhere. Coordinates stay
 * the layout's micrometres.
 */
#ifndef QUCS_RF25_MESH_H
#define QUCS_RF25_MESH_H

#include "rf25_layout.h"

#include <QHash>
#include <QList>
#include <QMap>
#include <QPolygonF>
#include <QRectF>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>

namespace qucs_s::rf25 {

/// One cell of the mesh.
struct MeshCell {
    QString layer;       ///< the stack layer it is on
    QPolygonF outline;   ///< µm
    QPointF centre;      ///< µm
    double area = 0;     ///< µm²
    bool onEdge = false; ///< it touches the conductor's boundary
    double share = 1;    ///< how much of it is metal: its conductor's (Conductor::share)
    /// The rectangle its charge is spread over in the solvers' closed
    /// forms: its box where it is one; a cell clipped by a slanted side, a
    /// rectangle of its own area at its own centroid, as its box is in
    /// shape. Spread over its box - up to twice its area, its middle off
    /// its centroid -, a square turned 45 degrees read its C 8, 3.5 and
    /// 1.9 % over the square's at cells of a fifth, a tenth and a
    /// twentieth of its side.
    /// A strip's cell (Conductor::spine) lies in the frame of its segment of
    /// the centreline: \a angle the way that segment runs (radians from x),
    /// \a frame its cell's size along it and across it, as a rectangle of
    /// its own area. Nought and empty: a cell of the layout's own axes.
    double angle = 0;
    QSizeF frame;
    bool turned() const { return frame.isValid() && angle != 0; }
    /// \a p (µm, as the outline) in the cell's frame: turned about its centre
    /// by -angle, so that charged() is a rectangle of that frame's axes
    /// about it. As it is for a cell of the layout's own axes.
    QPointF intoFrame(QPointF p) const { return turnedAbout(p, centre, -angle); }
    /// \a p turned about \a about by \a by (radians): what a turned cell's
    /// frame takes a point to, in any units.
    static QPointF turnedAbout(QPointF p, QPointF about, double by)
    {
        if (by == 0) return p;
        const double c = std::cos(by), s = std::sin(by), x = p.x() - about.x(), y = p.y() - about.y();
        return QPointF(about.x() + c * x - s * y, about.y() + s * x + c * y);
    }
    /// The rectangle its charge is spread over, in its own frame (see
    /// above): a turned cell's, of its frame's size about its centre - the
    /// solvers' closed forms taken at a point turned into that frame.
    QRectF charged() const
    {
        if (frame.isValid()) return QRectF(centre - QPointF(frame.width() / 2, frame.height() / 2), frame);
        const QRectF box = outline.boundingRect();
        const double whole = box.width() * box.height();
        if (!(area > 0) || !(whole > 0) || area >= (1 - 1e-9) * whole) return box;
        const double k = std::sqrt(area / whole);
        const QSizeF size(box.width() * k, box.height() * k);
        return QRectF(centre - QPointF(size.width() / 2, size.height() / 2), size);
    }
};

/// An edge port as the mesh is graded for it (MeshSettings::ports).
struct MeshPort {
    QString metal;   ///< its metal; empty: whichever is there
    QPointF at;      ///< where, µm (the processed shapes' units)
    QPointF facing;  ///< its outward direction; nought: the face it is nearest
};

/// The rf_mesh node read.
struct MeshSettings {
    int perWavelength = 20;   ///< cells across a wavelength
    double maximum = 0;       ///< the largest cell, m (0: the wavelength alone decides)
    bool edges = true;        ///< smaller cells where the current crowds
    int skin = 0;             ///< layers through the skin depth (0: a surface impedance)
    /// At least this many cells across each conductor's narrowest part (0:
    /// none - the wavelength and the largest cell alone). The charge
    /// crowds at a conductor's edges, so the accuracy of its capacitance
    /// is in how finely its width is cut, not its length: a cell set by
    /// the wavelength alone was wider than a strip (three cells for 1000 by 100 µm, Z0 12 % out).
    int cellsAcross = 10;
    /// How many times longer than they are wide a straight strip's cells
    /// may be along it: its charge hardly changes along a line, so the
    /// unknowns are better spent across it.
    double stretch = 4;
    /// The most cells the mesh is cut into before fewer are put across a
    /// conductor; 0: what the solver it is for holds - kMostCharges for the
    /// quasi-static extraction's dense charge solve, kMostCompressedCells
    /// for a full-wave solve held compressed.
    int most = 0;
    /// The most panels a layer that ends sets up on its faces
    /// (rf25_dielectric.h); 0: the build's, dielectricMostPanels(). Each is a
    /// row of a dense system: 8000 half a gigabyte, 20,000 3.2.
    int mostPanels = 0;
    /// Whether it is for a full-wave solve held compressed (the study's
    /// Solver and Matrix): its cost said so, and its cells not held to the
    /// charge solve's bound. Not read from the node: the tab sets it.
    bool compressed = false;
    /// Whether it is for a quasi-static solve, whose charge is held
    /// compressed past the dense limit (kMostCharges) to kMostCompressedCells:
    /// its cells not refused at the dense limit, and said so. Not read from
    /// the node: the tab sets it.
    bool chargeCompressed = false;
    /// Whether a side that faces another conductor across a gap narrower
    /// than its outermost cells has them halved until they are no wider
    /// than a quarter of the gap, where the charge and the current crowd on
    /// both edges. The tab sets it for both studies, and a full-wave one's
    /// calibration strips are meshed so too; not read from the node.
    bool gaps = false;
    /// How wide, as a share of the gap, the outermost cells facing it are
    /// halved down to (\a gaps): the Mesh node's Gap share, which a
    /// convergence check's meshes refine with the rest (refinedBy()).
    double gapShare = 0.25;
    /// The layout's plane of symmetry (Processing), whose half the
    /// conductors are: 1 x = symmetryAt, 2 y = it (µm, the conductors'
    /// units); 0 none. A side lying on it is no edge - the conductor's mirror
    /// is beyond it -, and a piece cut across by it is as wide as it and its
    /// mirror together. Not read from the node: the tab sets it.
    int symmetryAxis = 0;
    double symmetryAt = 0;
    /// The model's edge ports. Where one's face (portFace()) ends at an inner
    /// corner of its conductor - a port on an L's inner edge -, the current
    /// is singular there, its field as r^(-2/3), and a rectangle that the
    /// corner is on has its lines graded toward it both ways, down to an
    /// eighth of its cells across. Cut as anywhere else, the L read 6.3 %
    /// high at 10 across, 2.5 % at 40. Not read from the node: the tab sets
    /// it.
    QList<MeshPort> ports;
    /// The most cells, as the solver has it.
    int mostCells() const;
    /// The most charges the quasi-static solve holds compressed: the build's
    /// kMostCompressedCells, or Most cells where that is more. (Most cells cut
    /// the mesh to it, and the solve refused it past 40,000 all the same, its
    /// warning saying Most cells raises it: the review's P68.)
    int mostCompressedCharges() const;
};
MeshSettings meshSettingsOf(const Node& node, const QList<fem::Model::Parameter>& parameters, QStringList* problems);
/// \a how with every size it sets divided by \a factor - the cells across
/// a conductor and per wavelength times it (at least one), the largest cell
/// and the share of a gap its facing cells are graded to over it -, the
/// edges' halving and the stretch along a line as they were: the same mesh,
/// \a factor times finer (a convergence check's meshes).
MeshSettings refinedBy(const MeshSettings& how, double factor);

/*!
 * The lines a piece of a curve is cut at along its band, from \a from to
 * \a from + \a length (meshOf()): on a lattice common to the curve's pieces -
 * \a origin + k h, h \a base halved until it is \a step or less -, each a
 * quarter of h or more from the piece's ends, so that a piece's lines are its
 * neighbours' where they overlap. A graded end's outermost space halved on
 * the lattice of h / 2 (and again, while wider than \a finestLow or \a
 * finestHigh there, on h / 4 and down). Every line within the piece, its two
 * ends first and last.
 */
QList<double> latticeLines(double from, double length, double origin, double base, double step, bool gradeLow, bool gradeHigh,
                           double finestLow = 0, double finestHigh = 0);

/*!
 * The lines of \a mine and of \a theirs within [\a lo, \a hi] each made the
 * other's too, where two pieces meet along that stretch (meshOf()): lines
 * within \a tol of each other are one, and with \a merge, those nearer than
 * it are one, the lower kept. \a ends: the stretch's own ends are lines of
 * both. Whether either gained a line or lost one.
 */
bool shareLines(QList<double>& mine, QList<double>& theirs, double lo, double hi, double tol, bool ends = true, double merge = 0);

/*!
 * A region's outline clipped a square at a time within one row of its
 * lattice, \a lo <= y <= \a hi (meshOf()), as clipTo() clips it whole, and
 * cheaply. Its band's outline: every edge of it that reaches the band, as it
 * is, and each stretch wholly above or below the band put as the one side
 * from where it leaves the band to where it comes back - outside the band
 * too, both its ends being on that side. In the band it is the outline's own
 * edges and corners. A square a slit crosses - an edge whose reverse is an
 * edge too, a keyhole's - is clipped against the whole outline: there the
 * boolean's pieces are not the edges' alone, and the band's outline came out
 * as two pieces along a slanted slit where the whole was one, a corner on
 * the square's side the cell beside it did not have.
 */
class RowClip
{
public:
    RowClip() = default;
    RowClip(const QPolygonF& outline, double lo, double hi);
    /// The outline within the band, empty where it has no area there.
    const QPolygonF& band() const { return m_band; }
    QList<QPolygonF> clip(const QRectF& square) const;

private:
    const QPolygonF* m_outline = nullptr;
    QPolygonF m_band;
    QList<QRectF> m_slits;   ///< the slits' boxes
};

/// How many cells the charge solve of a static extraction will set up a
/// dense matrix of: 8000 is half a gigabyte a matrix and some thirty
/// seconds a solve on a desktop of 2026.
constexpr int kMostCharges = 8000;
/// How many cells a mesh for a full-wave solve held compressed is cut into
/// before fewer are put across a conductor: some 120 000 unknowns, two to
/// three gigabytes and ten seconds a frequency on a desktop of 2026 (the
/// solve itself takes what the machine's memory allows).
constexpr int kMostCompressedCells = 40000;

/// What a mesh would cost a solver to hold.
struct MeshCost {
    /// The edges two cells share: where current flows - and, for a mesh for
    /// a full-wave solve held compressed, its cells too: that solve's
    /// unknowns.
    int unknowns = 0;
    double matrixBytes = 0;   ///< a dense complex matrix of that order, or the compressed one's
    bool tooBig = false;      ///< beyond what this build will hold
    QString said;             ///< the count and the memory, for the panel
};

struct Mesh {
    QList<MeshCell> cells;
    /// The charges a quasi-static solve of it has: its cells, a metal solved
    /// as its two faces counting each twice, and the cells of its walls
    /// facing across a narrow gap (rf25_static.h's facingWalls(), with room
    /// for all). (A tall via's walls' cells, viaWalls(), are the solve's
    /// own, beyond these.)
    int charges = 0;
    MeshCost cost;
    QStringList problems;
    QStringList lines;        ///< what it did, as the processing reports its own
    /// What makes a solve on it not to be trusted - said among the lines
    /// too: conductors that touch and that it does not join.
    QStringList warnings;
    double cellSize = 0;      ///< the size it aimed at, µm
    /// How many conductors' sides it graded where they face another across a
    /// narrow gap (MeshSettings::gaps).
    int facing = 0;
    /// What its cells are against what they cut, for the solve's note of it
    /// and the convergence check (µm): the narrowest conductor, how many
    /// cells were put across it and how wide they are there; the narrowest
    /// gap between two pieces of a layer facing each other (nought: none);
    /// and the smallest and the largest cell, each by its bounding box's
    /// shorter and longer side.
    double narrowest = 0;
    int across = 0;
    double acrossCell = 0;
    double narrowestGap = 0;
    /// Each layer's narrowest gap between two of its pieces facing each
    /// other across x or y, µm: what a metal's Solved as Automatic goes by
    /// (thickened()).
    QMap<QString, double> gapByLayer;
    /// Each layer's narrowest conductor, µm - a bond wire's by its strip's
    /// width, e^1.5 a, which Mesh::narrowest leaves out: what the current
    /// density's sampling keeps two samples across on the layers it draws
    /// (currentPicture()), not a via's or a hidden layer's. A layer it does
    /// not hold: none measured.
    QMap<QString, double> narrowestByLayer;
    double smallest = 0, largest = 0;
    bool ok() const { return problems.isEmpty(); }
    QMap<QString, int> byLayer() const;
};

/*!
 * The cells of a mesh in bins of the plane, layer by layer, each in every
 * bin its box touches: what is near a point, without a search of every
 * cell. The bins are as wide as the mesh's widest cell.
 */
class CellBins
{
public:
    explicit CellBins(const Mesh& mesh)
    {
        for (const MeshCell& cell : mesh.cells) {
            const QRectF box = cell.outline.boundingRect();
            a_bin = std::max({a_bin, box.width(), box.height()});
        }
        if (!(a_bin > 0)) a_bin = 1;
        for (int c = 0; c < mesh.cells.size(); ++c) {
            const QRectF box = mesh.cells.at(c).outline.boundingRect();
            QHash<qint64, QList<int>>& layer = a_layers[mesh.cells.at(c).layer];
            for (qint64 i = binOf(box.left()); i <= binOf(box.right()); ++i)
                for (qint64 j = binOf(box.top()); j <= binOf(box.bottom()); ++j) layer[key(i, j)] << c;
        }
    }
    /// The cells of \a layer in the bins within \a reach of \a at, each once.
    QList<int> near(const QString& layer, QPointF at, double reach) const
    {
        QList<int> out;
        const auto found = a_layers.constFind(layer);
        if (found == a_layers.constEnd()) return out;
        for (qint64 i = binOf(at.x() - reach); i <= binOf(at.x() + reach); ++i)
            for (qint64 j = binOf(at.y() - reach); j <= binOf(at.y() + reach); ++j) {
                const auto bin = found->constFind(key(i, j));
                if (bin != found->constEnd()) out << *bin;
            }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

private:
    qint64 binOf(double v) const { return qint64(std::floor(v / a_bin)); }
    static qint64 key(qint64 i, qint64 j) { return (i << 32) ^ (j & 0xffffffffLL); }
    double a_bin = 0;
    QHash<QString, QHash<qint64, QList<int>>> a_layers;
};

/*!
 * \a conductors divided into cells. \a top is the highest frequency to be
 * solved (Hz) and \a stack the layers, which together give the wavelength
 * the cell size comes from; \a micrometre is how many metres one unit of
 * the polygons is.
 *
 * A conductor smaller than one cell is one cell. Where \a how.edges is on,
 * the cells that touch a conductor's boundary are divided once more, which
 * is where the current crowds.
 */
Mesh meshOf(const QList<Conductor>& conductors, const MeshSettings& how, const Stack& stack, double top,
            double micrometre = 1e-6);
/// \a conductors with their mirrors across a plane of symmetry (1: x = \a at,
/// 2: y = it, in the conductors' units): each that reaches the plane united
/// with its own mirror - one outline, as the whole has it -, the rest beside
/// theirs. As they are where \a axis is nought.
QList<Conductor> withMirrors(const QList<Conductor>& conductors, int axis, double at);

/// What a mesh of that many unknowns would cost, and whether this build
/// will hold it: a dense matrix of complex doubles, both triangles - or,
/// \a compressed, held compressed, some 20 kB an unknown as measured
/// (rf25_fast.h).
MeshCost costOf(int unknowns, bool compressed = false);

/// What the charge solve of \a cells cells costs, said: one unknown a
/// cell, a dense real matrix of them, and whether it is more than this
/// build solves (kMostCharges). The mesh has two counts - its cells, the
/// charge solve's, and the edges between them, a full-wave solve's - and
/// they were said side by side with the second's matrix.
QString chargeCostOf(int cells, bool compressedPast = false, int mostCompressed = 0);

/// The highest frequency of the model's study, Hz; 0 when it says none.
double topFrequency(const Model& model);

/*!
 * \a stack, \a conductors and \a mesh with every metal solved as its two
 * faces (Layer::twoSheets) made into what the solvers take, which know
 * sheets and vias and nothing of a metal's thickness: its bottom face the
 * metal itself, its top a metal layer of its own at its thickness over it,
 * and its walls a via layer joining the two along its edges - each cell
 * with a side on its conductor's edge joined to the same cell of its top.
 * The room between the two is what is over the metal, a dielectric or the
 * air, so that what is beside the walls is what fills the gap there; the
 * layers above it are then as high as the stack draws them, and a via up
 * from it leaves its top. The rest is as it was.
 *
 * The mesh's own cells keep their places; the top faces' cells and the
 * walls' come after them. A metal that is to be two sheets and has no
 * thickness is one.
 */
struct Thickened {
    Stack stack;
    QList<Conductor> conductors;
    Mesh mesh;
    bool any = false;              ///< whether any metal is two sheets
    int cells = 0;                 ///< the mesh's own cells, which come first
    int walls = 0;                 ///< the walls' cells, which come last
    QHash<int, int> topOf;         ///< a bottom face's cell, and the same cell of its top
    QHash<int, int> bottomOf;      ///< and back
    QHash<int, int> wallOn;        ///< each wall's cell, and the cell (its bottom face's) it stands on
    QStringList said;              ///< what was done, in words
    /// Each metal's room beside its walls (its "<metal> (beside)"), and
    /// the dielectric above that it is filled with: where that layer ends at
    /// its shapes, the room ends with it (roomsEnded(), rf25_dielectric.h).
    QHash<QString, QString> filledBy;
    /// Whether \a layer of the stack is a metal's top face or its walls:
    /// what the solvers made and the caller did not.
    bool made(const QString& layer) const;
};
/// \a whole, given, the conductors whole where \a conductors are a plane
/// of symmetry's half (withMirrors()): the film rule - a metal thin beside
/// its narrowest conductor one sheet - is of the whole's widths, which the
/// half's halved where the plane cuts a strip along its length; and the
/// cut along the plane is no edge, to stand walls along.
Thickened thickened(const Stack& stack, const QList<Conductor>& conductors, const Mesh& mesh,
                    const QList<Conductor>* whole = nullptr);

/*!
 * The charge on the side walls of a metal solved as its two faces, which
 * neither face holds: across each narrow gap, a capacitance between the
 * edge cells of the two walls that face each other (WallGap), what a 2D
 * field solve of solid metal against its two faces alone leaves between
 * walls of that thickness that far apart (wallExcess()). Walls along x or
 * y, each with the nearest wall facing it across a gap no wider than
 * sixteen times the metal's thickness (past which it is under a per cent of
 * the gap's). \a micrometre is how many metres one unit of the mesh is.
 */
struct WallGap {
    int a = -1, b = -1;   ///< the two edge cells, of the thickened mesh
    double capacitance = 0;   ///< F
    double gap = 0, length = 0;   ///< m
    double epsr = 1;          ///< of what fills the gap
    bool alongX = false;      ///< its walls run along x (else along y)
    double lo = 0, hi = 0;    ///< where they face each other along them, the mesh's units
};
QList<WallGap> wallGapsOf(const Thickened& thick, double micrometre);
/// The capacitance per length a gap of \a tau = thickness / gap between two
/// metals' walls has beyond what their two faces alone hold, over the
/// permittivity of what fills it: a 2D finite-difference solve of two
/// conductors across a gap, solid against each as its two faces with no
/// walls, extrapolated in its grid. Nought below 1/32.
double wallExcess(double tau);

} // namespace qucs_s::rf25

#endif
