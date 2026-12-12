/*
 * fem3_var.h - light through a layered 3D device in 2.5D: the variational
 *              effective-index method (Hammer and Ivanova, Opt. Quantum
 *              Electron. 41, 267 (2009)) - each column of the plan's stack
 *              weighed by the reference column's slab mode X(z) into the
 *              permittivity (and, slab-TM, the permeability) of a 2D problem
 *              in the plan, solved at each wavelength by the plane's
 *              frequency-domain wave solver: its ports, PMLs and walls the
 *              3D model's, its S-parameters the full wave's names
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM3_VAR_H
#define QUCS_FEM3_VAR_H

#include "fem3_eme.h"
#include "fem3_estimate.h"
#include "fem3_geometry.h"
#include "fem_model.h"

#include <QPointF>
#include <QString>
#include <QStringList>

#include <array>
#include <complex>
#include <functional>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace qucs_s::fem {

struct Mesh;
struct Mesh3;
class Space3;

/// A column of a layered geometry, slab by slab (rising, as Topology3's
/// levels): each slab's relative permittivity, or none - outside every
/// solid, the field nought there (metal, as the 3D solve's outside).
struct SlabColumn {
    std::vector<std::complex<double>> eps;
    std::vector<char> solid;
};

/*!
 * A column's fundamental slab mode, X(z) e^-jβs: the slab-TE one, E along
 * the layers - -X'' - k0² ε X = -β² X -, or the slab-TM one, X its H
 * along the layers - -(X'/ε)' - k0² X = -β² X/ε -, by Lagrange elements of
 * \a order along z, metal at the column's ends and in its slabs of no solid.
 * X normalized ∫ X² dz = 1 (no conjugate), its largest real part positive.
 * Its integrals by slab, I0 = ∫ X² dz and I1 = ∫ X'² dz, are what the
 * reduction weighs the other columns by.
 */
struct SlabMode {
    std::complex<double> beta2;     ///< β² (1/m²)
    double k0 = 0;
    int order = 2;
    std::vector<double> z;          ///< its nodes (m), rising
    std::vector<std::complex<double>> X;
    std::vector<std::complex<double>> I0, I1;   ///< by slab
    /// Whether it is guided: β² above k0² ε of the column's first and last
    /// solid slabs (it dies out toward its ends).
    bool guided = false;
    /// |X| at the column's ends (where the metal is), of its largest.
    double edge = 0;
    int iterations = 0;
    std::complex<double> neff() const { return std::sqrt(beta2) / k0; }
    /// X at \a z (m), by its elements; 0 outside.
    std::complex<double> at(double z) const;
    /// X' at \a z (m): its element's (at a node, the one below's); 0 outside.
    std::complex<double> derivative(double z) const;
};

/// \a column's fundamental mode between \a levels (m, rising) at \a k0
/// (1/m): elements no longer than \a h (m), two a slab at least. Empty and
/// why in \a error (no solid, or no mode found).
SlabMode solveSlabMode(const std::vector<double>& levels, const SlabColumn& column, double k0, bool tm, int order, double h, QString* error);

/// A port of a 2.5D solve: the plan boundaries of its 3D faces.
struct Wave25Port {
    QString name;
    std::vector<int> faces;         ///< its 3D faces
    std::vector<int> boundaries;    ///< their plan boundaries
    int betweenPmls = 0;            ///< its faces between two PMLs, left out
    bool excite = true;
};

/// What a physics of type "waves25" asks for.
struct Wave25Settings {
    bool tm = false;                ///< slab-TM (the plan's Ez), else slab-TE (Hz)
    bool plain = false;             ///< each column's own slab index, not the variational one
    /// The variational method's column that guides no slab mode, of its own
    /// or as the reduction weighs it (its slabs of no solid taken as the
    /// reference column's) - a wire's oxide, not a core with nothing over
    /// it: its own ε weighed by the reference mode, not its
    /// variational N² - which, the reference's mode silicon's, comes near
    /// or below nought, the plan's cladding then resonating and its PMLs
    /// giving out power.
    bool bulkCladding = true;
    /// A plan whose N² comes near nought solved all the same (else refused).
    bool force = false;
    int order = 2;                  ///< the plan's elements'
    double resolution = 10;         ///< the plan's elements per wavelength in each domain (λ0/N)
    double zStep = 0;               ///< the slab's elements (m); 0: λ0/(40 n) in its largest index
    bool autoReference = true;
    QPointF reference;              ///< the reference column's plan point (the geometry's unit)
    std::vector<Wave25Port> ports;
    std::vector<int> pmlDomains;    ///< 3D domains
    double pmlReflection = 1e-6;
    std::vector<int> pecBoundaries, pmcBoundaries;   ///< plan boundaries
    /// The wavelength (m) the plan is meshed for (0: each solve's own): a
    /// sweep's every wavelength of one mesh, the shortest's.
    double meshWavelength = 0;
    /// Wavelengths solved side by side (0: as the machine's cores allow).
    int threads = 0;
    std::function<bool()> cancelled;
    std::function<void(double, const QString&)> progress;
};

/// The settings \a physics (of type "waves25") of 3D \a model asks for.
/// False and why in \a error.
bool readWave25Settings(const Model& model, const Node& physics, const Topology3& topology, const ParameterScope& parameters,
                        Wave25Settings* out, QString* error);

/*!
 * A 3D layered model reduced to its plan at one wavelength: each plan
 * domain's ε (and µ) of the 2D problem, and the reference slab mode it came
 * from. Slab-TE: ε = N² = n_r² + ∫(ε - ε_r) X² dz / ∫ X² dz, µ 1. Slab-TM:
 * ε = ∫ X² / ∫ X²/ε, µ = 1 - ∫ X'²/ε / (k0² ∫ X²) - in the reference column
 * ε µ = n_r², as N² is slab-TE's. (The plain method: each column's own
 * slab index squared, µ 1.) A column that guides no slab mode of its own,
 * nor with its slabs of no solid taken as the reference's, its cladding bulk (Wave25Settings::bulkCladding): slab-TE ε = ∫ ε X² dz
 * / ∫ X² dz, slab-TM µ 1 - the variational form without its X'² term. A
 * lossy stack's reference mode its column's without the losses (X real):
 * each column's N² takes its own losses, to first order - Im N² = ∫ Im ε
 * X² dz slab-TE -, none a gain. A plan N² near nought - under 1 % of n_r²
 * - refused unless Wave25Settings::force.
 */
struct PlanReduction {
    std::vector<std::complex<double>> epsilon;   ///< by plan domain
    std::vector<std::complex<double>> mu;        ///< by plan domain
    std::vector<int> columnClass;                ///< by plan domain: its stack's class
    int classes = 0;
    int referenceClass = -1;
    int referenceDomain = -1;                    ///< a plan domain of it
    std::complex<double> nRef;                   ///< the reference column's slab index
    SlabMode reference;
    /// By class: its index in the plan (√(ε µ)), its own slab index (0: no
    /// guided mode), the plan's area it covers (the geometry's unit²).
    std::vector<std::complex<double>> classIndex, classOwn;
    std::vector<double> classArea;
    QStringList log, warnings;
};

/// \a topology of 3D \a model reduced as \a settings say, at \a frequency
/// (Hz). False and why in \a error.
bool reducePlan(const Model& model, const ParameterScope& parameters, const Topology3& topology, const Wave25Settings& settings,
                double frequency, PlanReduction* out, QString* error);

/// A 2.5D solve over wavelengths: each one's S-matrix between the ports'
/// first modes (as an eigenmode expansion's, the full wave's names), and,
/// given \a nodes (order 1, of the 3D mesh), the first fed port's field
/// there, of 1 W fed - slab-TE E = X(z) E(x, y); slab-TM E of H = X(z) H(x,
/// y), its part across the layers X ε2 Ez/ε (jumping as the device's ε).
struct Wave25Run {
    std::vector<EmeResult> results;
    std::vector<std::vector<std::array<std::complex<double>, 3>>> fields;
    std::vector<PlanReduction> reductions;
    qint64 unknowns = 0;
    /// Where the first wavelength's reference slab mode is largest (m): the
    /// height its plan's field is seen at.
    double planeHeight = std::numeric_limits<double>::quiet_NaN();
    QStringList log, warnings;
    QString error;
    bool ok() const { return error.isEmpty(); }
};

/// Each of \a results whose ports carry out more than is fed - some fed
/// port's column of S above 1 + \a tolerance in power, no field of a
/// lossless plan (the plan's cladding near ε = 0) -: its index in \a
/// results and the most, of 1 fed.
std::vector<std::pair<int, double>> powerGainedAt(const std::vector<EmeResult>& results, double tolerance = 1e-3);
/// powerGainedAt() said: at how many wavelengths, the most, and each; or
/// nothing.
QString powerGained(const std::vector<EmeResult>& results, double tolerance = 1e-3);

/// \a settings' device of 3D \a model at each of \a frequencies (Hz): the
/// plan meshed once, at the shortest wavelength (or settings'), each
/// wavelength reduced and solved.
Wave25Run solveWave25(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, const Wave25Settings& settings,
                      const std::vector<double>& frequencies, const Space3* nodes = nullptr);

/// A 2.5D solve's unknowns, memory and time a wavelength, before it is
/// solved: its plan's domains meshed at \a lambda (m) - each at the
/// resolution in its column's largest index, an upper bound of its N -,
/// its memory that of \a atOnce wavelengths solved side by side.
Estimate3 estimateWave25(const Model& model, const ParameterScope& parameters, const Topology3& topology, const Node& physics, double lambda,
                         int atOnce = 1);
/*!
 * Adds to 3D \a model, beside its full-wave physics \a fullWave (an
 * Electromagnetic Waves, Frequency or Time Domain, by its tag), a 2.5D one
 * of the same selection: each Optical Port its port (its faces, name and
 * whether fed), each Perfectly Matched Layer its PML (its domains and
 * reflection). Each study whose Wavelength Domain step names the full
 * wave's physics copied, the copy naming the 2.5D one instead - one model
 * holding both, a study choosing. Its tag, what it added in \a said; empty
 * and why in \a error.
 */
QString addWave25Twin(Model& model, const QString& fullWave, QStringList* said, QString* error);

/// The shortest wavelength (m) the Wavelength Domain steps of \a model's
/// studies ask for (\a study's alone where given, found by its tag in a
/// copy of its model too): a length a wavelength, else - a plain number
/// too - a frequency in Hz, as the step reads them; 0 none. \a atOnce the
/// most wavelengths a step solves side by side.
double shortestWavelength(const Model& model, const Scope& scope, const Node* study = nullptr, int* atOnce = nullptr);

} // namespace qucs_s::fem

#endif // QUCS_FEM3_VAR_H
