/***************************************************************************
                           simulationrun.h
                           ---------------
    begin                : Sun Nov 9 2014 (as ngspicesimdialog.h)
    copyright            : (C) 2014 by Vadim Kuznetsov
    email                : ra3xdh@gmail.com
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#ifndef SIMULATIONRUN_H
#define SIMULATIONRUN_H

#include <QObject>
#include <QPointer>
#include <QProcess>

#include "ngspice.h"
#include "xyce.h"
#include "optimizer.h"

class Schematic;
class QPlainTextEdit;
class QListWidget;
class QProgressBar;

/*!
 * \brief One simulation of one schematic with the external SPICE kernel
 *        from the settings (ngspice, Xyce or SPICE OPUS): the netlist, the
 *        simulator process, its output and the conversion of the result to
 *        a Qucs dataset.
 *
 * This used to be the modal "Simulate with external simulator" dialog
 * (ExternSimDialog). The window is gone: the run writes into the widgets
 * of the SimulationConsole dock it is attached to and reports through
 * signals, so the application stays usable while the simulator works. In
 * netlist mode (no widgets attached) it only produces the netlist.
 */
class SimulationRun : public QObject
{
    Q_OBJECT

private:
    QPointer<Schematic> a_schematic;   // may be closed while the simulator runs

    QPlainTextEdit *a_console;
    QListWidget *a_statusLog;
    QProgressBar *a_progress;

    Ngspice *a_ngspice;
    Xyce *a_xyce;

    bool a_wasSimulated;
    bool a_hasError;
    bool a_netlist2Console;
    bool a_running;
    bool a_stopped = false;           // stop() ended it
    bool a_killed = false;            // kill(): no best point after an optimization
    bool a_optimizationStopped = false;   // stop() stopped the optimizer
    int a_warningCount = 0;           // the simulator's lines that warn
    int a_exitCode = -1;              // the simulator's, when it finished
    bool a_optimizationAllowed = false;
    bool a_afterOptimization = false;   // the simulation of the best point
    Optimizer *a_optimizer = nullptr;
    // Verilog-A: OpenVAF compiling a module the netlist uses, before the
    // simulation; what is still to compile.
    QProcess *a_compiler = nullptr;
    QList<qucs_s::osdi::Build> a_builds;
    bool a_compiled = false;         // what start() needed is compiled: simulate
    bool a_compileStopped = false;
    bool a_keepConsole = false;      // the console shows the compilation
    bool a_quiet = false;            // no message box: a tool waits for the run (setQuiet())
    QString a_datasetError;          // why the dataset could not be written
    bool a_noResults = false;        // ... because the simulator wrote no results

public:
    explicit SimulationRun(Schematic* sch, bool netlist2Console, QObject* parent = nullptr);
    ~SimulationRun();

    /// The widgets that show the simulator's output (the console dock's).
    void attach(QPlainTextEdit* console, QListWidget* statusLog, QProgressBar* progress);

    bool wasSimulated() const { return a_wasSimulated; }
    /// The schematic this run simulates, nullptr once it has been closed.
    Schematic* schematic() const { return a_schematic; }
    bool hasError() const { return a_hasError; }
    /// From start() until the simulator has finished (or failed to start).
    bool isRunning() const { return a_running; }
    /// Whether stop() ended the run.
    bool wasStopped() const { return a_stopped; }
    /// How many lines of the simulator's output warn (countWarnings()).
    int warningCount() const { return a_warningCount; }
    /// The simulator's exit code when it finished (-1: it crashed, did not
    /// start, or has not finished).
    int exitCode() const { return a_exitCode; }
    /// Why the simulator's output could not be written as the dataset;
    /// empty when it was (or there was nothing to write).
    QString datasetError() const { return a_datasetError; }
    /// Whether that is because the simulator wrote no results (its own
    /// failure, as an exit code may tell first).
    bool wroteNoResults() const { return a_noResults; }
    /// What goes wrong is not shown in a message box but kept (for Claude's
    /// tools, whose answer tells it, and which no box may wait on).
    void setQuiet(bool quiet) { a_quiet = quiet; }

private:
    void saveLog();
    void addLogEntry(const QString&text, const QIcon &icon);
    void setSimulator();
    void startOptimization(Component* optimization);
    /// NgOpt: what ngspice's optimize said in \a out, in the status log,
    /// and the values it found as the knobs' initial values.
    void reportNgOptimizations(const QString& out);
    /// NgMonteCarlo, NgCorners: their yields or corners, and what ngspice
    /// noted, in the status log.
    void reportNgStatistics(const QString& out);
    /// NgSweep: what ngspice's sweep swept, and its warnings, in the
    /// status log.
    void reportNgSweeps(const QString& out);
    void writeBackOptimum();
    /// Starts compiling the Verilog-A modules the netlist uses whose
    /// library is missing or older than its source; false when there is
    /// nothing to compile (or no OpenVAF to compile it with).
    bool startBuilds();
    void compileNext();
    void compileFailed(const QString& why);

signals:
    /// The simulator process is running.
    void started();
    /// The run is over: the result (if any) has been converted to the
    /// dataset. Handled by QucsApp::slotAfterSpiceSimulation().
    void simulated(SimulationRun *);
    void warnings();
    void success();

public:
    /// Whether the simulator's output reports an error (a warning) - the
    /// patterns of the simulator in the settings.
    static bool logContainsError(const QString &out);
    static bool logContainsWarning(const QString &out);
    /// The lines of \a out that warn, by the same patterns.
    static int countWarnings(const QString &out);
    /// Points a kernel at the ngspice of the settings, with its parameters.
    static void configureNgspice(Ngspice* kernel);

    /// An active optimization component (.Opt) in the schematic makes
    /// start() optimize with ngspice (Optimizer) before it simulates the
    /// best point found; allowed unless this is a DC bias run or a tuner
    /// step. Off by default.
    void setOptimizationAllowed(bool allowed) { a_optimizationAllowed = allowed; }
    /// The optimization of this run, while it runs and after.
    Optimizer* optimizer() const { return a_optimizer; }

    /// Writes the netlist of the schematic to \a filename (a SPICE
    /// simulator's: ngspice, SPICE OPUS or Xyce) without asking anything;
    /// false when the simulator is not one of those or the file was not
    /// written.
    bool writeNetlist(const QString& filename);
    /// What the simulator's netlister said while writing it (why it could
    /// not: a part with no model, a subcircuit it could not read).
    QString netlistOutput() const;

public slots:
    void saveNetlist();
    void start();
    void stop();
    /// As stop(), and an optimization's best point not simulated after: the
    /// run ends with what it had.
    void kill();

private slots:
    void slotProcessOutput();
    void slotNgspiceStarted();
    void slotNgspiceStartError(QProcess::ProcessError err);
    void slotOptimized(bool ok);
    void slotCompilerOutput();
    void slotCompiled(int exitCode, QProcess::ExitStatus status);
    void slotCompilerError(QProcess::ProcessError error);
};

#endif // SIMULATIONRUN_H
