/*
 * rf25_optimize.h - what an RF 2.5D model's Parametric Sweep and
 *                   Optimization read of a solution: its values by name,
 *                   frequency by frequency (S21_dB, Z11_re, GD21, Z0, C11,
 *                   Lloop...), an expression of them and of the parameters
 *                   over a window of frequencies, judged by its worst, its
 *                   last, its least or most, or its value at one frequency
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_RF25_OPTIMIZE_H
#define QUCS_RF25_OPTIMIZE_H

#include "../multiphysics/fem_expr.h"
#include "../multiphysics/fem_model.h"
#include "../multiphysics/fem_optimize.h"
#include "../multiphysics/optimizer_core.h"
#include "rf25_solve.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>

namespace qucs_s::rf25 {

/*!
 * A solution's values by name, at each of its frequencies:
 *
 * - a full wave's, for each pair of ports i, j (from 1): S21_dB, S21_mag,
 *   S21_deg, S21_re, S21_im; Z21_re, Z21_im, Z21_mag (Ohm); GD21, the group
 *   delay -d(phase)/d(omega) (s, where there are two frequencies at least);
 *   VSWR1 for each port; written S2_1 too, as they must be past nine ports;
 * - a quasi-static solve's, at each of the study's frequencies: C11, the
 *   capacitance matrix (F, the nets' order); of a uniform line, Z0 (Ohm),
 *   eps_eff, R, L, G and C per metre (Ohm/m, H/m, S/m, F/m) and alpha_dB
 *   (dB/m) of its first net, Z0_2... of the others; of a loop two ports make,
 *   Lloop (H) and Rloop (its resistance at direct current, Ohm);
 * - f, the frequency (Hz).
 *
 * A name a solution has not is not there: an expression of it is refused
 * with the names it has.
 */
struct SolutionValues {
    QList<double> frequencies;          ///< Hz, in order
    QStringList names;
    QList<fem::Dim> dims;               ///< by name
    QList<QVector<double>> at;          ///< by frequency, by name
    /// A value's unit where its dimension does not say it: alpha_dB's dB/m,
    /// which as a dimension is 1/m.
    QHash<QString, QString> units;
    int index(const QString& name) const { return int(names.indexOf(name)); }
};
/// \a solution's values; \a model gives a quasi-static solve its frequencies
/// (its study's sweep, else its top).
SolutionValues solutionValues(const ModelSolution& solution, const Model& model);

/// What a sweep's quantity or an objective reads: \a expression, of the
/// values and the parameters, over \a from to \a to (Hz; NaN: the sweep's
/// end), judged as \a over says.
struct Reading {
    enum class Over {
        Worst,   ///< an objective's: by its goal, as an optimization's goals judge a sweep (optimization::measure)
        Last,    ///< the last frequency's
        At,      ///< at \a at, read between the two frequencies about it
        Least,   ///< the least
        Most,    ///< the most
        /// Where the least or the most falls, Hz - a notch's frequency, a
        /// peak's - read at the sweep's frequency.
        LeastAt,
        MostAt
    };
    QString expression;
    double from = std::numeric_limits<double>::quiet_NaN();
    double to = std::numeric_limits<double>::quiet_NaN();
    Over over = Over::Worst;
    double at = std::numeric_limits<double>::quiet_NaN();
};
/// "worst", "last", "at", "min", "max", "min_at", "max_at" (empty: \a
/// fallback); false where it is none of them.
bool overOf(const QString& text, Reading::Over fallback, Reading::Over* over);
/// \a reading named by how it reads its expression: "S21_dB min 3-7 GHz",
/// "S21_dB at 5 GHz".
QString readingName(const Reading& reading);
/// \a text as a frequency in \a parameters ("2.4[GHz]", an expression); NaN
/// where it is empty. False and why where it is no frequency.
bool frequencyOf(const QString& text, const fem::ParameterScope& parameters, double* hertz, QString* why);

/// \a expression's value at each of \a values' frequencies within [\a from,
/// \a to], with its unit. False and why: no expression of them, no frequency
/// in the window.
bool seriesOf(const SolutionValues& values, const fem::ParameterScope& parameters, const QString& expression, double from, double to,
              QList<double>* frequencies, QList<double>* series, fem::Dim* dim, QString* why);
/// \a reading of \a values as it judges it; \a goal says what Worst is
/// (a Minimize's worst is its largest, a target's the furthest from it...).
/// False and why where it cannot be.
bool readingValue(const SolutionValues& values, const fem::ParameterScope& parameters, const Reading& reading,
                  const optimization::Goal& goal, double* value, fem::Dim* dim, QString* why);

/// \a model with \a overrides in place of its parameters' expressions (by
/// name; one it has not, added), the rest as it is.
Model withParameters(const Model& model, const QHash<QString, QString>& overrides);
/// \a value of \a dim as a parameter's expression: SI, its unit after it.
QString siText(double value, const fem::Dim& dim);

/// What a run of a model's Parametric Sweep or Optimization is stopped by,
/// from another thread: each solve under way stopped at once with it.
struct RunControl {
    std::atomic_bool stop{false};
    std::atomic_int done{0}, of{0};   ///< points solved, of how many (an optimization's: of its budget, a thousand)
    std::atomic_int solves{0};        ///< an optimization's solves so far
    void requestStop();
    /// (The solves under way, so that a stop reaches them.)
    void begin(SolveJob* job);
    void end(SolveJob* job);

private:
    std::mutex a_mutex;
    QSet<SolveJob*> a_active;
};

/*!
 * A Parametric Sweep (Analyses > Parametric Sweep, rf_sweep) read: one or
 * two parameters, each over its values - a list, or from and to in a number
 * of points, linear or logarithmic -, crossed (each value of the first with
 * each of the second) or paired (the first of each, then the second...);
 * the quantities read at each point, each a Reading; how many points are
 * solved at once.
 */
struct SweepAxis {
    QString parameter;
    QList<double> values;   ///< SI
    fem::Dim dim;
};
struct SweepPlan {
    QString tag, name;
    QList<SweepAxis> axes;
    bool paired = false;
    QList<Reading> quantities;
    int parallel = 1;
    /// The points, each its axes' values in order.
    QList<QList<double>> points() const;
};
std::optional<SweepPlan> sweepPlan(const Model& model, const Node& node, QString* error);
/// The Parametric Sweep of \a tag, or (empty) the model's first; null where
/// there is none.
const Node* sweepNode(const Model& model, const QString& tag = {});

/// One point of a sweep: its parameters' values, what it measured (NaN
/// where a quantity could not be read), why it did not solve; a full wave's
/// S and Z, for its Touchstone.
struct SweepPoint {
    QList<double> values;
    QList<double> measured;
    bool solved = false;
    QString why;
    QList<double> frequencies;
    QStringList portNames;
    QList<double> references;
    QList<QList<QList<Complex>>> s, z;
    /// What a file of its S says of its ports - where each reference plane
    /// is, and a de-embedded feed shorter than its field reaches
    /// (deembeddingNotes()): a parameter that moves the substrate can make
    /// one point's feeds short and not another's.
    QStringList said;
};
/// What a sweep found: what its node keeps ("result") and its page shows.
struct SweepResult {
    QString error;          ///< it could not be run at all: why
    QString setup;          ///< what it was of (analysisSetup): the model changed since?
    QStringList columns;    ///< its parameters', then its quantities'
    QStringList units;      ///< each column's
    int parameters = 0;     ///< how many of the columns are parameters
    QList<SweepPoint> points;
    /// What a reader of its columns should know: the frequency a quantity
    /// with no window was read at.
    QStringList notes;
    int solved = 0, failed = 0;
    bool stopped = false;
    double seconds = 0;
    QJsonObject toJson() const;
    static SweepResult fromJson(const QJsonObject& object);
    /// Point \a index as a full wave, for touchstoneOf(); null where it has none.
    std::shared_ptr<FullWave> waveOf(int index) const;
};
/// What a run's result depends on, as a text: the model but for the
/// parameters \a node varies and its own result. A result of another setup
/// is of the model before a change.
QString analysisSetup(const Model& model, const Node& node);
/*!
 * \a plan run on \a model: each point the model with its parameters, solved
 * as its tab solves it (solveModel(), on \a layout as read, \a called its
 * file, \a folder the model's) by its study, its quantities read. Points
 * solved \a plan.parallel at once. A point that does not solve is kept with
 * why; a quantity no solution can give ends the run, with why. Blocking;
 * \a control stops it, with what it has.
 */
SweepResult runSweep(const Model& model, std::shared_ptr<const qucs_s::layout::Layout> layout, const QString& called, const QString& folder,
                     const SweepPlan& plan, RunControl& control);

/*!
 * An Optimization (Analyses > Optimization, rf_optimization) read: what the
 * multiphysics one reads - its mode, method and settings, the parameters it
 * varies, design centering's spreads, the shared checks of what a method
 * can take - by the same pieces (fem_optimize.h), and its objectives' own
 * columns: Over (worst, the default; last, min, max, at, min_at, max_at), From, To, At - a
 * Reading for each objective, in order.
 */
struct OptimizationPlan {
    fem::OptimizationPlan plan;
    QList<Reading> readings;
};
std::optional<OptimizationPlan> optimizationPlan(const Model& model, const Node& node, QString* error);
/// The Optimization of \a tag, or (empty) the model's first; null where there
/// is none.
const Node* optimizationNode(const Model& model, const QString& tag = {});
/*!
 * \a plan run on \a model: each candidate the model with its parameters,
 * solved as its tab solves it (solveModel()) by its study, each objective
 * read as its Reading says - by its worst as its goal judges a sweep -, the
 * search the multiphysics one's (runOptimizationPlan()). Blocking; \a control
 * stops it, with the best point so far; \a listener told of each solve.
 */
fem::OptimizationResult runOptimization(const Model& model, std::shared_ptr<const qucs_s::layout::Layout> layout, const QString& called,
                                        const QString& folder, const OptimizationPlan& plan, RunControl& control,
                                        const fem::OptimizationListener& listener = {});
/// The optimum of Optimization \a node's result (a Pareto front: its design
/// \a point, from 1) written into \a model's parameters, each in the unit its
/// expression has; what it wrote in \a written. False and why.
bool applyOptimum(Model& model, const Node& node, int point, QStringList* written, QString* why);

} // namespace qucs_s::rf25

#endif
