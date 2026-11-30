/*
 * fem3_rf.h - a 3D model's RF structure by the finite element method in
 *             full: E on edge elements of its prism mesh, the curl-curl
 *             equation at each frequency of a Frequency Domain step, its
 *             metal perfect or lossy, lumped ports and elements, waveguide
 *             ports that absorb their cut's modes, absorbing boundaries and
 *             PMLs - the S-parameters between its ports
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM3_RF_H
#define QUCS_FEM3_RF_H

#include "fem3_estimate.h"
#include "fem3_wave.h"

#include <Eigen/Core>

#include <complex>
#include <functional>
#include <memory>
#include <vector>

namespace qucs_s::fem {

/// A lumped port or element: faces across which E is taken as uniform along
/// its direction - a gap between two conductors, its voltage V = (L/A) ∫ E·ê
/// dS (L its length along ê, A its area), its current spread evenly across
/// its width. A port is the S-parameters' port (its reference impedance z0,
/// a source fed in turn), an element a fixed impedance: a series or parallel
/// R, L and C.
struct Rf3Lumped {
    QString name;
    bool port = true;
    std::vector<int> faces;
    int axis = -1;   ///< its direction's axis (0 x, 1 y, 2 z); -1: z (its faces walls)
    int sign = 1;    ///< along the axis (+1) or against it (-1)
    double z0 = 50;
    bool excite = true;
    bool parallel = false;
    double R = 0, L = 0, C = 0;   ///< an element's (0: none - in series a short, in parallel open)
    /// An element's admittance at angular frequency \a omega (S): 1/(R + jωL
    /// + 1/(jωC)) in series, 1/R + 1/(jωL) + jωC in parallel.
    std::complex<double> admittance(double omega) const;
};

/// A waveguide port: faces in one vertical plane on the geometry's outside -
/// the end of a guide, a coax's or a microstrip's cross-section whose modes
/// (the 2D mode solver's, its metal domains holes in the cut) it absorbs, the
/// modes it takes the S-parameters' ports (each normalized to 1 W).
struct Rf3WavePort {
    QString name;
    std::vector<int> faces;
    QStringList modes{QStringLiteral("1")};
    int absorbed = 5;
    bool excite = true;
};

/// A good conductor's surface on boundaries: Zs = √(jωµ0µr/(σ + jωε0)),
/// its skin's - on the outside one side, inside both (a thin sheet).
struct Rf3Impedance {
    QString name;
    std::vector<int> faces;
    double sigma = 5.8e7, mur = 1;
};

/// What an RF solve solves.
struct Rf3Settings {
    int order = 2;   ///< (a model's physics 1 unless it says 2)
    std::vector<Rf3Lumped> lumped;          ///< ports and elements
    std::vector<Rf3WavePort> wavePorts;
    std::vector<int> metalDomains;          ///< perfect conductors: E nought inside
    std::vector<int> pecFaces, pmcFaces, scatteringFaces;
    std::vector<Rf3Impedance> impedances;
    std::vector<int> pmlDomains;
    double pmlReflection = 1e-6;
    /// Elements per wavelength of a waveguide port's cut (and four across
    /// each of its rectangles at least).
    double portResolution = 20;
    /// And so many across each of its rectangles at least: a coax's inner
    /// conductor's corners want them (its TEM mode's |S11| 0.0105 at four,
    /// 0.0018 at eight, 0.0014 at sixteen).
    int portAcross = 12;
    /// The frequency (Hz) the waveguide ports' cuts are meshed for (0: each
    /// solve's own): a sweep's every frequency on one mesh, its highest.
    double portMeshFrequency = 0;
    /// A sweep's (sweepRf3): a few frequencies solved exactly, the rest on
    /// the space their solutions span, each one's residual under \a
    /// sweepTolerance of its right-hand side.
    bool fastSweep = true;
    double sweepTolerance = 1e-4;
    double memoryLimit = 0;   ///< bytes; 0: none
    /// The fed ports whose field is kept: the first so many (-1: every one).
    int fieldsKept = 1;
    std::function<bool()> cancelled;
    std::function<void(double, const QString&)> progress;
};

/// One frequency's RF solve: the S-matrix between its ports (lumped ports
/// first, in order, then the waveguide ports' modes taken), each fed one's
/// field, what each fed port's power leaves by, the log.
struct Rf3Result {
    double frequency = 0;
    struct Port {
        QString name;
        bool lumped = true;
        QString mode;                  ///< a waveguide port's mode taken
        double z0 = 50;                ///< a lumped port's reference impedance (a waveguide port's modes: of 1 W)
        std::complex<double> neff;     ///< a waveguide port's mode's
        bool excite = true;
    };
    std::vector<Port> ports;
    Eigen::MatrixXcd S;   ///< [out][in]; a column not fed nought
    /// By port fed: the power leaving by every port (the waveguide ports'
    /// every mode carrying power, taken or not) of 1 W fed - 1 - it is lost:
    /// radiated, absorbed in lossy materials, metal or elements.
    std::vector<double> balance;
    std::shared_ptr<const EdgeSpace3> space;
    std::vector<Eigen::VectorXcd> fields;   ///< by fed port, their order (E of 1 W fed, rms)
    std::vector<int> fed;
    int unknowns = 0;
    bool reduced = false;   ///< a sweep's on its reduced basis, not solved exactly
    double residual = 0;    ///< its residual's, of its right-hand side
    QStringList log, warnings;
    QString error;
    bool ok() const { return error.isEmpty(); }
};

/// The settings an Electromagnetic Waves, RF physics (rf3) of 3D \a model
/// asks for. False and why where it cannot be solved.
bool readRf3Settings(const Model& model, const Node& physics, const Topology3& topology, const ParameterScope& parameters, Rf3Settings* out,
                     QString* error);

/// \a mesh's structure of 3D \a model at \a frequency (Hz).
Rf3Result solveRf3(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology, std::shared_ptr<const Mesh3> mesh,
                   const Rf3Settings& settings, double frequency);

/// The same at each of \a frequencies (Hz): settings.fastSweep and more than
/// three, a few solved exactly - the band's ends and middle, then where the
/// residual is largest - with their solutions' moments, the rest on the
/// space all those span (a reduced basis), until every one's residual is
/// under settings.sweepTolerance; else each solved exactly. \a each, given:
/// each result handed to it once (in no set order: by its index), its
/// fields let go after. On a failure \a error.
std::vector<Rf3Result> sweepRf3(const Model& model, std::shared_ptr<ParameterScope> parameters, const Topology3& topology,
                                std::shared_ptr<const Mesh3> mesh, const Rf3Settings& settings, const std::vector<double>& frequencies,
                                QStringList* log, QString* error, const std::function<void(int, Rf3Result&)>& each = {});

/// What an RF solve of \a order on \a mesh will hold and take: a full-wave
/// solve's (estimateWave3()).
Estimate3 estimateRf3(std::shared_ptr<const Mesh3> mesh, int order);

} // namespace qucs_s::fem

#endif
