/*
 * fem_eme.h - light through a 2D model's waveguides by eigenmode
 *             expansion: the geometry cut across a straight axis (every
 *             cut a line of intervals, a domain each), each cut's modes
 *             solved on a 1D mesh of its own - the field out of the plane,
 *             Ez or Hz, and all its modes, the walls' absorbing layer's
 *             too -, the cuts joined by mode matching (their overlaps exact
 *             on the two meshes' nodes merged) and each section's modes
 *             carried along it as e^-jβs; the S-matrices cascaded as the 3D
 *             model's are (fem_eme_core.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM_EME_H
#define QUCS_FEM_EME_H

#include "fem_eme_core.h"
#include "fem_geometry.h"

#include <Eigen/Core>

#include <QPointF>
#include <QString>

#include <complex>
#include <functional>
#include <vector>

namespace qucs_s::fem {

struct Node;
class Scope;

/*!
 * A cut of a 2D geometry across a line: the intervals of the domains it
 * crosses, u along the line in the geometry's unit, from u0 to u1 (its
 * window). The line runs along `across`, the propagation's direction turned
 * a quarter to the left (along +x, u is y; along +y, u is -x), through
 * `origin` at u = 0.
 */
struct EmeCut {
    struct Piece {
        double u0 = 0, u1 = 0;
        int domain = -1;
    };
    std::vector<Piece> pieces;
    double u0 = 0, u1 = 0;
    QPointF origin, across{0, 1};
    /// The point at \a u along it (the geometry's unit).
    QPointF at(double u) const { return origin + across * u; }
    /// Whether \a o has the same pieces, their ends within \a tolerance (the
    /// geometry's unit) and their domains the same.
    bool sameAs(const EmeCut& o, double tolerance) const;
};

/// The cut of \a topology across the line through \a origin along \a across
/// (a unit vector), from u0 to u1 along it. Empty and why in \a error where
/// it reaches outside every domain.
EmeCut cutAcross2D(const Topology& topology, QPointF origin, QPointF across, double u0, double u1, QString* error = nullptr);

/// What a cut's mode equation reads at a point, -(pt f')' - k0² q f =
/// -β² pn f: Ez's pt 1/µ across the axis... (the plane's P along the cut),
/// pn the same across it (along the axis), q εzz; Hz's from ε's inverse in
/// the plane and q µzz - as a port's mode of the frequency domain.
struct EmeMedium {
    std::complex<double> pt{1, 0}, pn{1, 0}, q{1, 0};
};
/// The medium at a point of a domain (the geometry's unit); false and why
/// where there is none.
using EmeMediumAt = std::function<bool(int domain, QPointF at, EmeMedium* out, QString* error)>;

/// How a 2D expansion's cuts are solved.
struct Eme2DSettings {
    bool hz = false;             ///< the field out of the plane: Hz (TM), else Ez (TE)
    int modes = 40;              ///< of each cut
    int order = 2;               ///< the elements' (Lagrange's)
    /// Elements per wavelength in each material (λ0/n), four in each
    /// interval at least.
    double resolution = 15;
    /// The wavelength (m) the elements are sized for (0: the solve's own) -
    /// a sweep's cuts all of one mesh.
    double meshWavelength = 0;
    /// The window's walls: "pec", "pmc", "absorbing" (a layer of the
    /// material at the window's edge, its extinction growing in
    /// \a absorberLayers steps as the square of the depth to \a
    /// absorberKappa, metal behind) or "pml" (that layer's coordinate
    /// stretched, s = 1 - jσ0ξ², σ0 = 1.5 ln(1/R)/(k0 depth) - the same in
    /// every cut, metal behind) - its modes the radiation's basis.
    QString sides = QStringLiteral("pec");
    double layerThickness = 1;   ///< the geometry's unit
    double absorberKappa = 1;
    int absorberLayers = 4;
    double pmlReflection = 1e-6;
    /// Its end at u0, at u1, left free - the field's natural condition (a
    /// magnetic wall for Ez, a metal one for Hz) -, not the sides': a box
    /// port's end inside the window, as a frequency domain port's line's.
    bool openLow = false, openHigh = false;
    std::function<bool()> cancelled;
};

/*!
 * The modes of a 2D cut, f(u) e^-jβs (f Ez in V/m, or Hz in A/m), on the
 * cut's own 1D mesh - its window's intervals and the walls' layers -, each
 * normalized so that ∫ (e × h)·ŝ du = 1 without a conjugate (per metre out
 * of the plane), and turned forward: Im β ≤ 0. Signs as the 3D modes':
 * ∫ f over the window positive, else ∫ (u - uc) f.
 */
struct EmeCutModes {
    EmeCut cut;
    bool hz = false;
    double frequency = 0, k0 = 0;
    double unitScale = 1e-6;   ///< metres in a unit of the cut
    int order = 2;
    std::vector<double> x;     ///< the elements' ends (the geometry's unit), rising
    std::vector<std::complex<double>> pn, pt, q;   ///< by element
    std::vector<char> layer;   ///< by element: in a wall's layer
    double inner0 = 0, inner1 = 0;   ///< the window (the geometry's unit)
    double sigma0 = 0, depth = 0;    ///< a PML's stretching (depth: the geometry's unit; 0: none)
    std::vector<std::complex<double>> beta;
    Eigen::MatrixXcd F;              ///< by node (order × elements + 1), a column a mode
    std::vector<double> inLayers;    ///< of each mode's |f|², the part in the layers
    bool kept = false;               ///< taken from the cuts solved before, not solved again
    int count() const { return int(beta.size()); }
    int elements() const { return int(x.size()) - 1; }
    std::complex<double> neff(int m) const { return beta[std::size_t(m)] / k0; }
    /// The stretching at \a u (1 outside a PML).
    std::complex<double> stretch(double u) const;
    /// Whether mode \a m is one of the window's, not a layer's (most of it
    /// out of the layers, losing less than 5 % of its index a radian).
    bool inWindow(int m) const;
    /// "TE0", "TM1" (Ez's TE, Hz's TM), numbered in order of index among
    /// the window's; a layer's own "PML3" by its number.
    QString label(int m) const;
    /// The mode labelled \a label ("TE0"), or by number ("1"): -1 none.
    int find(const QString& label) const;
    /// Every mode's f at \a u (the geometry's unit) of element \a e.
    void valuesAt(int e, double u, Eigen::RowVectorXcd& f) const;
    /// Mode \a m's f at \a u (0 outside its mesh).
    std::complex<double> valueAt(int m, double u) const;
};

/// The modes of \a cut at \a frequency (Hz): its 1D mesh, its media read by
/// \a medium at each element's middle, all its modes solved densely and
/// the settings' count kept - those nearest (k0 n)², n its largest index.
/// Empty and why in \a error.
EmeCutModes solveCutModes(const EmeCut& cut, double frequency, double unitScale, const Eme2DSettings& settings, const EmeMediumAt& medium,
                          QString* error);

/// \a ab ⟨e of a, h of b⟩ and \a ba (null: not wanted) ⟨e of b, h of a⟩,
/// each ∫ (e × h)·ŝ du over the two meshes' common extent - exact, Gauss's
/// on each piece between their nodes merged.
void cutOverlaps(const EmeCutModes& a, const EmeCutModes& b, Eigen::MatrixXcd* ab, Eigen::MatrixXcd* ba);

/// The power its modes carry together through the window of \a m (its
/// walls' layers left out): G(i, k) = ∫ e_i h_k* du, so that a field of
/// amplitudes b carries Re(bᵀ G b*) - its own modes' cross terms counted.
Eigen::MatrixXcd cutPowers(const EmeCutModes& m);

/// What a 2D expansion solves: a straight axis (from origin, s along
/// `along`), its range, the window of its cuts (u across it, to the left),
/// its ports.
struct Eme2DDevice {
    QPointF origin, along{1, 0}, across{0, 1};
    double s0 = 0, s1 = 0;      ///< along the axis (the geometry's unit)
    double u0 = 0, u1 = 0;      ///< the window
    double maxCell = 0;         ///< the longest cell where the cut changes
    double unitScale = 1e-6;
    std::vector<EmePort> ports;
    Eme2DSettings settings;
};

/// The cut of \a device at s along its axis.
EmeCut cutAt2D(const Topology& topology, const Eme2DDevice& device, double s, QString* error);

/// What tells cuts apart beyond their pieces: their media sampled (a
/// material that changes along the axis, of x or y); empty, nothing.
using EmeCutSignature = std::function<std::vector<std::complex<double>>(const EmeCut&)>;

/// The cells of \a device: a cell from each change of the cut to the next -
/// a vertex of the geometry across the window, or where a boundary meets
/// the window's side -, a piece where the cut changes all along it (a
/// taper) divided into cells no longer than maxCell; its distinct cuts in
/// \a cuts. Given \a signature, cuts alike only where theirs are too, and
/// a piece whose signature changes divided as a taper is.
std::vector<EmeCell> emeCells2D(const Topology& topology, const Eme2DDevice& device, std::vector<EmeCut>* cuts, QString* error,
                                const EmeCutSignature& signature = {});

/// \a device of a 2D model's \a topology at \a frequency (Hz), its media
/// read by \a medium (\a signature as emeCells2D's).
EmeResult solveEme2D(const Topology& topology, const Eme2DDevice& device, double frequency, const EmeMediumAt& medium,
                     const EmeCutSignature& signature = {});
/// The cuts solved and kept let go.
void clearEme2DCache();

/// \a r as numbers (a 2D solution's field keeps them with each snapshot):
/// its frequency, its port modes, S and the balance - not its cells, log
/// or warnings.
std::vector<double> emeResultNumbers(const EmeResult& r);
/// emeResultNumbers() read back; false where they are not one's.
bool emeResultOfNumbers(const std::vector<double>& numbers, EmeResult* r);

/// The device a physics of type "eme" of a 2D model asks for, its
/// expressions read in \a scope (the parameters'). False and why in
/// \a error.
bool readEme2DDevice(const Node& physics, const Topology& topology, const Scope& scope, Eme2DDevice* device, QString* error);

} // namespace qucs_s::fem

#endif // QUCS_FEM_EME_H
