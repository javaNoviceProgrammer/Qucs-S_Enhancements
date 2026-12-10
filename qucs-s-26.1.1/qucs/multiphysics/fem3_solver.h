/*
 * fem3_solver.h - the multiphysics solver in 3D: a 3D model's heat,
 *                 electrostatics and electric currents on a swept mesh's
 *                 prisms, its study at rest and in time, and the fields and
 *                 globals as solved (at each output time)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM3_SOLVER_H
#define QUCS_FEM3_SOLVER_H

#include "fem3_eme.h"
#include "fem3_wave.h"
#include "fem3_estimate.h"
#include "fem3_fe.h"
#include "fem_expr.h"
#include "fem_model.h"
#include "fem_solver.h"

#include <limits>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace qucs_s::fem {

/// One physics solved in 3D: its field on its space, and what was found.
struct Field3;
/// Whether field \a f's values hold its imaginary parts after its real ones
/// (a solid's harmonic response).
bool harmonicLayout(const Field3& f);

struct Field3 {
    QString tag;           ///< es, ec, ht, solid
    QString type;          ///< electrostatics, currents, heat, solid
    QString variable;      ///< its dependent variable's name: V, T (a vector's first component's: u)
    /// A vector field's components' names (u, v, w: a displacement); empty:
    /// a scalar.
    QStringList components;
    int count() const { return components.isEmpty() ? 1 : int(components.size()); }
    Dim dim;
    std::shared_ptr<const Space3> space;
    /// A magnetic field's edge elements: its values A's on them first, then
    /// the gauge's multiplier's on \a space.
    std::shared_ptr<const EdgeSpace3> edges;
    /// By degree of freedom, SI; a vector field's components one after the
    /// other (component c of dof i at c * space->size() + i).
    std::vector<double> values;
    std::vector<char> domains;    ///< by domain: solved there
    struct Terminal {
        QString name;
        bool floating = false;    ///< of a charge (current) given, its potential found
        double potential = 0;     ///< V
        double charge = 0;        ///< C (es) or A (ec): into the domain from it
    };
    std::vector<Terminal> terminals;
    /// Each terminal at 1 V in turn, the others at 0: the capacitance (es, F)
    /// or conductance (ec, S) matrix - [i][j] terminal i's charge of j's
    /// volt. Empty: no sweep.
    std::vector<std::vector<double>> matrix;
    double initial = 0;           ///< its value before it is solved
    bool solved = false;
    /// Its values an eigenmode's - a shape scaled to 1, not a state: a
    /// solid's stress of its shape alone, its phase a swing. Set by an
    /// Eigenfrequency step as it keeps each mode, cleared as a step begins;
    /// each snapshot its own.
    bool mode = false;
    /// Its state at its elements' quadrature points (a plastic solid's
    /// plastic strain, Voigt's with engineering shears, and its equivalent:
    /// 7 a point), \a internalStride a prism's; empty: none.
    std::vector<double> internal;
    int internalStride = 0;
    /// A laminar flow's thin walls: by prism and corner, its side's
    /// pressure - an extra value after its 4n (-1: its node's own). Null:
    /// none.
    std::shared_ptr<const std::vector<int>> sides;
    /// What else it keeps of a solve, by its type: a geometrical optics'
    /// traced rays (rayPaths3()).
    std::vector<double> extra;
};

class PointEvaluator3;
class Locator;

/*!
 * A 3D model's fields as solved - each physics' on its space - and its
 * globals (ht.Tmax, es.C11, ec.R...). Expressions read x, y, z (m), t, dom
 * and the fields' variables (es.V, es.Ex, es.normE, ec.Jz, ec.Qrh, ht.T,
 * ht.qz...) in its point scope; its scope has the globals too.
 */
class Solution3
{
public:
    Solution3(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Mesh3> mesh);

    const Model& model() const { return a_model; }
    const Mesh3& mesh() const { return *a_mesh; }
    std::shared_ptr<const Mesh3> meshPtr() const { return a_mesh; }
    const Topology3& topology() const { return *a_mesh->topology; }
    const ParameterScope& parameters() const { return *a_params; }
    std::shared_ptr<ParameterScope> parametersPtr() const { return a_params; }
    std::vector<Field3>& fields() { return a_fields; }
    const std::vector<Field3>& fields() const { return a_fields; }
    int fieldIndex(const QString& tag) const;
    /// The time the fields are at (s): 0 at rest.
    double time() const { return a_time; }
    void setTime(double t) { a_time = t; }

    // Snapshots: a study in time's fields and globals at its output times
    // (none at rest), one of which is selected.
    int snapshotCount() const { return int(a_snapshots.size()); }
    double snapshotTime(int i) const { return a_snapshots[std::size_t(i)].time; }
    /// The snapshot the fields and globals are of (-1: none kept).
    int selected() const { return a_selected; }
    /// The fields and globals of snapshot \a i (out of range: the last).
    void select(int i);
    /// The fields and globals as they are now, kept as a snapshot at time()
    /// (\a frequencyDomain: a Frequency Domain step's, at frequency()).
    /// (\a mode: an Eigenfrequency step's mode, its number lowest 1; 0 none.
    /// \a atRest: a step at rest's after a step not in time - not an output
    /// time.)
    void addSnapshot(bool frequencyDomain = false, int mode = 0, bool atRest = false);
    /// The last snapshot made again of the fields as they are now (a step at
    /// rest after one in time).
    void replaceLastSnapshot();
    /// The snapshot nearest time \a t (s), or -1 when there is none - among
    /// those neither a mode nor a Frequency Domain step's where there are
    /// any (theirs kept at the time of the step before).
    int snapshotAt(double t) const;
    /// \a text, an expression of the globals and parameters, at each
    /// snapshot (none: empty, and why); its dimension in \a dim. The
    /// selected snapshot's as they were after.
    std::vector<double> globalSeries(const QString& text, Dim* dim, QString* why) const;
    /// Its snapshots are of output times (a Time Dependent step's).
    bool timeDependent = false;
    /// Its snapshots are of wavelengths (a Wavelength Domain step's), each of
    /// its frequency (Hz).
    bool spectral = false;
    /// Its spectral snapshots of frequencies, not wavelengths (an RF solve's,
    /// by a Frequency Domain step): shown in Hz.
    bool inHertz = false;
    /// Its snapshots are modes (an Eigenfrequency step's), each of its
    /// eigenfrequency (Hz).
    bool eigen = false;
    /// Its snapshots are frequencies (a Frequency Domain step's small
    /// signal about the solution at rest), each of its frequency (Hz).
    bool smallSignal = false;
    double snapshotFrequency(int i) const { return a_snapshots[std::size_t(i)].frequency; }
    /// Snapshot \a i a Frequency Domain step's (not an Eigenfrequency
    /// step's mode, nor a Wavelength Domain step's).
    bool snapshotFrequencyDomain(int i) const { return a_snapshots[std::size_t(i)].frequencyDomain; }
    /// Whether snapshot \a i is an Eigenfrequency step's mode, and its
    /// number among that step's, lowest 1 (0: not a mode) - kept with the
    /// snapshot as the step keeps it, whatever later steps solve.
    bool snapshotMode(int i) const { return snapshotModeNumber(i) > 0; }
    int snapshotModeNumber(int i) const { return i >= 0 && i < int(a_snapshots.size()) ? a_snapshots[std::size_t(i)].mode : 0; }
    /// Whether snapshot \a i is a step at rest's kept of its own (after a
    /// mode or a Frequency Domain step's - not an output time).
    bool snapshotAtRest(int i) const { return i >= 0 && i < int(a_snapshots.size()) && a_snapshots[std::size_t(i)].atRest; }
    /// Its output times: the snapshots neither a mode, a Frequency Domain
    /// step's nor a step at rest's of its own.
    std::vector<int> outputTimes() const
    {
        std::vector<int> out;
        for (int i = 0; i < int(a_snapshots.size()); ++i)
            if (const Snapshot& s = a_snapshots[std::size_t(i)]; s.mode == 0 && !s.frequencyDomain && !s.atRest) out.push_back(i);
        return out;
    }
    /// The snapshot a study shows at its end: its last, or where that is a
    /// mode, the lowest of its step's (-1: none).
    int endSnapshot() const
    {
        const int last = int(a_snapshots.size()) - 1;
        const int k = snapshotModeNumber(last);
        return k > 1 ? last - (k - 1) : last;
    }
    /// Field \a field's terminals in snapshot \a i (null: none kept).
    const std::vector<Field3::Terminal>* snapshotTerminals(int i, int field) const
    {
        if (i < 0 || i >= int(a_snapshots.size()) || field < 0 || field >= int(a_snapshots[std::size_t(i)].terminals.size())) return nullptr;
        return &a_snapshots[std::size_t(i)].terminals[std::size_t(field)];
    }
    /// The frequency the globals are of (Hz; 0: none).
    double frequency() const { return a_frequency; }
    void setFrequency(double f) { a_frequency = f; }
    /// The phase φ (rad) a frequency domain's solid is read at: each of its
    /// parts Re(û e^{jφ}) - its displacement, strain, stress, a Deformation
    /// -, its _im parts Im(û e^{jφ}); an Eigenfrequency step's mode its
    /// fields times cos φ (its shape through its cycle). 0: as solved.
    double phase() const { return a_phase; }
    void setPhase(double radians) { a_phase = radians; }
    /// An eigenmode expansion's results, by physics: its device as read, and
    /// its S-parameters and ports' modes at each wavelength solved (the
    /// snapshots' order). A full-wave solve's (Electromagnetic Waves,
    /// Frequency Domain) the same: its ports' names and whether each is fed
    /// in the device, its S-parameters and ports' modes in the results.
    struct Optics {
        QString physics;
        EmeDevice device;
        std::vector<EmeResult> results;
        bool fullWave = false;
        /// An RF solve's (Electromagnetic Waves, RF): its ports lumped (their
        /// reference impedance) or waveguide ports, over frequencies.
        bool rf = false;
        /// A 2.5D solve's: where its reference slab mode is largest (the
        /// geometry's unit) - the height its plan's field is seen at; NaN
        /// for the others.
        double planeHeight = std::numeric_limits<double>::quiet_NaN();
    };
    std::vector<Optics> optics;

    /// The scope of point expressions: x, y, z, t, dom, the fields'
    /// variables.
    const Scope& pointScope() const { return *a_pointScope; }
    /// That and the globals: a plot's or a derived value's.
    const Scope& scope() const { return *a_globalScope; }
    QList<Variable> variables() const;
    QList<Variable> globals() const;
    void setGlobal(const QString& name, double value, const Dim& dim, const QString& description = {});
    /// The globals whose names begin with one of \a prefixes, or are one of
    /// \a names, made NaN - kept, said, but none of what is solved now (a
    /// step in time's start: what a step before it set and it does not).
    void blankGlobals(const QStringList& prefixes, const QStringList& names = {});
    std::optional<double> global(const QString& name) const;
    /// A global as it is shown, in its unit.
    QString globalText(const QString& name, int digits = 4) const;

    /// Each physics' coefficient - by domain its tensor (row by row, xx, xy,
    /// xz, yx...; invalid: not solved there) and whether it is isotropic -,
    /// and its sources by domain, each scaled (a total power spread).
    struct Coefficients {
        std::vector<std::array<Expression, 9>> c;
        std::vector<char> isotropic;
        std::vector<std::vector<Expression>> sources;
        std::vector<double> sourceScale;
        /// By domain: what multiplies ∂u/∂t (heat: ρ Cp; invalid: not given).
        std::vector<Expression> capacity;
        /// A physics' own coefficients by name, each by domain (a solid's
        /// C11..C66 in the model's axes, alpha1..alpha6, dT, rho).
        std::map<QString, std::vector<Expression>> named;
        /// By domain: a magnetic field's B-H curve (null: linear).
        std::vector<std::shared_ptr<const BHCurve>> curves;
        /// A physics' values by mesh prism, by name (a semiconductor's
        /// mobilities as solved: mun, mup).
        std::map<QString, std::vector<double>> elements;
    };
    std::vector<Coefficients>& coefficients() { return a_coefficients; }
    const std::vector<Coefficients>& coefficients() const { return a_coefficients; }

    /// How each variable is found at a point (PointEvaluator3), by slot.
    struct VariableDef {
        enum Kind { X, Y, Z, Time, DomainNumber, Value, Gradient, GradNorm, Coefficient, Derived };
        Variable info;
        Kind kind = X;
        int field = -1;
        int component = 0;     ///< a gradient's axis; a coefficient's tensor entry (-1: its diagonal's mean)
        int part = 0;          ///< a vector field's component (u 0, v 1, w 2)
        double sign = 1;       ///< a gradient's (E is -∇V)
        std::function<double(PointEvaluator3&)> derived;
    };
    const std::vector<VariableDef>& definitions() const { return a_defs; }
    /// The variables of \a model's fields as solved here (and x, y, z, t,
    /// dom): made once its fields are, before its problems compile what they
    /// read.
    void defineVariables();
    /// Whether \a e may change as the fields do (it reads one, or t).
    bool varies(const Expression& e) const;
    /// Whether \a e reads field \a f.
    bool reads(const Expression& e, int f) const;

    QStringList log;
    /// What its physics warn of as they solve (a Contact that pairs nothing),
    /// the study's warnings at its end.
    QStringList warnings;
    QString studyTag;
    double seconds = 0;
    /// Of a sweep: the parameters' values this solution is of ("w = 2 mm"),
    /// and each in SI by name.
    QString label;
    QHash<QString, double> sweptValues;

private:
    int define(const QString& name, const Dim& dim, const QString& description, VariableDef::Kind kind, int field, int component = 0,
               double sign = 1, std::function<double(PointEvaluator3&)> derived = {});
    /// A vector field's component's value (\a axis -1) or gradient.
    int definePart(const QString& name, const Dim& dim, const QString& description, int field, int part, int axis = -1);
    void defineSolid(int f);
    void defineAcoustics(int f);
    void defineMagnetic(int f);
    void defineSemiconductor(int f);

    Model a_model;   // (a copy: the window's changes after)
    std::shared_ptr<ParameterScope> a_params;
    std::shared_ptr<const Mesh3> a_mesh;
    std::vector<Field3> a_fields;
    std::vector<Coefficients> a_coefficients;
    double a_time = 0;
    double a_frequency = 0;
    double a_phase = 0;
    std::unique_ptr<Scope> a_pointScope, a_globalScope;
    std::vector<VariableDef> a_defs;
    struct Global {
        double value = 0;
        Dim dim;
        QString description;
    };
    std::map<QString, Global> a_globals;
    QStringList a_globalOrder;
    struct Snapshot {
        double time = 0;
        double frequency = 0;
        bool frequencyDomain = false;                             // a Frequency Domain step's
        int mode = 0;                                             // an Eigenfrequency step's mode's number (0: none)
        bool atRest = false;                                      // a step at rest's of its own, not an output time
        std::vector<std::vector<double>> values;                  // by field
        std::vector<std::vector<Field3::Terminal>> terminals;     // by field
        std::vector<std::vector<std::vector<double>>> matrices;   // by field
        std::vector<std::vector<double>> internals;               // by field
        std::vector<std::vector<double>> extras;                  // by field
        std::vector<char> modes;                                  // by field: Field3::mode
        std::map<QString, Global> globals;
    };
    Snapshot snapshotNow() const;
    std::vector<Snapshot> a_snapshots;
    /// The globals' names any snapshot has: one a snapshot lacks is NaN
    /// there (not the one selected before's).
    std::set<QString> a_snapshotNames;
    int a_selected = -1;
};

/*!
 * A solution read at one point: its variables by slot, as Expression::eval
 * wants them, each found when first asked - a field's value or gradient by
 * its prism's shape functions there, a coefficient by its domain's
 * expression. NaN where it is not there (a field not solved in that
 * domain).
 */
class PointEvaluator3
{
public:
    explicit PointEvaluator3(const Solution3& solution);
    ~PointEvaluator3();

    /// At reference point (ξ, η, ζ) of prism \a e.
    void at(int e, double xi, double eta, double zeta);
    /// The same, its point \a x (m) as the caller's space maps it.
    void at(int e, double xi, double eta, double zeta, const Vec3& x);
    /// At point \a x of the model (m); false where no prism holds it.
    bool at(const Vec3& x);
    const Solution3& solution() const { return a_s; }
    int prism() const { return a_prism; }
    int domain() const { return a_domain; }
    double xi() const { return a_xi; }
    double eta() const { return a_eta; }
    double zeta() const { return a_zeta; }
    Vec3 point() const { return a_x; }
    double value(int slot);
    /// \a e's value here (NaN where it reads what is not here).
    double eval(const Expression& e);
    /// Field \a f's value here and its gradient (m^-1 times its unit); false
    /// where it is not solved here.
    bool field(int f, double& u, double g[3]) { return field(f, 0, u, g); }
    /// The same of a vector field's component \a part.
    bool field(int f, int part, double& u, double g[3]);
    /// Field \a f's value here taken as \a du more (0: as it is), every value
    /// read of it found again: a coefficient's derivative in its field, as
    /// Newton's method takes it.
    void perturb(int f, double du);

private:
    const Solution3& a_s;
    int a_perturbed = -1;
    double a_perturbation = 0;
    int a_prism = -1, a_domain = -1;
    double a_xi = 0, a_eta = 0, a_zeta = 0;
    Vec3 a_x;
    std::vector<double> a_values;
    std::vector<char> a_known;   // 0 not yet, 1 known, 2 being found (a loop: NaN)
    std::vector<double> a_scratch;
    std::vector<std::unique_ptr<Locator>> a_locators;   // by band
};

/// What a 3D solve is asked beyond its model: its linear solver for this
/// solve alone, and the memory its estimate is held to.
struct SolveAsked3 {
    QString solver;       ///< auto, direct or iterative (empty: each step's own)
    double limit = 0;     ///< bytes: a study estimated past it is not solved (0: no limit)
    bool force = false;   ///< solved past the limit all the same, said
};

/// A 3D study solved: its solution, or why not; what it was estimated to
/// hold and take, each physics', before it began.
struct StudyResult3 {
    std::shared_ptr<Solution3> solution;
    QString error;
    QStringList warnings;
    QStringList log;
    std::vector<Estimate3> estimates;
};

/// The order physics \a subset (field indices) are solved in, by what each
/// reads (\a reads(i, j): physics i reads field j): groups, each after
/// every group it reads; a group of more than one a cycle of what they read,
/// solved in turn till they agree, any other solved once. Where nothing
/// orders them, the subset's own order (a group by its first member).
std::vector<std::vector<int>> solveOrder3(const std::vector<int>& subset, const std::function<bool(int, int)>& reads);

/// Solves study \a studyTag (the first when empty) of 3D \a model on \a mesh:
/// its Stationary steps, each its physics (all when none chosen) in the
/// order of what they read - once each, those of a cycle in turn till they
/// agree (solveOrder3()) -, and its Time Dependent ones - heat by BDF (its ρ Cp ∂T/∂t),
/// the other physics at rest at each step, kept at the output times; a step
/// of another kind is refused, said. Each physics' estimate (its own
/// domains' unknowns) is said in its log first, and that of each system of
/// physics solved together; past \a asked's limit it is not solved unless
/// forced, and what would bring it under is said.
StudyResult3 solveStudy3(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Mesh3> mesh,
                         const QString& studyTag = {}, const Progress& progress = {}, const SolveAsked3& asked = {});

/*!
 * A 3D study run whole: once, or once for each point of its Parametric
 * Sweep - each with its own parameters, and its own geometry and mesh where
 * a parameter swept shapes them -, one point after another. The solutions in
 * the sweep's order; a point without one after the first stops the sweep
 * there, its points before kept, where and why said.
 */
struct StudyRun3 {
    std::vector<std::shared_ptr<Solution3>> solutions;
    QStringList swept;                     ///< the parameters swept, in order
    std::shared_ptr<const Mesh3> mesh;     ///< the mesh of the model's own parameters, when made or given
    QString error;
    QStringList warnings;
    QStringList log;
    QString stopped;
    std::vector<Estimate3> estimates;      ///< its first point's (or its own)
    bool ok() const { return error.isEmpty() && !solutions.empty(); }
};
/// Runs study \a studyTag (the first when empty): \a topology and \a mesh
/// are of the model's own parameters (null: made); each point solved as \a
/// asked.
StudyRun3 runStudy3(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Topology3> topology,
                    std::shared_ptr<const Mesh3> mesh, const QString& studyTag = {}, const Progress& progress = {},
                    const SolveAsked3& asked = {});

/// The variables a 3D model's physics give its expressions (x, y, z, t, dom,
/// es.V, ht.T...): for a menu, a completer and Claude.
QList<Variable> modelVariables3(const Model& model);

/// The parts a 3D assembly's elements are made in, each on a thread of its
/// own and joined in the elements' order (0, as it is unless set: one for
/// each 2,000 elements, 64 at most; 1: one, the calling thread's) - for a
/// test of the matrix's being the same, bit for bit, whatever the parts.
void setAssemblyParts(int parts);
int assemblyParts();

/// The physics a 3D model solves (heat, electrostatics, currents, solid
/// mechanics, magnetic fields, semiconductors): those of its enabled
/// physics that are not, by type.
QStringList unsolvedPhysics3(const Model& model);

} // namespace qucs_s::fem

#endif // QUCS_FEM3_SOLVER_H
