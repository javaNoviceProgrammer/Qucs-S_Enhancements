/*
 * fem3_estimate.h - what a 3D solve will hold and take, said before it
 *                   starts: each physics' unknowns and its matrix's
 *                   nonzeros (counted), and the memory and time of an
 *                   iterative and of a direct solve, fitted to the solves
 *                   measured in phase C; the limit a solve is refused past
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM3_ESTIMATE_H
#define QUCS_FEM3_ESTIMATE_H

#include "fem3_fe.h"
#include "fem_model.h"

#include <memory>
#include <vector>

namespace qucs_s::fem {

/*!
 * One physics' solve: its unknowns, its matrix's nonzeros (the pairs of
 * degrees of freedom that share a prism, counted), and its peak memory and
 * seconds by conjugate gradients with algebraic multigrid and by a Cholesky
 * in METIS's order.
 *
 * A solve's peak is the larger of its assembly - the elements' triplets, 16
 * bytes each of elements x per element², and the matrix made of them twice -
 * and its matrix with the solver's own: multigrid's hierarchy and the rest,
 * 85 bytes a nonzero; the Cholesky's factor, 74.3 bytes x n^1.248 x (its
 * nonzeros a row)^0.480. Its seconds are the assembly's and the solver's:
 * multigrid's 0.15 us a nonzero, the Cholesky's 0.25 s + 2.14e-9 s x
 * n^1.387 x (nonzeros a row)^1.292. Fitted on an M2 Ultra to the solves of
 * boxes of order 1 and 2 from 15,000 to 310,000 unknowns in the app's own
 * solver, and to order-1 Laplacians of up to 1,020,100 unknowns: multigrid's
 * memory within 7 % of each, its time 25 % past 40,000 unknowns; the
 * Cholesky's memory within 17 %, its time within a factor of two.
 */
struct Estimate3 {
    QString physics;   ///< its tag
    QString name;      ///< its node's name
    int order = 1;
    qint64 unknowns = 0;
    qint64 nonzeros = 0;
    qint64 elements = 0;
    int perElement = 6;
    double iterativeBytes = 0, iterativeSeconds = 0;
    double directBytes = 0, directSeconds = 0;
    /// How it is solved: "iterative", "direct", or "auto" - the solver's own
    /// choice, which may factorize a matrix of many right-hand sides (no
    /// more than 300,000 unknowns, on macOS).
    QString method = QStringLiteral("iterative");
    /// Its method direct because the direct solver was asked - not because
    /// it solves no other way (an LU's physics, a complex LDLᵀ, a full wave).
    bool directAsked = false;
    /// It solves by a direct solve whatever is asked: a laminar flow's and
    /// a semiconductor's LU, a solid's or sound's complex LDLᵀ, a full wave,
    /// a magnetic field at rest. (A magnetic field at a frequency iterates
    /// when asked.)
    bool directAlone = false;
    /// A 2.5D solve's plan: its unknowns set by its elements per wavelength,
    /// not by the 3D mesh; \a atOnce wavelengths solved side by side, each
    /// its own factorization (its bytes all of theirs).
    bool plan = false;
    int atOnce = 1;
    /// A time-domain solve's step (s) and its steps - the pulse's and all
    /// (0: not one).
    double dt = 0;
    qint64 pulseSteps = 0, steps = 0;
    /// Its peak (bytes): the method's, auto's the larger of the two.
    double bytes() const;
    double seconds() const;
};

/// What a physics' own system holds: the degrees of freedom of its domains'
/// prisms (as its equations number them - held ones counted too), the
/// pairs of them that share one of those prisms, and the prisms.
struct Pattern3 {
    qint64 dofs = 0;
    qint64 nonzeros = 0;
    qint64 elements = 0;
};

/// \a space's on the prisms of \a domains (a flag a topology domain; empty:
/// every prism) - counted on \a threads (0: one below 20,000 rows, else the
/// machine's, at most 16).
Pattern3 patternOn(const Space3& space, const std::vector<char>& domains = {}, int threads = 0);
/// The nonzeros of \a space's matrix over every prism (patternOn()'s).
qint64 patternNonzeros(const Space3& space, int threads = 0);
/// The domains \a physics is on, by its selection on \a mesh's topology (a
/// flag a domain), as its problem's setup resolves them.
std::vector<char> domainsOf(const Model& model, const Mesh3& mesh, const Node& physics);

/// One physics on \a space, its matrix of \a nonzeros, solved by \a solver
/// (auto, direct, iterative; empty: auto; lu, a direct LU of an indefinite
/// system - a laminar flow's); a vector field of \a components
/// (a solid's 3) as many unknowns at each degree of freedom, their square as
/// many nonzeros - its costs a matrix of components x components blocks on
/// the scalar pattern's (its factor's bytes the blocks', its work the scalar
/// fits' at its own unknowns with the pattern's nonzeros a row), its
/// multigrid's iterations and coarse levels a vector's.
Estimate3 estimateOn(const Space3& space, qint64 nonzeros, const QString& solver, int components = 1);
/// The same on a physics' own system, \a own (patternOn() of its domains).
Estimate3 estimateOn(const Space3& space, const Pattern3& own, const QString& solver, int components = 1);
/// A physics' own estimate on \a space over its own system \a own (patternOn()
/// of its domains): of type \a type, solved by \a solver - a laminar flow
/// and a semiconductor by LU alone (luAlone()), with componentsOf() its
/// unknowns a node -, a solid at a study's \a frequencies above nought and
/// sound always by a complex LDLᵀ (solidHarmonic()). estimate3() and the
/// solver's own estimates both make it so.
Estimate3 physicsEstimate3(const Space3& space, const Pattern3& own, const QString& type, const QString& solver, int frequencies);
/// Whether physics type \a type solves by LU alone, whatever the solver
/// asked (a laminar flow, a semiconductor): its estimate's solver "lu".
bool luAlone(const QString& type);
/// The unknowns at each degree of freedom of physics type \a type (a
/// solid's displacement 3, a semiconductor's potential and carriers 3, a
/// laminar flow's velocity and pressure 4, else 1).
int componentsOf(const QString& type);

/// Whether \a study (any, where null) solves light physics \a physics (an
/// Electromagnetic Waves, Frequency, Time Domain or 2.5D): a Wavelength
/// Domain step of it naming it, or naming none.
bool studySolvesLight(const Node* study, const Node& physics);

/// Each enabled physics of \a model on \a mesh, each on its order's space
/// (made once an order) over its own domains, solved by \a solver; then
/// each system of several physics (coupledEstimates3()).
std::vector<Estimate3> estimate3(const Model& model, std::shared_ptr<const Mesh3> mesh, const QString& solver = {},
                                 const Node* study = nullptr);
/// A solid solved with the fluids of its Acoustic-Structure Boundaries as
/// one system, at each of a Frequency Domain step's \a frequencies above
/// nought (none: nothing added): one more estimate after \a estimates'
/// own (found by their physics' tags), "solid + fluid" - its unknowns and
/// prisms theirs together, its nonzeros theirs and the coupling's (each
/// component of the solid's degrees of freedom on a boundary between them
/// with each of the fluid's on it, twice) - by a complex LDLᵀ at each
/// frequency (solidHarmonic()). \a spaces: each order's space (by its
/// index; those of the physics coupled made).
void coupledEstimates3(std::vector<Estimate3>& estimates, const Model& model, const Mesh3& mesh, const std::shared_ptr<const Space3>* spaces,
                       int frequencies);

/// A study's peak: its largest system's (each solves alone and lets go of
/// it; physics solved together, their system's).
double peakBytes(const std::vector<Estimate3>& estimates);

/// "ht (order 1): 28,830 unknowns, 410,248 nonzeros - by multigrid some 52 MB
/// and 0.1 s, by a direct solve some 160 MB and 0.2 s" - and, solved
/// directly, " (direct asked)" where the direct solver was asked, " (by a
/// direct solve alone)" where it solves no other way (directAlone), else
/// nothing.
QString estimateText(const Estimate3& e);
/// A size: "350 MB", "1.2 GB" (2^20 and 2^30 bytes).
QString bytesText(double bytes);

/// Why a study of \a estimates is not solved past \a limit (bytes), and what
/// would bring it under: the iterative solver (where it would solve some
/// physics iteratively - not those solved by a direct solve alone), a
/// coarser mesh, fewer divisions in z (empty: it fits, or no limit).
QString pastTheLimit(const std::vector<Estimate3>& estimates, double limit);

/// The solvers' own terms, as fitted (bytes and seconds of a matrix of \a
/// unknowns rows and \a nonzeros).
double iterativeSolverBytes(double nonzeros);
double iterativeSolverSeconds(double nonzeros);
double directSolverBytes(double unknowns, double nonzeros);
double directSolverSeconds(double unknowns, double nonzeros);
/// The assembly's seconds: \a entries element-matrix entries (elements x
/// per element²).
double assemblySeconds(double entries);
/// The 3D magnetostatics' saddle point's real LDLT (Accelerate's, METIS's
/// ordering, threshold pivoting): its analysis and numeric factorization
/// (seconds) and its factors and workspace (bytes), of \a unknowns, \a
/// perRow nonzeros a row of the whole matrix and a mesh of \a layers - a
/// swept mesh's fill grows with its layers, the plan's triangles repeated in
/// each (fitted on 18 November to six solves: a coax of 10 layers at orders
/// 1 and 2, 0.2 to 1.4 million unknowns, and a loop in air of 17 layers, 1.7
/// million; each within 3 %).
double magneticFactorSeconds(double unknowns, double perRow, double layers);
double magneticFactorBytes(double unknowns, double perRow, double layers);
/// The frequency domain's: its complex symmetric LDLT's numeric
/// factorization over the real one's (\a seconds), and its factors' bytes
/// over the real one's, of the same mesh - its conductors' potential's
/// unknowns in it (Accelerate's, measured on 18 November on a coax of
/// 300,000 and 670,000 unknowns at rest).
void magneticComplexFactor(double* seconds, double* bytes);
/// The frequencies above 0 of a study's enabled Frequency Domain steps
/// (their magnetic fields solved harmonically at each), in \a scope.
int harmonicFrequencies(const Node& study, const Scope& scope);
/// A magnetic field's (\a physics) solves in the study's Frequency Domain
/// steps: at each frequency the field's and, swept, one a coil fed a
/// current; a fast sweep (more than three frequencies, none of 0, no B-H
/// curve) some three of its frequencies solved exactly, each column three
/// times (its moments in ω).
int magneticSolves(const Node& study, const Node* physics, const Scope& scope);
/// A solid's estimate \a e made for its harmonic response at \a frequencies
/// (more than 0: none changed otherwise) - a complex LDLᵀ at each, 1.75
/// times the real solve's bytes and 2.2 (n / 150,000)^0.33 times its work
/// (n its unknowns; at least once, at most four times); no iterative solve
/// of it.
void solidHarmonic(Estimate3& e, int frequencies);

/// This machine's memory (bytes; 0 not known).
double physicalMemory();

} // namespace qucs_s::fem

#endif // QUCS_FEM3_ESTIMATE_H
