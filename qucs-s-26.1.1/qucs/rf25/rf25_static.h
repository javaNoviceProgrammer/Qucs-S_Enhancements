/*
 * rf25_static.h - the quasi-static extraction: the charge on the metals,
 *                 the capacitance matrix, and a line's RLGC
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * The quasi-static extraction: charge MoM with the static layered Green's
 * function for C. The mesh of rf25_mesh.h gives the cells; the Green's
 * function of rf25_green.h gives the potential of a charge in the stack;
 * this puts the two together.
 *
 * The method is the textbook one. Each cell carries a uniform charge, the
 * potential at each cell's centre is the sum over every cell of its charge
 * times a coefficient, and holding one conductor at a volt and the rest at
 * none gives a column of the capacitance matrix. Near pairs and a cell's
 * own term are integrated over the cell in closed form - the potential of
 * a uniformly charged rectangle has one, for every image of the stack as
 * well as for the charge itself - and far pairs are taken at the centre,
 * where the difference is below a part in ten thousand.
 *
 * From C, and from the C0 of the same structure with every dielectric
 * replaced by vacuum, come a line's quasi-TEM parameters by the relations
 * the multiphysics engine's own lineparams uses, so that the two agree:
 *
 *     eps_eff = C/C0,  Z0 = 1/(c0 sqrt(C C0)),  L = 1/(c0^2 C0)
 *
 * Several metal layers are solved together: the Green's function answers
 * the potential at a point on one layer of a charge on another, and a via
 * joins what it lands on into one net. A via wider than it is tall carries
 * no charge of its own here - it is a wire between two sheets, and its
 * sidewall's charge is small beside theirs - so its cells are not unknowns,
 * only the joins they make. One as tall as it is wide or taller - a bump, a
 * pillar, a through-board via - carries charge on its walls as well: panels
 * up them, unknowns of their own on its net (rf25_static.cpp's
 * viaWalls()). A metal solved as its two faces is
 * two sheets, its bottom and its top, and its walls a via between them
 * (thickened()): the charge on both, its top's in what is over the metal -
 * its walls' field across a narrow gap, which the one sheet had in the
 * dielectric under it as much as in the air.
 *
 * What it does NOT do yet: R from the surface impedance, the partial
 * inductances that a non-TEM structure needs for L, the ports and the
 * S-parameters, which are the rest of phase B.
 */
#ifndef QUCS_RF25_STATIC_H
#define QUCS_RF25_STATIC_H

#include "rf25_dielectric.h"
#include "rf25_edge.h"
#include "rf25_green.h"
#include "rf25_mesh.h"

#include <QList>
#include <QMap>
#include <QPointF>
#include <QString>
#include <QStringList>

#include <atomic>
#include <complex>
#include <functional>

namespace qucs_s::rf25 {

/// One conductor held at one potential: the cells that make it up.
struct Net {
    QString name;         ///< the conductors in it ("M1", "M1 #2", "M1+M2")
    QStringList layers;   ///< the metals it reaches, in the stack's order
    QList<int> cells;     ///< indices into the mesh
    double area = 0;      ///< µm²
};

/*!
 * The conductors of \a mesh grouped into nets. The processing has already
 * joined what touches on a layer, so a cell belongs to the conductor it
 * was cut from; what remains is the vias, which join a conductor on one
 * metal to one on another where they overlap in x and y.
 *
 * A net is named for the conductors in it ("M1", "M1 #2", "M1+M2" where a
 * via joins them). A via's own cells are left out: it carries the current
 * between two sheets, not a charge of its own.
 */
QList<Net> netsOf(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack);

/// A conductor a line returns through, marked on the layout (a Return
/// Conductor under Ports): the net under \a at (µm), on \a metal - any
/// where it is empty.
struct ReturnMark {
    QPointF at;
    QString metal;
};

/*!
 * Which of \a nets a line returns through - held at nought with the ground,
 * the rest the lines' signals - and why, in \a said:
 *
 *   - a net under a mark of \a marks;
 *   - a net a via joins to the ground plane, at its potential;
 *   - where neither is and there is no ground plane, the two outermost of
 *     three or more nets across a straight run of them, each the run's whole
 *     length and wholly outside the rest: a coplanar line's grounds.
 *
 * None where none is, and every net is then a line against the ground or,
 * with no ground, against infinity.
 */
QList<bool> returnNetsOf(const QList<Net>& nets, const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack,
                        const QList<ReturnMark>& marks, QString* said = nullptr);

/// What the extraction found.
struct Extraction {
    QStringList names;                ///< the nets, in the order of the matrices
    QList<QList<double>> c;           ///< the capacitance matrix, F (mutual form)
    QList<QList<double>> c0;          ///< the same with every dielectric vacuum, F
    QList<QList<double>> maxwell;     ///< as solved: the short-circuit matrix, F
    QList<QList<double>> maxwell0;    ///< the same with every dielectric vacuum, F
    /*!
     * The matrix the dielectrics' losses make, F, in the same
     * short-circuit form: sum over the lossy layers of tand_k eps_k
     * dC/deps_k, so that the conductance matrix of a line is w times it.
     *
     * It is the matrix form of \a lossTangent, and the one that is
     * actually solved for - a layer's permittivity is nudged a part in a
     * thousand and the whole matrix is solved again, which gives dC/deps
     * for every pair of nets at once. Reducing it to one number per net
     * (which is what \a lossTangent is) throws away how a layer's loss
     * couples two conductors, and coupled lines need that.
     *
     * A uniform line's is its cross-section's (PerMetre) over its length,
     * its two ends' share left out: its losses are read per metre, and the
     * whole solved again for each lossy layer was read by nothing - two
     * thirds of its time once the stack's Green's functions took
     * milliseconds.
     */
    QList<QList<double>> dielectricLoss;
    int unknowns = 0;                 ///< the cells it solved for
    /// The dense systems of all of them it filled and factored: the stack's
    /// and the vacuum's, and for a structure that is no uniform line the
    /// whole again for each lossy layer.
    int solves = 0;
    double conditionHint = 0;         ///< the matrix's diagonal spread, for a warning
    /*!
     * How the charge crowds on each net, 1/m^2: sum(q^2/A) over its cells
     * divided by (sum q)^2, with the net at a volt.
     *
     * It is what a conductor's resistance per metre needs beyond the
     * surface resistance. For a line of width W carrying its current
     * evenly it comes to 1/(W L), so Rs L times it is the Rs/W of the
     * textbook; where the current crowds at the edges - which it does,
     * and which is the whole reason to solve rather than divide by a
     * width - it is larger, and the resistance with it. A transmission
     * line's current follows its charge, which is why the charge this
     * solved for can stand for it.
     */
    QList<double> crowding;
    /// Each net's effective loss tangent: the dielectrics' own, weighted
    /// by how much of the field each holds (eps dC/deps). G = w C tand.
    /// The diagonal of \a dielectricLoss over that of the capacitance, as
    /// a single line needs it: the dielectrics' loss tangents' share, a
    /// layer that conducts (PerMetre::conducting) with its own loss tangent
    /// and not its conductivity, whose share is of the frequency - the
    /// line's G there (lineParameters()).
    QList<double> lossTangent;
    /// The metal each net is on, for its surface resistance: its
    /// conductivity (S/m) and thickness (m), or zero where it said none.
    QList<double> sigma, thickness;
    /// Its rms roughness, m, for the loss it adds (roughnessFactor()).
    QList<double> roughness;
    /// Its Huray's nodules' radius and surface ratio, where its metal's
    /// roughness is Huray's (0: Hammerstad's, of \a roughness).
    QList<double> nodule, surfaceRatio;
    /// What net \a k's metal's roughness multiplies its surface resistance by
    /// at \a frequency.
    double roughnessAt(int k, double frequency) const;
    /*!
     * The line's own values per metre, of its middle cross-section as if
     * the line ran on for ever: each cell there a strip, tiled along by
     * copies of itself, and the charge per metre on those strips solved
     * for, so that the fringing of its two open ends is not in them.
     * Dividing the whole charge by the length put both ends' fringing into
     * every value "per metre" - a 50 Ohm line came out 7 % low, a coupled
     * pair's even mode 9 %. The ends are
     * a real capacitance, but it is at the ends, which is what a port puts
     * in a circuit, not spread along the line.
     *
     * Empty (fromMiddle false) where the layout is no uniform line - a net
     * that does not run the whole length, or whose cross-section changes
     * along it - and then the whole over the length is all there is, and
     * said to be.
     */
    struct PerMetre {
        bool fromMiddle = false;
        double length = 0;            ///< m: the line's whole length along its axis
        double reach = 0;             ///< m: how far either way its copies were summed
        QList<QList<double>> maxwell, maxwell0, dielectricLoss;   ///< F/m, as the matrices above
        QList<double> crowding;       ///< 1/m: a net's R per metre is its surface resistance times this
        /*!
         * R by Wheeler's incremental-inductance rule, R = (Rs/mu0) dL/dn:
         * what each net's metal - [k] - and the ground add to the
         * resistance matrix per metre per ohm of their surface resistance,
         * dL/dn/mu0 with every face of that conductor receding into it.
         * L is of the cross-section's own rectangles, the metal's thickness
         * and walls in them, by a 2D solve in vacuum over the ground - L
         * is the vacuum's whatever the dielectrics. The crowding above is a
         * zero-thickness sheet's, whose edges make R grow without end as
         * the mesh is refined (the phase B check's F4: +10.5 % from 5 µm
         * cells to 2.5); this does not. Empty where the line's metal has no
         * thickness or there is no ground, and the crowding is then all
         * there is, said.
         */
        QList<QList<QList<double>>> wheeler;   ///< [k][i][j], 1/m
        QList<QList<double>> wheelerGround;    ///< [i][j], 1/m
        QList<double> dcResistance;            ///< Ohm/m, each net's at direct current
        /// Ohm/m: the return conductors' at direct current, all of them
        /// together, which every signal's current comes back through.
        double dcReturn = 0;
        QString said;                 ///< what was done, in words
        /// Why a uniform line has no values per metre all the same: the
        /// correction of a layer that ends, drawn everywhere, that did not
        /// solve (past the panels' most). Empty where it is no uniform line.
        QString refused;
        /*!
         * R and L per metre of the signals by the current in the conductors
         * (currentSolve2D()), at each of \a currentAt (Hz), where a net joins
         * metals whose conductivities are more than a hundred times apart -
         * a doped semiconductor's rail on an aluminium electrode: there the
         * charge sits on both, the current keeps to the better one, and L
         * as 1/(c^2 C0) and Wheeler's R, both of where the charge sits,
         * were 2.7 times too little and 3 times too much. Empty elsewhere.
         */
        QList<double> currentAt;
        QList<QList<QList<double>>> currentR, currentL;   ///< [frequency][i][j], Ohm/m and H/m
        /// R and L at \a frequency (Hz; nought or less: the lowest), from
        /// the two of \a currentAt about it; false where there are none.
        bool byCurrent(double frequency, QList<QList<double>>* r, QList<QList<double>>* l) const;
        /*!
         * A dielectric that conducts (Layer::sigma - a silicon substrate's
         * few S/m), its share of the line's C and G per metre of the
         * frequency: the cross-section solved over a span of real
         * permittivities of that layer, and each of the Maxwell matrix's
         * quadratic forms fitted as a Stieltjes function of it - its value
         * as nought permittivity there, and positive weights over poles,
         *
         *     q(eps) = q0 + sum_i w_i eps / (eps + delta_i),
         *
         * the form a capacitance takes as the function of one material's
         * permittivity (Bergman, Phys. Rep. 43(9), 1978) - then read at the
         * layer's complex permittivity eps_r (1 - j tan delta) - j sigma /
         * (w eps0). Its real part is C, and minus its imaginary part G / w:
         * the slow-wave mode of a line over oxide on silicon, and the
         * transition to the dielectric quasi-TEM one above it (Hasegawa et
         * al., IEEE Trans. MTT 19(11), 1971). L stays the vacuum's: the
         * substrate's own currents, which lower it only where its skin depth
         * falls under its thickness, are left out. Empty where no layer
         * conducts, more than one does, or the line is no uniform one.
         */
        struct Conducting {
            QString layer;                ///< its name
            double epsr = 0, tand = 0, sigma = 0;   ///< its own (S/m)
            QList<double> poles;          ///< delta_i, relative permittivities
            QList<QList<double>> constant;              ///< F/m: the matrix at nought permittivity there
            QList<QList<QList<double>>> weights;        ///< [i] F/m: each pole's
            int solves = 0;               ///< of the cross-section, over its permittivity
            double misfit = 0;            ///< the fit's worst over them, a share of each value
            bool on() const { return !constant.isEmpty(); }
            /// The complex Maxwell matrix per metre at \a frequency (Hz;
            /// nought or less: direct current, the layer as a metal), F/m.
            QList<QList<std::complex<double>>> at(double frequency) const;
        };
        Conducting conducting;
        /*!
         * The line's C and its dielectrics' loss (G / w) per metre at
         * \a frequency (Hz), each a matrix of the nets: with a layer that
         * conducts (\a conducting) and a frequency above nought, of that
         * frequency, the other layers' loss tangents' share added; else the
         * matrices as solved (\a maxwell, \a dielectricLoss).
         */
        void at(double frequency, QList<QList<double>>* c, QList<QList<double>>* loss) const;
    };
    PerMetre perMetre;
    /// Whether there is a ground plane under the stack, so that a lone
    /// conductor has something to be a line against.
    bool grounded = false;
    /*!
     * Which nets the lines return through (returnNetsOf()): held at nought
     * with the ground, so that the lines are of the rest, the signals,
     * against them. Empty, or all false, where none is: every net is then a
     * line against the ground, or against infinity with none.
     *
     * The matrices above are of every net, as solved; the lines' are of the
     * signals with the returns at nought (signalsOf()), and Wheeler's
     * factors of PerMetre are of the signals alone where there are returns.
     */
    QList<bool> returns;
    QString returnsSaid;      ///< which, and why
    /// The signals' nets, in order: every net where none returns.
    QList<int> signalNets() const;
    bool hasReturns() const { return returns.contains(true); }
    /// The ground's own kind ("perfect", "impedance", "metal", "open")
    /// and, for its loss, its surface impedance (Ohm a square) or its
    /// metal's conductivity (S/m).
    QString groundKind;
    double groundValue = 0;
    QStringList problems;
    QStringList lines;                ///< what it did, for the panel
    /// What makes it doubtful, among the lines too: a capacitance matrix
    /// that is no Maxwell matrix (maxwellDoubts()); a dielectric that
    /// conducts, whose conductivity the solve leaves out.
    QStringList warnings;
    bool ok() const { return problems.isEmpty() && !c.isEmpty(); }
    /// The self capacitance of net \a i to everything else, F.
    double selfCapacitance(int i) const;
};

/*!
 * What an extraction looks at and tells as it goes: its stop - between its
 * steps, as the stack's Green's functions are built, as its matrices are
 * filled - and how far it has got, for the tab's bar and rf25_solve's
 * answer when it is still at work.
 *
 * Stopped, it returns at once with "Stopped." in its problems. Before, the
 * tab's Stop let a quasi-static solve go and it ran on regardless: a stack
 * whose Green's function did not end kept a core and twelve gigabytes busy
 * until Qucs-S was killed, and a second solve started beside it.
 */
struct ExtractControl {
    /// What it is doing.
    enum Step {
        Starting,
        Greens,         ///< building the stack's Green's functions: done of all
        Charge,         ///< solving the charge on the cells (the matrix filled, then factored)
        Vacuum,         ///< the same with every dielectric vacuum, for C0
        CrossSection,   ///< a uniform line's middle cross-section, per metre
        Losses,         ///< each lossy dielectric's share, a solve each: done of all
        /// The loop's inductance, after the charge (rf25_inductance.h) - the
        /// tab said "starting" through it, minutes of it.
        Loop,
        /// The layers that end: their correction's Green's functions, one for
        /// each pair of heights its panels and cells are at - thousands,
        /// where the stack's own are some tens: done of all
        /// (the tab said the stack's "20 of 20" through 20 minutes).
        Ended,
        /// A layer that conducts: the line's cross-section solved again over
        /// its permittivity, for its C and G of the frequency
        /// (Extraction::PerMetre::conducting): done of all.
        Conducting,
        /// A net that joins metals far apart in conductivity: where its
        /// current runs across the line's cross-section, for its L and R
        /// per metre (currentSolve2D()).
        Current
    };
    const std::atomic_bool* stop = nullptr;
    /// Past this many cells the charge is solved compressed (nought: the
    /// build's, kMostCharges) - tests set it lower, to hold a compressed
    /// solve to the dense one on one mesh.
    int mostDense = 0;
    /// The most pairs the compressed solve's near field may hold (nought:
    /// the build's, the smaller of 20,000,000 and a hundred to a cell) -
    /// tests set it lower, to reach the cap.
    qint64 mostNearPairs = 0;
    /// The most entries that near field's LU may be estimated to hold
    /// (nought: the build's, kMostNearFill in rf25_static.cpp) - tests set
    /// it lower, to reach the bound.
    qint64 mostNearFill = 0;
    /// The most iterations GMRES takes for each net in the compressed solve
    /// (nought: the build's 3,000) - tests set it lower, to stop it short.
    int mostIterations = 0;
    /// Tests: the vacuum's solve's most iterations alone (nought: as the
    /// stack's), to leave one of the two matrices unsolved and the other not.
    int mostVacuumIterations = 0;
    /// The most charges solved compressed (nought, or under the build's
    /// kMostCompressedCells: that): the Mesh node's Most cells, where it asks
    /// for more (MeshSettings::mostCompressedCharges()).
    int mostCompressed = 0;
    /// Tests: the most charges solved compressed, in place of the build's
    /// kMostCompressedCells and mostCompressed (nought: theirs) - set lower,
    /// to reach the bound, which kMostCompressedCells' 40,000 cells put out
    /// of a test's reach.
    int compressedBound = 0;
    /// The most panels a layer that ends sets up (the Mesh node's Most
    /// panels); 0: dielectricMostPanels().
    int mostPanels = 0;
    /// Tests: the most filaments a net's 2D current solve takes
    /// (currentSolve2D(); nought: kMostCurrentFilaments) - set lower, to
    /// reach the bound.
    int mostCurrentFilaments = 0;
    std::atomic_int* step = nullptr;   ///< a Step
    std::atomic_int* done = nullptr;
    std::atomic_int* all = nullptr;
    /// The images the Green's function last built has, for what is said
    /// while the next is built.
    std::atomic_int* images = nullptr;
    /// Tests: the most pairs each Green's function's expansion may form
    /// (Green::limitPairs; 0, its own).
    double mostPairs = 0;
    /// Tests: set - the test's own stop, as if pressed then - once a dense
    /// matrix's fill reaches its column fillStoppedAt; and how many columns
    /// the fills filled, counted in filled.
    std::atomic_bool* fillStop = nullptr;
    int fillStoppedAt = 0;
    std::atomic_int* filled = nullptr;
    /// Tests: called as each step begins (at()) - to press the test's own
    /// stop as one begins.
    std::function<void(Step)> began;
    /// The stack's layers that end: there only inside their shapes
    /// (rf25_dielectric.h). Not stopping's or counting's, but an input the
    /// solve's callers already hand it through here.
    QList<Extent> extents;

    bool stopped() const { return stop != nullptr && stop->load(); }
    void at(Step s, int d = 0, int a = 0) const
    {
        if (step != nullptr) step->store(s);
        if (done != nullptr) done->store(d);
        if (all != nullptr) all->store(a);
        if (began) began(s);
    }
};

/*!
 * The charge on the walls of a via as tall as it is wide or taller, which neither
 * metal it joins holds: a via was a wire between two sheets, joining them
 * and carrying no charge of its own - true of a chip's via, a fraction of a
 * micrometre between metals as close, and not of a bump or a pillar, 50 µm
 * across and as tall, whose walls face the next one's: two square posts
 * 100 µm across and tall, 100 µm apart, read their mutual capacitance a
 * third under what their walls hold. Each such via's wall a grid of
 * panels about as tall as they are wide, each a charge of its own spread
 * evenly over it, of its via's net: cells of the solve on a layer of their
 * own at each slice's middle height (the stack's Green's functions are of
 * any height), their near pairs over the panel itself (ChargePart's plane
 * 3) and their far ones over a square as wide as the panel at that
 * height. Of the charge solve alone: what carries the current, R and a
 * line's cross-section are of the metals' cells as before.
 *
 * Vias stacked on each other through pads no larger than themselves (at
 * most twice the larger's area, each pair overlapping by half the smaller
 * or more) are one column, as tall as all of them, and every via of a
 * column as tall as its widest via is wide has walls: a pillar under its
 * solder cap, two vias each squat. Through a larger pad - a plane - each
 * via is its own.
 *
 * A panel's side is the mesh's beside it (the cells of the metals the via
 * joins over its box), and no more than a quarter of the via's height or
 * of its round: four to 32 round it, one to kMostViaSlices up it. Past
 * \a most cells in all, each via's panels are made larger alike - fewer
 * round it and up it, to some four round (a long side two) and one up -,
 * and past that no via carries any (said).
 *
 * The full wave's walls (rf25_fullwave.h) are these panels too, up to
 * \a mostSlices up a via, and with \a slicesByLayer each via layer's vias
 * as many up - the most any of them takes -, so that their panels share
 * their heights: its Green's functions are of each pair of heights.
 */
constexpr int kMostViaSlices = 32;
/// The most cells the vias' walls may add (a solve gives them less where
/// the metals leave less: what the dense limit leaves them with a layer
/// that ends, else what the compressed bound does).
constexpr int kMostWallCells = 2000;

struct ViaWalls {
    QList<MeshCell> cells;               ///< µm, after the mesh's own
    QHash<int, QList<ChargePart>> parts; ///< by their index in the mesh with them
    QHash<int, int> via;                 ///< each one's via, of the conductors
    QHash<int, int> beside;              ///< or the mesh's cell whose net it is of (facingWalls())
    QHash<QString, double> height;       ///< each layer made for them, m
    QStringList said;
};


/// The walls of \a conductors' tall vias, cells numbered from \a first
/// (\a mesh's own before them); \a why says what bounds \a most where they
/// are cut coarser or left out: the build's own bound, or what the dense
/// limit (a layer that ends) or the compressed bound leaves the metals.
/// With \a halfAxis, the walls of the half beyond a plane of symmetry
/// alone - x >= \a halfAt (the layout's units) across x (1), y >= across y
/// (2) -, \a conductors whole (withMirrors()): a via cut by the plane has
/// no wall along it.
ViaWalls viaWalls(const Stack& stack, const QList<Conductor>& conductors, const Mesh& mesh, int first, double micrometre,
                  qsizetype most, const QString& why, int mostSlices = kMostViaSlices, bool slicesByLayer = false,
                  int halfAxis = 0, double halfAt = 0);

/*!
 * The walls of the metals solved as their two faces where they face
 * another's across a narrow gap (facingWallSides()), as cells of the charge
 * solve of their own, numbered from \a first: up each edge cell's side from
 * its bottom face to its top, \a up slices (none given: as many as the
 * metal is thick against its narrowest edge cell is wide, two to
 * kMostFacingSlices), graded toward the faces, where the field crowds into
 * the corners; each slice its own layer, at its middle's height. Each is of
 * the net of the edge cell it stands on (ViaWalls::beside). Fewer slices up
 * past \a most cells, and none at all where one up is past it - each said,
 * with \a why, what bounds \a most. \a zOf is each of \a thick's cells'
 * height, m.
 */
ViaWalls facingWalls(const Thickened& thick, double micrometre, const std::function<double(int)>& zOf, int first, qsizetype most,
                     int up = 0, const QString& why = QString());
/// How many cells facingWalls() would stand up \a mesh's walls facing
/// across a narrow gap, with room for all: what a quasi-static solve has
/// beyond its metals' cells (Mesh::charges counts them).
int facingWallCount(const Stack& stack, const QList<Conductor>& conductors, const Mesh& mesh, double micrometre);
/// The most slices up a metal's facing wall (facingWalls()).
constexpr int kMostFacingSlices = 4;

/// What \a step of an extraction is, in words, with how far into it
/// \a done of \a all are and the images of the Green's function built last:
/// what the tab's bar and rf25_solve say while it is at work.
QString extractStepSaid(int step, int done, int all, int images);

/// What makes \a maxwell (F, nets in the order of \a names) no Maxwell
/// matrix: a self capacitance not above nought, a mutual one above it, or a
/// row summing to less than nothing - a conductor's capacitance to the
/// ground and to infinity below nought -, each beyond a part in 1e6 of the
/// largest self capacitance. Empty where it is one.
/// (silicon beside a metal's walls through a thin film read C12 positive, and
/// nothing said so.)
QStringList maxwellDoubts(const QList<QList<double>>& maxwell, const QStringList& names);

/*!
 * \a mesh (cells in the layout's micrometres) solved on \a stack: the
 * capacitance matrix of its nets.
 *
 * \a micrometre is how many metres one unit of the cells is. The cells
 * must all be on one metal layer of the stack, and that layer must be a
 * metal of it; anything else is said in problems() rather than answered.
 */
Extraction extract(const Mesh& mesh, const QList<Conductor>& conductors, const Stack& stack, double micrometre = 1e-6,
                   const QList<ReturnMark>& returns = {}, const ExtractControl* control = nullptr);

/*!
 * The lines of \a extraction's signals against its returns, per metre, in
 * Maxwell form - the charge on each signal of a volt on one, the rest and
 * the returns at nought: \a c, \a c0 with every dielectric vacuum, and
 * \a loss, the dielectrics' (as Extraction::dielectricLoss).
 *
 * Of the line's middle where that was taken, else the whole over
 * \a length. Where there is no ground plane a line's charge to infinity
 * per metre is nothing - it falls as the log of its length - and so the
 * charge is held to none in all (infinity floats, Kron-reduced out); with a
 * ground plane the plane takes it. With no returns every net is a signal,
 * the matrices as solved. At \a frequency (Hz) above nought, a line over a
 * layer that conducts takes its C and loss of that frequency
 * (Extraction::PerMetre::at()).
 */
struct SignalLines {
    QList<int> nets;                  ///< the signals' nets
    QList<QList<double>> c, c0, loss; ///< F/m
    QString problem;
    bool ok() const { return problem.isEmpty() && !c.isEmpty(); }
};
SignalLines signalsOf(const Extraction& extraction, double length, double frequency = 0);

/// A conductor's cross-section for currentSolve2D(): a rectangle, its
/// cells across (m), its bottom and top (m), and its metal's conductivity.
struct CurrentBox2D {
    int net = 0;
    QList<double> across;
    double z0 = 0, z1 = 0;
    double sigma = 0;   ///< S/m (nought: perfect)
};
/// R and L per metre of the signals, each frequency's.
struct CurrentSolve2D {
    QList<double> frequencies;
    QList<QList<QList<double>>> r, l;   ///< Ohm/m and H/m, [frequency][signal][signal]
    int filaments = 0;
    /// Why it was not solved - its filaments, at their coarsest, more than
    /// it may take -, or empty. (Stopped, it says nothing: its frequencies
    /// are fewer than asked.)
    QString refused;
};
/// The most filaments currentSolve2D() takes: a dense complex matrix of
/// them factorized at each frequency, some 64 MB and a second or two at
/// this many - at the 768 a rectangle may have, a few rectangles took
/// minutes. Past it the rectangles are cut coarser, across and then up.
constexpr int kMostCurrentFilaments = 2000;
/*!
 * R and L per metre of the signals \a signalNets among the conductors
 * \a boxes - the rest held at nought, their return - by the current in
 * them: each rectangle in filaments, finest at its faces (half a skin
 * depth at \a resolvedAt), the partial inductances between them in closed
 * form, and the current each takes solved for at each frequency. Over a
 * perfect ground where \a plane, its image below; else the currents are
 * none in all. Where one net joins metals of conductivities far apart, the
 * current keeps to the better one - which the charge's L and Wheeler's
 * rule, of the conductors' shapes alone, cannot tell. At most
 * \a mostFilaments (nought: kMostCurrentFilaments), each rectangle cut
 * coarser till they fit, else refused; \a stopped, where given, asked
 * between frequencies and rows - stopped, it returns the frequencies done.
 */
CurrentSolve2D currentSolve2D(const QList<CurrentBox2D>& boxes, const QList<int>& signalNets, bool plane,
                              const QList<double>& frequencies, double resolvedAt, int mostFilaments = 0,
                              const std::function<bool()>& stopped = {});

/// A line's quasi-TEM parameters, per metre, from the capacitance of a
/// length of it.
struct LineParameters {
    double length = 0;      ///< the length the capacitance was of, m
    double c = 0;           ///< F/m
    double c0 = 0;          ///< F/m, every dielectric vacuum
    double epsilonEff = 0;  ///< C/C0
    double z0 = 0;          ///< Ohm, the lossless quasi-TEM value
    double l = 0;           ///< H/m
    double velocity = 0;    ///< m/s
    double nEff = 0;
    // At a frequency, the rest of RLGC and what comes of it. Zero where
    // none was asked for (the quasi-static values above stand alone).
    double frequency = 0;   ///< Hz
    double r = 0;           ///< Ohm/m, from the surface impedance
    double rGround = 0;     ///< Ohm/m of it the ground's (Wheeler's rule only)
    double rDc = 0;         ///< Ohm/m at direct current (Wheeler's rule only)
    double g = 0;           ///< S/m, from the dielectrics' loss tangents
    double skinDepth = 0;   ///< m, in the metal at that frequency
    double surfaceResistance = 0;   ///< Ohm a square, the roughness's factor in it
    double roughnessFactor = 1;     ///< what the metal's roughness multiplies it by
    std::complex<double> zc;        ///< sqrt((R + jwL)/(G + jwC)), Ohm
    std::complex<double> gamma;     ///< sqrt((R + jwL)(G + jwC)), 1/m
    double alphaDb = 0;     ///< dB/m
    QStringList problems;
    bool ok() const { return problems.isEmpty(); }
};

/*!
 * The quasi-TEM parameters of net \a index of \a extraction, taken as a
 * uniform line of length \a length (m) - the length of the layout that was
 * meshed, which is what makes a capacitance into one per metre.
 *
 * The relations are those of the multiphysics engine's lineparams, so that
 * a structure solved both ways gives the same numbers.
 */
LineParameters lineParameters(const Extraction& extraction, int index, double length, double frequency = 0);

/// A line's slowest quasi-TEM velocity, m/s - what the quasi-static
/// solve's limit takes its first resonance from (quasiStaticLimit()): its
/// velocity as solved, or, over a layer that conducts
/// (Extraction::PerMetre::conducting), its slow-wave mode's at direct
/// current, that layer a metal, where that is slower. A strip 20 µm wide
/// on 2 µm of oxide over 300 µm of silicon of 10 S/m is 2.4 times slower
/// there than its velocity as solved, and its limit was said that much too
/// high. Nought where it has none.
double slowestVelocity(const Extraction& extraction, int index, double length);

/*!
 * The surface impedance of a metal of conductivity \a sigma (S/m) and
 * thickness \a t (m) at \a frequency, Ohm a square.
 *
 * (1 + j)/(sigma d) coth((1 + j) t/d) with d the skin depth: a slab, not
 * a half space, so it is right both where the metal is many skin depths
 * thick (it tends to 1/(sigma d)) and where it is thin beside one (it
 * tends to the direct-current 1/(sigma t)). Zero conductivity or
 * thickness gives nothing, which is how a metal that says neither is
 * treated - as perfect.
 */
std::complex<double> surfaceImpedance(double sigma, double t, double frequency);

/*!
 * The resistance matrix per metre of \a extraction's line at \a frequency
 * by Wheeler's rule (Extraction::PerMetre::wheeler): each metal's surface
 * resistance - a slab's, Re surfaceImpedance() - times its factor, and the
 * ground's times its own, a net's own resistance no less than at direct
 * current, where the current runs through the whole metal and not along
 * its faces. \a ground, given, is the ground's part alone. Empty where the
 * factors were not taken.
 */
QList<QList<double>> resistancePerMetre(const Extraction& extraction, double frequency,
                                        QList<QList<double>>* ground = nullptr);

/*!
 * What a metal's surface roughness \a rms (m) multiplies its surface
 * resistance by at \a frequency, for a metal of conductivity \a sigma:
 * Hammerstad and Bekkadal's 1 + (2/pi) atan(1.4 (rms/delta)^2), delta the
 * skin depth - nothing added while the roughness is small beside the skin
 * depth, and at most twice the loss once it is large, the current then
 * following the surface up and down. 1 where there is no roughness.
 */
double roughnessFactor(double rms, double sigma, double frequency);
/*!
 * Huray's snowball model (Huray et al., IEEE Trans. MTT 58(3), 2010), of one
 * nodule size: what nodules of \a radius (m) whose surface is \a ratio times
 * the flat surface they stand on multiply a metal's surface resistance by at
 * \a frequency,
 *
 *     1 + (3/2) ratio / (1 + delta/a + delta^2/(2 a^2)),
 *
 * delta the skin depth: nothing added while the skin is deep beside the
 * nodules, and 1 + 3/2 ratio, no less, once it is shallow - Hammerstad's
 * saturates at twice the loss, where a rough foil goes on.
 */
double hurayFactor(double radius, double ratio, double sigma, double frequency);


/// The surface resistance of the ground of \a extraction at \a frequency,
/// Ohm a square: nothing for a perfect plane, the given one for a surface
/// impedance, a metal's 1/(sigma delta) for a metal plane.
double groundSurfaceResistance(const Extraction& extraction, double frequency);

/// The potential at \a point of a rectangle \a rect carrying unit total
/// charge spread evenly over it, times 4 pi eps, with the charge \a z out
/// of the plane: the closed form a uniformly charged rectangle has. Public
/// because it is what the tests hold the near terms to.
double rectanglePotential(const QRectF& rect, const QPointF& point, double z);

} // namespace qucs_s::rf25

#endif
