/*
 * fem3_estimate.cpp - what a 3D solve will hold and take, said before it
 *                     starts
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_estimate.h"
#include "fem3_mesh.h"
#include "fem3_rf.h"
#include "fem3_var.h"
#include "fem3_wave.h"
#include "fem_solver.h"
#include "fem_sparse.h"

#include <QCoreApplication>
#include <QLocale>

#include <algorithm>
#include <cmath>
#include <map>
#include <thread>

#if defined(Q_OS_MACOS)
#include <sys/sysctl.h>
#elif defined(Q_OS_LINUX)
#include <unistd.h>
#elif defined(Q_OS_WIN)
#include <windows.h>
#endif

namespace qucs_s::fem {

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::fem::Estimate3", text);
}

// (Eigen's compressed matrix: a double and an index a nonzero, an index a
// column; an element-matrix entry's triplet, two indices and a double.)
constexpr double kMatrixPerNonzero = 12, kMatrixPerColumn = 4, kTriplet = 16;
// The vectors a solve holds beside its matrix: the right-hand side, the
// solution and conjugate gradients' four.
constexpr double kVectors = 6 * 8;
// The largest a matrix factorizes at on its own (System3::factorize).
constexpr qint64 kAutoDirectAtMost = 300000;

/// A prism of \a domains' (empty: every one).
bool inDomains(const Mesh3& mesh, const std::vector<char>& domains, int e)
{
    if (domains.empty()) return true;
    const int d = mesh.domain[std::size_t(e)];
    return d >= 0 && d < int(domains.size()) && domains[std::size_t(d)];
}

} // namespace

double iterativeSolverBytes(double nonzeros)
{
    // Multigrid's hierarchy and ILU(0) smoothers over the matrix, and what
    // else a solve holds: 85 bytes a nonzero (80 to 88 in the app's solves of
    // orders 1 and 2; phase C's benchmark of the solver alone 74).
    return 85.0 * nonzeros;
}

double iterativeSolverSeconds(double nonzeros)
{
    // Its set-up and some 11 to 15 iterations: 0.15 us a nonzero (within 25
    // %); harder matrices - thin layers, order 2's - take more iterations.
    return 1.508e-7 * nonzeros;
}

double directSolverBytes(double unknowns, double nonzeros)
{
    // The METIS-ordered factor: its fill grows with the rows and, more
    // slowly, with a row's nonzeros - order 2's denser rows fill more for
    // the same unknowns (within 17 % of each measured).
    if (!(unknowns > 0)) return 0;
    return 74.3342 * std::pow(unknowns, 1.2483) * std::pow(nonzeros / unknowns, 0.4802);
}

double directSolverSeconds(double unknowns, double nonzeros)
{
    // Its analysis, factorization and a solve, and its threads' start
    // (within a factor of two: timings under the other work of the machine).
    if (!(unknowns > 0)) return 0;
    return 0.25 + 2.14424e-9 * std::pow(unknowns, 1.3874) * std::pow(nonzeros / unknowns, 1.2916);
}

double assemblySeconds(double entries)
{
    // The elements' matrices, their coefficients read at each quadrature
    // point, and the matrix made of their triplets, and a solve's set-up:
    // fitted to the boxes of order 1 and 2 measured beside the solvers'.
    return 0.05 + 2.5e-8 * entries;
}

double magneticFactorSeconds(double unknowns, double perRow, double layers)
{
    if (!(unknowns > 0)) return 0;
    return 2.032e-8 * std::pow(unknowns, 1.351) * std::pow(std::max(perRow, 1.0), 0.655) * std::pow(std::max(layers, 1.0) / 10, 1.815);
}

double magneticFactorBytes(double unknowns, double perRow, double layers)
{
    if (!(unknowns > 0)) return 0;
    return 55.4 * std::pow(unknowns, 1.172) * std::pow(std::max(perRow, 1.0), 0.570) * std::pow(std::max(layers, 1.0) / 10, 0.714);
}

void magneticComplexFactor(double* seconds, double* bytes)
{
    // (A coax shorted by an end cap, 6 mm long, at 0.12 and 0.08 mm: 294,242
    // and 667,239 unknowns at rest; in the frequency domain 13 % more, its
    // conductors' potential - 19.7 s against 9.6 and 57.8 against 26.3, its
    // factors 4.8 GB against 1.9 and 12.1 against 4.6.)
    *seconds = 2.2;
    *bytes = 2.6;
}

int harmonicFrequencies(const Node& study, const Scope& scope)
{
    int n = 0;
    for (const Node& step : study.children) {
        if (!step.enabled || step.type != QLatin1String("frequency")) continue;
        const std::optional<std::vector<double>> listed = valueList(step.text(QStringLiteral("frequencies")), scope);
        if (listed)
            for (double f : *listed) n += f > 0 ? 1 : 0;
    }
    return n;
}

int magneticSolves(const Node& study, const Node* physics, const Scope& scope)
{
    int ports = 0;
    bool curve = false;   // a B-H curve: no fast sweep, each frequency solved
    if (physics)
        for (const Node& c : physics->children) {
            if (!c.enabled) continue;
            if (c.type == QLatin1String("magnetic/ampere") && c.text(QStringLiteral("constitutive")) == QLatin1String("bh")) curve = true;
            if (c.type != QLatin1String("magnetic/coil")) continue;
            const QString role = c.text(QStringLiteral("role"));
            const bool single = c.text(QStringLiteral("conductor")) != QLatin1String("multi");
            if (!single || role.isEmpty() || role == QLatin1String("current")) ++ports;
        }
    int n = 0;
    for (const Node& step : study.children) {
        if (!step.enabled || step.type != QLatin1String("frequency")) continue;
        const std::optional<std::vector<double>> listed = valueList(step.text(QStringLiteral("frequencies")), scope);
        if (!listed) continue;
        int frequencies = 0;
        bool rest = false;   // a frequency of 0: the fast sweep refused
        for (double f : *listed) {
            frequencies += f > 0 ? 1 : 0;
            rest = rest || !(f > 0);
        }
        const int columns = 1 + (step.flag(QStringLiteral("sweep")) ? ports : 0);
        const bool fast = frequencies > 3 && !rest && !curve && step.text(QStringLiteral("fastsweep")) != QLatin1String("exact");
        n += fast ? 3 * 3 * columns : frequencies * columns;
    }
    return n;
}

void solidHarmonic(Estimate3& e, int frequencies)
{
    if (frequencies <= 0) return;
    e.method = QStringLiteral("direct");
    e.directAsked = false;
    e.directAlone = true;
    // (Its peak 1.4 to 2 times a real solve's in those measured - a solid's
    // 1.4 to 1.5 times its own at rest, sound's 1.7 to 2 times heat's on its
    // mesh -, its time 1.4 to 3 times, more as it grows: at 34k to 320k
    // unknowns within 30 % of 2.2 (n / 150,000)^0.33, at most the four a
    // complex product's work would be, never less than a real solve's.)
    e.directBytes *= 1.75;
    e.directSeconds *= std::clamp(2.2 * std::pow(std::max(double(e.unknowns), 1.0) / 1.5e5, 0.33), 1.0, 4.0) * frequencies;
    e.iterativeBytes = e.directBytes;
    e.iterativeSeconds = e.directSeconds;
}

Estimate3 estimateMagnetic3(std::shared_ptr<const Mesh3> mesh, int order, int frequencies, const QString& solver, int solves,
                            const std::vector<char>& domains)
{
    Estimate3 e;
    e.order = order;
    e.method = QStringLiteral("direct");
    // (At rest a direct solve alone; at a frequency direct unless the
    // iterative solver is asked.)
    e.directAsked = frequencies > 0 && solver == QLatin1String("direct");
    e.directAlone = frequencies <= 0;
    if (!mesh || mesh->prisms.empty()) return e;
    const EdgeSpace3 space(mesh, order);
    const Space3 nodes(mesh, order);
    // (Every edge and node of its domains' prisms: those held - on insulated
    // faces - are not unknowns, some 10 % fewer in the solves measured.)
    const auto touched = [&mesh, &domains](const auto& sp) {
        qint64 count = 0;
        std::vector<char> seen(std::size_t(sp.size()), 0);
        for (int el = 0; el < sp.elements(); ++el) {
            if (!inDomains(*mesh, domains, el)) continue;
            const int* d = sp.dofs(el);
            for (int i = 0; i < sp.perElement(); ++i)
                if (d[i] >= 0 && !seen[std::size_t(d[i])]) {
                    seen[std::size_t(d[i])] = 1;
                    ++count;
                }
        }
        return count;
    };
    e.unknowns = touched(space) + touched(nodes);
    for (int el = 0; el < space.elements(); ++el) e.elements += inDomains(*mesh, domains, el) ? 1 : 0;
    e.perElement = space.perElement() + nodes.perElement();
    // (The whole matrix's nonzeros a row, both triangles: 99 to 104 of order
    // 2, 37 of order 1, in the solves measured.)
    const double perRow = order == 2 ? 100 : 37;
    e.nonzeros = qint64(double(e.unknowns) * perRow);
    const double n = double(e.unknowns), layers = double(std::max<std::size_t>(1, mesh->heights.size() - 1));
    // One factorization - fem3_solver solves a coil's field once after the
    // currents it reads, and keeps the factors for a matrix unchanged -,
    // two assemblies (the field's, and the coils' swept right-hand sides),
    // the solves and their refinement. Its peak the factors twice over: the
    // matrix and its copies, the assembly's triplets (1.65 to 2.25 times the
    // factors in the solves measured).
    const double entries = double(e.elements) * e.perElement * e.perElement;
    const double factor = magneticFactorSeconds(n, perRow, layers);
    e.directSeconds = 1.1 * factor + 2 * assemblySeconds(entries);
    e.directBytes = 2 * magneticFactorBytes(n, perRow, layers);
    // In the frequency domain: a complex factorization at each frequency
    // (its analysis kept from the first), its factors twice the bytes; its
    // assembly complex, and the coils' right-hand sides.
    if (frequencies > 0) {
        double time = 1, bytes = 1;
        magneticComplexFactor(&time, &bytes);
        e.directSeconds = frequencies * (1.1 * time * factor + 3 * assemblySeconds(entries));
        e.directBytes = 2 * bytes * magneticFactorBytes(n, perRow, layers);
    }
    // (At rest no iterative solve of it: the same.)
    e.iterativeBytes = e.directBytes;
    e.iterativeSeconds = e.directSeconds;
    if (frequencies > 0) {
        // The iterative solve (MagneticProblem3::solveIteratively): K0 and
        // K1, complex (a value and an index a nonzero), the preconditioner's
        // real matrix of A and ψ, its cycles (1.35 kB an unknown, measured),
        // GMRES's 201 complex vectors (restarted every 200); some 100
        // iterations a solve (51 to 164
        // on a coax from 10 Hz to 1 MHz), each 3.3 µs an unknown, \a solves
        // of them (magneticSolves(); not given, two a frequency).
        const double nnz = double(e.nonzeros);
        e.iterativeBytes = 2 * 20 * nnz + 12 * nnz + n * (1350 + 201 * 16 + 200);
        e.iterativeSeconds = frequencies * 3 * assemblySeconds(entries) + double(solves > 0 ? solves : 2 * frequencies) * 100 * 3.3e-6 * n;
        if (solver == QLatin1String("iterative")) e.method = QStringLiteral("iterative");
    }
    return e;
}

double Estimate3::bytes() const
{
    if (method == QLatin1String("direct")) return directBytes;
    if (method == QLatin1String("auto")) return std::max(directBytes, iterativeBytes);
    return iterativeBytes;
}

double Estimate3::seconds() const
{
    return method == QLatin1String("direct") ? directSeconds : iterativeSeconds;
}

namespace {

/// patternOn() of a nodal or an edge space.
template <class S>
Pattern3 patternOf(const S& space, const std::vector<char>& domains, int threads)
{
    // Each degree of freedom's elements, then the degrees of freedom they
    // hold: its row's nonzeros.
    const Mesh3& mesh = space.mesh();
    const int n = space.size(), per = space.perElement(), elements = space.elements();
    Pattern3 out;
    std::vector<int> start(std::size_t(n) + 1, 0);
    for (int e = 0; e < elements; ++e) {
        if (!inDomains(mesh, domains, e)) continue;
        ++out.elements;
        const int* d = space.dofs(e);
        for (int i = 0; i < per; ++i)
            if (d[i] >= 0) ++start[std::size_t(d[i]) + 1];
    }
    for (int i = 0; i < n; ++i) out.dofs += start[std::size_t(i) + 1] > 0 ? 1 : 0;
    for (int i = 0; i < n; ++i) start[std::size_t(i) + 1] += start[std::size_t(i)];
    std::vector<int> of(std::size_t(start.back()), 0);
    std::vector<int> at(start.begin(), start.end() - 1);
    for (int e = 0; e < elements; ++e) {
        if (!inDomains(mesh, domains, e)) continue;
        const int* d = space.dofs(e);
        for (int i = 0; i < per; ++i)
            if (d[i] >= 0) of[std::size_t(at[std::size_t(d[i])]++)] = e;
    }
    // Each row's degrees of freedom, sorted and counted once: rows in chunks
    // on threads (a million unknowns' took 0.9 s on one), summed in order.
    auto count = [&space, &start, &of, per](int from, int to) {
        qint64 total = 0;
        std::vector<int> row;
        for (int i = from; i < to; ++i) {
            row.clear();
            for (int k = start[std::size_t(i)]; k < start[std::size_t(i) + 1]; ++k) {
                const int* d = space.dofs(of[std::size_t(k)]);
                for (int j = 0; j < per; ++j)
                    if (d[j] >= 0) row.push_back(d[j]);
            }
            std::sort(row.begin(), row.end());
            total += std::unique(row.begin(), row.end()) - row.begin();
        }
        return total;
    };
    if (threads <= 0) threads = n < 20000 ? 1 : std::clamp(int(std::thread::hardware_concurrency()), 1, 16);
    threads = std::clamp(threads, 1, std::max(1, n));
    std::vector<qint64> part(std::size_t(threads), 0);
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t)
        pool.emplace_back([&part, &count, t, threads, n] { part[std::size_t(t)] = count(int(qint64(n) * t / threads), int(qint64(n) * (t + 1) / threads)); });
    part[0] = count(0, int(qint64(n) / threads));
    for (std::thread& th : pool) th.join();
    for (qint64 v : part) out.nonzeros += v;
    return out;
}

} // namespace

Pattern3 patternOn(const Space3& space, const std::vector<char>& domains, int threads)
{
    return patternOf(space, domains, threads);
}

qint64 patternNonzeros(const Space3& space, int threads)
{
    return patternOf(space, {}, threads).nonzeros;
}

std::vector<char> domainsOf(const Model& model, const Mesh3& mesh, const Node& physics)
{
    if (!mesh.topology) return {};
    const std::size_t D = mesh.topology->domains.size();
    std::vector<char> out(D, 0);
    for (int d : resolveSelection3(*mesh.topology, model, Level::Domain, physics.selection()))
        if (d >= 0 && d < int(D)) out[std::size_t(d)] = 1;
    return out;
}

bool luAlone(const QString& type)
{
    return type == QLatin1String("flow") || type == QLatin1String("semiconductor");
}

int componentsOf(const QString& type)
{
    return type == QLatin1String("flow") ? 4 : type == QLatin1String("solid") || type == QLatin1String("semiconductor") ? 3 : 1;
}

namespace {

/// \a e's memory, time and method from its counts - its unknowns, nonzeros
/// and its elements' \a entries (elements x per element²) - and its
/// unknowns at a node, \a perNode (a vector physics' components; a coupled
/// system's, its unknowns over its nodes).
void fromCounts(Estimate3& e, double entries, const QString& solver, double perNode = 1)
{
    const double nnz = double(e.nonzeros), n = double(e.unknowns), c = std::max(1.0, perNode);
    const double matrix = kMatrixPerNonzero * nnz + kMatrixPerColumn * n;
    // Its assembly: the triplets, and the matrix made of them (Eigen sorts
    // them into a transposed one first).
    const double assembly = kTriplet * entries + 2 * matrix;
    const double vectors = kVectors * n;
    // The solvers' fits are a scalar matrix's. A vector's is c x c blocks on
    // its nodes' pattern: its factor c² times the nodes' (the same
    // ordering, each entry a block), its work the scalar fit's at its
    // unknowns with its nodes' nonzeros a row - its blocks' dense work
    // cheaper a flop (a solid's whole solve at orders 1 and 2, 45k to 257k
    // unknowns: its memory 0.7 to 1.05 times the measured, its time 1 to
    // 1.8 times; with c² times the nonzeros a row, as a scalar's, its time
    // 2.4 to 5.8 times over, its memory a third under). Its multigrid, a scalar
    // hierarchy over coupled components, takes ten times the iterations (a
    // solid's 166 against heat's 16) and more as it grows: six times the
    // time at 100,000 unknowns, as n^0.3 (within 20 %, 34k to 180k); its
    // coarse levels denser, some 13 kB an unknown (a solid's whole solve 12
    // to 17 kB an unknown at orders 1 and 2 - its nonzeros 85 bytes each
    // were half of it at order 1).
    const double vectorIterations = c > 1 ? 6.0 * std::pow(n / 1e5, 0.3) : 1.0;
    const double multigrid = c > 1 ? std::max(iterativeSolverBytes(nnz), 13e3 * n) : iterativeSolverBytes(nnz);
    e.iterativeBytes = std::max(assembly, matrix + multigrid) + vectors;
    e.directBytes = std::max(assembly, matrix + c * c * directSolverBytes(n / c, nnz / (c * c))) + vectors;
    e.iterativeSeconds = assemblySeconds(entries) + vectorIterations * iterativeSolverSeconds(nnz);
    e.directSeconds = assemblySeconds(entries) + directSolverSeconds(n, nnz / c);
    if (solver == QLatin1String("lu")) {
        // An LU of an unsymmetric or indefinite system (a laminar flow's
        // saddle point, a semiconductor's Newton steps): L and U, pivoted,
        // filling faster than a Cholesky as it grows - its factor 1.65 (n /
        // 100,000)^0.29 times the Cholesky's, its work 1.1 (n /
        // 100,000)^0.64 times, neither less than the Cholesky's (a Stokes
        // flow in a box, 45k to 205k unknowns: within 25 % of each measured;
        // a pn diode forward biased, 93k and 182k: 0.77 and 1.02 of its
        // peak).
        const double factor = c * c * directSolverBytes(n / c, nnz / (c * c));
        e.directBytes = std::max(assembly, matrix + std::max(1.0, 1.65 * std::pow(n / 1e5, 0.29)) * factor) + vectors;
        e.directSeconds = assemblySeconds(entries) + std::max(1.0, 1.1 * std::pow(n / 1e5, 0.64)) * directSolverSeconds(n, nnz / c);
    }
    // (As System3::factorize chooses: direct asked, or where a Cholesky is
    // multithreaded - Accelerate's, MUMPS's, STRUMPACK's - a matrix of many
    // right-hand sides; with Eigen's alone auto iterates.)
    e.directAsked = solver == QLatin1String("direct");
    e.directAlone = solver == QLatin1String("lu");
    if (e.directAsked || solver == QLatin1String("lu")) e.method = QStringLiteral("direct");
    else if (solver != QLatin1String("iterative") && threadedCholesky() && e.unknowns <= kAutoDirectAtMost)
        e.method = QStringLiteral("auto");
    else e.method = QStringLiteral("iterative");
}

} // namespace

Estimate3 estimateOn(const Space3& space, const Pattern3& own, const QString& solver, int components)
{
    Estimate3 e;
    const int c = std::max(1, components);
    e.order = space.order();
    e.unknowns = own.dofs * c;
    e.nonzeros = own.nonzeros * c * c;
    e.elements = own.elements;
    e.perElement = space.perElement() * c;
    // (Its elements' entries: the nonzeros' own fill, c² of a scalar's.)
    fromCounts(e, double(e.elements) * e.perElement * e.perElement, solver, c);
    return e;
}

Estimate3 physicsEstimate3(const Space3& space, const Pattern3& own, const QString& type, const QString& solver, int frequencies)
{
    // (Rays traced, no system: their absorbed power's values alone.)
    if (type == QLatin1String("rays")) {
        Estimate3 e;
        e.order = 1;
        e.unknowns = own.dofs;
        e.elements = own.elements;
        e.method = QStringLiteral("direct");
        e.directAlone = true;
        e.directBytes = e.iterativeBytes = 8.0 * double(space.elements()) * 4 + 2e7;
        e.directSeconds = e.iterativeSeconds = 1e-7 * double(space.elements()) + 0.1;
        return e;
    }
    // (A laminar flow's saddle point, a semiconductor's Newton steps, by LU
    // alone; a solid in the frequency domain, and sound always, complex, by
    // LDLᵀ.)
    Estimate3 e = estimateOn(space, own, luAlone(type) ? QStringLiteral("lu") : solver, componentsOf(type));
    if (type == QLatin1String("solid")) solidHarmonic(e, frequencies);
    else if (type == QLatin1String("acoustics")) solidHarmonic(e, std::max(1, frequencies));
    return e;
}

Estimate3 estimateOn(const Space3& space, qint64 nonzeros, const QString& solver, int components)
{
    Pattern3 all;
    all.dofs = space.size();
    all.nonzeros = nonzeros;
    all.elements = space.elements();
    return estimateOn(space, all, solver, components);
}

bool studySolvesLight(const Node* study, const Node& physics)
{
    if (!study) return true;
    for (const Node& step : study->children) {
        if (!step.enabled || step.type != QLatin1String("wavelength")) continue;
        const QStringList chosen = step.list(QStringLiteral("physics"));
        if (chosen.isEmpty() || chosen.contains(physics.tag)) return true;
    }
    return false;
}

std::vector<Estimate3> estimate3(const Model& model, std::shared_ptr<const Mesh3> mesh, const QString& solver, const Node* study)
{
    std::vector<Estimate3> out;
    if (!mesh || mesh->prisms.empty()) return out;
    // (The most frequencies a study solves its magnetic fields and solids at;
    // a magnetic field's most solves, magneticSolves().)
    int frequencies = 0;
    std::shared_ptr<ParameterScope> ps;
    // (\a study's alone, where one is given: the one solved.)
    const auto counted = [study](const Node& c) { return c.type == QLatin1String("study") && (!study || &c == study); };
    for (const Node& c : model.root.children)
        if (counted(c)) {
            if (!ps) ps = evaluateParameters(model);
            if (ps) frequencies = std::max(frequencies, harmonicFrequencies(c, ps->scope));
        }
    const auto solvesOf = [&](const Node* physics) {
        int most = 0;
        if (ps)
            for (const Node& c : model.root.children)
                if (counted(c)) most = std::max(most, magneticSolves(c, physics, ps->scope));
        return most;
    };
    std::shared_ptr<const Space3> spaces[3];
    // (Each order's patterns by the domains counted: physics on the same
    // domains counted once.)
    std::map<std::pair<int, std::vector<char>>, Pattern3> patterns;
    for (const Node* p : model.physics()) {
        if (!p->enabled) continue;
        // (An eigenmode expansion has no field on the mesh - its cuts'
        // own -; a full wave's on edge elements of its own, everywhere: each
        // as the solver estimates it.)
        if (p->type == QLatin1String("eme")) continue;
        // (A 2.5D solve's on its plan's mesh of its own, a wavelength.)
        // (A light solve the study does not solve - a full wave beside its
        // 2.5D twin - not counted.)
        if ((p->type == QLatin1String("waves25") || p->type == QLatin1String("waves3") || p->type == QLatin1String("waves3t"))
            && !studySolvesLight(study, *p))
            continue;
        if (p->type == QLatin1String("waves25")) {
            if (!ps) ps = evaluateParameters(model);
            if (!ps || !mesh->topology) continue;
            int atOnce = 1;
            const double shortest = shortestWavelength(model, ps->scope, study, &atOnce);
            Estimate3 e = estimateWave25(model, *ps, *mesh->topology, *p, shortest > 0 ? shortest : 1.55e-6, atOnce);
            e.physics = p->tag;
            e.name = p->name();
            out.push_back(e);
            continue;
        }
        if (p->type == QLatin1String("waves3") || p->type == QLatin1String("waves3t") || p->type == QLatin1String("rf3")) {
            const int order = p->text(QStringLiteral("order")) == QLatin1String("1") ? 1 : 2;
            // (A time domain's steps: its band's, its transit's.)
            Wave3TimeAsk ask;
            if (p->type == QLatin1String("waves3t")) {
                if (!ps) ps = evaluateParameters(model);
                if (ps && mesh->topology) ask = wave3TimeAsk(model, ps->scope, *mesh->topology, *p, study);
            }
            Estimate3 e = p->type == QLatin1String("waves3t") ? estimateWave3Time(mesh, order, ask)
                          : p->type == QLatin1String("rf3")   ? estimateRf3(mesh, order)
                                                               : estimateWave3(mesh, order);
            e.physics = p->tag;
            e.name = p->name();
            out.push_back(e);
            continue;
        }
        const int order = (p->text(QStringLiteral("order")) == QLatin1String("2") || p->type == QLatin1String("flow")) && p->type != QLatin1String("semiconductor") ? 2 : 1;
        // Its own domains' unknowns: those its equations number.
        const std::vector<char> own = domainsOf(model, *mesh, *p);
        // (A magnetic field's from the mesh's counts: no space made for it -
        // on 8 million nodes, a gigabyte and more.)
        if (!spaces[order] && p->type != QLatin1String("magnetic")) spaces[order] = std::make_shared<Space3>(mesh, order);
        Estimate3 e;
        if (p->type == QLatin1String("magnetic")) {
            e = estimateMagnetic3(mesh, order, frequencies, solver, solvesOf(p), own);
        } else {
            const auto key = std::make_pair(order, own);
            auto it = patterns.find(key);
            if (it == patterns.end()) it = patterns.emplace(key, patternOn(*spaces[order], own)).first;
            e = physicsEstimate3(*spaces[order], it->second, p->type, solver, frequencies);
        }
        e.physics = p->tag;
        e.name = p->name();
        out.push_back(e);
    }
    coupledEstimates3(out, model, *mesh, spaces, frequencies);
    return out;
}

void coupledEstimates3(std::vector<Estimate3>& estimates, const Model& model, const Mesh3& mesh, const std::shared_ptr<const Space3>* spaces, int frequencies)
{
    // (At rest, or with no Frequency Domain step, each solves alone.)
    if (frequencies <= 0 || !mesh.topology) return;
    const Topology3& topo = *mesh.topology;
    const auto estimateOf = [&estimates](const QString& tag) -> const Estimate3* {
        for (const Estimate3& e : estimates)
            if (e.physics == tag) return &e;
        return nullptr;
    };
    const auto orderOf = [](const Node& p) { return p.text(QStringLiteral("order")) == QLatin1String("2") ? 2 : 1; };
    std::vector<Estimate3> added;
    for (const Node* s : model.physics()) {
        if (!s->enabled || s->type != QLatin1String("solid")) continue;
        const Estimate3* se = estimateOf(s->tag);
        const std::shared_ptr<const Space3>& ss = spaces[orderOf(*s)];
        if (!se || !ss) continue;
        const std::vector<char> solidDomains = domainsOf(model, mesh, *s);
        Estimate3 c;
        c.physics = s->tag;
        c.name = s->name();
        c.order = se->order;
        c.unknowns = se->unknowns;
        c.nonzeros = se->nonzeros;
        c.elements = se->elements;
        double entries = double(se->elements) * se->perElement * se->perElement;
        // (Its nodes: the solid's three unknowns a node, a fluid's one.)
        double nodes = double(se->unknowns) / componentsOf(s->type);
        int fluids = 0;
        // The fluids that name it (as SolidProblem3::solvesWith()): each
        // face whose last condition is its Acoustic-Structure Boundary (as
        // the fluid's setup takes them, a later one's over an earlier one's).
        for (const Node* p : model.physics()) {
            if (!p->enabled || p->type != QLatin1String("acoustics")) continue;
            std::vector<char> structure(topo.faces.size(), 0);
            bool names = false;
            for (const Node& f : p->children) {
                if (!f.enabled) continue;
                const NodeKind* k = f.kind();
                if (!k || k->selection != Level::Boundary) continue;
                static const QStringList conditions = {QStringLiteral("acoustics/soft"),      QStringLiteral("acoustics/pressure"),
                                                       QStringLiteral("acoustics/velocity"),  QStringLiteral("acoustics/impedance"),
                                                       QStringLiteral("acoustics/radiation"), QStringLiteral("acoustics/structure"),
                                                       QStringLiteral("acoustics/hard")};
                if (!conditions.contains(f.type)) continue;
                const bool mine = f.type == QLatin1String("acoustics/structure") && f.text(QStringLiteral("solid")).trimmed() == s->tag;
                names = names || mine;
                for (int b : resolveSelection3(topo, model, Level::Boundary, f.selection()))
                    if (b >= 0 && b < int(structure.size())) structure[std::size_t(b)] = mine ? 1 : 0;
            }
            const Estimate3* fe = estimateOf(p->tag);
            const std::shared_ptr<const Space3>& fs = spaces[orderOf(*p)];
            if (!names || !fe || !fs) continue;
            const std::vector<char> fluidDomains = domainsOf(model, mesh, *p);
            const auto in = [](const std::vector<char>& v, int d) { return d >= 0 && d < int(v.size()) && v[std::size_t(d)]; };
            // The coupling's pairs: each component the face's normal has
            // (outwardNormal3()'s: a floor's z alone, a wall's x and y - a
            // plane wall's those not nought) of each of the solid's degrees
            // of freedom on it, with each of the fluid's - counted once over
            // the faces that share them.
            const qint64 ns = ss->size(), nf = fs->size();
            std::vector<qint64> pairs;
            for (int fi = 0; fi < int(mesh.faces.size()); ++fi) {
                const int face = mesh.faces[std::size_t(fi)].face;
                if (face < 0 || face >= int(structure.size()) || !structure[std::size_t(face)]) continue;
                const Topology3::Face& tf = topo.faces[std::size_t(face)];
                if (!((in(fluidDomains, tf.back) && in(solidDomains, tf.front)) || (in(fluidDomains, tf.front) && in(solidDomains, tf.back)))) continue;
                const double nv[3] = {tf.normal.x, tf.normal.y, tf.normal.z};
                const std::vector<int> sd = ss->faceDofs(fi), fd = fs->faceDofs(fi);
                const bool wall = mesh.faces[std::size_t(fi)].quad;
                for (int a = 0; a < 3; ++a) {
                    if ((a == 2) == wall || (tf.planar && std::abs(nv[a]) < 1e-12)) continue;
                    for (int i : sd)
                        for (int j : fd)
                            if (i >= 0 && j >= 0) pairs.push_back((a * ns + i) * nf + j);
                }
            }
            std::sort(pairs.begin(), pairs.end());
            const qint64 coupling = std::unique(pairs.begin(), pairs.end()) - pairs.begin();
            c.physics += QStringLiteral(" + ") + p->tag;
            c.name += QStringLiteral(" + ") + p->name();
            c.order = std::max(c.order, fe->order);
            c.unknowns += fe->unknowns;
            nodes += double(fe->unknowns);
            c.nonzeros += fe->nonzeros + 2 * coupling;
            c.elements += fe->elements;
            entries += double(fe->elements) * fe->perElement * fe->perElement;
            ++fluids;
        }
        if (fluids == 0) continue;
        c.perElement = c.elements > 0 ? int(std::lround(std::sqrt(entries / double(c.elements)))) : se->perElement;
        fromCounts(c, entries, QStringLiteral("direct"), nodes > 0 ? double(c.unknowns) / nodes : 1.0);
        solidHarmonic(c, frequencies);
        added.push_back(c);
    }
    for (Estimate3& e : added) estimates.push_back(std::move(e));
}

double peakBytes(const std::vector<Estimate3>& estimates)
{
    double most = 0;
    for (const Estimate3& e : estimates) most = std::max(most, e.bytes());
    return most;
}

QString bytesText(double bytes)
{
    if (bytes >= 1024.0 * 1048576.0) return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1048576.0), 0, 'f', bytes >= 10 * 1024.0 * 1048576.0 ? 0 : 1);
    return QStringLiteral("%1 MB").arg(std::max(1.0, std::round(bytes / 1048576.0)), 0, 'f', 0);
}

namespace {

QString secondsText(double s)
{
    if (s < 1) return QStringLiteral("%1 s").arg(s, 0, 'g', 1);
    if (s < 120) return QStringLiteral("%1 s").arg(s, 0, 'f', 0);
    if (s < 7200) return QStringLiteral("%1 min").arg(s / 60, 0, 'f', 0);
    return QStringLiteral("%1 h").arg(s / 3600, 0, 'f', 1);
}

} // namespace

QString estimateText(const Estimate3& e)
{
    const QLocale c;
    return tr("%1 (order %2): %3 unknowns, %4 nonzeros - by multigrid some %5 and %6, by a direct solve some %7 and %8%9")
        .arg(e.physics)
        .arg(e.order)
        .arg(c.toString(e.unknowns), c.toString(e.nonzeros), bytesText(e.iterativeBytes), secondsText(e.iterativeSeconds),
             bytesText(e.directBytes), secondsText(e.directSeconds),
             e.method != QLatin1String("direct") ? QString()
             : e.directAsked                   ? tr(" (direct asked)")
             : e.directAlone                   ? tr(" (by a direct solve alone)")
                                               : QString())
        + (e.atOnce > 1 ? tr(" - %1 wavelengths at once, each its own factorization").arg(e.atOnce) : QString())
        + (e.steps > 0 ? tr(" - its step %1 fs, some %2 steps: the pulse's %3, then its ringing down (a guess: a straight guide settles "
                            "sooner, a resonance later)")
                             .arg(e.dt * 1e15, 0, 'g', 3)
                             .arg(c.toString(e.steps), c.toString(e.pulseSteps))
                       : QString());
}

QString pastTheLimit(const std::vector<Estimate3>& estimates, double limit)
{
    if (!(limit > 0)) return {};
    const double peak = peakBytes(estimates);
    if (peak <= limit) return {};
    // What would fit: the iterative solver, where the direct one was asked
    // or may be chosen - not for those solved by a direct solve alone,
    // which asking it leaves as they are; else a mesh of fewer unknowns, by
    // the share that would - the memory's growth near the unknowns' own.
    QStringList ways;
    std::vector<Estimate3> iterated = estimates;
    for (Estimate3& e : iterated)
        if (!e.directAlone) e.method = QStringLiteral("iterative");
    const double iterative = peakBytes(iterated);
    if (iterative < peak && iterative <= limit) ways << tr("the iterative solver (some %1: fem_solve's solver iterative, or the step's Solver)").arg(bytesText(iterative));
    // (The memory near the unknowns' own growth, a factorization's more:
    // the share errs low.)
    const double share = limit / peak;
    const int percent = std::max(1, int(std::floor(100 * share)));
    // (A 2.5D solve past it: its plan's unknowns its elements per
    // wavelength's, its memory its wavelengths at once - not the 3D mesh's.)
    bool mesh3 = false, plan = false;
    int atOnce = 1;
    for (const Estimate3& e : estimates) {
        if (e.bytes() <= limit) continue;
        (e.plan ? plan : mesh3) = true;
        if (e.plan) atOnce = std::max(atOnce, e.atOnce);
    }
    if (plan)
        ways << (atOnce > 1 ? tr("fewer elements per wavelength in the 2.5D plan (its Elements per wavelength: %1 % of its unknowns, or fewer), "
                                 "or fewer wavelengths at once (the step's Wavelengths at once: %2 now)")
                                  .arg(percent)
                                  .arg(atOnce)
                            : tr("fewer elements per wavelength in the 2.5D plan (its Elements per wavelength: %1 % of its unknowns, or fewer)")
                                  .arg(percent));
    if (mesh3 || !plan)
        ways << tr("a coarser mesh - %1 % of the unknowns, or fewer - or fewer divisions in z (the mesh's Distribution in z)").arg(percent);
    return tr("it would take some %1, past the limit of %2 (Multiphysics 3D > Settings): %3. fem_solve's force solves past it all the same.")
        .arg(bytesText(peak), bytesText(limit), ways.join(tr("; or ")));
}

double physicalMemory()
{
#if defined(Q_OS_MACOS)
    quint64 bytes = 0;
    size_t size = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0) return double(bytes);
    return 0;
#elif defined(Q_OS_LINUX)
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    return pages > 0 && page > 0 ? double(pages) * double(page) : 0;
#elif defined(Q_OS_WIN)
    MEMORYSTATUSEX status;
    status.dwLength = sizeof(status);
    return GlobalMemoryStatusEx(&status) ? double(status.ullTotalPhys) : 0;
#else
    return 0;
#endif
}

} // namespace qucs_s::fem
