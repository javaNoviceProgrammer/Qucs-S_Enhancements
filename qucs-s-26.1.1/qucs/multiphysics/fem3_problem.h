/*
 * fem3_problem.h - what the 3D solver's physics have in common (not
 *                  installed: the solver's own): a physics as a problem on a
 *                  3D solution, and a symmetric system solved by multigrid or
 *                  a Cholesky
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM3_PROBLEM_H
#define QUCS_FEM3_PROBLEM_H

#include "fem3_solver.h"
#include "fem_amg.h"
#include "fem_sparse.h"
#include "fem_tensor.h"

#include <QSet>

#include <complex>
#include <functional>
#include <memory>

namespace qucs_s::fem::detail3 {

QString tr(const char* text);

/// How a 3D physics is solved, once.
struct Options3 {
    QString solver = QStringLiteral("auto");   ///< auto, direct or iterative
    double tolerance = 1e-6;                   ///< its nonlinear iterations', and (to 1e-9 at most) the iterative solve's
    int maxIterations = 50;                    ///< its nonlinear iterations
    bool sweep = true;                         ///< the terminals' matrix
    /// A Frequency Domain step's frequency (Hz): a magnetic field solved
    /// harmonically, its eddy currents jωσA in its conductors - 0 at rest.
    double frequency = 0;
    /// An Eigenfrequency step's: the solid's stress as it is solved (at
    /// rest, before) stiffening its modes - K + Kσ, the geometric stiffness.
    bool prestress = false;
    /// A step in time's: what multiplies the capacity's ∂u/∂t of u (1/h,
    /// BDF2's (1 + 2ω)/((1 + ω)h)), and the history it is taken from by dof
    /// - C (mass u - history) + K u = F. 0: at rest.
    double mass = 0;
    const std::vector<double>* history = nullptr;
    /// A Time Dependent step's solve - a physics at rest at each of its
    /// times too (no mass).
    bool inTime = false;
    /// A physics that reads its own field: by Newton's method (auto, newton)
    /// or Picard's iterations (picard).
    QString nonlinear = QStringLiteral("auto");
    std::function<bool()> cancelled;
    /// The pass of physics solved in turn till they agree (a cycle of what
    /// they read: 1, 2...); 0 solved once.
    int pass = 0;
    /// What it is doing now, told to the progress line: the physics and its
    /// phase ("Magnetic Fields: factorizing (pass 1)") - a factorization of
    /// an hour said as more than "Solving, 64 %".
    /// Empty: none told.
    std::function<void(const QString&)> status;
    /// \a what told (status()), with its pass where it has one.
    void tell(const QString& what) const
    {
        if (status) status(pass > 0 ? QStringLiteral("%1 (pass %2)").arg(what).arg(pass) : what);
    }
};

/*!
 * A symmetric positive definite system solved for as many right-hand sides
 * as wanted: by conjugate gradients preconditioned by algebraic multigrid
 * (AmgSolver) - or, asked for, or (auto) on macOS where more right-hand sides
 * than about 6 + n/20,000 share a matrix of no more than 300,000 unknowns, by
 * Accelerate's Cholesky in METIS's order (an iterative solve is quicker for
 * one right-hand side at every size measured). Off macOS, the direct solve
 * asked for is Eigen's. What it did is said in the log.
 */
class System3
{
public:
    /// \a a factorized, or set up for its iterations; \a symmetric false (a
    /// Newton's matrix): by an LU (direct) or BiCGStab with multigrid.
    bool factorize(const Eigen::SparseMatrix<double>& a, const QString& solver, int rhs, double tolerance, const QString& name,
                   QStringList* log, QString* error, bool symmetric = true);
    /// Solves for \a b, from \a x as it is (an iterative solve's guess).
    bool solve(const Eigen::VectorXd& b, Eigen::VectorXd& x, const QString& name, QStringList* log, QString* error);
    bool direct() const { return a_chol != nullptr || a_lu != nullptr; }
    /// Multigrid's near null space (AmgSolver::setNearNullspace), before
    /// factorize().
    void setNearNullspace(int cols, std::vector<double> b, int blockSize = 1)
    {
        a_nullCols = cols;
        a_nullB = std::move(b);
        a_blockSize = blockSize;
    }
    int size() const { return a_n; }
    /// Asked inside an iterative solve's iterations whether to stop
    /// (Options3::cancelled), before factorize(): a solve stopped fails,
    /// "cancelled" its error.
    void setStop(std::function<bool()> stop) { a_stop = std::move(stop); }

private:
    std::function<bool()> a_stop;
    std::unique_ptr<AmgSolver> a_amg;
    std::unique_ptr<SparseCholesky> a_chol;
    std::unique_ptr<SparseLu<double>> a_lu;
    bool a_symmetric = true;
    int a_n = 0;
    int a_nullCols = 0;
    std::vector<double> a_nullB;
    int a_blockSize = 1;
    double a_tolerance = 1e-9;
};

class Problem3
{
public:
    Problem3(Solution3& solution, int field);
    virtual ~Problem3() = default;
    /// Reads the model; false and why (every problem found) in \a error.
    virtual bool setup(QString* error) = 0;
    /// Its field's initial values.
    virtual void initialize() {}
    /// Assembles and solves (one that reads its own field: Picard's
    /// iterations); false and why.
    virtual bool solve(const Options3& options, QString* error) = 0;
    /// Its globals from the field as solved.
    virtual void setGlobals() = 0;
    /// Lets go of what it keeps between solves for a matrix unchanged (a
    /// magnetic field's factors): at a step's end, and after an
    /// Eigenfrequency step's solve at rest - two large factorizations not
    /// held at once.
    virtual void releaseFactors() {}
    /// A Frequency Domain step's fast sweep: its field at every one of \a
    /// frequencies (more than 0) from a few solved exactly, the rest on the
    /// space their solutions span (a reduced basis, each checked by its
    /// residual against \a tolerance and the space grown where it is
    /// largest); \a each told k (false: stop) once its field and results
    /// are frequency k's. False and why (empty: it has none - each
    /// frequency solved instead).
    virtual bool sweepFrequencies(const Options3& options, const std::vector<double>& frequencies, double tolerance,
                                  const std::function<bool(int)>& each, QString* error)
    {
        (void)options;
        (void)frequencies;
        (void)tolerance;
        (void)each;
        error->clear();
        return false;
    }
    /// Whether its field changes in time (heat: ρ Cp ∂T/∂t), or is at rest
    /// at each step (electrostatics, currents).
    virtual bool hasMass() const { return false; }
    /// What a step in time is measured on besides the field (as solved
    /// last), each with its rounding: a semiconductor's contacts' currents,
    /// as the plane's Problem::stepMonitors().
    struct StepMonitor {
        double value = 0, rounding = 0;
    };
    virtual std::vector<StepMonitor> stepMonitors() const { return {}; }
    /// Whether a step in time starts from its solution at rest at its first
    /// time (a semiconductor's), not from its field as it is.
    virtual bool solvedAtRestFirst() const { return false; }
    /// Before a Time Dependent step's first step: its field's values put in
    /// the layout its steps keep (a magnetic field's: its conductors'
    /// potential's time integral after A), so that each step's values and
    /// the history are alike.
    virtual void beginStepping() {}
    /// Its \a count eigenfrequencies nearest \a shift (Hz) and their modes
    /// (its field's values, each scaled to a largest value of 1), lowest
    /// first - a solid's, K x = ω² M x; false and why (one that has none). A
    /// mode of ω² below 0 (prestressed past a buckling) its frequency
    /// -√(-ω²)/2π, less than 0.
    virtual bool eigenmodes(const Options3& options, int count, double shift, std::vector<double>* frequencies,
                            std::vector<std::vector<double>>* modes, QString* error)
    {
        (void)options;
        (void)count;
        (void)shift;
        (void)frequencies;
        (void)modes;
        *error = QStringLiteral("no eigenfrequencies");
        return false;
    }
    /// The physics it solves with its own as one system in a Frequency
    /// Domain step (a solid, the fluid of an Acoustic-Structure Boundary on
    /// it): their tags, as the plane's Problem::solvesWith(). Given them
    /// (coupleWith, one by one; null: none again) before a frequency above
    /// 0, it solves them too, and the step does not.
    virtual QStringList solvesWith() const { return {}; }
    virtual void coupleWith(Problem3* other) { (void)other; }
    /// Its equations as they stand at angular frequency \a w (given), for
    /// another that solves them with its own, [A, C; Cᵀ, B] [u; p] = [F; b]
    /// - one complex symmetric system: by degree of freedom its equation
    /// (below 0: none; -3 a fixed value, \a fixed's), B's entries (one at
    /// least for each pair of its equations an element joins) and b, what
    /// is on the right less the fixed values' columns - and C (\a coupling:
    /// the other's degree of freedom, component * n + node, its own, the
    /// value). False and why: it cannot be.
    struct Block {
        double w = 0;
        const Space3* space = nullptr;
        int neq = 0;
        std::vector<int> eq;
        std::vector<std::complex<double>> fixed;
        struct Entry {
            int row, col;
            std::complex<double> value;
        };
        std::vector<Entry> entries;
        std::vector<std::complex<double>> rhs;
        struct Coupling {
            int other, own;
            double value;
        };
        std::vector<Coupling> coupling;
    };
    virtual bool block(Block* out, QString* error)
    {
        (void)out;
        *error = tr("%1 cannot be solved with another physics").arg(field().tag);
        return false;
    }
    /// Its field as that other solved it, complex (\a value by degree of
    /// freedom: nought off its domains), at angular frequency \a w.
    virtual void takeSolved(const std::vector<std::complex<double>>& value, double w)
    {
        (void)value;
        (void)w;
    }
    /// Whether what it reads reads field \a f.
    bool reads(int f) const { return a_reads.contains(f); }
    int index() const { return a_fi; }
    Field3& field() { return a_s.fields()[std::size_t(a_fi)]; }
    const Node* node() const { return a_node; }

protected:
    void problem(const QString& what)
    {
        if (!a_problems.contains(what)) a_problems << what;
    }
    /// \a text of property \a key of \a feature compiled in the point
    /// scope, the fields it reads noted; one read where \a spatial is not,
    /// an error; its unit against the property's (a warning, once).
    Expression compile(const QString& text, const Node& feature, const QString& key, bool spatial = true);
    /// The material of each domain: the last that has it (null: none).
    std::vector<const Node*> materials();

    Solution3& a_s;
    int a_fi;
    const Node* a_node = nullptr;
    QSet<int> a_reads;
    QStringList a_problems;
};

/// The problem of field \a field of \a solution (heat, electrostatics,
/// currents).
std::unique_ptr<Problem3> makeScalarProblem3(Solution3& solution, int field);
/// A solid mechanics' (fem3_solid.cpp).
std::unique_ptr<Problem3> makeSolidProblem3(Solution3& solution, int field);
/// A pressure acoustics' (fem3_acoustics.cpp).
std::unique_ptr<Problem3> makeAcousticProblem3(Solution3& solution, int field);
/// A geometrical optics' (fem3_rays.cpp): its rays traced, no system.
std::unique_ptr<Problem3> makeRayProblem3(Solution3& solution, int field);
/// A laminar flow's (fem3_flow.cpp).
std::unique_ptr<Problem3> makeFlowProblem3(Solution3& solution, int field);

/// A semiconductor's (fem3_semiconductor.cpp).
std::unique_ptr<Problem3> makeSemiconductorProblem3(Solution3& solution, int field);

/// A semiconductor's small-signal admittance at \a frequency (Hz) about its
/// solution: Y[k][l] its contact k's current per volt at contact l.
bool semiconductorSmallSignal3(Problem3& problem, double frequency, std::vector<std::vector<std::complex<double>>>* Y, QStringList* names,
                               QString* error);

/// A magnetic field's (fem3_magnetic.cpp).
std::unique_ptr<Problem3> makeMagneticProblem3(Solution3& solution, int field);

/// A magnetic field at a point: A (Wb/m), B = ∇ × A (T), H (A/m), its
/// energy density (J/m³: ½ H·(B - Br), or ∫ H dB on a B-H curve) and its
/// relative permeability (a tensor's diagonal's mean; a curve's B/(µ0 H)).
/// Solved in the frequency domain (\a harmonic): A, B and H their real parts
/// and \a Ai, \a Bi, \a Hi their imaginary ones; the energy its time
/// average, ¼ Re(B·H*). J the current density - its sources' (a coil's of
/// turns, an External Current Density) and, in the frequency domain, what is
/// conducted, σ E with E = -jωA - ∇V in a conductor (\a E, \a Ei; nought
/// elsewhere); \a q the resistive losses' density, ½ Re(E*·σE), and \a qm
/// the magnetic ones', ½ ω µ0 µr'' |H|² (½ Re(jω B·H*)), each a time
/// average.
struct MagneticState {
    double A[3] = {0, 0, 0}, B[3] = {0, 0, 0}, H[3] = {0, 0, 0};
    double energy = 0;
    double mur = 1;
    bool harmonic = false;
    double Ai[3] = {0, 0, 0}, Bi[3] = {0, 0, 0}, Hi[3] = {0, 0, 0};
    double J[3] = {0, 0, 0}, Ji[3] = {0, 0, 0};
    double E[3] = {0, 0, 0}, Ei[3] = {0, 0, 0};
    double q = 0, qm = 0;
    double sigma = 0;   ///< the conductivity (a tensor's diagonal's mean)
    double V = 0, Vi = 0;   ///< the electric potential in a conductor (the frequency domain's; and currents asked)
};
/// Field \a f's (a magnetic field's) at \a ev's point; false where it is
/// not solved. J, E and the resistive losses only where \a currents (the
/// sources' J reads what they read: a currents physics', whose σ may read
/// this field's B).
bool magneticStateAt(PointEvaluator3& ev, int f, MagneticState& out, bool currents = false);

/// The outward normal of mesh face \a face at its point \a fp, from the
/// prism beside it: a floor's ±z, a wall's from its triangle's edge (exact
/// on an order 2 arc).
Vec3 outwardNormal3(const Space3& space, const Mesh3::Face& face, const Space3::FacePoint& fp);

/// A piezoelectric solid's stress constants e (3 x 6, Voigt's) in a 3D
/// model's axes: its feature's own, or its material's - e, or d C - turned
/// by its orientation. None, and why.
std::optional<VoigtText> piezoMatrix3(const Scope& params, const Node& feature, const Node* material, QString* why);

/// A solid's state at a point: its strain (Voigt's order xx, yy, zz, yz, xz,
/// xy, engineering shears), its stress σ = C (ε - ε0) - eᵀE (Pa) and its
/// strain energy density ½ (ε - ε0)·C (ε - ε0).
struct SolidState {
    double strain[6] = {0, 0, 0, 0, 0, 0};
    double stress[6] = {0, 0, 0, 0, 0, 0};
    double energy = 0;
    double epeq = 0;   ///< a plastic solid's equivalent plastic strain (at its prism's nearest quadrature point)
};
/// Field \a f's (a solid's) at \a ev's point; false where it is not solved.
/// \a imaginary: a frequency domain's imaginary parts' (at the solution's
/// phase) - C ε alone, its sources' stresses being in phase; false where it
/// holds none.
bool solidStateAt(PointEvaluator3& ev, int f, SolidState& out, bool imaginary = false);

} // namespace qucs_s::fem::detail3

#endif // QUCS_FEM3_PROBLEM_H
