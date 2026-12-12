/*
 * rf25_green.h - the static Green's function of a layered stack: the
 *                potential of a unit charge in it
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * The first piece of the quasi-static extraction - charge MoM with the
 * static layered Green's function for C -, the heart of the work and its
 * risk.
 *
 * It is the static (zero frequency) scalar-potential Green's function of a
 * stack of dielectrics, with or without a ground plane under it: the
 * potential at a distance from a unit point charge, both of them at metal
 * heights in the stack.
 *
 * Two ways: the discrete complex image method where it converges, and
 * direct Sommerfeld integration on a deformed path as the fallback and the
 * reference:
 *
 *   - **Images.** In the spectral domain the reflections of a stratified
 *     medium are a rational function of exp(-2 k h) with constant
 *     coefficients, so expanding it gives a sum of exponentials - and
 *     every exponential transforms in closed form,
 *     Integral exp(-k z) J0(k rho) dk = 1/sqrt(rho^2 + z^2). That is the
 *     static case of the discrete image method, and here the images are
 *     not fitted but enumerated: each is one path of reflections, with the
 *     product of their coefficients and the length it travelled. It is
 *     exact to the term it is truncated at, closed form in the distance,
 *     and costs nothing per distance asked for.
 *   - **The integral.** The same thing from
 *     G(rho) = 1/(2 pi) Integral Gt(k) J0(k rho) k dk, with the
 *     free-space term taken out so what is left decays. Slower, and less
 *     accurate far from the charge, but it rests on no expansion at all -
 *     so it is the reference the images are held to, and the tests hold
 *     them to each other over distance and over stacks.
 *
 * What it does NOT do yet: the charge and the point where the potential is
 * wanted must be in the same dielectric layer of the stack. Two metals in
 * two different layers need the transmission through the interfaces
 * between them, which is the next round; sameLayer() says so, and the
 * static solver refuses that case rather than answering it wrongly.
 */
#ifndef QUCS_RF25_GREEN_H
#define QUCS_RF25_GREEN_H

#include "rf25_model.h"

#include <QList>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <complex>

#include <atomic>

namespace qucs_s::rf25 {

/// \a x as a count between \a lo and \a hi: bounded before it is made an
/// int, so that a value past an int's range - a point a hair from a panel,
/// a count of its size over nought - or no number at all is the bound, not
/// undefined (NaN: \a lo).
inline int boundedCount(double x, int lo, int hi)
{
    if (!(x > lo)) return lo;
    if (!(x < hi)) return hi;
    return int(x);
}

/// The permittivity of free space, F/m, and the speed of light, m/s - the
/// values the multiphysics engine uses (multiphysics/fem_physics.h).
constexpr double kEps0 = 8.8541878128e-12;
/// The most relative permittivity a layer may be given (rf25_green.cpp's
/// valueProblemsOf(), the model's checks): past any dielectric's, and past
/// the hundred million a layer standing for a metal is given - a layer that
/// conducts is given its conductivity.
constexpr double kMostPermittivity = 1e12;
/// \a layer's relative permittivity, any of them - as given, along x, y or
/// z, or beyond its shapes -, past kMostPermittivity or no number at all:
/// no dielectric's. (An axis's nought is one not given.) One test for the
/// model's checks and the solvers' alike, which had each a different few.
/// Which it was in \a which - nought as given, 1 to 3 along x, y and z, 4
/// beyond its shapes -, and its value in \a value: for
/// permittivityOfNoneSaid().
template <class L> bool permittivityOfNone(const L& layer, int* which = nullptr, double* value = nullptr)
{
    const double all[] = {layer.epsr, layer.epsx, layer.epsy, layer.epsz, layer.beyond};
    for (int i = 0; i < 5; ++i)
        if (!(all[i] <= kMostPermittivity)) {
            if (which != nullptr) *which = i;
            if (value != nullptr) *value = all[i];
            return true;
        }
    return false;
}
/// The layer \a name's permittivity past 1e12, as permittivityOfNone()
/// found it, said: the one it was and its value - not eps_r's, of one
/// along z (the review of cd6e59b9's "(1)" of eps_z 2e12).
QString permittivityOfNoneSaid(const QString& name, int which, double value);
constexpr double kLightSpeed = 299792458.0;

/*!
 * The stack as this reads it: dielectric slabs from the bottom up, each
 * with its permittivity, and what closes the stack at either end.
 *
 * A metal layer takes no room of its own here - a conductor is a surface
 * charge at its z - so the slabs are the dielectrics and the substrate,
 * and a metal's z falls inside one of them.
 */
struct Layers {
    struct Slab {
        double z0 = 0, z1 = 0;   ///< m, z0 below z1
        double epsr = 1;
        double tand = 0;         ///< its loss tangent (the retarded Green's functions only)
        double sigma = 0;        ///< S/m, a conductive substrate's (the same)
        QString name;
        /// Djordjevic-Sarkar's, through epsr and tand at \a dispersionAt
        /// (Layer::dispersion): the retarded Green's functions take its
        /// permittivity at their frequency (permittivityAt()); a static one
        /// is of a stack already taken at one (Stack::atFrequency()).
        bool dispersive = false;
        double dispersionAt = 1e9;   ///< Hz
        /// Its relative permeability and magnetic loss tangent (Layer::mur):
        /// the retarded Green's functions take mu0 mur (1 - j mtand); a
        /// static charge sees none of it.
        double mur = 1, mtand = 0;
        /// Uniaxial, its axis along z: its relative permittivity along z, eps_r
        /// the one in the plane (Layer::epsz). Nought: isotropic, eps_r both.
        double epsz = 0;
        /// Its relative permittivity along z at \a frequency: permittivityAt()
        /// times epsz / epsr, its loss and its dispersion the plane's.
        std::complex<double> permittivityZAt(double frequency) const;
        bool uniaxial() const { return epsz > 0 && epsz != epsr; }
        /// Its relative permittivity at \a frequency (Hz), eps' - j eps'' -
        /// its loss tangent in it, its conductivity not.
        std::complex<double> permittivityAt(double frequency) const;
    };
    QList<Slab> slabs;        ///< from the bottom up, touching
    bool groundBelow = false; ///< a ground plane under the lowest slab
    /// A perfect metal lid over the top slab (a cover's "A metal lid"): its
    /// gap of air the top slab, where its height is more than nought.
    bool groundAbove = false;
    /// The lid's side walls (Layer::walls): a perfect box round \a box, m,
    /// from the ground up to the lid.
    bool walls = false;
    QRectF box;
    double epsrBelow = 1;     ///< what is below it when there is no ground
    double epsrAbove = 1;     ///< above the top slab, to infinity (air)
    /// The half-spaces' relative permeability (the retarded Green's functions
    /// alone): air's 1, as a stack has it; a test immerses a stack in one
    /// magnetic medium with them.
    double murBelow = 1, murAbove = 1;
    QStringList problems;

    bool ok() const { return problems.isEmpty() && !slabs.isEmpty(); }
    /// The slab \a z lies in, or -1. A z on a boundary belongs to the slab
    /// below it (a metal sits on the dielectric under it).
    int slabAt(double z) const;
    double height() const { return slabs.isEmpty() ? 0 : slabs.last().z1; }
};

/// An image of a charge, or of a current, in a box's perfect walls: its
/// sign and where it is.
struct BoxImage {
    double sign = 1;
    QRectF rect;   ///< m
    /// Whether it is mirrored across x's walls and y's (else shifted alone):
    /// a point of the source at x is at rect.left() + rect.right() - x' of
    /// it, x' the source rectangle's own, where mirrored.
    bool mirroredX = false, mirroredY = false;
};
/// The images of what is spread over \a rect (m) in the perfect walls of
/// \a box (m), the walls at its edges, whose centres lie within \a reach (m)
/// of \a at - every one but the source itself. Mirrored across a wall at x,
/// an image takes \a signX (a charge's -1, a current along x +1, along y -1),
/// across one at y \a signY, each mirror's sign its own; and the box's
/// period, twice its size, repeats them.
QList<BoxImage> boxImagesOf(const QRectF& box, const QRectF& rect, const QPointF& at, double reach, double signX = -1,
                            double signY = -1);

/// How fast a static potential dies sideways between \a layers' ground and
/// lid: kappa_1 (1/m) of K0(kappa_1 rho), the lowest root of the static
/// transverse resonance - Z'' = -kappa^2 (eps_t/eps_z) Z in each slab, Z and
/// eps_z Z' continuous, Z nought at both plates. pi/H for one fill; less with
/// a dense layer between thin ones at the plates, which spreads it sideways.
/// Nought without both plates.
double staticDecay(const Layers& layers);

/// What of \a stack's values no solver can take, each said - what the
/// model's reader refuses of them: a permittivity under 1, a loss tangent,
/// a conductivity or a magnetic loss tangent below nought, a permeability of
/// nought or less, Djordjevic-Sarkar outside its poles or past its loss
/// tangent, a metal's roughness below nought or Huray nodules of no radius or
/// a surface ratio below nought, a substrate, dielectric or metal thinner
/// than nothing, a layer more than a metre thick. A thickness or a metal's
/// conductivity of nothing is not among them: the sheet and the perfect
/// conductor each solver takes and says. layersOf() starts from it; a solve of a model checks it
/// before its stack is taken at one frequency.
QStringList valueProblemsOf(const Stack& stack);

/// \a stack read as dielectric slabs: its metals and vias left out, its
/// ground noted, its dielectrics and substrate kept in order. A stack with
/// nothing to stand on (no dielectric at all) says so.
Layers layersOf(const Stack& stack);

/*!
 * The static Green's function of \a layers for charges at height \a z.
 *
 * Built once for a height and used for every pair of cells at it: the
 * table over distance is where the work is. \a potential() is the
 * potential at a distance from a unit charge, V/C, with the free-space
 * part in closed form and the stack's part interpolated.
 */
class Green
{
public:
    Green() = default;
    /// For a charge and a point both at \a z (m) in \a layers. Invalid,
    /// with why in problems(), where \a z is in no slab.
    Green(const Layers& layers, double z);
    /// The potential at height \a zField of a unit charge at height
    /// \a zSource - the two in different slabs of the stack, which is
    /// what two metal layers are. Across two heights there is no
    /// free-space term to separate out: the direct path crosses
    /// interfaces to get there, so it is one of the images like the rest,
    /// freeSpace() is nothing and potential() is the images alone.
    Green(const Layers& layers, double zField, double zSource);
    /*!
     * The normal field's Green's function: E_z at height \a zField of a
     * unit charge at \a zSource, V/m per coulomb. Each path's length
     * changes with the point's height at a slope of one, up or down; its
     * image carries that sign in its coefficient (Image::a), so that
     *
     *     E_z(rho) = sum a z / (4 pi eps (rho^2 + z^2)^(3/2))
     *
     * of the same images, signed - exact, where the difference of two
     * potentials built at two heights (each expansion binned and pruned
     * on its own) is good to a part in some thousands of what each is,
     * and a thin film's two faces' bound charge, nearly opposite, is
     * their small difference. \a side: where the point is at the charge's
     * own height, just above it (+1) or just below (-1) - the side of a
     * charged sheet the field is read on.
     */
    Green(const Layers& layers, double zField, double zSource, int side);
    /// Whether this is the normal field's (the constructor above).
    bool isField() const { return a_side != 0; }

    /// Whether it can be read: its heights in the stack and, once its
    /// images are built, that they were - not stopped, nor past the bound
    /// on what the expansion may cost (limitPairs()).
    bool ok() const { return a_problems.isEmpty() && a_unbuilt.isEmpty(); }
    QStringList problems() const { return a_problems + a_unbuilt; }

    /// The solve's stop, which the expansion looks at as it forms its
    /// products: stopped, the Green has no images and says so.
    void stopWith(const std::atomic_bool* stop) { a_stop = stop; }
    /// The most pairs of terms the expansion's products may form - 0, the
    /// build's own kMostPairs; past them it says the stack's images did not
    /// settle, and which of its layers is likeliest why. (Lower, a test
    /// meets the bound.)
    void limitPairs(double most) { a_mostPairs = most; }
    /// What building the images cost: the pairs of terms its products
    /// formed - a count, not a time, so that it reads the same in every
    /// build.
    double pairs() const
    {
        build();
        return a_pairs;
    }
    /// How much of the reflection went to crowded bins' nodes: paths of
    /// lengths a part in sixty-four apart, not told apart (rf25_green.cpp,
    /// kBinBits).
    double gathered() const
    {
        build();
        return a_gathered;
    }

    /// The potential at distance \a rho (m) from a unit charge, V/C: the
    /// free-space 1/(4 pi eps rho) of the slab the charge is in, plus what
    /// the stack's interfaces and its ground reflect back.
    double potential(double rho) const;
    /// The free-space part alone, for a test and for the self term.
    double freeSpace(double rho) const;
    /// What the stack adds to it, from the images: exact, and what the
    /// table is filled from.
    double reflected(double rho) const;
    /// The same read from the table over distance, which is what
    /// potential() uses: a stack of any depth is then one interpolation
    /// per distance asked for, where summing its images would be
    /// thousands of terms. Exact at the samples and within about 1e-8
    /// between them.
    double reflectedByTable(double rho) const;
    /// The same from the spectral integral, which rests on no expansion:
    /// the reference the images are held to. Slower by far.
    double reflectedByIntegral(double rho) const;

    /// Whether the charge and the point are at one height, which is the
    /// case with a free-space term of its own.
    bool sameHeight() const { return a_z == a_zSource; }
    /// The permittivity the charge sits in, F/m.
    double epsilon() const { return kEps0 * a_epsr; }
    /// The spectral Green's function at \a k (1/m) less its free-space
    /// part, times 2 eps k: the reflections alone, dimensionless and
    /// bounded by 1. Public for the tests, which hold it to the closed
    /// forms a single interface and a ground plane have.
    double spectralReflection(double k) const;

    /// One reflection path: a charge of \a a times the unit charge, at
    /// \a z below or above the plane, so its potential is
    /// a/(4 pi eps sqrt(rho^2 + z^2)). \a z of zero is a charge in the
    /// plane itself, which happens where the charge lies on an interface.
    struct Image {
        double a = 0;
        double z = 0;
    };
    /// The images, strongest first; how much of them was left out when
    /// they were truncated (0 when nothing was).
    const QList<Image>& images() const
    {
        build();
        return a_images;
    }
    /// How much of the reflection nothing stands for: the bounces ran out
    /// before the series did, which only a stack that reflects nearly
    /// everything manages.
    double truncated() const
    {
        build();
        return a_truncated;
    }
    /// How much of it was coarsened into one image at the mean distance
    /// of the paths it replaced - its charge is all there, and only where
    /// along the path it sat is approximate.
    double coarsened() const
    {
        build();
        return a_coarsened;
    }
    /// Every term of the potential together, so that a caller need not
    /// know which case it has: the charge itself ({1, 0}) and its images
    /// at one height, and the images alone across two.
    QList<Image> allTerms() const;
    /// The \a most valuable of allTerms(), by what each is worth near the
    /// charge - an image far away is worth little however strong it is.
    /// A deep stack runs to thousands of images, which is cheap to build
    /// once and far too slow to sum for every pair of cells a method of
    /// moments has; these are the ones worth integrating over a cell, and
    /// the rest are smooth over one and come from the table.
    /// And with them, where \a within is above nought, every other image
    /// nearer than it: one a cell's centre would take as a point charge
    /// at all but its own distance, where across the cell it is not.
    QList<Image> strongestTerms(int most, double within = 0) const;
    /// strongestTerms()' terms each given to \a f, in its order, none
    /// copied: what a near pair of cells sums at every entry of a matrix of
    /// thousands of cells, where the two lists made each time were a tenth
    /// of the fill.
    template <typename F> void forStrongestTerms(int most, double within, F&& f) const
    {
        build();
        const bool own = sameHeight() && a_side == 0;
        const qsizetype all = a_images.size() + (own ? 1 : 0);
        const auto at = [&](qsizetype i) { return own ? (i == 0 ? Image{1.0, 0.0} : a_images.at(i - 1)) : a_images.at(i); };
        const qsizetype first = std::min<qsizetype>(all, std::max(0, most));
        for (qsizetype i = 0; i < first; ++i) f(at(i));
        if (all <= most || !(within > 0)) return;
        for (qsizetype i = first; i < all; ++i) {
            const Image t = at(i);
            if (std::abs(t.z) < within) f(t);
        }
    }
    /// What those leave out, as a potential at \a rho: the whole of it
    /// less the terms strongestTerms() returned.
    double beyondStrongest(double rho, int most, double within = 0) const;

    /// The normal field's (isField()): E_z at \a rho, V/m per coulomb, read
    /// from its table; summed over the images exactly; what the \a most
    /// strongest leave out, summed.
    double normalField(double rho) const;
    double normalFieldExact(double rho) const;
    double normalFieldBeyond(double rho, int most) const;

private:
    /// The images and the table, built when something first asks for
    /// them. A Green asked only for its spectral value - which is what
    /// the tests that hold the recursion to the layered problem do - then
    /// pays nothing for an expansion it never reads, and a deep stack's
    /// expansion is not cheap.
    void build() const;

    /// The reflection of everything above slab \a i, seen from inside it
    /// at its top interface; and of everything below, at its bottom. The
    /// recursion of a stratified medium, numerically at \a k.
    double upwardAt(int i, double k) const;
    double downwardAt(int i, double k) const;
    /// The single interface between slab \a i and the one above it.
    double interfaceAt(int i) const;
    double thicknessAt(int i) const;

    Layers a_layers;
    int a_src = -1, a_fld = -1;        ///< the slabs the charge and the point are in
    double a_epsr = 1;                 ///< the charge's own slab's
    double a_z = 0, a_zSource = 0;
    bool a_ground = false;
    mutable bool a_built = false;
    mutable QList<Image> a_images;
    mutable double a_truncated = 0;    ///< what nothing stands for
    mutable double a_coarsened = 0;    ///< what the lump stands for
    double a_zRef = 1;                 ///< the stack's finest length, m
    mutable QList<double> a_table;     ///< rho times the images' sum, at a_rho
    mutable QList<double> a_rho;       ///< log-spaced, m
    mutable double a_pairs = 0;        ///< what the build's products formed
    mutable double a_gathered = 0;     ///< what went to crowded bins' nodes
    mutable QStringList a_unbuilt;     ///< why the images are not there, once built
    const std::atomic_bool* a_stop = nullptr;
    double a_mostPairs = 0;
    int a_side = 0;                    ///< the normal field's: the side of a charge at its own height
    mutable double a_fieldScale = 0;   ///< the normal field's: its nearest image's distance, m
    QStringList a_problems;
};

/// Bessel's J0(x), to about 1e-8 relative: libc++ has no
/// std::cyl_bessel_j, and POSIX's j0() is not everywhere.
double besselJ0(double x);

} // namespace qucs_s::rf25

#endif
