/*
 * fem_solver.cpp - the multiphysics solver: solutions, their variables and
 *                  snapshots, the sparse systems, studies in steps (at
 *                  rest, in time) and their sweeps
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_solver.h"
#include "fem3_solver.h"

#include "fem_edge.h"
#include "fem_materials.h"
#include "fem_problem.h"

#include <Eigen/Dense>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonDocument>
#include <QMutex>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <tuple>

namespace qucs_s::fem {

namespace detail {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::fem::Solver", text);
}

int parallelThreads(int n)
{
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 16);
    return n < 2000 ? 1 : threads;
}

void parallelForThreads(int n, const std::function<void(int, int, int)>& work)
{
    const int threads = parallelThreads(n);
    if (threads == 1) {
        work(0, 0, n);
        return;
    }
    // (Four chunks a thread, taken as each is done: elements of one region
    // costing more than another's - a PML's coefficients - no thread
    // waiting for the one whose chunk they all fell in.)
    const int chunks = 4 * threads, chunk = (n + chunks - 1) / chunks;
    std::atomic<int> next{0};
    Threads pool;
    for (int t = 0; t < threads; ++t)
        pool.start([&next, &work, chunk, n, t] {
            for (int k = next++; k * chunk < n; k = next++) work(t, k * chunk, std::min(n, (k + 1) * chunk));
        });
    pool.join();
}

void parallelFor(int n, const std::function<void(int, int)>& work)
{
    parallelForThreads(n, [&work](int, int begin, int end) { work(begin, end); });
}

void Threads::start(std::function<void()> work)
{
    std::unique_ptr<QThread> t(QThread::create(std::move(work)));
    t->setStackSize(8u << 20);
    t->start();
    a_threads.push_back(std::move(t));
}

void Threads::join()
{
    for (const std::unique_ptr<QThread>& t : a_threads) t->wait();
    a_threads.clear();
}

// ------------------------------------------------------------------ LinearSystem

void buildPattern(int neq, const ElementPattern& elements, std::vector<int>& outer, std::vector<int>& inner)
{
    std::vector<std::vector<int>> rows(static_cast<std::size_t>(neq));
    elements([&](const int* eqs, int n) {
        for (int i = 0; i < n; ++i) {
            if (eqs[i] < 0) continue;
            std::vector<int>& row = rows[std::size_t(eqs[i])];
            for (int j = 0; j < n; ++j)
                if (eqs[j] >= 0) row.push_back(eqs[j]);
        }
    });
    outer.assign(std::size_t(neq) + 1, 0);
    for (int r = 0; r < neq; ++r) {
        std::vector<int>& row = rows[std::size_t(r)];
        std::sort(row.begin(), row.end());
        row.erase(std::unique(row.begin(), row.end()), row.end());
        if (!std::binary_search(row.begin(), row.end(), r)) row.insert(std::lower_bound(row.begin(), row.end(), r), r);
        outer[std::size_t(r) + 1] = outer[std::size_t(r)] + int(row.size());
    }
    inner.resize(std::size_t(outer.back()));
    for (int r = 0; r < neq; ++r) {
        std::copy(rows[std::size_t(r)].begin(), rows[std::size_t(r)].end(), inner.begin() + outer[std::size_t(r)]);
        std::vector<int>().swap(rows[std::size_t(r)]);
    }
}

void LinearSystem::setPattern(int neq, const ElementPattern& elements)
{
    a_n = neq;
    std::vector<int> outer, inner;
    buildPattern(neq, elements, outer, inner);
    // (Its pattern is symmetric: column j holds row j's columns.)
    a_A = Eigen::SparseMatrix<double>(neq, neq);
    a_A.resizeNonZeros(outer.back());
    std::copy(outer.begin(), outer.end(), a_A.outerIndexPtr());
    std::copy(inner.begin(), inner.end(), a_A.innerIndexPtr());
    clear();
    a_ldlt.reset();
    a_lu.reset();
    a_cg.reset();
    a_ldltAnalyzed = a_luAnalyzed = false;
}

void LinearSystem::clear()
{
    std::fill(a_A.valuePtr(), a_A.valuePtr() + a_A.nonZeros(), 0.0);
}

void LinearSystem::add(int i, int j, double v)
{
    const int* inner = a_A.innerIndexPtr();
    const int* outer = a_A.outerIndexPtr();
    const int* begin = inner + outer[j];
    const int* end = inner + outer[j + 1];
    const int* at = std::lower_bound(begin, end, i);
    a_A.valuePtr()[at - inner] += v;
}

bool LinearSystem::factorize(bool symmetric, const QString& solver, double tolerance, const QString& name, QStringList* log, QString* error)
{
    // (Conjugate gradients from 400 000 unknowns, unless asked otherwise -
    // where Eigen's simplicial Cholesky is the direct one; Accelerate's
    // supernodal one is the faster there too.)
    const bool iterative = symmetric && (solver == QLatin1String("iterative")
                                         || (solver != QLatin1String("direct") && a_n > 400000 && !acceleratedCholesky()));
    a_cg.reset();
    if (iterative) {
        a_ldlt.reset();
        a_lu.reset();
        a_cg = std::make_unique<std::remove_reference_t<decltype(*a_cg)>>();
        a_cg->setTolerance(std::min(1e-9, tolerance * 1e-3));
        a_cg->setMaxIterations(std::max(1000, 4 * int(std::sqrt(double(a_n))) * 50));
        a_cg->compute(a_A);
        if (a_cg->info() == Eigen::Success) return true;
        if (log) *log << tr("%1: the incomplete Cholesky factorization failed; the direct solver instead").arg(name);
        a_cg.reset();
    }
    if (symmetric) {
        if (!a_ldlt) {
            a_ldlt = std::make_unique<SparseCholesky>();
            a_ldltAnalyzed = false;
        }
        if (!a_ldltAnalyzed) {
            a_ldlt->analyzePattern(a_A);
            a_ldltAnalyzed = true;
        }
        // (A matrix not positive definite fails it: an LU then. One singular
        // to rounding is said - an LU would solve it, garbage.)
        a_ldlt->factorize(a_A);
        if (a_ldlt->info() == Eigen::Success) {
            a_lu.reset();
            return true;
        }
        if (a_ldlt->singularToRounding()) {
            *error = tr("%1: the matrix is singular - %2 (a part of the model whose value nothing sets?)")
                         .arg(name, QString::fromStdString(a_ldlt->lastErrorMessage()));
            a_ldlt.reset();
            a_ldltAnalyzed = false;
            return false;
        }
        a_ldlt.reset();
        a_ldltAnalyzed = false;
    } else {
        a_ldlt.reset();
        a_ldltAnalyzed = false;
    }
    if (!a_lu) {
        a_lu = std::make_unique<SparseLu<double>>();
        // (singular to rounding said: a symmetric one whose Cholesky found a
        // pivot of rounding's size below nought comes here)
        a_lu->setSingularChecked(true);
        a_luAnalyzed = false;
    }
    if (!a_luAnalyzed) {
        a_lu->analyzePattern(a_A);
        a_luAnalyzed = true;
    }
    a_lu->factorize(a_A);
    if (a_lu->info() != Eigen::Success) {
        *error = tr("%1: the matrix is singular - %2").arg(name, QString::fromStdString(a_lu->lastErrorMessage()));
        a_lu.reset();
        a_luAnalyzed = false;
        return false;
    }
    return true;
}

bool LinearSystem::solve(const Eigen::VectorXd& rhs, Eigen::VectorXd& x, const QString& name, QString* error) const
{
    if (a_ldlt) x = a_ldlt->solve(rhs);
    else if (a_lu) x = a_lu->solve(rhs);
    else if (a_cg) {
        // In rounds of 500 iterations from the last: stopped where five
        // rounds have not halved the error - a singular system's (a part of
        // the model nothing sets) stalls, and its 170,000 iterations took an
        // hour.
        countIterative();
        const int limit = a_cg->maxIterations();
        a_cg->setMaxIterations(std::min(limit, 500));
        x = Eigen::VectorXd::Zero(rhs.size());
        int done = 0, flat = 0;
        double best = std::numeric_limits<double>::infinity();
        bool stalled = false;
        while (true) {
            x = a_cg->solveWithGuess(rhs, x);
            done += int(a_cg->iterations());
            if (a_cg->info() == Eigen::Success || done >= limit) break;
            if (a_cg->error() < 0.5 * best) {
                best = a_cg->error();
                flat = 0;
            } else if (++flat >= 5) {
                stalled = true;
                break;
            }
        }
        a_cg->setMaxIterations(limit);
        if (a_cg->info() != Eigen::Success) {
            *error = stalled ? tr("%1: the conjugate gradients stalled at an error of %2 after %3 iterations - a singular system (a part "
                                  "of the model whose value nothing sets?), or try the direct solver")
                                   .arg(name)
                                   .arg(a_cg->error())
                                   .arg(done)
                             : tr("%1: the conjugate gradients did not converge in %2 iterations (error %3): try the direct solver")
                                   .arg(name)
                                   .arg(done)
                                   .arg(a_cg->error());
            return false;
        }
    } else {
        *error = tr("%1: nothing is factorized").arg(name);
        return false;
    }
    if (!x.allFinite()) {
        *error = tr("%1: the solution is not finite").arg(name);
        return false;
    }
    return true;
}

// ------------------------------------------------------------------ ComplexSystem

void ComplexSystem::setPattern(int neq, const ElementPattern& elements)
{
    a_n = neq;
    std::vector<int> outer, inner;
    buildPattern(neq, elements, outer, inner);
    a_A = Matrix(neq, neq);
    a_A.resizeNonZeros(outer.back());
    std::copy(outer.begin(), outer.end(), a_A.outerIndexPtr());
    std::copy(inner.begin(), inner.end(), a_A.innerIndexPtr());
    clear();
    a_lu.reset();
    a_analyzed = false;
    // Its real equivalent's pattern: each entry a 2 × 2 block.
    std::vector<Eigen::Triplet<double>> t;
    t.reserve(std::size_t(outer.back()) * 4);
    for (int j = 0; j < neq; ++j)
        for (int k = outer[std::size_t(j)]; k < outer[std::size_t(j) + 1]; ++k) {
            const int i = inner[std::size_t(k)];
            for (int a = 0; a < 2; ++a)
                for (int b = 0; b < 2; ++b) t.emplace_back(2 * i + a, 2 * j + b, 1.0);
        }
    a_real = Eigen::SparseMatrix<double>(2 * neq, 2 * neq);
    a_real.setFromTriplets(t.begin(), t.end());
    a_ldlt.reset();
    a_ldltAnalyzed = false;
}

void ComplexSystem::clear()
{
    std::fill(a_A.valuePtr(), a_A.valuePtr() + a_A.nonZeros(), std::complex<double>(0, 0));
}

void ComplexSystem::add(int i, int j, std::complex<double> v)
{
    const int* inner = a_A.innerIndexPtr();
    const int* outer = a_A.outerIndexPtr();
    const int* begin = inner + outer[j];
    const int* end = inner + outer[j + 1];
    const int* at = std::lower_bound(begin, end, i);
    a_A.valuePtr()[at - inner] += v;
}

bool ComplexSystem::factorize(const QString& name, QString* error, bool quasiDefinite)
{
    // (Accelerate's complex LU, where there is one, faster than the real
    // equivalent's simplicial LDLT.)
    if (quasiDefinite && !acceleratedLu()) {
        // [Re, -Im; -Im, -Re] in each 2 × 2 block: its rows the real part's
        // equation and minus the imaginary part's.
        for (int j = 0; j < a_n; ++j)
            for (Matrix::InnerIterator it(a_A, j); it; ++it) {
                const int i = int(it.row());
                const double re = it.value().real(), im = it.value().imag();
                a_real.coeffRef(2 * i, 2 * j) = re;
                a_real.coeffRef(2 * i, 2 * j + 1) = -im;
                a_real.coeffRef(2 * i + 1, 2 * j) = -im;
                a_real.coeffRef(2 * i + 1, 2 * j + 1) = -re;
            }
        if (!a_ldlt) {
            a_ldlt = std::make_unique<Eigen::SimplicialLDLT<Eigen::SparseMatrix<double>>>();
            a_ldltAnalyzed = false;
        }
        if (!a_ldltAnalyzed) {
            a_ldlt->analyzePattern(a_real);
            a_ldltAnalyzed = true;
        }
        a_ldlt->factorize(a_real);
        if (a_ldlt->info() == Eigen::Success && (a_ldlt->vectorD().array() != 0).all()) {
            a_lu.reset();
            a_analyzed = false;
            return true;
        }
        a_ldlt.reset();
        a_ldltAnalyzed = false;
    } else {
        a_ldlt.reset();
        a_ldltAnalyzed = false;
    }
    if (!a_lu) {
        a_lu = std::make_unique<SparseLu<std::complex<double>>>();
        a_analyzed = false;
    }
    if (!a_analyzed) {
        a_lu->analyzePattern(a_A);
        a_analyzed = true;
    }
    a_lu->factorize(a_A);
    if (a_lu->info() != Eigen::Success) {
        *error = tr("%1: the matrix is singular - %2").arg(name, QString::fromStdString(a_lu->lastErrorMessage()));
        a_lu.reset();
        a_analyzed = false;
        return false;
    }
    return true;
}

bool ComplexSystem::solve(const Eigen::VectorXcd& rhs, Eigen::VectorXcd& x, const QString& name, QString* error) const
{
    if (a_ldlt) {
        Eigen::VectorXd r(2 * a_n);
        for (int i = 0; i < a_n; ++i) {
            r[2 * i] = rhs[i].real();
            r[2 * i + 1] = -rhs[i].imag();
        }
        const Eigen::VectorXd y = a_ldlt->solve(r);
        x.resize(a_n);
        for (int i = 0; i < a_n; ++i) x[i] = std::complex<double>(y[2 * i], y[2 * i + 1]);
        if (!x.allFinite()) {
            *error = tr("%1: the solution is not finite").arg(name);
            return false;
        }
        return true;
    }
    if (!a_lu) {
        *error = tr("%1: nothing is factorized").arg(name);
        return false;
    }
    x = a_lu->solve(rhs);
    if (!x.allFinite()) {
        *error = tr("%1: the solution is not finite").arg(name);
        return false;
    }
    return true;
}

// ------------------------------------------------------------------ Problem

Problem::Problem(Solution& solution, int field) : a_s(solution), a_fi(field)
{
    const QString tag = solution.fields()[std::size_t(field)].tag;
    for (const Node* p : solution.model().physics())
        if (p->tag == tag) a_node = p;
}

Expression Problem::compile(const QString& text, const Node& feature, const QString& key, bool spatial, bool unitChecked, const Scope* scope)
{
    const Expression e = Expression::compile(text, scope ? *scope : a_s.pointScope());
    const QString where = tr("%1 of %2").arg(feature.kind() && feature.kind()->property(key) ? feature.kind()->property(key)->label : key,
                                              feature.name());
    if (!e.isValid()) {
        problem(tr("%1: %2").arg(where, e.error()));
        return e;
    }
    for (int slot : e.variables()) {
        const Solution::VariableDef& d = a_s.definitions()[std::size_t(slot)];
        if (d.field >= 0) a_reads.insert(d.field);
        if (!spatial && d.field >= 0) problem(tr("%1 may not read a field (%2) here").arg(where, d.info.name));
    }
    const PropertyDef* p = feature.kind() ? feature.kind()->property(key) : nullptr;
    // (Once: a feature's expression is compiled for each domain it is on -
    // the OLED model's 18 said in 1,148 lines.)
    if (unitChecked && p && !e.dim().isNone() && !(e.dim() == p->dim())) {
        const QString said = tr("Warning: %1 is in %2, where %3 is expected").arg(where, dimName(e.dim()), dimName(p->dim()));
        if (!a_s.log.contains(said)) a_s.log << said;
    }
    return e;
}

std::vector<const Node*> Problem::materials()
{
    const Topology& topo = a_s.topology();
    std::vector<const Node*> material(topo.domains.size(), nullptr);
    QString why;
    for (const Node& m : a_s.model().materials().children) {
        if (!m.enabled) continue;
        const QVector<int> on = resolveSelection(topo, a_s.model(), Level::Domain, m.selection(), &why);
        if (!why.isEmpty()) problem(tr("%1: %2").arg(m.name(), why));
        for (int d : on) material[std::size_t(d)] = &m;
        // A composition solved for its gap: what it is, or why there is none.
        QString unsolved;
        if (const std::optional<std::pair<double, double>> xy = solvedComposition(m, &a_s.parameters().scope, &unsolved)) {
            const QString compound = materialText(m, QStringLiteral("compound")).trimmed();
            const bool four = QStringList{QStringLiteral("InGaAsP"), QStringLiteral("AlGaInAs"), QStringLiteral("AlGaInP")}.contains(compound, Qt::CaseInsensitive);
            a_s.log << tr("%1: %2 of its gap - x = %3%4").arg(m.name(), compound, formatNumber(xy->first, 5),
                                                              four ? tr(", y = %1").arg(formatNumber(xy->second, 5)) : QString());
        } else if (!unsolved.isEmpty() && !on.isEmpty()) {
            problem(tr("%1: %2").arg(m.name(), unsolved));
        }
    }
    // A physics of isotropic media: a tensor's mean, said.
    const QString type = a_node ? a_node->type : QString();
    if (type == QLatin1String("semiconductor") || type == QLatin1String("rays") || type == QLatin1String("quantum")) {
        const QVector<int> mine = resolveSelection(topo, a_s.model(), Level::Domain, a_node->selection(), &why);
        QSet<const Node*> said;
        for (int d : mine) {
            const Node* m = d >= 0 && d < int(material.size()) ? material[std::size_t(d)] : nullptr;
            if (!m || said.contains(m)) continue;
            said.insert(m);
            QStringList keys;
            for (const QString& k : tensorKeys())
                if (isTensorText(materialText(*m, k))) keys << k;
            if (!keys.isEmpty())
                a_s.log << tr("%1: %2's %3 a tensor - its mean taken (%4 is isotropic)").arg(a_node->name(), m->name(), keys.join(QLatin1String(", ")), type);
        }
    }
    return material;
}

const QStringList& Problem::tensorKeys()
{
    static const QStringList keys = {QStringLiteral("epsilonr"), QStringLiteral("sigma"), QStringLiteral("k"),     QStringLiteral("tand"), QStringLiteral("mur"),
                                     QStringLiteral("alpha"),    QStringLiteral("n"),     QStringLiteral("kappa"), QStringLiteral("dndT"),
                                     QStringLiteral("S")};
    return keys;
}

Rotation Problem::rotationOf(const Node& m)
{
    QString why;
    const std::optional<Rotation> r = materialRotation(m, a_s.parameters().scope, &why);
    if (!r) {
        const QString said = tr("%1").arg(why);
        if (!a_problems.contains(said)) problem(said);
        return Rotation();
    }
    return *r;
}

std::optional<VoigtText> Problem::piezoMatrix(const Node& feature, const Node* material, QString* why)
{
    const bool user = feature.text(QStringLiteral("source")) == QLatin1String("user");
    const QString text = user ? feature.text(QStringLiteral("e")) : material ? materialText(*material, QStringLiteral("e")) : QString();
    // A material's strain constants d instead: e = d C (its crystal's axes).
    if (!user && material && text.trimmed().isEmpty() && !materialText(*material, QStringLiteral("d")).trimmed().isEmpty()) {
        const QString stiffness = materialText(*material, QStringLiteral("C"));
        if (stiffness.trimmed().isEmpty()) {
            *why = tr("its material, %1, has piezoelectric strain constants d but no stiffness Cij: e = d C (%2)").arg(material->name(), feature.name());
            return std::nullopt;
        }
        const std::optional<VoigtText> d = voigtText(materialText(*material, QStringLiteral("d")), QLatin1Char('d'), 3, 6, false, why);
        if (!d) return std::nullopt;
        const std::optional<VoigtText> c = voigtText(stiffness, QLatin1Char('C'), 6, 6, true, why);
        if (!c) return std::nullopt;
        return rotated(multiplied(*d, *c), rotationOf(*material), QLatin1Char('e'));
    }
    if (text.trimmed().isEmpty()) {
        *why = user ? tr("%1: its piezoelectric constants e are not given").arg(feature.name())
               : material ? tr("its material, %1, has no piezoelectric constants, e or d (%2)").arg(material->name(), feature.name())
                          : tr("it has no material: its piezoelectric constants e are needed (%1)").arg(feature.name());
        return std::nullopt;
    }
    std::optional<VoigtText> e = voigtText(text, QLatin1Char('e'), 3, 6, false, why);
    if (!e) return std::nullopt;
    if (!user) *e = rotated(*e, rotationOf(*material), QLatin1Char('e'));
    return e;
}

std::optional<TensorText> Problem::materialTensor(const Node& m, const QString& key, const QList<int>& allowed, Rotation* rotation)
{
    const QString text = materialText(m, key, &a_s.parameters().scope);
    if (text.trimmed().isEmpty()) return std::nullopt;
    QString why;
    const std::optional<TensorText> t = tensorText(text, &why, allowed);
    if (!t) {
        const NodeKind* k = m.kind();
        const PropertyDef* p = k ? k->property(key) : nullptr;
        problem(tr("%1's %2: %3").arg(m.name(), p ? p->label : key, why));
        return std::nullopt;
    }
    const Rotation r = rotationOf(m);
    if (rotation) *rotation = r;
    return rotated(*t, r);
}

QString Problem::givenProperty(const Node& m, const QString& key, const Scope* scope)
{
    // Its own, else its library entry's ({"material": "FR-4"} in a file).
    std::optional<MaterialEntry> entry;
    if (!m.text(QStringLiteral("library")).isEmpty()) entry = findMaterial(m.text(QStringLiteral("library")));
    auto own = [&](const QString& k) {
        const QString t = m.text(k);
        return t.trimmed().isEmpty() && entry ? entry->properties.value(k).toString() : t;
    };
    QString text = own(key);
    // (A composition solved for the gap: the compound's gap at it.)
    if (text.trimmed().isEmpty() && key == QLatin1String("Eg") && m.text(QStringLiteral("composition")) != QLatin1String("gap")) {
        // A gap wavelength's (the "1.3Q" quaternary's 1.3 µm): hc/λg.
        const QString lambda = own(QStringLiteral("lambdag"));
        const Scope none;
        if (!lambda.trimmed().isEmpty())
            if (const std::optional<double> l = evaluateConstant(lambda, scope ? *scope : none, Dim::length()); l && *l > 0)
                text = formatNumber(6.62607015e-34 * 299792458.0 / *l / 1.602176634e-19, 10) + QStringLiteral("[eV]");
    }
    return text;
}

QString Problem::materialProperty(const Node& m, const QString& key, const Scope* scope, double T)
{
    const QString text = materialText(m, key, scope, T);
    return tensorKeys().contains(key) && isTensorText(text) ? isotropicText(text) : text;
}

std::optional<std::pair<double, double>> Problem::solvedComposition(const Node& m, const Scope* scope, QString* error)
{
    // (The model's choice, not a library entry's: read before any lookup.)
    if (m.text(QStringLiteral("composition")) != QLatin1String("gap")) return std::nullopt;
    std::optional<MaterialEntry> entry;
    if (!m.text(QStringLiteral("library")).isEmpty()) entry = findMaterial(m.text(QStringLiteral("library")));
    auto own = [&](const QString& k) {
        const QString t = m.text(k);
        return t.trimmed().isEmpty() && entry ? entry->properties.value(k).toString() : t;
    };
    const QString compound = own(QStringLiteral("compound")).trimmed();
    QString lattice = own(QStringLiteral("lattice")).trimmed();
    if (lattice.isEmpty()) lattice = QStringLiteral("InP");
    const Scope none;
    // Its gap: as a wavelength λg, or an energy Eg (eV; refused once, the
    // wavelength alone taken).
    double gap = NaN;
    if (const QString lg = own(QStringLiteral("lambdag")); !lg.trimmed().isEmpty()) {
        const std::optional<double> lambda = evaluateConstant(lg, scope ? *scope : none, Dim::length());
        if (lambda && *lambda > 0) gap = 6.62607015e-34 * 299792458.0 / *lambda / 1.602176634e-19;
    } else if (const QString eg = m.text(QStringLiteral("Eg")); !eg.trimmed().isEmpty()) {
        const Expression e = Expression::compile(eg, scope ? *scope : none);
        if (e.isValid() && e.isConstant())
            gap = e.dim() == Dim::of(2, 1, -2) ? e.constant() / 1.602176634e-19 : e.dim().isNone() ? e.constant() : NaN;
    }
    if (compound.isEmpty() || !(gap > 0)) {
        if (error) *error = tr("its composition is solved for its gap: give it a compound and the gap - its wavelength λg, or its energy Eg");
        return std::nullopt;
    }
    // (Solved once for each: the same material read again and again.)
    static QMutex lock;
    static QHash<QString, std::pair<std::optional<std::pair<double, double>>, QString>> solved;
    const BandSet set = bandSetOf(own(QStringLiteral("bands")));
    const QString key = QStringLiteral("%1|%2|%3|%4").arg(compound, lattice).arg(gap, 0, 'g', 17).arg(int(set));
    QMutexLocker held(&lock);
    auto it = solved.find(key);
    if (it == solved.end()) {
        QString why;
        const std::optional<std::pair<double, double>> xy = compositionForGap(compound, gap, lattice, set, &why);
        it = solved.insert(key, {xy, why});
    }
    if (!it->first && error) *error = it->second;
    return it->first;
}

QString Problem::materialText(const Node& m, const QString& key, const Scope* scope, double T)
{
    // A composition solved for its gap: x and y its, over those given.
    const std::optional<std::pair<double, double>> solved = solvedComposition(m, scope);
    if (solved && (key == QLatin1String("x") || key == QLatin1String("y")))
        return formatNumber(key == QLatin1String("x") ? solved->first : solved->second, 10);
    QString text = givenProperty(m, key, scope);
    if (!text.trimmed().isEmpty() || key == QLatin1String("compound") || key == QLatin1String("x") || key == QLatin1String("y")) return text;
    // A III-V alloy's: from its compound at its composition.
    std::optional<MaterialEntry> entry;
    if (!m.text(QStringLiteral("library")).isEmpty()) entry = findMaterial(m.text(QStringLiteral("library")));
    auto own = [&](const QString& k) {
        const QString t = m.text(k);
        return t.trimmed().isEmpty() && entry ? entry->properties.value(k).toString() : t;
    };
    const QString compound = own(QStringLiteral("compound"));
    if (compound.trimmed().isEmpty()) return text;
    const Scope none;
    double xy[2] = {0, 0};
    if (solved) {
        xy[0] = solved->first;
        xy[1] = solved->second;
    } else {
        for (int i = 0; i < 2; ++i) {
            const QString t = own(i == 0 ? QStringLiteral("x") : QStringLiteral("y"));
            if (t.trimmed().isEmpty()) continue;
            const std::optional<double> v = evaluateConstant(t, scope ? *scope : none, Dim());
            if (!v) return text;
            xy[i] = *v;
        }
    }
    return compoundProperty(compound, xy[0], xy[1], key, bandSetOf(own(QStringLiteral("bands"))), T);
}

QJsonValue materialValue(const Node& m, const QString& key)
{
    const QJsonValue v = m.value(key);
    if (v.isArray() && !v.toArray().isEmpty()) return v;
    if (v.isString() && !v.toString().trimmed().isEmpty()) return v;
    if (v.isDouble()) return v;
    if (!m.text(QStringLiteral("library")).isEmpty())
        if (const std::optional<MaterialEntry> entry = findMaterial(m.text(QStringLiteral("library"))))
            return entry->properties.value(key);
    return {};
}

std::unique_ptr<Problem> makeScalarProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeElasticProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeMagneticProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeModeProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeWaveProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeEmeProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeResonatorProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeSemiconductorProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeRayProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeQuantumProblem(Solution& solution, int field);
std::unique_ptr<Problem> makePdeProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeNernstPlanckProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeFlowProblem(Solution& solution, int field);
std::unique_ptr<Problem> makeAcousticProblem(Solution& solution, int field);

std::unique_ptr<Problem> makeProblem(Solution& solution, int field)
{
    const QString& type = solution.fields()[std::size_t(field)].type;
    if (type == QLatin1String("semiconductor")) return makeSemiconductorProblem(solution, field);
    if (type == QLatin1String("rays")) return makeRayProblem(solution, field);
    if (type == QLatin1String("quantum")) return makeQuantumProblem(solution, field);
    if (type == QLatin1String("pde")) return makePdeProblem(solution, field);
    if (type == QLatin1String("nernstplanck")) return makeNernstPlanckProblem(solution, field);
    if (type == QLatin1String("solid")) return makeElasticProblem(solution, field);
    if (type == QLatin1String("flow")) return makeFlowProblem(solution, field);
    if (type == QLatin1String("acoustics")) return makeAcousticProblem(solution, field);
    if (type == QLatin1String("magnetic")) return makeMagneticProblem(solution, field);
    if (type == QLatin1String("modes")) return makeModeProblem(solution, field);
    if (type == QLatin1String("waves")) return makeWaveProblem(solution, field);
    if (type == QLatin1String("eme")) return makeEmeProblem(solution, field);
    if (type == QLatin1String("resonator")) return makeResonatorProblem(solution, field);
    return makeScalarProblem(solution, field);
}

bool ranAway(const std::vector<double>& changes, double tolerance, bool failed)
{
    // Grown from its least - steadily, to a swing between two states, or
    // wandering (a thermoelectric's S 3.2e-4: 0.15 at its second round,
    // then from 0.4 to 8 till its last, at 1905 A) - and not falling
    // however slowly. A swing the same size from the second round on has
    // not grown: kept, as not converged. Each above 1e-6 and
    // ten times the tolerance: a dielectric drawn into a capacitor, asked
    // for 1e-11, wandered between 1.1e-11 and 3.2e-11 - its rounding's,
    // refused now and then.
    const std::size_t n = changes.size(), m = failed ? 2 : 5;
    if (n < m + 1 || n < 3) return false;
    const double least = *std::min_element(changes.begin() + 1, changes.end());
    const double above = std::max({2 * least, 1e-6, 10 * tolerance});
    bool falling = true;
    for (std::size_t k = n - m; k < n; ++k) {
        if (changes[k] <= above) return false;
        falling = falling && changes[k] < changes[k - 1];
    }
    return failed || !falling;
}

} // namespace detail

using detail::NaN;
using detail::tr;

// ------------------------------------------------------------------ Solution

namespace {

/// A physics as its variables need it.
struct FieldInfo {
    QString tag, type, variable;
    QStringList components;
    Dim dim;
    bool planeStress = false;   // (solid)
    bool line = false;          // (quantum, pde: 1D along a line)
    int pdeVars = 0;            // (pde: its variables, before their rates)
    bool lasing = false;        // (semiconductor: a Lasing feature - its gain and rate)
    std::vector<char> gainOn;   // (by domain: of its gain region)
};

FieldInfo infoOf(const Node& p, bool axisymmetric)
{
    FieldInfo f;
    f.tag = p.tag;
    f.type = p.type;
    if (p.type == QLatin1String("heat")) {
        f.variable = QStringLiteral("T");
        f.dim = Dim::temperature();
    } else if (p.type == QLatin1String("species")) {
        f.variable = QStringLiteral("c");
        f.dim = Dim::of(-3, 0, 0, 0, 0, 1);
    } else if (p.type == QLatin1String("nernstplanck")) {
        // Its species' concentrations, then the potential.
        f.variable = QStringLiteral("V");
        f.dim = Dim::voltage();
    } else if (p.type == QLatin1String("solid")) {
        f.variable = QStringLiteral("u");
        f.dim = Dim::length();
        f.planeStress = p.text(QStringLiteral("model")) == QLatin1String("planestress");
    } else if (p.type == QLatin1String("flow")) {
        // The velocity (u, v) and its pressure p.
        f.variable = QStringLiteral("u");
        f.dim = Dim::of(1, 0, -1);
    } else if (p.type == QLatin1String("acoustics")) {
        // The acoustic pressure, complex.
        f.variable = QStringLiteral("p");
        f.dim = Dim::of(-1, 1, -2);
    } else if (p.type == QLatin1String("magnetic")) {
        // The magnetic vector potential out of the plane (round the axis).
        f.variable = axisymmetric ? QStringLiteral("Aphi") : QStringLiteral("Az");
        f.dim = Dim::of(1, 1, -2, -1);
    } else if (p.type == QLatin1String("modes") || p.type == QLatin1String("resonator")) {
        f.variable = QStringLiteral("E");
        f.dim = Dim::of(1, 1, -3, -1);
    } else if (p.type == QLatin1String("rays")) {
        // What the rays leave in the media: a power density.
        f.variable = QStringLiteral("Q");
        f.dim = Dim::of(-1, 1, -3);
    } else if (p.type == QLatin1String("quantum")) {
        // Each carrier's wavefunction (of the state selected).
        f.variable = QStringLiteral("psi");
        f.line = p.text(QStringLiteral("space")) != QLatin1String("2d");
    } else if (p.type == QLatin1String("pde")) {
        // Its variables (of their unit), and their rates when it is of the
        // second order in time.
        const QStringList names = detail::pdeVariables(p);
        f.variable = names.front();
        const QString unit = p.text(QStringLiteral("unit")).trimmed();
        if (!unit.isEmpty() && unit != QLatin1String("1")) {
            const Expression e = Expression::compile(QStringLiteral("1[%1]").arg(unit), Scope());
            if (e.isValid()) f.dim = e.dim();
        }
        f.line = p.text(QStringLiteral("space")) == QLatin1String("1d");
        f.pdeVars = int(names.size());
    } else if (p.type == QLatin1String("semiconductor")) {
        // The potential; the carriers and the doping with it.
        f.variable = QStringLiteral("V");
        f.dim = Dim::voltage();
        for (const Node& c : p.children) f.lasing = f.lasing || (c.enabled && c.type == QLatin1String("semiconductor/laser"));
    } else if (p.type == QLatin1String("waves") || p.type == QLatin1String("eme")) {
        // E or H out of the plane (an eigenmode expansion's built in the
        // plane from its cells' modes).
        const bool h = p.text(QStringLiteral("polarization")) == QLatin1String("hz");
        f.variable = h ? QStringLiteral("Hz") : QStringLiteral("Ez");
        f.dim = h ? Dim::of(-1, 0, 0, 1) : Dim::of(1, 1, -3, -1);
    } else {
        f.variable = QStringLiteral("V");
        f.dim = Dim::voltage();
    }
    // (A solid's imaginary parts after them: in the frequency domain it is
    // complex; its velocity after those, its inertia in time's.)
    if (p.type == QLatin1String("solid"))
        f.components = QStringList{QStringLiteral("u"), QStringLiteral("v"), QStringLiteral("u_im"), QStringLiteral("v_im"),
                                   QStringLiteral("ut"), QStringLiteral("vt")};
    // (A turbulent flow's k, ε and its eddies' viscosity µt after them.)
    else if (p.type == QLatin1String("flow")) {
        f.components = QStringList{QStringLiteral("u"), QStringLiteral("v"), QStringLiteral("p")};
        if (p.text(QStringLiteral("turbulence")) == QLatin1String("kepsilon"))
            f.components << QStringLiteral("k") << QStringLiteral("ep") << QStringLiteral("mut");
    }
    // (Its real and imaginary parts: in the frequency domain it is complex.)
    // (A magnetic field's rate ∂A/∂t after them: in time its conductors'
    // eddy currents -σ ∂A/∂t, its coils' dΦ/dt.)
    else if (p.type == QLatin1String("magnetic"))
        f.components = QStringList{f.variable, f.variable + QStringLiteral("_im"), f.variable + QLatin1Char('t')};
    else if (p.type == QLatin1String("waves") || p.type == QLatin1String("eme"))
        f.components = QStringList{f.variable, f.variable + QStringLiteral("_im")};
    // (In time the pressure's rate ∂p/∂t and integral ∫ p dt after them:
    // its velocity -∇(∫ p dt)/ρ.)
    else if (p.type == QLatin1String("acoustics"))
        f.components = QStringList{f.variable, f.variable + QStringLiteral("_im"), f.variable + QLatin1Char('t'), f.variable + QStringLiteral("int")};
    // (Solved with a piezoelectric solid in the frequency domain, complex.)
    else if (p.type == QLatin1String("electrostatics")) f.components = QStringList{QStringLiteral("V"), QStringLiteral("V_im")};
    // (Currents with their displacement current: complex in the frequency
    // domain, the potential's rate ∂V/∂t in time.)
    else if (p.type == QLatin1String("currents") && p.flag(QStringLiteral("displacement")))
        f.components = QStringList{QStringLiteral("V"), QStringLiteral("V_im"), QStringLiteral("Vt")};
    else if (p.type == QLatin1String("nernstplanck")) f.components = detail::nernstPlanckSpecies(p) << QStringLiteral("V");
    else if (p.type == QLatin1String("modes")) f.components = QStringList{QStringLiteral("Et"), QStringLiteral("Ez")};
    else if (p.type == QLatin1String("resonator")) f.components = QStringList{QStringLiteral("Et"), QStringLiteral("chi")};
    else if (p.type == QLatin1String("semiconductor"))
        f.components = QStringList{QStringLiteral("V"), QStringLiteral("n"), QStringLiteral("p"), QStringLiteral("Nd"), QStringLiteral("Na")};
    else if (p.type == QLatin1String("quantum"))
        f.components = QStringList{QStringLiteral("psi_e"), QStringLiteral("psi_hh"), QStringLiteral("psi_lh"), QStringLiteral("n"), QStringLiteral("p")};
    else if (p.type == QLatin1String("pde")) {
        f.components = detail::pdeVariables(p);
        if (detail::pdeSecondOrder(p))
            for (int k = 0, n = int(f.components.size()); k < n; ++k) f.components << f.components[k] + QLatin1Char('t');
    }
    else f.components = QStringList{f.variable};
    return f;
}

bool axisymmetricModel(const Model& model)
{
    return model.component().text(QStringLiteral("space")) == QLatin1String("axisymmetric");
}

} // namespace

Solution::Solution(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Mesh> mesh)
    : a_model(model), a_params(std::move(parameters)), a_mesh(std::move(mesh))
{
    QString why;
    const std::optional<double> d = evaluateConstant(a_model.component().text(QStringLiteral("thickness")), a_params->scope,
                                                     Dim::length(), &why);
    a_thickness = d && *d > 0 ? *d : 1.0;
    a_axisymmetric = axisymmetricModel(a_model);
    std::map<int, std::shared_ptr<const Space>> spaces;
    for (const Node* p : a_model.physics()) {
        if (!p->enabled) continue;
        const FieldInfo info = infoOf(*p, a_axisymmetric);
        Field f;
        f.tag = info.tag;
        f.type = info.type;
        f.variable = info.variable;
        f.components = info.components;
        f.dim = info.dim;
        f.initial = p->type == QLatin1String("heat") ? 293.15 : 0.0;
        // (A semiconductor's elements are linear: Scharfetter and Gummel's
        // currents along their edges.)
        const int order = p->text(QStringLiteral("order")) == QLatin1String("1") || p->type == QLatin1String("semiconductor")
                                  || p->type == QLatin1String("rays") || p->type == QLatin1String("nernstplanck")
                              ? 1
                              : 2;
        auto it = spaces.find(order);
        if (it == spaces.end()) it = spaces.emplace(order, std::make_shared<Space>(a_mesh, order)).first;
        f.space = it->second;
        f.values.assign(std::size_t(f.space->size()) * std::size_t(f.count()), f.initial);
        if (p->type == QLatin1String("modes") || p->type == QLatin1String("resonator")) {
            // Et on edge elements of the order, Ez (a resonator's χ = -j r E_φ)
            // on the nodes: each complex.
            f.edges = std::make_shared<EdgeSpace>(a_mesh, order);
            f.values.assign(std::size_t(2 * f.edges->size() + 2 * f.space->size()), 0.0);
            f.extra.assign(3, 0.0);
        }
        f.domains.assign(a_mesh->topology->domains.size(), 0);
        a_fields.push_back(std::move(f));
    }
    a_coefficients.resize(a_fields.size());
    defineVariables();
}

int Solution::fieldIndex(const QString& tag) const
{
    for (int i = 0; i < int(a_fields.size()); ++i)
        if (a_fields[std::size_t(i)].tag == tag) return i;
    return -1;
}

int Solution::define(const QString& name, const Dim& dim, const QString& description, VariableDef::Kind kind, int field,
                     std::function<double(PointEvaluator&)> derived)
{
    if (a_pointScope->variable(name) >= 0) return a_pointScope->variable(name);
    // A parameter of a plain name (t, h, x, T...) keeps it: no such variable
    // (es.V, ht.T are the fields' still).
    if (!name.contains(QLatin1Char('.')) && a_params->scope.constant(name)) return -1;
    const int slot = a_pointScope->addVariable(name, dim);
    if (int(a_defs.size()) <= slot) a_defs.resize(std::size_t(slot) + 1);
    VariableDef& d = a_defs[std::size_t(slot)];
    d.info = {name, dim, description, QString()};
    d.kind = kind;
    d.field = field;
    d.derived = std::move(derived);
    return slot;
}

namespace {

using K = Solution::VariableDef::Kind;

/// A Nernst-Planck species' flux in its linear triangle at the evaluator's
/// point, \a k its component, \a ns the potential's: each edge's
/// Scharfetter and Gummel's flux along it, as the solve took it, and the
/// one vector nearest them (least squares) - exact for a uniform gradient
/// or drift, nought at equilibrium. (Of the nodes' values pointwise, -D (∇c
/// + z c ∇V/VT) + u c, a double layer's linear gradients had left fluxes
/// of some percent of D c/λD where there was none.)
void nernstPlanckFlux(PointEvaluator& e, int f, int k, int ns, double D, double z, double vt, double ux, double uy, double* jx, double* jy)
{
    auto bern = [](double x) {
        if (std::abs(x) < 1e-5) return 1 - x / 2 + x * x / 12;
        if (x > 600) return x * std::exp(-x);
        if (x < -600) return -x;
        return x / std::expm1(x);
    };
    double c, cx, cy, v, vx, vy;
    e.component(f, k, c, cx, cy);
    e.component(f, ns, v, vx, vy);
    const Field& field = e.solution().fields()[std::size_t(f)];
    const int t = e.triangle();
    if (!std::isfinite(c) || !std::isfinite(v) || !(D > 0) || !(vt > 0) || !field.space || field.space->order() != 1 || t < 0) {
        // (Not where it was solved, or not as it was solved: pointwise.)
        *jx = -D * (cx + z * c * vx / vt) + ux * c;
        *jy = -D * (cy + z * c * vy / vt) + uy * c;
        return;
    }
    const Space& sp = *field.space;
    const int* dofs = sp.dofs(t);
    Shape s;
    shapeAt(1, e.xi(), e.eta(), s);
    const QPointF p = e.point();
    double xy[3][2], cn[3], vn[3], craw = 0, vraw = 0;
    for (int i = 0; i < 3; ++i) {
        const QPointF x = sp.point(dofs[i]);
        xy[i][0] = x.x();
        xy[i][1] = x.y();
        cn[i] = field.valueAt(t, i, k);
        vn[i] = field.valueAt(t, i, ns);
        craw += s.n[i] * cn[i];
        vraw += s.n[i] * vn[i];
    }
    // (As the evaluator reads them: a shift asked for a derivative in.)
    for (int i = 0; i < 3; ++i) {
        const double ddx = xy[i][0] - p.x(), ddy = xy[i][1] - p.y();
        cn[i] += c - craw + e.shiftOf(f, k, 1) * ddx + e.shiftOf(f, k, 2) * ddy;
        vn[i] += v - vraw + e.shiftOf(f, ns, 1) * ddx + e.shiftOf(f, ns, 2) * ddy;
    }
    double A00 = 0, A01 = 0, A11 = 0, b0 = 0, b1 = 0;
    for (int a = 0; a < 3; ++a) {
        const int b = (a + 1) % 3;
        const double tx = xy[b][0] - xy[a][0], ty = xy[b][1] - xy[a][1];
        const double delta = z * (vn[b] - vn[a]) / vt - (ux * tx + uy * ty) / D;
        // J·t, t the edge from a to b.
        const double g = D * (bern(delta) * cn[a] - bern(-delta) * cn[b]);
        A00 += tx * tx;
        A01 += tx * ty;
        A11 += ty * ty;
        b0 += tx * g;
        b1 += ty * g;
    }
    const double det = A00 * A11 - A01 * A01;
    if (!(std::abs(det) > 0)) {
        *jx = *jy = std::numeric_limits<double>::quiet_NaN();
        return;
    }
    *jx = (A11 * b0 - A01 * b1) / det;
    *jy = (A00 * b1 - A01 * b0) / det;
}

/// How a variable is declared: its name, unit, what it is, its kind, its
/// field and component, a coefficient's name, a derived one's function.
using DefineFunction = std::function<int(const QString& name, const Dim& dim, const QString& description, K kind, int field,
                                         int component, const QString& coefficient, std::function<double(PointEvaluator&)> derived)>;

/// The stress state of a solid at a point: strains, stresses (SI).
struct StressState {
    double e1 = 0, e2 = 0, e3 = 0, g12 = 0;   // εx, εy, εz (εθ about the axis), γxy (engineering)
    double s1 = 0, s2 = 0, s3 = 0, s12 = 0;   // σx, σy, σz (σθ), τxy
    double elastic = 0;                        // strain energy density
};

/// Its strain's stress, of part \a part's displacement (a frequency
/// domain's 1: imaginary); \a drive false: the elastic stress alone, no
/// piezoelectric drive.
StressState stressOf(PointEvaluator& e, int field, bool planeStress, bool axisymmetric, int sE, int sNu, int sAlpha, int sDT, int part, bool drive)
{
    StressState st;
    double u = 0, ux = 0, uy = 0, v = 0, vx = 0, vy = 0;
    e.component(field, 2 * part, u, ux, uy);
    e.component(field, 2 * part + 1, v, vx, vy);
    const double E = e.value(sE), nu = e.value(sNu);
    // (A mode, or a response in the frequency domain - its field's extra 1 -:
    // no thermal strain of the state at rest. A response keeps a
    // piezoelectric stress eᵀE, its imaginary part eᵀ E_im - nought where
    // the electrostatics was solved at rest, not with it; a mode - its
    // extra's frequency after the 1 - has none.)
    const std::vector<double>& extra = e.solution().fields()[std::size_t(field)].extra;
    const bool dynamic = part > 0 || (!extra.empty() && extra.front() != 0);
    const bool driven = drive && !(dynamic && extra.size() > 1);
    const double a = dynamic ? 0.0 : e.value(sAlpha), dT = dynamic ? 0.0 : e.value(sDT);
    const double th = (std::isfinite(a) ? a : 0) * (std::isfinite(dT) ? dT : 0);   // the free thermal strain
    st.e1 = ux;
    st.e2 = vy;
    st.g12 = uy + vx;
    // An anisotropic solid: σ = C (S - S0) - eᵀE, its stiffness C (Voigt's,
    // the model's axes), S0 its free thermal strain, eᵀE a piezoelectric
    // one's stress; in plane stress S's zz, yz and xz those that leave no
    // stress out of the plane.
    if (std::isfinite(e.coefficient(field, QStringLiteral("C11")))) {
        double C[6][6], S0[6], sp[6], S[6] = {ux, vy, 0, 0, 0, uy + vx};
        for (int I = 0; I < 6; ++I) {
            for (int J = 0; J < 6; ++J) C[I][J] = e.coefficient(field, QStringLiteral("C%1%2").arg(I + 1).arg(J + 1));
            const double al = e.coefficient(field, QStringLiteral("alpha%1").arg(I + 1));
            S0[I] = std::isfinite(al) && std::isfinite(dT) ? (I < 3 ? 1.0 : 2.0) * al * dT : 0.0;
            const double p = driven ? e.coefficient(field, (part == 0 ? QStringLiteral("sp%1") : QStringLiteral("spi%1")).arg(I + 1)) : 0.0;
            sp[I] = std::isfinite(p) ? p : 0.0;
        }
        if (axisymmetric) {
            const double r = e.point().x();
            S[2] = r > 0 ? u / r : ux;
        } else if (planeStress) {
            // C_oo (S - S0)_o = -C_oi (S - S0)_i + sp_o.
            const int in[3] = {0, 1, 5}, out[3] = {2, 3, 4};
            Eigen::Matrix3d Coo;
            Eigen::Vector3d rhs;
            for (int i = 0; i < 3; ++i) {
                rhs(i) = sp[out[i]];
                for (int j = 0; j < 3; ++j) {
                    Coo(i, j) = C[out[i]][out[j]];
                    rhs(i) -= C[out[i]][in[j]] * (S[in[j]] - S0[in[j]]);
                }
            }
            const Eigen::Vector3d eo = Coo.fullPivLu().solve(rhs);
            for (int i = 0; i < 3; ++i) S[out[i]] = eo(i) + S0[out[i]];
        }
        double sigma[6];
        for (int I = 0; I < 6; ++I) {
            sigma[I] = -sp[I];
            for (int J = 0; J < 6; ++J) sigma[I] += C[I][J] * (S[J] - S0[J]);
        }
        st.e3 = S[2];
        st.s1 = sigma[0];
        st.s2 = sigma[1];
        st.s3 = sigma[2];
        st.s12 = sigma[5];
        st.elastic = 0;
        for (int I = 0; I < 6; ++I) st.elastic += 0.5 * (sigma[I] + sp[I]) * (S[I] - S0[I]);
        return st;
    }
    const double mu = E / (2 * (1 + nu));
    if (axisymmetric) {
        const double r = e.point().x();
        st.e3 = r > 0 ? u / r : ux;
        const double lambda = E * nu / ((1 + nu) * (1 - 2 * nu));
        const double tr = st.e1 + st.e2 + st.e3;
        const double t = (3 * lambda + 2 * mu) * th;
        st.s1 = lambda * tr + 2 * mu * st.e1 - t;
        st.s2 = lambda * tr + 2 * mu * st.e2 - t;
        st.s3 = lambda * tr + 2 * mu * st.e3 - t;
    } else if (planeStress) {
        const double f = E / (1 - nu * nu);
        st.s1 = f * ((st.e1 - th) + nu * (st.e2 - th));
        st.s2 = f * (nu * (st.e1 - th) + (st.e2 - th));
        st.s3 = 0;
        st.e3 = -nu / (1 - nu) * (st.e1 + st.e2 - 2 * th) + th;
    } else {
        const double lambda = E * nu / ((1 + nu) * (1 - 2 * nu));
        const double tr = st.e1 + st.e2;
        const double t = (3 * lambda + 2 * mu) * th;
        st.s1 = lambda * tr + 2 * mu * st.e1 - t;
        st.s2 = lambda * tr + 2 * mu * st.e2 - t;
        st.s3 = lambda * tr - t;
        st.e3 = 0;
    }
    st.s12 = mu * st.g12;
    st.elastic = 0.5 * (st.s1 * (st.e1 - th) + st.s2 * (st.e2 - th) + st.s3 * (st.e3 - th) + st.s12 * st.g12);
    return st;
}

/// A solid's stress, part \a part of it: a response in the frequency
/// domain of a damped solid with its damping's, j (η + ωβ) times the
/// elastic stress (E (1 + jη), βK's viscous stress); not a drive's.
StressState stressAt(PointEvaluator& e, int field, bool planeStress, bool axisymmetric, int sE, int sNu, int sAlpha, int sDT, int part)
{
    StressState st = stressOf(e, field, planeStress, axisymmetric, sE, sNu, sAlpha, sDT, part, true);
    const std::vector<double>& extra = e.solution().fields()[std::size_t(field)].extra;
    if (extra.size() != 1 || extra.front() == 0) return st;
    const double eta = e.coefficient(field, QStringLiteral("eta")), beta = e.coefficient(field, QStringLiteral("betadK"));
    const double g = (std::isfinite(eta) ? eta : 0.0) + 2 * M_PI * e.frequency() * (std::isfinite(beta) ? beta : 0.0);
    if (g == 0 || !std::isfinite(g)) return st;
    const StressState o = stressOf(e, field, planeStress, axisymmetric, sE, sNu, sAlpha, sDT, 1 - part, false);
    const double sign = part == 0 ? -1.0 : 1.0;
    st.s1 += sign * g * o.s1;
    st.s2 += sign * g * o.s2;
    st.s3 += sign * g * o.s3;
    st.s12 += sign * g * o.s12;
    return st;
}

constexpr double Mu0 = 1.25663706127e-6;

/// A magnetic field at a point: B and H (each component's real and
/// imaginary parts), the current density out of the plane (round the
/// axis), what is conducted of it, the energy and loss densities (time
/// averages in the frequency domain).
struct MagneticState {
    double B[2][2] = {{0, 0}, {0, 0}};   // [x (r), y (z)][re, im]
    double H[2][2] = {{0, 0}, {0, 0}};
    double J[2] = {0, 0};
    double Jc[2] = {0, 0};
    double sigma = 0;
    double mur = NaN;
    double w = 0;
    double q = 0;
};

MagneticState magneticAt(PointEvaluator& e, int f, bool axisymmetric)
{
    MagneticState st;
    // (Its third component ∂A/∂t: a study in time's, nought otherwise.)
    double a[3], ax[3], ay[3];
    for (int c = 0; c < 3; ++c) e.component(f, c, a[c], ax[c], ay[c]);
    if (!std::isfinite(a[2])) a[2] = 0;
    if (!std::isfinite(a[0])) {
        for (auto& b : st.B) b[0] = b[1] = NaN;
        for (auto& h : st.H) h[0] = h[1] = NaN;
        st.J[0] = st.J[1] = st.Jc[0] = st.Jc[1] = st.w = st.q = NaN;
        return st;
    }
    const double r = axisymmetric ? e.point().x() : 1.0;
    for (int c = 0; c < 2; ++c) {
        if (axisymmetric) {
            // B = curl(A φ): (-∂A/∂z, ∂A/∂r + A/r)
            st.B[0][c] = -ay[c];
            st.B[1][c] = ax[c] + (r > 0 ? a[c] / r : ax[c]);
        } else {
            st.B[0][c] = ay[c];
            st.B[1][c] = -ax[c];
        }
    }
    const Solution& s = e.solution();
    const int dom = e.domain();
    const Solution::Coefficients& coef = s.coefficients()[std::size_t(f)];
    const BHCurve* curve = dom >= 0 && dom < int(coef.curves.size()) ? coef.curves[std::size_t(dom)].get() : nullptr;
    auto orZero = [](double v) { return std::isfinite(v) ? v : 0.0; };
    const double brx = orZero(e.coefficient(f, QStringLiteral("Brx"))), bry = orZero(e.coefficient(f, QStringLiteral("Bry")));
    // (Time averages of a field that changes: none at 0 Hz.)
    const bool harmonic = s.frequencyDomain && s.frequency() > 0;
    double nu = NaN;
    if (curve) {
        const double b = std::sqrt(st.B[0][0] * st.B[0][0] + st.B[1][0] * st.B[1][0] + st.B[0][1] * st.B[0][1] + st.B[1][1] * st.B[1][1]);
        nu = curve->nu(b);
        st.mur = 1 / (Mu0 * nu);
        st.w = harmonic ? 0.25 * nu * b * b : curve->energy(b);
    } else {
        st.mur = e.coefficient(f, QString());
        nu = 1 / (Mu0 * st.mur);
    }
    // ν in the plane: isotropic, or the inverse of an anisotropic µr.
    double nut[4] = {nu, 0, 0, nu};
    if (!curve) {
        const double mt[4] = {e.coefficient(f, QStringLiteral("murxx")), e.coefficient(f, QStringLiteral("murxy")), e.coefficient(f, QStringLiteral("muryx")),
                              e.coefficient(f, QStringLiteral("muryy"))};
        if (std::isfinite(mt[0]) && std::isfinite(mt[3])) {
            const double det = Mu0 * (mt[0] * mt[3] - orZero(mt[1]) * orZero(mt[2]));
            nut[0] = mt[3] / det;
            nut[1] = -orZero(mt[1]) / det;
            nut[2] = -orZero(mt[2]) / det;
            nut[3] = mt[0] / det;
        }
    }
    st.H[0][0] = nut[0] * (st.B[0][0] - brx) + nut[1] * (st.B[1][0] - bry);
    st.H[1][0] = nut[2] * (st.B[0][0] - brx) + nut[3] * (st.B[1][0] - bry);
    st.H[0][1] = nut[0] * st.B[0][1] + nut[1] * st.B[1][1];
    st.H[1][1] = nut[2] * st.B[0][1] + nut[3] * st.B[1][1];
    if (!curve)
        st.w = harmonic ? 0.25 * (st.B[0][0] * st.H[0][0] + st.B[1][0] * st.H[1][0] + st.B[0][1] * st.H[0][1] + st.B[1][1] * st.H[1][1])
                        : 0.5 * ((st.B[0][0] - brx) * st.H[0][0] + (st.B[1][0] - bry) * st.H[1][0]);
    st.sigma = orZero(e.coefficient(f, QStringLiteral("sigma")));
    const double je = orZero(e.coefficient(f, QStringLiteral("Je")));
    // A conductor's field from its voltage: U along the plane's normal (V/m),
    // round the axis U/(2πr) (U its loop voltage); and -jωA (in time -∂A/∂t).
    double ure = 0, uim = 0;
    const double coil = e.coefficient(f, QStringLiteral("coil"));
    if (std::isfinite(coil) && coil >= 0 && coil < double(s.fields()[std::size_t(f)].terminals.size())) {
        const Field::Terminal& t = s.fields()[std::size_t(f)].terminals[std::size_t(coil)];
        ure = t.potential;
        uim = t.potentialIm;
    }
    const double g = axisymmetric ? (r > 0 ? 1 / (2 * M_PI * r) : 0.0) : 1.0;
    const double omega = 2 * M_PI * s.frequency();
    const double ere = g * ure + omega * a[1] - a[2], eim = g * uim - omega * a[0];
    st.Jc[0] = st.sigma * ere;
    st.Jc[1] = st.sigma * eim;
    st.J[0] = je + st.Jc[0];
    st.J[1] = st.Jc[1];
    st.q = st.sigma * (ere * ere + eim * eim) * (harmonic ? 0.5 : 1.0);
    return st;
}

/// The variables of a solution of \a fields, each to \a define: x, y (r, z
/// about the axis), t, the fields and what follows from them.
void declareVariables(const std::vector<FieldInfo>& fields, bool axisymmetric, const DefineFunction& defineVariable)
{
    auto define = [&](const QString& name, const Dim& dim, const QString& description, K kind, int field = -1,
                      std::function<double(PointEvaluator&)> derived = {}) {
        return defineVariable(name, dim, description, kind, field, 0, QString(), std::move(derived));
    };
    auto component = [&](const QString& name, const Dim& dim, const QString& description, K kind, int field, int c) {
        return defineVariable(name, dim, description, kind, field, c, QString(), {});
    };
    auto coefficient = [&](const QString& name, const Dim& dim, const QString& description, int field, const QString& which) {
        return defineVariable(name, dim, description, K::Coefficient, field, 0, which, {});
    };
    define(QStringLiteral("x"), Dim::length(), axisymmetric ? tr("x coordinate (r)") : tr("x coordinate"), K::X);
    define(QStringLiteral("y"), Dim::length(), axisymmetric ? tr("y coordinate (z)") : tr("y coordinate"), K::Y);
    if (axisymmetric) {
        define(QStringLiteral("r"), Dim::length(), tr("the distance from the axis"), K::X);
        define(QStringLiteral("z"), Dim::length(), tr("the position along the axis"), K::Y);
    }
    define(QStringLiteral("t"), Dim::of(0, 0, 1), tr("time"), K::Time);
    define(QStringLiteral("time"), Dim::of(0, 0, 1), tr("time (as t; where a parameter is named t)"), K::Time);
    define(QStringLiteral("freq"), Dim::of(0, 0, -1), tr("frequency (in the frequency domain; 0 at rest)"), K::Frequency);
    define(QStringLiteral("dom"), Dim(), tr("the domain's number"), K::DomainNumber);
    define(QStringLiteral("h"), Dim::length(), tr("the mesh element's size"), K::Size);
    // A wavelength, of what waves and rays are at.
    bool optical = false;
    for (const FieldInfo& fi : fields)
        optical = optical || fi.type == QLatin1String("rays") || fi.type == QLatin1String("modes") || fi.type == QLatin1String("waves")
                  || fi.type == QLatin1String("eme") || fi.type == QLatin1String("resonator") || fi.type == QLatin1String("quantum");
    if (optical)
        define(QStringLiteral("lambda0"), Dim::length(), tr("free-space wavelength: c0/freq (a ray's, a mode's)"), K::Derived, -1, [](PointEvaluator& e) {
            const double f = e.frequency();
            return f > 0 ? 299792458.0 / f : NaN;
        });
    const Dim efield = Dim::of(1, 1, -3, -1), dfield = Dim::of(-2, 0, 1, 1), jfield = Dim::of(-2, 0, 0, 1);
    const Dim power = Dim::of(-1, 1, -3), gradT = Dim::of(-1, 0, 0, 0, 1), heatFlux = Dim::of(0, 1, -3);
    const Dim pressure = Dim::of(-1, 1, -2), energyDensity = Dim::of(-1, 1, -2);
    for (int f = 0; f < int(fields.size()); ++f) {
        const FieldInfo& field = fields[std::size_t(f)];
        const QString p = field.tag + QLatin1Char('.');
        if (field.type == QLatin1String("solid")) {
            const QString a = axisymmetric ? tr("radial") : tr("x");
            const QString b = axisymmetric ? tr("axial") : tr("y");
            component(p + QStringLiteral("u"), Dim::length(), tr("displacement, %1 component").arg(a), K::Value, f, 0);
            component(p + QStringLiteral("v"), Dim::length(), tr("displacement, %1 component").arg(b), K::Value, f, 1);
            component(QStringLiteral("u"), Dim::length(), tr("displacement, %1 component (%2)").arg(a, field.tag), K::Value, f, 0);
            component(QStringLiteral("v"), Dim::length(), tr("displacement, %1 component (%2)").arg(b, field.tag), K::Value, f, 1);
            const int su = component(p + QStringLiteral("u"), Dim::length(), QString(), K::Value, f, 0);
            const int sv = component(p + QStringLiteral("v"), Dim::length(), QString(), K::Value, f, 1);
            // (In the frequency domain u and v their real parts; _im their
            // imaginary ones, nought at rest.)
            const int sui = component(p + QStringLiteral("u_im"), Dim::length(),
                                      tr("displacement, %1 component, its imaginary part (the frequency domain's)").arg(a), K::Value, f, 2);
            const int svi = component(p + QStringLiteral("v_im"), Dim::length(),
                                      tr("displacement, %1 component, its imaginary part (the frequency domain's)").arg(b), K::Value, f, 3);
            // (Its velocity: in time, its inertia taken; nought otherwise.)
            const Dim speed = Dim::of(1, 0, -1);
            const int sut = component(p + QStringLiteral("ut"), speed, tr("velocity, %1 component (in time, its inertia taken)").arg(a), K::Value, f, 4);
            const int svt = component(p + QStringLiteral("vt"), speed, tr("velocity, %1 component (in time, its inertia taken)").arg(b), K::Value, f, 5);
            define(p + QStringLiteral("speed"), speed, tr("velocity, magnitude (in time, its inertia taken)"), K::Derived, f,
                   [sut, svt](PointEvaluator& e) { return std::hypot(e.value(sut), e.value(svt)); });
            define(p + QStringLiteral("disp"), Dim::length(), tr("displacement, magnitude (its amplitude in the frequency domain)"), K::Derived, f,
                   [su, sv, sui, svi](PointEvaluator& e) {
                       const double x = e.value(su), y = e.value(sv), xi = e.value(sui), yi = e.value(svi);
                       return std::sqrt(x * x + y * y + (std::isfinite(xi) ? xi * xi : 0.0) + (std::isfinite(yi) ? yi * yi : 0.0));
                   });
            const int sE = coefficient(p + QStringLiteral("E"), pressure, tr("Young's modulus"), f, QStringLiteral("E"));
            const int sNu = coefficient(p + QStringLiteral("nu"), Dim(), tr("Poisson's ratio"), f, QStringLiteral("nu"));
            const int sA = coefficient(p + QStringLiteral("alpha"), Dim::of(0, 0, 0, 0, -1), tr("coefficient of thermal expansion"), f,
                                       QStringLiteral("alpha"));
            const int sT = coefficient(p + QStringLiteral("dT"), Dim::temperature(), tr("temperature above the strain-free one"), f,
                                       QStringLiteral("dT"));
            const bool ps = field.planeStress;
            auto st = [f, ps, axisymmetric, sE, sNu, sA, sT](PointEvaluator& e) { return stressAt(e, f, ps, axisymmetric, sE, sNu, sA, sT, 0); };
            struct Out {
                const char* plane;
                const char* axi;
                Dim dim;
                QString what;
                double StressState::*member;
                double factor;
            };
            const Out outs[] = {
                {"ex", "er", Dim(), tr("strain, %1 component").arg(a), &StressState::e1, 1},
                {"ey", "ez", Dim(), tr("strain, %1 component").arg(b), &StressState::e2, 1},
                {"ez", "ephi", Dim(), axisymmetric ? tr("strain, hoop component") : tr("strain, out of the plane"), &StressState::e3, 1},
                {"exy", "erz", Dim(), tr("shear strain (tensor: half the engineering shear)"), &StressState::g12, 0.5},
                {"sx", "sr", pressure, tr("stress, %1 component").arg(a), &StressState::s1, 1},
                {"sy", "sz", pressure, tr("stress, %1 component").arg(b), &StressState::s2, 1},
                {"sz", "sphi", pressure, axisymmetric ? tr("stress, hoop component") : tr("stress, out of the plane"), &StressState::s3, 1},
                {"sxy", "srz", pressure, tr("shear stress"), &StressState::s12, 1},
                {"Ws", "Ws", energyDensity, tr("strain energy density"), &StressState::elastic, 1},
            };
            for (const Out& o : outs) {
                const QString name = QString::fromLatin1(axisymmetric ? o.axi : o.plane);
                const auto member = o.member;
                const double factor = o.factor;
                define(p + name, o.dim, o.what, K::Derived, f, [st, member, factor](PointEvaluator& e) { return factor * (st(e).*member); });
            }
            define(p + QStringLiteral("mises"), pressure, tr("von Mises stress"), K::Derived, f, [st](PointEvaluator& e) {
                const StressState s = st(e);
                return std::sqrt(0.5 * ((s.s1 - s.s2) * (s.s1 - s.s2) + (s.s2 - s.s3) * (s.s2 - s.s3) + (s.s3 - s.s1) * (s.s3 - s.s1))
                                 + 3 * s.s12 * s.s12);
            });
            define(p + QStringLiteral("p"), pressure, tr("pressure: minus the mean of the normal stresses"), K::Derived, f,
                   [st](PointEvaluator& e) {
                       const StressState s = st(e);
                       return -(s.s1 + s.s2 + s.s3) / 3;
                   });
            // Its von Mises stress's peak over a cycle (the frequency domain's;
            // at rest von Mises itself): σ(t) = A cos t - B sin t of its parts
            // A and B, q = σ_vm² a quadratic form - q(t) = q(A) cos² t + q(B)
            // sin² t - 2 b(A, B) sin t cos t, greatest (q(A) + q(B))/2 +
            // √(((q(A) - q(B))/2)² + b²).
            define(p + QStringLiteral("misespeak"), pressure, tr("von Mises stress, its peak over a cycle (the frequency domain's; at rest von Mises)"),
                   K::Derived, f, [st, f, ps, axisymmetric, sE, sNu, sA, sT](PointEvaluator& e) {
                       const StressState A = st(e), B = stressAt(e, f, ps, axisymmetric, sE, sNu, sA, sT, 1);
                       const auto form = [](const StressState& x, const StressState& y) {
                           return 0.5 * ((x.s1 - x.s2) * (y.s1 - y.s2) + (x.s2 - x.s3) * (y.s2 - y.s3) + (x.s3 - x.s1) * (y.s3 - y.s1))
                                  + 3 * x.s12 * y.s12;
                       };
                       const double qa = form(A, A), qb = form(B, B), b = form(A, B);
                       if (!std::isfinite(qb) || !std::isfinite(b)) return std::sqrt(std::max(qa, 0.0));
                       const double q = 0.5 * (qa + qb) + std::sqrt(0.25 * (qa - qb) * (qa - qb) + b * b);
                       return std::sqrt(std::max(q, 0.0));
                   });
            continue;
        }
        if (field.type == QLatin1String("flow")) {
            // Its velocity, pressure, their gradients; the speed, the
            // vorticity, ρ and µ.
            const QString a = axisymmetric ? tr("radial") : tr("x");
            const QString b = axisymmetric ? tr("axial") : tr("y");
            const Dim velocity = Dim::of(1, 0, -1), rate = Dim::of(0, 0, -1), gradP = Dim::of(-2, 1, -2);
            const int su = component(p + QStringLiteral("u"), velocity, tr("velocity, %1 component").arg(a), K::Value, f, 0);
            const int sv = component(p + QStringLiteral("v"), velocity, tr("velocity, %1 component").arg(b), K::Value, f, 1);
            // (The pressure of each triangle's own corners - linear on it, a
            // thin wall's side's own: the nodes' alone beside one read the
            // other side's half across the triangle.)
            const auto pressureOf = [f](PointEvaluator& e, int which) {
                const Solution& s = e.solution();
                const Field& fl = s.fields()[std::size_t(f)];
                const int t = e.triangle(), d = e.domain();
                if (t < 0 || d < 0 || d >= int(fl.domains.size()) || !fl.domains[std::size_t(d)] || !fl.space) return NaN;
                const Space& sp = *fl.space;
                const int n = sp.size();
                Shape sh;
                shapeAt(1, e.xi(), e.eta(), sh);
                Space::Map m{};
                if (which > 0) m = sp.map(t, e.xi(), e.eta());
                double v = 0;
                for (int k = 0; k < 3; ++k) {
                    const int x = fl.sides ? (*fl.sides)[std::size_t(3 * t + k)] : -1;
                    const std::size_t idx = x >= 0 ? std::size_t(fl.components.size()) * std::size_t(n) + std::size_t(x) : std::size_t(2 * n + sp.dofs(t)[k]);
                    if (idx >= fl.values.size()) return NaN;
                    double w = sh.n[k];
                    if (which > 0) {
                        double gx = 0, gy = 0;
                        Space::gradient(m, sh.dxi[k], sh.deta[k], gx, gy);
                        w = which == 1 ? gx : gy;
                    }
                    v += w * fl.values[idx];
                }
                return v;
            };
            define(p + QStringLiteral("p"), pressure, tr("pressure"), K::Derived, f, [pressureOf](PointEvaluator& e) { return pressureOf(e, 0); });
            component(QStringLiteral("u"), velocity, tr("velocity, %1 component (%2)").arg(a, field.tag), K::Value, f, 0);
            component(QStringLiteral("v"), velocity, tr("velocity, %1 component (%2)").arg(b, field.tag), K::Value, f, 1);
            define(QStringLiteral("p"), pressure, tr("pressure (%1)").arg(field.tag), K::Derived, f, [pressureOf](PointEvaluator& e) { return pressureOf(e, 0); });
            const int ux = component(p + QStringLiteral("ux"), rate, tr("velocity u's derivative in x"), K::GradX, f, 0);
            const int uy = component(p + QStringLiteral("uy"), rate, tr("velocity u's derivative in y"), K::GradY, f, 0);
            const int vx = component(p + QStringLiteral("vx"), rate, tr("velocity v's derivative in x"), K::GradX, f, 1);
            const int vy = component(p + QStringLiteral("vy"), rate, tr("velocity v's derivative in y"), K::GradY, f, 1);
            define(p + QStringLiteral("px"), gradP, tr("pressure gradient, x component"), K::Derived, f, [pressureOf](PointEvaluator& e) { return pressureOf(e, 1); });
            define(p + QStringLiteral("py"), gradP, tr("pressure gradient, y component"), K::Derived, f, [pressureOf](PointEvaluator& e) { return pressureOf(e, 2); });
            define(p + QStringLiteral("U"), velocity, tr("velocity, magnitude (the speed)"), K::Derived, f,
                   [su, sv](PointEvaluator& e) { return std::hypot(e.value(su), e.value(sv)); });
            // (About the axis its φ component, ∂u/∂z - ∂v/∂r.)
            define(p + QStringLiteral("vort"), rate, axisymmetric ? tr("vorticity, round the axis: ∂u/∂z - ∂v/∂r") : tr("vorticity: ∂v/∂x - ∂u/∂y"),
                   K::Derived, f, [axisymmetric, uy, vx](PointEvaluator& e) { return axisymmetric ? e.value(uy) - e.value(vx) : e.value(vx) - e.value(uy); });
            define(p + QStringLiteral("divu"), rate, tr("the velocity's divergence (nought, solved)"), K::Derived, f,
                   [axisymmetric, ux, vy, su](PointEvaluator& e) {
                       const double r = e.point().x();
                       return e.value(ux) + e.value(vy) + (axisymmetric && r > 0 ? e.value(su) / r : 0.0);
                   });
            coefficient(p + QStringLiteral("rho"), Dim::of(-3, 1), tr("density"), f, QStringLiteral("rho"));
            coefficient(p + QStringLiteral("mu"), Dim::of(-1, 1, -1), tr("dynamic viscosity"), f, QStringLiteral("mu"));
            if (field.components.size() >= 6) {
                component(p + QStringLiteral("k"), Dim::of(2, 0, -2), tr("turbulent kinetic energy k"), K::Value, f, 3);
                component(p + QStringLiteral("ep"), Dim::of(2, 0, -3), tr("turbulent dissipation rate ε"), K::Value, f, 4);
                component(p + QStringLiteral("mut"), Dim::of(-1, 1, -1), tr("turbulent (eddy) viscosity µt"), K::Value, f, 5);
            }
            continue;
        }
        if (field.type == QLatin1String("resonator")) {
            // A body of revolution's mode: along r, z and φ (at φ = 0).
            const Dim eDim = Dim::of(1, 1, -3, -1), hDim = Dim::of(-1, 0, 0, 1), sDim = Dim::of(0, 1, -3);
            const char* parts[3] = {"r", "z", "phi"};
            for (int which = 0; which < 2; ++which) {
                const bool e = which == 0;
                for (int k = 0; k < 3; ++k) {
                    const QString name = p + (e ? QStringLiteral("E") : QStringLiteral("H")) + QString::fromLatin1(parts[k]);
                    auto part = [f, k, e](PointEvaluator& ev, bool imag) {
                        const detail::ResonatorFields rf = detail::resonatorFieldsAt(ev, f);
                        if (!rf.defined) return NaN;
                        const std::complex<double> v = e ? rf.E[k] : rf.H[k];
                        return imag ? v.imag() : v.real();
                    };
                    define(name, e ? eDim : hDim,
                           tr("%1 field along %2 (its real part, at φ = 0)").arg(e ? tr("electric") : tr("magnetic"), QString::fromLatin1(parts[k])),
                           K::Derived, f, [part](PointEvaluator& ev) { return part(ev, false); });
                    define(name + QStringLiteral("_im"), e ? eDim : hDim,
                           tr("%1 field along %2, imaginary part").arg(e ? tr("electric") : tr("magnetic"), QString::fromLatin1(parts[k])), K::Derived,
                           f, [part](PointEvaluator& ev) { return part(ev, true); });
                }
                define(p + (e ? QStringLiteral("normE") : QStringLiteral("normH")), e ? eDim : hDim,
                       tr("%1 field, norm (its amplitude; the largest |E| 1 V/m)").arg(e ? tr("electric") : tr("magnetic")), K::Derived, f,
                       [f, e](PointEvaluator& ev) {
                           const detail::ResonatorFields rf = detail::resonatorFieldsAt(ev, f);
                           if (!rf.defined) return NaN;
                           const std::complex<double>* v = e ? rf.E : rf.H;
                           return std::sqrt(std::norm(v[0]) + std::norm(v[1]) + std::norm(v[2]));
                       });
            }
            // The energy density, ½ ε0 Re ε |E|² (the mode's stored energy,
            // emr.U, its integral outside the layers), and Re ε.
            define(p + QStringLiteral("we"), Dim::of(-1, 1, -2), tr("energy density, ½ ε0 Re ε |E|² (its integral the stored energy emr.U; nought in the absorbing layers)"),
                   K::Derived, f, [f](PointEvaluator& ev) {
                       const detail::ResonatorFields rf = detail::resonatorFieldsAt(ev, f);
                       if (!rf.defined) return NaN;
                       if (!std::isfinite(rf.eps)) return 0.0;
                       return 0.5 * 8.8541878188e-12 * rf.eps * (std::norm(rf.E[0]) + std::norm(rf.E[1]) + std::norm(rf.E[2]));
                   });
            define(p + QStringLiteral("epsr"), Dim(), tr("relative permittivity, its real part (the diagonal's mean)"), K::Derived, f,
                   [f](PointEvaluator& ev) {
                       const detail::ResonatorFields rf = detail::resonatorFieldsAt(ev, f);
                       return rf.defined ? rf.eps : NaN;
                   });
            // ½ Re(E × H*) in (r, φ, z): S_r = Eφ Hz* - Ez Hφ*, S_z = Er Hφ* - Eφ Hr*.
            define(p + QStringLiteral("Sr"), sDim, tr("power flow along r (a time average)"), K::Derived, f, [f](PointEvaluator& ev) {
                const detail::ResonatorFields rf = detail::resonatorFieldsAt(ev, f);
                return rf.defined ? 0.5 * (rf.E[2] * std::conj(rf.H[1]) - rf.E[1] * std::conj(rf.H[2])).real() : NaN;
            });
            define(p + QStringLiteral("Sz"), sDim, tr("power flow along z (a time average)"), K::Derived, f, [f](PointEvaluator& ev) {
                const detail::ResonatorFields rf = detail::resonatorFieldsAt(ev, f);
                return rf.defined ? 0.5 * (rf.E[0] * std::conj(rf.H[2]) - rf.E[2] * std::conj(rf.H[0])).real() : NaN;
            });
            continue;
        }
        if (field.type == QLatin1String("modes") || field.type == QLatin1String("waves")) {
            const bool modes = field.type == QLatin1String("modes");
            const QString im = QStringLiteral("_im");
            const Dim eDim = Dim::of(1, 1, -3, -1), hDim = Dim::of(-1, 0, 0, 1), sDim = Dim::of(0, 1, -3);
            using FieldsAt = std::function<void(PointEvaluator&, std::complex<double>*, std::complex<double>*, bool*)>;
            FieldsAt at;
            if (modes)
                at = [f](PointEvaluator& e, std::complex<double>* E, std::complex<double>* H, bool* ok) {
                    const detail::ModeFields m = detail::modeFieldsAt(e, f);
                    for (int k = 0; k < 3; ++k) {
                        E[k] = m.E[k];
                        H[k] = m.H[k];
                    }
                    *ok = m.defined;
                };
            else
                at = [f](PointEvaluator& e, std::complex<double>* E, std::complex<double>* H, bool* ok) {
                    const detail::WaveFields w = detail::waveFieldsAt(e, f);
                    for (int k = 0; k < 3; ++k) {
                        E[k] = w.E[k];
                        H[k] = w.H[k];
                    }
                    *ok = w.defined;
                };
            const char* axes[3] = {"x", "y", "z"};
            for (int k = 0; k < 3; ++k) {
                const QString c = QString::fromLatin1(axes[k]);
                for (int which = 0; which < 2; ++which) {
                    const bool e = which == 0;
                    const QString name = p + (e ? QStringLiteral("E") : QStringLiteral("H")) + c;
                    auto part = [at, k, e](PointEvaluator& ev, bool imag) {
                        std::complex<double> E[3], H[3];
                        bool ok = false;
                        at(ev, E, H, &ok);
                        if (!ok) return NaN;
                        const std::complex<double> v = e ? E[k] : H[k];
                        return imag ? v.imag() : v.real();
                    };
                    define(name, e ? eDim : hDim,
                           tr("%1 field, %2 component (its real part: at a phase of 0)").arg(e ? tr("electric") : tr("magnetic"), c), K::Derived, f,
                           [part](PointEvaluator& ev) { return part(ev, false); });
                    define(name + im, e ? eDim : hDim, tr("%1 field, %2 component, imaginary part").arg(e ? tr("electric") : tr("magnetic"), c),
                           K::Derived, f, [part](PointEvaluator& ev) { return part(ev, true); });
                }
            }
            for (int which = 0; which < 2; ++which) {
                const bool e = which == 0;
                define(p + (e ? QStringLiteral("normE") : QStringLiteral("normH")), e ? eDim : hDim,
                       tr("%1 field, norm (its amplitude)").arg(e ? tr("electric") : tr("magnetic")), K::Derived, f, [at, e](PointEvaluator& ev) {
                           std::complex<double> E[3], H[3];
                           bool ok = false;
                           at(ev, E, H, &ok);
                           if (!ok) return NaN;
                           const std::complex<double>* v = e ? E : H;
                           return std::sqrt(std::norm(v[0]) + std::norm(v[1]) + std::norm(v[2]));
                       });
            }
            // The power flow, its time average: ½ Re(E × H*).
            for (int k = 0; k < 3; ++k) {
                const QString c = QString::fromLatin1(axes[k]);
                define(p + QStringLiteral("S") + c, sDim, tr("power flow, %1 component (a time average)").arg(c), K::Derived, f,
                       [at, k](PointEvaluator& ev) {
                           std::complex<double> E[3], H[3];
                           bool ok = false;
                           at(ev, E, H, &ok);
                           if (!ok) return NaN;
                           const int a = (k + 1) % 3, b = (k + 2) % 3;
                           return 0.5 * (E[a] * std::conj(H[b]) - E[b] * std::conj(H[a])).real();
                       });
            }
            define(p + QStringLiteral("normS"), sDim, tr("power flow, norm"), K::Derived, f, [at](PointEvaluator& ev) {
                std::complex<double> E[3], H[3];
                bool ok = false;
                at(ev, E, H, &ok);
                if (!ok) return NaN;
                double s2 = 0;
                for (int k = 0; k < 3; ++k) {
                    const int a = (k + 1) % 3, b = (k + 2) % 3;
                    const double v = 0.5 * (E[a] * std::conj(H[b]) - E[b] * std::conj(H[a])).real();
                    s2 += v * v;
                }
                return std::sqrt(s2);
            });
            if (modes) {
                // What a mode carrying 1 W absorbs, per volume (W/m³): all of it,
                // ½ ω ε0 Σ -Im εk |Ek|²; across a gap - the media's κ and a direct
                // gap's, the electron-hole pairs a photodiode collects -, ω ε0 n κ |E|².
                const Dim qDim = Dim::of(-1, 1, -3), perMetre = Dim::of(-1);   // (W/m³)
                define(p + QStringLiteral("Qh"), qDim, tr("power absorbed per volume, the mode carrying 1 W"), K::Derived, f, [f](PointEvaluator& e) {
                    const detail::MediumAt m = detail::modeMediumAt(e, f);
                    const detail::ModeFields mf = detail::modeFieldsAt(e, f);
                    if (!m.defined || !mf.defined) return NaN;
                    // Eᴴ ε'' E (ε'' Hermitian: real).
                    std::complex<double> q = 0;
                    for (int i = 0; i < 3; ++i)
                        for (int j = 0; j < 3; ++j) q += std::conj(mf.E[i]) * m.lossEps[i][j] * mf.E[j];
                    return 0.5 * m.omega * detail::Eps0 * q.real();
                });
                define(p + QStringLiteral("Qgap"), qDim,
                       tr("power absorbed per volume across a gap (the media's κ and a direct gap's, not the free carriers'), the mode "
                          "carrying 1 W: the electron-hole pairs made, times ħω"),
                       K::Derived, f, [f](PointEvaluator& e) {
                           const detail::MediumAt m = detail::modeMediumAt(e, f);
                           const detail::ModeFields mf = detail::modeFieldsAt(e, f);
                           if (!m.defined || !mf.defined) return NaN;
                           return m.omega * detail::Eps0 * m.n * m.kappaGap * (std::norm(mf.E[0]) + std::norm(mf.E[1]) + std::norm(mf.E[2]));
                       });
                define(p + QStringLiteral("alphagap"), perMetre, tr("absorption coefficient across a gap, 4πκ/λ (the power's)"), K::Derived, f,
                       [f](PointEvaluator& e) {
                           const detail::MediumAt m = detail::modeMediumAt(e, f);
                           return m.defined ? 2 * m.omega / 299792458.0 * m.kappaGap : NaN;
                       });
                define(p + QStringLiteral("dncarriers"), Dim(),
                       tr("the free carriers' index change: their plasma dispersion and band filling (the wave feature's)"), K::Derived, f,
                       [f](PointEvaluator& e) {
                           const detail::MediumAt m = detail::modeMediumAt(e, f);
                           return m.defined ? m.dnCarriers : NaN;
                       });
                define(p + QStringLiteral("alphacarriers"), perMetre,
                       tr("the free carriers' absorption coefficient, less what band filling bleaches (the power's)"), K::Derived, f,
                       [f](PointEvaluator& e) {
                           const detail::MediumAt m = detail::modeMediumAt(e, f);
                           return m.defined ? m.alphaCarriers : NaN;
                       });
                for (int pol = 0; pol < 2; ++pol) {
                    const QString which = pol == 0 ? QStringLiteral("TE") : QStringLiteral("TM");
                    define(p + QStringLiteral("dnqw") + which, Dim(),
                           tr("quantum wells' index change from F0 (the wave feature's Quantum Wells' Absorption), %1").arg(which), K::Derived, f,
                           [f, pol](PointEvaluator& e) {
                               const detail::MediumAt m = detail::modeMediumAt(e, f);
                               return m.defined ? m.dnWells[pol] : NaN;
                           });
                    define(p + QStringLiteral("alphaqw") + which, perMetre, tr("quantum wells' absorption coefficient at the field there, %1").arg(which),
                           K::Derived, f, [f, pol](PointEvaluator& e) {
                               const detail::MediumAt m = detail::modeMediumAt(e, f);
                               return m.defined ? m.alphaWells[pol] : NaN;
                           });
                }
                define(p + QStringLiteral("dalphaEA"), perMetre,
                       tr("what the field adds to a direct gap's absorption coefficient (the Franz-Keldysh effect)"), K::Derived, f,
                       [f](PointEvaluator& e) {
                           const detail::MediumAt m = detail::modeMediumAt(e, f);
                           return m.defined ? 2 * m.omega / 299792458.0 * (m.kappaEA - m.kappaEA0) : NaN;
                       });
            }
            if (!modes) {
                component(p + field.variable, field.dim, tr("the field out of the plane%1").arg(tr(" (its real part)")), K::Value, f, 0);
                component(p + field.variable + im, field.dim, tr("the field out of the plane, its imaginary part"), K::Value, f, 1);
            }
            coefficient(p + QStringLiteral("n"), Dim(), tr("refractive index (as given)"), f, QString());
            continue;
        }
        if (field.type == QLatin1String("rays")) {
            component(p + QStringLiteral("Q"), Dim::of(-1, 1, -3), tr("power absorbed from the rays, per volume"), K::Value, f, 0);
            coefficient(p + QStringLiteral("n"), Dim(), tr("refractive index"), f, QString());
            continue;
        }
        if (field.type == QLatin1String("pde")) {
            // Each variable (and rate) by its own name and with the tag; its
            // gradient; along a line, from the line's values.
            const Dim length = Dim::length(), time = Dim::of(0, 0, 1);
            for (int c = 0; c < int(field.components.size()); ++c) {
                const QString name = field.components[c];
                const bool rate = c >= field.pdeVars;
                const Dim dim = rate ? field.dim / time : field.dim;
                const QString what = rate ? tr("the rate of %1, ∂%1/∂t").arg(field.components[c - field.pdeVars]) : tr("dependent variable %1").arg(name);
                if (field.line) {
                    auto at = [f, c](PointEvaluator& e, int part) {
                        double u = NaN, us = NaN;
                        detail::pdeLineAt(e, f, c, &u, &us);
                        if (part == 0) return u;
                        if (part == 3) return us;
                        // The gradient along the line's direction.
                        const Field& fl = e.solution().fields()[std::size_t(f)];
                        if (!fl.fixed || fl.fixed->size() < 5) return NaN;
                        const std::vector<double>& fx = *fl.fixed;
                        const double dx = fx[3] - fx[1], dy = fx[4] - fx[2], L = std::hypot(dx, dy);
                        return L > 0 ? us * (part == 1 ? dx : dy) / L : NaN;
                    };
                    for (const QString& n : {p + name, name}) {
                        define(n, dim, what, K::Derived, f, [at](PointEvaluator& e) { return at(e, 0); });
                        define(n + QLatin1Char('x'), dim / length, tr("%1's derivative in x").arg(name), K::Derived, f,
                               [at](PointEvaluator& e) { return at(e, 1); });
                        define(n + QLatin1Char('y'), dim / length, tr("%1's derivative in y").arg(name), K::Derived, f,
                               [at](PointEvaluator& e) { return at(e, 2); });
                        define(n + QLatin1Char('s'), dim / length, tr("%1's derivative along the line").arg(name), K::Derived, f,
                               [at](PointEvaluator& e) { return at(e, 3); });
                    }
                } else {
                    for (const QString& n : {p + name, name}) {
                        component(n, dim, what, K::Value, f, c);
                        component(n + QLatin1Char('x'), dim / length, tr("%1's derivative in x").arg(name), K::GradX, f, c);
                        component(n + QLatin1Char('y'), dim / length, tr("%1's derivative in y").arg(name), K::GradY, f, c);
                    }
                }
            }
            continue;
        }
        if (field.type == QLatin1String("quantum")) {
            const Dim energy = Dim::of(2, 1, -2);
            const Dim density = field.line ? Dim::of(-1) : axisymmetric ? Dim::of(-3) : Dim::of(-2);
            auto st = [f](PointEvaluator& e) { return detail::quantumAt(e, f); };
            const QString carriers[3] = {QStringLiteral("e"), QStringLiteral("hh"), QStringLiteral("lh")};
            const QString names[3] = {tr("electron"), tr("heavy hole"), tr("light hole")};
            for (int c = 0; c < 3; ++c) {
                const QString n = carriers[c];
                define(p + QStringLiteral("psi_") + n, Dim(), tr("the %1 state's wavefunction, its largest 1").arg(names[c]), K::Derived, f,
                       [st, c](PointEvaluator& e) {
                           const detail::QuantumState q = st(e);
                           return q.defined && q.peak[c] > 0 ? q.psi[c] / std::sqrt(q.peak[c]) : NaN;
                       });
                define(p + QStringLiteral("P_") + n, density, tr("the %1 state's probability density |ψ|²").arg(names[c]), K::Derived, f,
                       [st, c](PointEvaluator& e) {
                           const detail::QuantumState q = st(e);
                           return q.defined ? q.psi[c] * q.psi[c] : NaN;
                       });
                // A band diagram's picture: the state's level, its |ψ|² on it
                // (a hole's hanging down).
                define(p + QStringLiteral("wave_") + n, energy, tr("the %1 state's energy and its |ψ|² drawn on it").arg(names[c]), K::Derived,
                       f, [st, c](PointEvaluator& e) {
                           const detail::QuantumState q = st(e);
                           if (!q.defined || !(q.peak[c] > 0)) return NaN;
                           return q.E[c] + (c == 0 ? 1 : -1) * q.drawn * q.psi[c] * q.psi[c] / q.peak[c];
                       });
            }
            define(p + QStringLiteral("Ec"), energy, tr("conduction band edge"), K::Derived, f, [st](PointEvaluator& e) { return st(e).Ec; });
            define(p + QStringLiteral("Ehh"), energy, tr("heavy holes' band edge"), K::Derived, f, [st](PointEvaluator& e) { return st(e).Ehh; });
            define(p + QStringLiteral("Elh"), energy, tr("light holes' band edge"), K::Derived, f, [st](PointEvaluator& e) { return st(e).Elh; });
            define(p + QStringLiteral("Ev"), energy, tr("valence band edge: the heavy and light holes' higher"), K::Derived, f, [st](PointEvaluator& e) {
                const detail::QuantumState q = st(e);
                return std::max(q.Ehh, q.Elh);
            });
            define(p + QStringLiteral("me"), Dim(), tr("electron effective mass (m0)"), K::Derived, f, [st](PointEvaluator& e) { return st(e).me; });
            define(p + QStringLiteral("mhh"), Dim(), tr("heavy hole mass along the growth axis (m0)"), K::Derived, f,
                   [st](PointEvaluator& e) { return st(e).mhh; });
            define(p + QStringLiteral("mlh"), Dim(), tr("light hole mass along the growth axis (m0)"), K::Derived, f,
                   [st](PointEvaluator& e) { return st(e).mlh; });
            define(p + QStringLiteral("strain"), Dim(), tr("strain in the plane of the layers: (a_substrate - a)/a"), K::Derived, f,
                   [st](PointEvaluator& e) { return st(e).strain; });
            component(p + QStringLiteral("n"), Dim::of(-3), tr("electrons in the states found, filled to the Fermi level given"), K::Value, f, 3);
            component(p + QStringLiteral("p"), Dim::of(-3), tr("holes in the states found, filled to the Fermi level given"), K::Value, f, 4);
            continue;
        }
        if (field.type == QLatin1String("semiconductor")) {
            const Dim conc = Dim::of(-3), energy = Dim::of(2, 1, -2), rate = Dim::of(-3, 0, -1), mobility = Dim::of(0, -1, 2, 1);
            component(p + QStringLiteral("V"), Dim::voltage(), tr("electric potential (the intrinsic level's: Ei = -qV)"), K::Value, f, 0);
            component(QStringLiteral("V"), Dim::voltage(), tr("electric potential (%1)").arg(field.tag), K::Value, f, 0);
            component(p + QStringLiteral("Nd"), conc, tr("donor concentration"), K::Value, f, 3);
            component(p + QStringLiteral("Na"), conc, tr("acceptor concentration"), K::Value, f, 4);
            const int sd = component(p + QStringLiteral("Nd"), conc, QString(), K::Value, f, 3);
            const int sa = component(p + QStringLiteral("Na"), conc, QString(), K::Value, f, 4);
            define(p + QStringLiteral("Ndop"), conc, tr("net doping: donors less acceptors"), K::Derived, f,
                   [sd, sa](PointEvaluator& e) { return e.value(sd) - e.value(sa); });
            auto st = [f](PointEvaluator& e) { return detail::semiconductorAt(e, f); };
            auto semi = [st](double (*get)(const detail::SemiconductorState&)) {
                return [st, get](PointEvaluator& e) {
                    const detail::SemiconductorState s = st(e);
                    return s.semiconductor ? get(s) : NaN;
                };
            };
            define(p + QStringLiteral("n"), conc, tr("electron concentration"), K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.n; }));
            define(p + QStringLiteral("p"), conc, tr("hole concentration"), K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.p; }));
            define(p + QStringLiteral("ni"), conc, tr("intrinsic carrier concentration"), K::Derived, f,
                   semi([](const detail::SemiconductorState& s) { return s.ni; }));
            define(p + QStringLiteral("Ex"), efield, tr("electric field, x component"), K::Derived, f, [f](PointEvaluator& e) {
                double u = 0, gx = 0, gy = 0;
                e.component(f, 0, u, gx, gy);
                return -gx;
            });
            define(p + QStringLiteral("Ey"), efield, tr("electric field, y component"), K::Derived, f, [f](PointEvaluator& e) {
                double u = 0, gx = 0, gy = 0;
                e.component(f, 0, u, gx, gy);
                return -gy;
            });
            define(p + QStringLiteral("normE"), efield, tr("electric field, norm"), K::Derived, f, [f](PointEvaluator& e) {
                double u = 0, gx = 0, gy = 0;
                e.component(f, 0, u, gx, gy);
                return std::hypot(gx, gy);
            });
            define(p + QStringLiteral("rho"), Dim::of(-3, 0, 1, 1), tr("space charge density: q (p - n + Nd⁺ - Na⁻)"), K::Derived, f,
                   [st, sd, sa](PointEvaluator& e) {
                       const detail::SemiconductorState s = st(e);
                       return s.semiconductor ? 1.602176634e-19 * (s.p - s.n + s.donors(e.value(sd)) - s.acceptors(e.value(sa))) : 0.0;
                   });
            define(p + QStringLiteral("Ndi"), conc, tr("ionized donors Nd⁺ (all of them unless ionized in part)"), K::Derived, f,
                   [st, sd](PointEvaluator& e) {
                       const detail::SemiconductorState s = st(e);
                       return s.semiconductor ? s.donors(e.value(sd)) : NaN;
                   });
            define(p + QStringLiteral("Nai"), conc, tr("ionized acceptors Na⁻ (all of them unless ionized in part)"), K::Derived, f,
                   [st, sa](PointEvaluator& e) {
                       const detail::SemiconductorState s = st(e);
                       return s.semiconductor ? s.acceptors(e.value(sa)) : NaN;
                   });
            // Band energies (J; shown in eV): Ei = -q (V + δ) - δ each
            // semiconductor's offset across a heterojunction -, Ec = Ei + (Ec - Ei).
            const double q = 1.602176634e-19;
            define(p + QStringLiteral("Ei"), energy, tr("intrinsic level"), K::Derived, f, [st, q](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? -q * (s.V + s.delta) : NaN;
            });
            define(p + QStringLiteral("Ec"), energy, tr("conduction band edge"), K::Derived, f, [st, q](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? -q * (s.V + s.delta) + s.dEc : NaN;
            });
            define(p + QStringLiteral("Ev"), energy, tr("valence band edge"), K::Derived, f, [st, q](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? -q * (s.V + s.delta) + s.dEc - s.Eg : NaN;
            });
            define(p + QStringLiteral("Efn"), energy, tr("electrons' quasi-Fermi level"), K::Derived, f, [st, q](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? -q * s.phin : NaN;
            });
            define(p + QStringLiteral("Efp"), energy, tr("holes' quasi-Fermi level"), K::Derived, f, [st, q](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? -q * s.phip : NaN;
            });
            define(p + QStringLiteral("phin"), Dim::voltage(), tr("electrons' quasi-Fermi potential"), K::Derived, f, [st](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? s.phin : NaN;
            });
            define(p + QStringLiteral("phip"), Dim::voltage(), tr("holes' quasi-Fermi potential"), K::Derived, f, [st](PointEvaluator& e) {
                const detail::SemiconductorState s = st(e);
                return s.semiconductor ? s.phip : NaN;
            });
            struct Cur {
                const char* name;
                QString what;
                int kind;   // 0 electrons', 1 holes', 2 both
                int axis;   // 0 x, 1 y, 2 norm
            };
            const Cur currents[] = {
                {"Jnx", tr("electron current density, x component"), 0, 0}, {"Jny", tr("electron current density, y component"), 0, 1},
                {"normJn", tr("electron current density, norm"), 0, 2},     {"Jpx", tr("hole current density, x component"), 1, 0},
                {"Jpy", tr("hole current density, y component"), 1, 1},     {"normJp", tr("hole current density, norm"), 1, 2},
                {"Jx", tr("current density, x component"), 2, 0},           {"Jy", tr("current density, y component"), 2, 1},
                {"normJ", tr("current density, norm"), 2, 2},
            };
            for (const Cur& c : currents) {
                const int kind = c.kind, axis = c.axis;
                define(p + QString::fromLatin1(c.name), jfield, c.what, K::Derived, f, [st, kind, axis](PointEvaluator& e) {
                    const detail::SemiconductorState s = st(e);
                    if (!s.semiconductor) return NaN;
                    double v[2];
                    for (int k = 0; k < 2; ++k) v[k] = kind == 0 ? s.Jn[k] : kind == 1 ? s.Jp[k] : s.Jn[k] + s.Jp[k];
                    return axis == 2 ? std::hypot(v[0], v[1]) : v[axis];
                });
            }
            define(p + QStringLiteral("R"), rate, tr("net recombination rate"), K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.R; }));
            // A laser's (Lasing): its material gain and stimulated rate at each
            // node of its gain region, linear between - nought in the other
            // domains' elements (a barrier's element took the well's nodes'
            // values: semi.Rst over every domain 9 times the stimulated
            // current, a gain inside the barriers - the update check of
            // 110e8b9).
            {
                if (field.lasing) {
                    auto nodal = [f, on = field.gainOn](int block) {
                        return [f, block, on](PointEvaluator& e) {
                            const Field& fl = e.solution().fields()[std::size_t(f)];
                            const int t = e.triangle();
                            const std::size_t n = std::size_t(fl.space->size());
                            if (t < 0 || fl.values.size() < 9 * n + 1) return NaN;
                            const int d = e.solution().mesh().domain[std::size_t(t)];
                            if (d < 0 || std::size_t(d) >= on.size() || !on[std::size_t(d)]) return 0.0;
                            const int* dof = fl.space->dofs(t);
                            const double w[3] = {1 - e.xi() - e.eta(), e.xi(), e.eta()};
                            double v = 0;
                            for (int k = 0; k < 3; ++k) v += w[k] * fl.values[std::size_t(block) * n + std::size_t(dof[k])];
                            return v;
                        };
                    };
                    define(p + QStringLiteral("gain"), Dim::of(-1), tr("the laser's material gain (1/m: unit 1/cm) on its gain region"), K::Derived, f, nodal(7));
                    define(p + QStringLiteral("Rst"), rate, tr("the laser's stimulated recombination rate, S v g Π per volume"), K::Derived, f, nodal(8));
                }
            }
            define(p + QStringLiteral("taun"), Dim::of(0, 0, 1), tr("electrons' SRH lifetime: by doping, over 1 + Γ with trap-assisted tunnelling"),
                   K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.taun; }));
            define(p + QStringLiteral("taup"), Dim::of(0, 0, 1), tr("holes' SRH lifetime: by doping, over 1 + Γ with trap-assisted tunnelling"),
                   K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.taup; }));
            define(p + QStringLiteral("mun"), mobility, tr("electron mobility"), K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.mun; }));
            // The heat the carriers and the light leave: the carriers' Joule
            // heat as solved (each edge's current times its quasi-Fermi
            // potential's drop, by triangle), the pairs' recombination's, q R
            // (φp - φn), and the light's, its pairs' energy as made less q G
            // (φp - φn) - a heat physics' source.
            define(p + QStringLiteral("H"), Dim::of(-1, 1, -3),
                   tr("heat the carriers and the light leave: the Joule heat, J·∇φ of each carrier, q R (φp - φn), and the "
                      "light's (semi.Hlight) - its integral the contacts' I V and the power absorbed, semi.Pabs"),
                   K::Derived, f,
                   semi([](const detail::SemiconductorState& s) { return std::isfinite(s.heat) ? s.heat : s.joule + 1.602176634e-19 * s.R * (s.phip - s.phin); }));
            define(p + QStringLiteral("Tn"), Dim::temperature(),
                   tr("the electrons' temperature: hot carriers' energy balance (the Mobility Model's driving force), else the physics' T"),
                   K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.Tn; }));
            define(p + QStringLiteral("Tp"), Dim::temperature(), tr("the holes' temperature: hot carriers' energy balance, else the physics' T"),
                   K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.Tp; }));
            define(p + QStringLiteral("Hlight"), Dim::of(-1, 1, -3),
                   tr("the light's heat: the energy its pairs are made with (ħω/η each for a mode's light) less what they carry, "
                      "q G (φp - φn) - their excess over the gap as they cool, at once"),
                   K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.lightHeat; }));
            define(p + QStringLiteral("mup"), mobility, tr("hole mobility"), K::Derived, f, semi([](const detail::SemiconductorState& s) { return s.mup; }));
            // (Where an avalanche makes its pairs: the triangle's, as solved.)
            define(p + QStringLiteral("Gion"), Dim::of(-3, 0, -1),
                   tr("impact ionization's pairs per volume and time, (αn |Jn| + αp |Jp|)/q at the triangle's field"), K::Derived, f,
                   semi([](const detail::SemiconductorState& s) { return s.Gion; }));
            coefficient(p + QStringLiteral("epsr"), Dim(), tr("relative permittivity"), f, QString());
            continue;
        }
        if (field.type == QLatin1String("acoustics")) {
            const QString a = axisymmetric ? QStringLiteral("r") : QStringLiteral("x"), b = axisymmetric ? QStringLiteral("z") : QStringLiteral("y");
            const Dim velocity = Dim::of(1, 0, -1), intensity = Dim::of(0, 1, -3), gradient = Dim::of(-2, 1, -2);
            const int pr = component(p + QStringLiteral("p"), pressure, tr("acoustic pressure, its real part (its amplitude in phase; in time p)"), K::Value, f, 0);
            const int pi = component(p + QStringLiteral("p_im"), pressure, tr("acoustic pressure, its imaginary part (nought in time)"), K::Value, f, 1);
            component(p + QStringLiteral("pt"), Dim::of(-1, 1, -3), tr("acoustic pressure's rate ∂p/∂t (in time; nought in the frequency domain)"), K::Value,
                      f, 2);
            const int gr[2] = {component(p + QStringLiteral("dpdx"), gradient, tr("acoustic pressure's derivative in %1").arg(a), K::GradX, f, 0),
                               component(p + QStringLiteral("dpdy"), gradient, tr("acoustic pressure's derivative in %1").arg(b), K::GradY, f, 0)};
            const int gi[2] = {component(p + QStringLiteral("dpdx_im"), gradient, tr("its imaginary part's derivative in %1").arg(a), K::GradX, f, 1),
                               component(p + QStringLiteral("dpdy_im"), gradient, tr("its imaginary part's derivative in %1").arg(b), K::GradY, f, 1)};
            const int rho = coefficient(p + QStringLiteral("rho"), Dim::of(-3, 1), tr("density"), f, QStringLiteral("rho"));
            coefficient(p + QStringLiteral("c"), velocity, tr("speed of sound"), f, QStringLiteral("cs"));
            coefficient(p + QStringLiteral("eta"), Dim(), tr("loss factor"), f, QStringLiteral("eta"));
            const int pabs = define(p + QStringLiteral("pabs"), pressure, tr("acoustic pressure's amplitude |p|"), K::Derived, f,
                                    [pr, pi](PointEvaluator& e) { return std::hypot(e.value(pr), e.value(pi)); });
            define(p + QStringLiteral("Lp"), Dim(), tr("sound pressure level, 20 log10(prms / 20 µPa) (dB)"), K::Derived, f, [pabs](PointEvaluator& e) {
                const double v = e.value(pabs);
                return v > 0 ? 20 * std::log10(v / std::sqrt(2.0) / 20e-6) : NaN;
            });
            // v = -∇p/(jωρ) = j ∇p/(ωρ): its real part -∇p_im/(ωρ), its
            // imaginary part ∇p/(ωρ). In time -∇P/ρ, P = ∫ p dt (its fourth
            // component), the imaginary part nought.
            int v[2][2];
            for (int k = 0; k < 2; ++k) {
                const int g = gr[k], h = gi[k];
                const QString c = k == 0 ? QStringLiteral("x") : QStringLiteral("y"), along = k == 0 ? a : b;
                v[k][0] = define(p + QStringLiteral("v") + c, velocity, tr("particle velocity, %1 component (its real part)").arg(along), K::Derived, f,
                                 [h, rho, f, k](PointEvaluator& e) {
                                     const double w = 2 * M_PI * e.frequency();
                                     if (w > 0) return -e.value(h) / (w * e.value(rho));
                                     double P, gx, gy;
                                     e.component(f, 3, P, gx, gy);
                                     return -(k == 0 ? gx : gy) / e.value(rho);
                                 });
                v[k][1] = define(p + QStringLiteral("v") + c + QStringLiteral("_im"), velocity, tr("particle velocity, %1 component, its imaginary part").arg(along),
                                 K::Derived, f, [g, rho](PointEvaluator& e) {
                                     const double w = 2 * M_PI * e.frequency();
                                     return w > 0 ? e.value(g) / (w * e.value(rho)) : 0.0;
                                 });
            }
            for (int k = 0; k < 2; ++k) {
                const int vr = v[k][0], vi = v[k][1];
                define(p + QStringLiteral("I") + (k == 0 ? QStringLiteral("x") : QStringLiteral("y")), intensity,
                       tr("sound intensity, %1 component: ½ Re(p v*), its time average (in time p v now)").arg(k == 0 ? a : b), K::Derived, f,
                       [pr, pi, vr, vi](PointEvaluator& e) {
                           const double pv = e.value(pr) * e.value(vr);
                           return e.frequency() > 0 ? 0.5 * (pv + e.value(pi) * e.value(vi)) : pv;
                       });
            }
            const int vx = v[0][0], vxi = v[0][1], vy = v[1][0], vyi = v[1][1];
            define(p + QStringLiteral("vabs"), velocity, tr("particle velocity's amplitude"), K::Derived, f, [vx, vxi, vy, vyi](PointEvaluator& e) {
                return std::sqrt(e.value(vx) * e.value(vx) + e.value(vxi) * e.value(vxi) + e.value(vy) * e.value(vy) + e.value(vyi) * e.value(vyi));
            });
            continue;
        }
        if (field.type == QLatin1String("eme")) {
            // Its field out of the plane, built from its cells' modes: its
            // real and imaginary parts, its amplitude.
            const bool h = field.variable == QLatin1String("Hz");
            const QString what = h ? tr("magnetic field out of the plane") : tr("electric field out of the plane");
            const int re = component(p + field.variable, field.dim, tr("%1, its real part").arg(what), K::Value, f, 0);
            const int im = component(p + field.variable + QStringLiteral("_im"), field.dim, tr("%1, its imaginary part").arg(what), K::Value, f, 1);
            define(p + (h ? QStringLiteral("normH") : QStringLiteral("normE")), field.dim, tr("%1, its amplitude").arg(what), K::Derived, f,
                   [re, im](PointEvaluator& e) { return std::hypot(e.value(re), e.value(im)); });
            define(field.variable, field.dim, tr("%1 (%2), its real part").arg(what, field.tag), K::Value, f, {});
            continue;
        }
        if (field.type == QLatin1String("nernstplanck")) {
            // Its species' concentrations, the potential and field; each
            // species' flux -D (∇c + z c ∇V/VT) + u c (its domain's D and z,
            // its element's edges' fluxes), the charge F Σ z c and the
            // current F Σ z J.
            const int ns = int(field.components.size()) - 1;
            const Dim conc = Dim::of(-3, 0, 0, 0, 0, 1), flux = Dim::of(-2, 0, -1, 0, 0, 1), jDim = Dim::of(-2, 0, 0, 1);
            const double F = 96485.33212;
            component(p + QStringLiteral("V"), Dim::voltage(), tr("electric potential (%1)").arg(field.tag), K::Value, f, ns);
            define(p + QStringLiteral("Ex"), efield, tr("electric field, x component"), K::Derived, f, [f, ns](PointEvaluator& e) {
                double v, gx, gy;
                e.component(f, ns, v, gx, gy);
                return -gx;
            });
            define(p + QStringLiteral("Ey"), efield, tr("electric field, y component"), K::Derived, f, [f, ns](PointEvaluator& e) {
                double v, gx, gy;
                e.component(f, ns, v, gx, gy);
                return -gy;
            });
            define(p + QStringLiteral("normE"), efield, tr("electric field, norm"), K::Derived, f, [f, ns](PointEvaluator& e) {
                double v, gx, gy;
                e.component(f, ns, v, gx, gy);
                return std::hypot(gx, gy);
            });
            // (A species' flux at the point: its D, z there, VT and the velocity.)
            auto fluxOf = [f, ns](PointEvaluator& e, int k, const QString& name, double* jx, double* jy) {
                const double D = e.coefficient(f, QStringLiteral("D_") + name), z = e.coefficient(f, QStringLiteral("z_") + name);
                const double vt = e.coefficient(f, QStringLiteral("VT"));
                double ux = e.coefficient(f, QStringLiteral("ux")), uy = e.coefficient(f, QStringLiteral("uy"));
                if (!std::isfinite(ux)) ux = 0;
                if (!std::isfinite(uy)) uy = 0;
                nernstPlanckFlux(e, f, k, ns, D, z, vt, ux, uy, jx, jy);
            };
            for (int k = 0; k < ns; ++k) {
                const QString name = field.components[k];
                component(p + name, conc, tr("concentration of %1").arg(name), K::Value, f, k);
                define(p + QStringLiteral("Jx_") + name, flux, tr("flux of %1, x component").arg(name), K::Derived, f, [fluxOf, k, name](PointEvaluator& e) {
                    double jx, jy;
                    fluxOf(e, k, name, &jx, &jy);
                    return jx;
                });
                define(p + QStringLiteral("Jy_") + name, flux, tr("flux of %1, y component").arg(name), K::Derived, f, [fluxOf, k, name](PointEvaluator& e) {
                    double jx, jy;
                    fluxOf(e, k, name, &jx, &jy);
                    return jy;
                });
                define(p + QStringLiteral("normJ_") + name, flux, tr("flux of %1, norm").arg(name), K::Derived, f, [fluxOf, k, name](PointEvaluator& e) {
                    double jx, jy;
                    fluxOf(e, k, name, &jx, &jy);
                    return std::hypot(jx, jy);
                });
            }
            const QStringList names = field.components.mid(0, ns);
            define(p + QStringLiteral("rho"), Dim::of(-3, 0, 1, 1), tr("the species' charge density, F Σ z c"), K::Derived, f,
                   [f, names, F](PointEvaluator& e) {
                       double rho = 0;
                       for (int k = 0; k < int(names.size()); ++k) {
                           double c, cx, cy;
                           e.component(f, k, c, cx, cy);
                           rho += F * e.coefficient(f, QStringLiteral("z_") + names[k]) * c;
                       }
                       return rho;
                   });
            for (int axis = 0; axis < 3; ++axis) {
                const QString what = axis == 0 ? tr("current density, x component (F Σ z J)") : axis == 1 ? tr("current density, y component (F Σ z J)")
                                                                                                     : tr("current density, norm (F Σ z J)");
                define(p + (axis == 0 ? QStringLiteral("Ix") : axis == 1 ? QStringLiteral("Iy") : QStringLiteral("normI")), jDim, what, K::Derived, f,
                       [f, fluxOf, names, F, axis](PointEvaluator& e) {
                           double ix = 0, iy = 0;
                           for (int k = 0; k < int(names.size()); ++k) {
                               double jx, jy;
                               fluxOf(e, k, names[k], &jx, &jy);
                               const double z = e.coefficient(f, QStringLiteral("z_") + names[k]);
                               ix += F * z * jx;
                               iy += F * z * jy;
                           }
                           return axis == 0 ? ix : axis == 1 ? iy : std::hypot(ix, iy);
                       });
            }
            coefficient(p + QStringLiteral("epsr"), Dim(), tr("relative permittivity"), f, QString());
            continue;
        }
        if (field.type == QLatin1String("magnetic")) {
            const QString A = field.variable;
            const QString im = QStringLiteral("_im");
            const QString inFrequency = tr(" (in the frequency domain, its real part)");
            const Dim bDim = Dim::of(0, 1, -2, -1), hDim = Dim::of(-1, 0, 0, 1), jDim = Dim::of(-2, 0, 0, 1);
            const QString along = axisymmetric ? tr("round the axis") : tr("out of the plane");
            component(p + A, field.dim, tr("magnetic vector potential, %1%2").arg(along, inFrequency), K::Value, f, 0);
            component(A, field.dim, tr("magnetic vector potential (%1)").arg(field.tag), K::Value, f, 0);
            component(p + A + im, field.dim, tr("magnetic vector potential, its imaginary part"), K::Value, f, 1);
            component(p + A + QLatin1Char('t'), Dim::of(1, 1, -3, -1), tr("magnetic vector potential's rate of change ∂A/∂t (in time; nought otherwise)"), K::Value, f, 2);
            const bool axi = axisymmetric;
            auto st = [f, axi](PointEvaluator& e) { return magneticAt(e, f, axi); };
            const QString b0 = axi ? QStringLiteral("r") : QStringLiteral("x"), b1 = axi ? QStringLiteral("z") : QStringLiteral("y");
            for (int k = 0; k < 2; ++k) {
                const QString c = k == 0 ? b0 : b1;
                define(p + QStringLiteral("B") + c, bDim, tr("magnetic flux density, %1 component").arg(c), K::Derived, f,
                       [st, k](PointEvaluator& e) { return st(e).B[k][0]; });
                define(p + QStringLiteral("B") + c + im, bDim, tr("magnetic flux density, %1 component, imaginary part").arg(c), K::Derived, f,
                       [st, k](PointEvaluator& e) { return st(e).B[k][1]; });
                define(p + QStringLiteral("H") + c, hDim, tr("magnetic field, %1 component").arg(c), K::Derived, f,
                       [st, k](PointEvaluator& e) { return st(e).H[k][0]; });
                define(p + QStringLiteral("H") + c + im, hDim, tr("magnetic field, %1 component, imaginary part").arg(c), K::Derived, f,
                       [st, k](PointEvaluator& e) { return st(e).H[k][1]; });
            }
            define(p + QStringLiteral("normB"), bDim, tr("magnetic flux density, norm (its amplitude in the frequency domain)"), K::Derived, f,
                   [st](PointEvaluator& e) {
                       const MagneticState m = st(e);
                       return std::sqrt(m.B[0][0] * m.B[0][0] + m.B[0][1] * m.B[0][1] + m.B[1][0] * m.B[1][0] + m.B[1][1] * m.B[1][1]);
                   });
            define(p + QStringLiteral("normH"), hDim, tr("magnetic field, norm (its amplitude)"), K::Derived, f, [st](PointEvaluator& e) {
                const MagneticState m = st(e);
                return std::sqrt(m.H[0][0] * m.H[0][0] + m.H[0][1] * m.H[0][1] + m.H[1][0] * m.H[1][0] + m.H[1][1] * m.H[1][1]);
            });
            const QString J = axi ? QStringLiteral("Jphi") : QStringLiteral("Jz");
            define(p + J, jDim, tr("current density, %1: the sources' and what is induced%2").arg(along, inFrequency), K::Derived, f,
                   [st](PointEvaluator& e) { return st(e).J[0]; });
            define(p + J + im, jDim, tr("current density, its imaginary part"), K::Derived, f, [st](PointEvaluator& e) { return st(e).J[1]; });
            define(p + QStringLiteral("normJ"), jDim, tr("current density, its amplitude"), K::Derived, f,
                   [st](PointEvaluator& e) { return std::hypot(st(e).J[0], st(e).J[1]); });
            define(p + QStringLiteral("Jc"), jDim, tr("conducted current density (σ E): eddy currents, a conductor's own%1").arg(inFrequency),
                   K::Derived, f, [st](PointEvaluator& e) { return st(e).Jc[0]; });
            define(p + QStringLiteral("Qrh"), Dim::of(-1, 1, -3), tr("resistive losses (a time average in the frequency domain)"), K::Derived, f,
                   [st](PointEvaluator& e) { return st(e).q; });
            define(p + QStringLiteral("Wm"), Dim::of(-1, 1, -2), tr("magnetic energy density (a time average in the frequency domain)"), K::Derived,
                   f, [st](PointEvaluator& e) { return st(e).w; });
            define(p + QStringLiteral("mur"), Dim(), tr("relative permeability (B/µ0H on a B-H curve; where it is a tensor, the mean of its xx and yy)"),
                   K::Derived, f, [st](PointEvaluator& e) { return st(e).mur; });
            for (const char* part : {"xx", "xy", "yx", "yy"})
                coefficient(p + QStringLiteral("mur") + QString::fromLatin1(part), Dim(),
                            tr("relative permeability, %1 component (where it is a tensor)").arg(QString::fromLatin1(part)), f,
                            QStringLiteral("mur") + QString::fromLatin1(part));
            coefficient(p + QStringLiteral("sigma"), Dim::of(-3, -1, 3, 2), tr("electrical conductivity (0 in a coil of turns)"), f,
                        QStringLiteral("sigma"));
            coefficient(p + QStringLiteral("Je"), jDim, tr("external current density (a coil of turns' too)"), f, QStringLiteral("Je"));
            if (axi) {
                // The flux through the circle of radius r about the axis: its
                // contours are the field lines.
                const int sa = component(p + A, field.dim, QString(), K::Value, f, 0);
                define(p + QStringLiteral("psi"), Dim::of(2, 1, -2, -1), tr("magnetic flux through the circle of radius r (2πr Aφ): its contours are field lines"),
                       K::Derived, f, [sa](PointEvaluator& e) { return 2 * M_PI * e.point().x() * e.value(sa); });
            }
            continue;
        }
        [[maybe_unused]] const int value = define(p + field.variable, field.dim, tr("the dependent variable"), K::Value, f, {});
        // Its plain name too (V, T), when no physics before has it.
        define(field.variable, field.dim, tr("the dependent variable of %1").arg(field.tag), K::Value, f, {});
        // (A coefficient's tensor in the plane, as solved: xx, xy, yx, yy.)
        auto tensor = [&](const QString& name, const Dim& dim, const QString& what) {
            std::array<int, 4> out{};
            const char* parts[4] = {"xx", "xy", "yx", "yy"};
            for (int k = 0; k < 4; ++k)
                out[std::size_t(k)] = coefficient(p + name + QString::fromLatin1(parts[k]), dim, tr("%1, %2 component").arg(what, QString::fromLatin1(parts[k])),
                                      f, QStringLiteral("c") + QString::fromLatin1(parts[k]));
            return out;
        };
        if (field.type == QLatin1String("electrostatics") || field.type == QLatin1String("currents")) {
            const int ex = define(p + QStringLiteral("Ex"), efield, tr("electric field, x component"), K::GradX, f);
            const int ey = define(p + QStringLiteral("Ey"), efield, tr("electric field, y component"), K::GradY, f);
            const int ne = define(p + QStringLiteral("normE"), efield, tr("electric field, norm"), K::GradNorm, f);
            auto zeroIfNaN = [](double v) { return std::isfinite(v) ? v : 0.0; };
            if (field.type == QLatin1String("electrostatics")) {
                // (Its imaginary parts: solved with a piezoelectric solid in
                // the frequency domain; nought otherwise.)
                component(p + QStringLiteral("V_im"), Dim::voltage(), tr("electric potential, its imaginary part (the frequency domain's, with a piezoelectric solid)"),
                          K::Value, f, 1);
                component(p + QStringLiteral("Ex_im"), efield, tr("electric field, x component, its imaginary part (the frequency domain's)"), K::GradX, f, 1);
                component(p + QStringLiteral("Ey_im"), efield, tr("electric field, y component, its imaginary part (the frequency domain's)"), K::GradY, f, 1);
                coefficient(p + QStringLiteral("epsr"), Dim(), tr("relative permittivity (where it is a tensor, the mean of its xx and yy)"), f, QString());
                const std::array<int, 4> er = tensor(QStringLiteral("epsr"), Dim(), tr("relative permittivity"));
                coefficient(p + QStringLiteral("tand"), Dim(), tr("loss tangent (its material's)"), f, QStringLiteral("tand"));
                coefficient(p + QStringLiteral("sigma"), Dim::of(-3, -1, 3, 2), tr("electrical conductivity (its material's)"), f,
                            QStringLiteral("sigma"));
                const char* parts[4] = {"xx", "xy", "yx", "yy"};
                for (const char* part : parts) {
                    const QString c = QString::fromLatin1(part);
                    coefficient(p + QStringLiteral("epsim") + c, Dim(), tr("a dielectric's loss, εr tan δ, %1 component (its material's)").arg(c), f,
                                QStringLiteral("epsim") + c);
                    coefficient(p + QStringLiteral("sigma") + c, Dim::of(-3, -1, 3, 2), tr("a dielectric's conductivity, %1 component (its material's)").arg(c), f,
                                QStringLiteral("sigma") + c);
                }
                // (A piezoelectric solid's polarization: e S.)
                const int px = coefficient(p + QStringLiteral("Px"), dfield, tr("polarization of a strained piezoelectric solid, x component"), f, QStringLiteral("Px"));
                const int py = coefficient(p + QStringLiteral("Py"), dfield, tr("polarization of a strained piezoelectric solid, y component"), f, QStringLiteral("Py"));
                const int dx = define(p + QStringLiteral("Dx"), dfield, tr("electric displacement, x component"), K::Derived, f,
                                      [er, ex, ey, px, zeroIfNaN](PointEvaluator& e) {
                                          return detail::Eps0 * (e.value(er[0]) * e.value(ex) + e.value(er[1]) * e.value(ey)) + zeroIfNaN(e.value(px));
                                      });
                const int dy = define(p + QStringLiteral("Dy"), dfield, tr("electric displacement, y component"), K::Derived, f,
                                      [er, ex, ey, py, zeroIfNaN](PointEvaluator& e) {
                                          return detail::Eps0 * (e.value(er[2]) * e.value(ex) + e.value(er[3]) * e.value(ey)) + zeroIfNaN(e.value(py));
                                      });
                define(p + QStringLiteral("normD"), dfield, tr("electric displacement, norm"), K::Derived, f,
                       [dx, dy](PointEvaluator& e) { return std::hypot(e.value(dx), e.value(dy)); });
                define(p + QStringLiteral("We"), Dim::of(-1, 1, -2), tr("electric energy density"), K::Derived, f, [er, ex, ey](PointEvaluator& e) {
                    const double x = e.value(ex), y = e.value(ey);
                    return 0.5 * detail::Eps0 * (e.value(er[0]) * x * x + (e.value(er[1]) + e.value(er[2])) * x * y + e.value(er[3]) * y * y);
                });
                (void)ne;
            } else {
                coefficient(p + QStringLiteral("sigma"), Dim::of(-3, -1, 3, 2), tr("electrical conductivity (where it is a tensor, the mean of its xx and yy)"), f, QString());
                const std::array<int, 4> sg = tensor(QStringLiteral("sigma"), Dim::of(-3, -1, 3, 2), tr("electrical conductivity"));
                // (A thermoelectric's Seebeck current, -σ S ∇T: in J too.)
                const int jsx = coefficient(p + QStringLiteral("Jsx"), jfield, tr("Seebeck current density, x component (-σ S ∇T, a thermoelectric's)"),
                                            f, QStringLiteral("Jsx"));
                const int jsy = coefficient(p + QStringLiteral("Jsy"), jfield, tr("Seebeck current density, y component (-σ S ∇T, a thermoelectric's)"),
                                            f, QStringLiteral("Jsy"));
                // (With its displacement current, ε ∂E/∂t: in time -ε ∇(∂V/∂t);
                // in the frequency domain (σ + jωε) E, its imaginary parts.)
                const bool displacement = field.components.size() > 2;
                int exi = -1, eyi = -1, gtx = -1, gty = -1;
                std::array<int, 4> er{-1, -1, -1, -1};
                if (displacement) {
                    component(p + QStringLiteral("V_im"), Dim::voltage(), tr("electric potential, its imaginary part (the frequency domain's)"), K::Value, f, 1);
                    exi = component(p + QStringLiteral("Ex_im"), efield, tr("electric field, x component, its imaginary part (the frequency domain's)"), K::GradX, f, 1);
                    eyi = component(p + QStringLiteral("Ey_im"), efield, tr("electric field, y component, its imaginary part (the frequency domain's)"), K::GradY, f, 1);
                    component(p + QStringLiteral("Vt"), Dim::of(2, 1, -4, -1), tr("electric potential's rate ∂V/∂t (in time)"), K::Value, f, 2);
                    // (A potential's GradX its -∂/∂x, as Ex is: ∂Ex/∂t.)
                    gtx = component(p + QStringLiteral("dExdt"), Dim::of(1, 1, -4, -1), tr("electric field's rate ∂Ex/∂t (in time)"), K::GradX, f, 2);
                    gty = component(p + QStringLiteral("dEydt"), Dim::of(1, 1, -4, -1), tr("electric field's rate ∂Ey/∂t (in time)"), K::GradY, f, 2);
                    coefficient(p + QStringLiteral("epsr"), Dim(), tr("relative permittivity (its displacement current's; a tensor's, the mean of its xx and yy)"), f,
                                QStringLiteral("epsr"));
                    const char* parts[4] = {"xx", "xy", "yx", "yy"};
                    for (int k = 0; k < 4; ++k)
                        er[std::size_t(k)] = coefficient(p + QStringLiteral("epsr") + QString::fromLatin1(parts[k]), Dim(),
                                                         tr("relative permittivity, %1 component").arg(QString::fromLatin1(parts[k])), f,
                                                         QStringLiteral("epsr") + QString::fromLatin1(parts[k]));
                }
                auto conduction = [sg, ex, ey, jsx, jsy, zeroIfNaN](PointEvaluator& e, int k) {
                    return k == 0 ? e.value(sg[0]) * e.value(ex) + e.value(sg[1]) * e.value(ey) + zeroIfNaN(e.value(jsx))
                                  : e.value(sg[2]) * e.value(ex) + e.value(sg[3]) * e.value(ey) + zeroIfNaN(e.value(jsy));
                };
                // (ε a b, row k of its tensor times (a, b).)
                auto epsTimes = [er](PointEvaluator& e, int k, double a, double b) {
                    return detail::Eps0 * (e.value(er[std::size_t(2 * k)]) * a + e.value(er[std::size_t(2 * k + 1)]) * b);
                };
                auto displaced = [displacement, epsTimes, exi, eyi, gtx, gty](PointEvaluator& e, int k) {
                    if (!displacement) return 0.0;
                    const double w = 2 * M_PI * e.frequency();
                    if (w > 0) return -w * epsTimes(e, k, e.value(exi), e.value(eyi));
                    const double gx = e.value(gtx), gy = e.value(gty);
                    return std::isfinite(gx) && std::isfinite(gy) ? epsTimes(e, k, gx, gy) : 0.0;
                };
                const int jx = define(p + QStringLiteral("Jx"), jfield, tr("current density, x component (with a displacement current, its part too)"), K::Derived, f,
                                      [conduction, displaced](PointEvaluator& e) { return conduction(e, 0) + displaced(e, 0); });
                const int jy = define(p + QStringLiteral("Jy"), jfield, tr("current density, y component (with a displacement current, its part too)"), K::Derived, f,
                                      [conduction, displaced](PointEvaluator& e) { return conduction(e, 1) + displaced(e, 1); });
                define(p + QStringLiteral("normJ"), jfield, tr("current density, norm"), K::Derived, f,
                       [jx, jy](PointEvaluator& e) { return std::hypot(e.value(jx), e.value(jy)); });
                if (displacement) {
                    // (σ + jωε) E's imaginary part: σ Ei + ωε Er.
                    auto imaginary = [sg, ex, ey, exi, eyi, epsTimes](PointEvaluator& e, int k) {
                        const double w = 2 * M_PI * e.frequency();
                        if (!(w > 0)) return 0.0;
                        const double xi = e.value(exi), yi = e.value(eyi);
                        const double s = k == 0 ? e.value(sg[0]) * xi + e.value(sg[1]) * yi : e.value(sg[2]) * xi + e.value(sg[3]) * yi;
                        return s + w * epsTimes(e, k, e.value(ex), e.value(ey));
                    };
                    define(p + QStringLiteral("Jx_im"), jfield, tr("current density, x component, its imaginary part (the frequency domain's)"), K::Derived, f,
                           [imaginary](PointEvaluator& e) { return imaginary(e, 0); });
                    define(p + QStringLiteral("Jy_im"), jfield, tr("current density, y component, its imaginary part (the frequency domain's)"), K::Derived, f,
                           [imaginary](PointEvaluator& e) { return imaginary(e, 1); });
                }
                // (The conduction current's alone: in the frequency domain its
                // time average ½ σ |E|².)
                define(p + QStringLiteral("Qrh"), power, tr("resistive (Joule) heating (in the frequency domain its time average)"), K::Derived, f,
                       [conduction, sg, ex, ey, exi, eyi, displacement](PointEvaluator& e) {
                           if (!displacement || !(e.frequency() > 0)) return conduction(e, 0) * e.value(ex) + conduction(e, 1) * e.value(ey);
                           // ½ (Er·σ Er + Ei·σ Ei).
                           double heat = 0;
                           for (const auto& [x, y] : {std::pair{ex, ey}, std::pair{exi, eyi}}) {
                               const double a = e.value(x), b = e.value(y);
                               heat += a * (e.value(sg[0]) * a + e.value(sg[1]) * b) + b * (e.value(sg[2]) * a + e.value(sg[3]) * b);
                           }
                           return 0.5 * heat;
                       });
                (void)ne;
            }
        } else if (field.type == QLatin1String("heat")) {
            const int gx = define(p + QStringLiteral("gradTx"), gradT, tr("temperature gradient, x component"), K::GradX, f);
            const int gy = define(p + QStringLiteral("gradTy"), gradT, tr("temperature gradient, y component"), K::GradY, f);
            define(p + QStringLiteral("gradT"), gradT, tr("temperature gradient, norm"), K::GradNorm, f);
            coefficient(p + QStringLiteral("k"), Dim::of(1, 1, -3, 0, -1), tr("thermal conductivity (where it is a tensor, the mean of its xx and yy)"), f, QString());
            const std::array<int, 4> k = tensor(QStringLiteral("k"), Dim::of(1, 1, -3, 0, -1), tr("thermal conductivity"));
            // (gradients' signs: Ex is -dV/dx; gradTx is +dT/dx)
            // (A turbulent flow's eddies conduct too, Cp µt/Prt; its walls'
            // fluid at δw the thermal law of the wall's hw from the wall.)
            const int kt = coefficient(p + QStringLiteral("kt"), Dim::of(1, 1, -3, 0, -1),
                                       tr("eddy thermal conductivity (a turbulent flow's, Cp µt/Prt)"), f, QStringLiteral("kt"));
            define(p + QStringLiteral("hw"), Dim::of(0, 1, -3, 0, -1),
                   tr("wall heat transfer coefficient (a turbulent flow's wall function's, ρ Cp uτ/T+ at its walls' cells)"), K::Derived, f,
                   [f](PointEvaluator& e) { return detail::wallHeatTransfer(e, f); });
            auto eddy = [kt](PointEvaluator& e) {
                const double v = e.value(kt);
                return std::isfinite(v) ? v : 0.0;
            };
            const int qx = define(p + QStringLiteral("qx"), heatFlux, tr("conductive heat flux, x component (a turbulent flow's eddies' too)"),
                                  K::Derived, f,
                                  [k, gx, gy, eddy](PointEvaluator& e) { return -((e.value(k[0]) + eddy(e)) * e.value(gx) + e.value(k[1]) * e.value(gy)); });
            const int qy = define(p + QStringLiteral("qy"), heatFlux, tr("conductive heat flux, y component (a turbulent flow's eddies' too)"),
                                  K::Derived, f,
                                  [k, gx, gy, eddy](PointEvaluator& e) { return -(e.value(k[2]) * e.value(gx) + (e.value(k[3]) + eddy(e)) * e.value(gy)); });
            define(p + QStringLiteral("normq"), heatFlux, tr("conductive heat flux, norm"), K::Derived, f,
                   [qx, qy](PointEvaluator& e) { return std::hypot(e.value(qx), e.value(qy)); });
            // (The heat a thermoelectric's current carries, T Sᵀ J.)
            coefficient(p + QStringLiteral("qPx"), heatFlux, tr("Peltier heat flux, x component (S T J, a thermoelectric's)"), f, QStringLiteral("qPx"));
            coefficient(p + QStringLiteral("qPy"), heatFlux, tr("Peltier heat flux, y component (S T J, a thermoelectric's)"), f, QStringLiteral("qPy"));
        } else if (field.type == QLatin1String("species")) {
            const Dim gradc = Dim::of(-4, 0, 0, 0, 0, 1), flux = Dim::of(-2, 0, -1, 0, 0, 1), diffusivity = Dim::of(2, 0, -1);
            const int gx = define(p + QStringLiteral("gradcx"), gradc, tr("concentration gradient, x component"), K::GradX, f);
            const int gy = define(p + QStringLiteral("gradcy"), gradc, tr("concentration gradient, y component"), K::GradY, f);
            define(p + QStringLiteral("gradc"), gradc, tr("concentration gradient, norm"), K::GradNorm, f);
            coefficient(p + QStringLiteral("D"), diffusivity, tr("diffusion coefficient"), f, QString());
            const std::array<int, 4> d = tensor(QStringLiteral("D"), diffusivity, tr("diffusion coefficient"));
            // (A turbulent flow's eddies diffuse too, µt/(ρ Sct); its walls'
            // fluid at δw the law of the wall's km from the wall.)
            const int dt = coefficient(p + QStringLiteral("Dt"), diffusivity, tr("eddy diffusivity (a turbulent flow's, µt/(ρ Sct))"), f,
                                       QStringLiteral("kt"));
            define(p + QStringLiteral("km"), Dim::of(1, 0, -1),
                   tr("wall mass transfer coefficient (a turbulent flow's wall function's, uτ/c+ at its walls' cells)"), K::Derived, f,
                   [f](PointEvaluator& e) { return detail::wallHeatTransfer(e, f); });
            const int ux = coefficient(p + QStringLiteral("ux"), Dim::of(1, 0, -1), tr("velocity carrying it, x component"), f, QStringLiteral("ux"));
            const int uy = coefficient(p + QStringLiteral("uy"), Dim::of(1, 0, -1), tr("velocity carrying it, y component"), f, QStringLiteral("uy"));
            const int c = value;
            auto finite = [](double v) { return std::isfinite(v) ? v : 0.0; };
            const int dx = define(p + QStringLiteral("dfluxx"), flux, tr("diffusive flux, x component (a turbulent flow's eddies' too)"), K::Derived, f,
                                  [d, dt, gx, gy, finite](PointEvaluator& e) {
                                      return -((e.value(d[0]) + finite(e.value(dt))) * e.value(gx) + e.value(d[1]) * e.value(gy));
                                  });
            const int dy = define(p + QStringLiteral("dfluxy"), flux, tr("diffusive flux, y component (a turbulent flow's eddies' too)"), K::Derived, f,
                                  [d, dt, gx, gy, finite](PointEvaluator& e) {
                                      return -(e.value(d[2]) * e.value(gx) + (e.value(d[3]) + finite(e.value(dt))) * e.value(gy));
                                  });
            define(p + QStringLiteral("normdflux"), flux, tr("diffusive flux, norm"), K::Derived, f,
                   [dx, dy](PointEvaluator& e) { return std::hypot(e.value(dx), e.value(dy)); });
            const int tx = define(p + QStringLiteral("tfluxx"), flux, tr("total flux, x component: diffusive and carried, u c"), K::Derived, f,
                                  [dx, ux, c, finite](PointEvaluator& e) { return e.value(dx) + finite(e.value(ux)) * e.value(c); });
            const int ty = define(p + QStringLiteral("tfluxy"), flux, tr("total flux, y component: diffusive and carried, v c"), K::Derived, f,
                                  [dy, uy, c, finite](PointEvaluator& e) { return e.value(dy) + finite(e.value(uy)) * e.value(c); });
            define(p + QStringLiteral("normtflux"), flux, tr("total flux, norm"), K::Derived, f,
                   [tx, ty](PointEvaluator& e) { return std::hypot(e.value(tx), e.value(ty)); });
        }
    }
}

std::vector<FieldInfo> fieldInfos(const Model& model)
{
    std::vector<FieldInfo> out;
    for (const Node* p : model.physics())
        if (p->enabled) out.push_back(infoOf(*p, axisymmetricModel(model)));
    return out;
}

} // namespace

QList<Variable> modelVariables(const Model& model)
{
    QList<Variable> out;
    QSet<QString> names;
    declareVariables(fieldInfos(model), axisymmetricModel(model),
                     [&](const QString& name, const Dim& dim, const QString& description, K, int, int, const QString&,
                         std::function<double(PointEvaluator&)>) {
                         if (!names.contains(name)) {
                             names.insert(name);
                             out << Variable{name, dim, description, QString()};
                         }
                         return int(out.size()) - 1;
                     });
    return out;
}

void Solution::defineVariables()
{
    a_pointScope = std::make_unique<Scope>(&a_params->scope);
    a_defs.clear();
    std::vector<FieldInfo> fields;
    for (const Field& f : a_fields) {
        FieldInfo info;
        info.tag = f.tag;
        info.type = f.type;
        info.variable = f.variable;
        info.components = f.components;
        info.dim = f.dim;
        for (const Node* p : a_model.physics())
            if (p->tag == f.tag) {
                info.planeStress = p->text(QStringLiteral("model")) == QLatin1String("planestress");
                info.line = (p->type == QLatin1String("quantum") && p->text(QStringLiteral("space")) != QLatin1String("2d"))
                            || (p->type == QLatin1String("pde") && p->text(QStringLiteral("space")) == QLatin1String("1d"));
                if (p->type == QLatin1String("pde")) info.pdeVars = int(detail::pdeVariables(*p).size());
                for (const Node& c : p->children)
                    if (c.enabled && c.type == QLatin1String("semiconductor/laser")) {
                        info.lasing = true;
                        QString why;
                        info.gainOn.resize(a_mesh->topology->domains.size(), 0);
                        for (int d : resolveSelection(*a_mesh->topology, a_model, Level::Domain, c.selection(), &why))
                            if (d >= 0 && d < int(info.gainOn.size())) info.gainOn[std::size_t(d)] = 1;
                    }
            }
        fields.push_back(info);
    }
    declareVariables(fields, a_axisymmetric,
                     [this](const QString& name, const Dim& dim, const QString& description, VariableDef::Kind kind, int field,
                            int component, const QString& coefficient, std::function<double(PointEvaluator&)> derived) {
                         const bool known = a_pointScope->variable(name) >= 0;
                         const int slot = define(name, dim, description, kind, field, std::move(derived));
                         if (!known && slot >= 0) {
                             a_defs[std::size_t(slot)].component = component;
                             a_defs[std::size_t(slot)].coefficient = coefficient;
                         }
                         return slot;
                     });
    // (An energy density in J/m³, not in Pa - its dimension's name: emr.we
    // was "Pa", the update check of 110e8b9.)
    for (VariableDef& d : a_defs)
        if (d.info.unit.isEmpty() && d.info.dim == Dim::of(-1, 1, -2) && d.info.description.contains(QLatin1String("energy density")))
            d.info.unit = QStringLiteral("J/m³");
    a_globalScope = std::make_unique<Scope>(a_pointScope.get());
}

void Solution::addProcessVariables(std::shared_ptr<const ProcessState> state, const QString& tag)
{
    if (!state || !state->dopants) return;
    const std::shared_ptr<const ProcessDopants> d = state->dopants;
    // Each domain's material on the grid: the cells' at a point inside it.
    auto materials = std::make_shared<std::vector<int>>();
    for (const Topology::Domain& dom : a_mesh->topology->domains) materials->push_back(d->materialAt(dom.inside.x(), dom.inside.y()));
    const double scale = a_mesh->unitScale;
    auto where = [materials, scale](PointEvaluator& e, int* m, QPointF* p) {
        const int dom = e.domain();
        if (dom < 0 || dom >= int(materials->size()) || (*materials)[std::size_t(dom)] < 0) return false;
        *m = (*materials)[std::size_t(dom)];
        *p = e.point() / scale;
        return true;
    };
    const QString pre = tag + QLatin1Char('.');
    const Dim conc = Dim::of(-3);
    for (const ProcessDopants::Field& f : d->fields) {
        const ProcessDopants::Field* fp = &f;
        auto read = [d, fp, where](bool active) {
            return [d, fp, where, active](PointEvaluator& e) {
                int m = -1;
                QPointF p;
                return where(e, &m, &p) ? d->at(*fp, p.x(), p.y(), m, active) : NaN;
            };
        };
        if (f.name.startsWith(QLatin1String("x:"))) {
            define(pre + QStringLiteral("x_") + f.name.mid(2), Dim(), tr("%1's share of its sublattice (an intermixed III-V's)").arg(f.name.mid(2)),
                   VariableDef::Derived, -1, read(false));
        } else if (f.name == QLatin1String("I")) {
            define(pre + QStringLiteral("I"), conc, tr("free interstitials over their equilibrium"), VariableDef::Derived, -1, read(false));
        } else if (f.name == QLatin1String("Icl")) {
            define(pre + QStringLiteral("Icl"), conc, tr("interstitials held in clusters (an implant's +1)"), VariableDef::Derived, -1, read(false));
        } else {
            define(pre + f.name, conc, tr("%1, all of it").arg(f.name), VariableDef::Derived, -1, read(false));
            define(pre + f.name + QStringLiteral("_a"), conc, tr("%1, its active part").arg(f.name), VariableDef::Derived, -1, read(true));
        }
    }
    auto carriers = [d, where](int which) {
        return [d, where, which](PointEvaluator& e) {
            int m = -1;
            QPointF p;
            if (!where(e, &m, &p)) return NaN;
            double nd = 0, na = 0;
            d->carriers(p.x(), p.y(), m, &nd, &na);
            return which == 0 ? nd : which == 1 ? na : nd - na;
        };
    };
    define(pre + QStringLiteral("Nd"), conc, tr("active donors (each species as its host has it)"), VariableDef::Derived, -1, carriers(0));
    define(pre + QStringLiteral("Na"), conc, tr("active acceptors"), VariableDef::Derived, -1, carriers(1));
    define(pre + QStringLiteral("net"), conc, tr("net doping, donors less acceptors"), VariableDef::Derived, -1, carriers(2));
}

bool Solution::varies(const Expression& e) const
{
    for (int slot : e.variables()) {
        const VariableDef& d = a_defs[std::size_t(slot)];
        if (d.kind != VariableDef::X && d.kind != VariableDef::Y && d.kind != VariableDef::DomainNumber && d.kind != VariableDef::Size)
            return true;
    }
    return false;
}

bool Solution::reads(const Expression& e, int f) const
{
    for (int slot : e.variables())
        if (a_defs[std::size_t(slot)].field == f) return true;
    return false;
}

QList<Variable> Solution::variables() const
{
    QList<Variable> out;
    for (const VariableDef& d : a_defs) out << d.info;
    return out;
}

QList<Variable> Solution::globals() const
{
    return a_globals;
}

void Solution::setGlobal(const QString& name, double value, const Dim& dim, const QString& description, const QString& unit)
{
    a_globalScope->setConstant(name, value, dim);
    // A unit of its dimension (eV, 1/nm) is where it is shown, the value
    // converted; one its dimension cannot say (dB/m) is the value's own.
    QString own, display;
    if (!unit.isEmpty()) {
        const std::optional<Unit> parsed = parseUnit(unit);
        if (parsed && parsed->dim == dim) display = unit;
        else own = unit;
    }
    for (Variable& v : a_globals)
        if (v.name == name) {
            v.dim = dim;
            if (!description.isEmpty()) v.description = description;
            v.unit = own;
            v.display = display;
            return;
        }
    a_globals << Variable{name, dim, description, own, display};
}

void Solution::setSeriesGlobal(const QString& name, const std::vector<double>& values, const Dim& dim, const QString& description)
{
    if (values.size() != a_snapshots.size() || values.empty()) return;
    const int shown = a_selected >= 0 ? a_selected : int(a_snapshots.size()) - 1;
    setGlobal(name, values[std::size_t(shown)], dim, description);
    int index = -1;
    for (int g = 0; g < int(a_globals.size()); ++g)
        if (a_globals[g].name == name) index = g;
    for (std::size_t k = 0; k < a_snapshots.size(); ++k) {
        std::vector<double>& globals = a_snapshots[k].globals;
        if (globals.size() < std::size_t(a_globals.size())) globals.resize(std::size_t(a_globals.size()), std::nan(""));
        globals[std::size_t(index)] = values[k];
    }
}

QString Solution::globalText(const QString& name, int digits) const
{
    for (const Variable& v : a_globals)
        if (v.name == name) {
            const double value = a_globalScope->constant(name)->value;
            if (!v.display.isEmpty())
                if (const std::optional<Unit> u = parseUnit(v.display))
                    return formatNumber((value - u->offset) / u->scale, digits) + QLatin1Char(' ') + v.display;
            return v.unit.isEmpty() ? formatQuantity(value, v.dim, digits) : formatNumber(value, digits) + QLatin1Char(' ') + v.unit;
        }
    return {};
}

std::optional<double> Solution::global(const QString& name) const
{
    for (const Variable& v : a_globals)
        if (v.name == name) return a_globalScope->constant(name)->value;
    return std::nullopt;
}

QString Solution::snapshotText(int i) const
{
    const double v = snapshotValue(i);
    if (frequencyDomain && photonAxis == 1)
        return QStringLiteral("E = ") + formatQuantity(6.62607015e-34 * v / 1.602176634e-19, Dim()) + QStringLiteral(" eV");
    if (frequencyDomain && photonAxis == 2) return QStringLiteral("λ = ") + formatQuantity(v > 0 ? 299792458.0 / v : 0, Dim::length());
    if (frequencyDomain && photonAxis == 3) return QStringLiteral("k = ") + formatNumber(v * 1e-9, 4) + QStringLiteral(" /nm");
    return snapshotSymbol() + QStringLiteral(" = ") + formatQuantity(v, snapshotDim());
}

void Solution::addSnapshot()
{
    Snapshot s;
    s.time = a_time;
    s.frequency = a_frequency;
    s.mode = a_mode;
    for (const Field& f : a_fields) {
        s.values.push_back(f.values);
        s.terminals.push_back(f.terminals);
        s.extra.push_back(f.extra);
        s.along.push_back(f.along);
    }
    for (const Variable& v : a_globals) s.globals.push_back(a_globalScope->constant(v.name)->value);
    a_snapshots.push_back(std::move(s));
    a_selected = int(a_snapshots.size()) - 1;
    a_live = -1;
}

void Solution::select(int i)
{
    if (a_snapshots.empty()) return;
    if (i < 0 || i >= int(a_snapshots.size())) i = int(a_snapshots.size()) - 1;
    if (i == a_selected) return;
    const Snapshot& s = a_snapshots[std::size_t(i)];
    for (std::size_t f = 0; f < a_fields.size() && f < s.values.size(); ++f) {
        a_fields[f].values = s.values[f];
        a_fields[f].terminals = s.terminals[f];
        if (f < s.extra.size()) a_fields[f].extra = s.extra[f];
        if (f < s.along.size()) a_fields[f].along = s.along[f];
    }
    a_time = s.time;
    a_frequency = s.frequency;
    a_mode = s.mode;
    for (int g = 0; g < int(a_globals.size()) && g < int(s.globals.size()); ++g)
        a_globalScope->setConstant(a_globals[g].name, s.globals[std::size_t(g)], a_globals[g].dim);
    a_selected = i;
}

std::vector<double> Solution::globalSeries(const QString& text, Dim* dim, QString* why) const
{
    std::vector<double> out;
    if (a_snapshots.empty()) {
        *why = tr("no snapshots: a step in time first");
        return out;
    }
    // (Each snapshot's globals into the scope - its constants, the
    // expression compiled again at each -, those of the one the fields are
    // of again after.)
    std::vector<double> now;
    for (const Variable& v : a_globals) now.push_back(a_globalScope->constant(v.name) ? a_globalScope->constant(v.name)->value : 0.0);
    for (const Snapshot& s : a_snapshots) {
        for (int g = 0; g < int(a_globals.size()) && g < int(s.globals.size()); ++g)
            a_globalScope->setConstant(a_globals[g].name, s.globals[std::size_t(g)], a_globals[g].dim);
        const Expression e = Expression::compile(text, *a_globalScope);
        if (!e.isValid() || !e.isConstant()) {
            *why = e.isValid() ? tr("%1 varies over the model: a global, or an integral as one").arg(text) : e.error();
            out.clear();
            break;
        }
        if (dim) *dim = e.dim();
        out.push_back(e.constant());
    }
    for (int g = 0; g < int(a_globals.size()) && g < int(now.size()); ++g) a_globalScope->setConstant(a_globals[g].name, now[std::size_t(g)], a_globals[g].dim);
    return out;
}

void Solution::replaceLastSnapshot()
{
    if (a_snapshots.empty()) return;
    const std::size_t at = a_live >= 0 && a_live < int(a_snapshots.size()) ? std::size_t(a_live) : a_snapshots.size() - 1;
    const double t = a_snapshots[at].time, f = a_snapshots[at].frequency;
    const int mode = a_snapshots[at].mode;
    const bool chosen = a_snapshots[at].chosen;
    const double nowT = a_time, nowF = a_frequency;
    const int nowM = a_mode;
    a_time = t;
    a_frequency = f;
    a_mode = mode;
    addSnapshot();
    Snapshot made = std::move(a_snapshots.back());
    a_snapshots.pop_back();
    made.chosen = chosen;
    a_snapshots[at] = std::move(made);
    a_selected = int(at);
    a_live = at + 1 == a_snapshots.size() ? -1 : int(at);
    a_time = nowT;
    a_frequency = nowF;
    a_mode = nowM;
}

int Solution::snapshotAtFrequency(double f) const
{
    int best = -1;
    double gap = INFINITY;
    for (int i = 0; i < int(a_snapshots.size()); ++i) {
        // (Nearest on a logarithmic scale: a list of decades.)
        const double v = a_snapshots[std::size_t(i)].frequency;
        const double d = v > 0 && f > 0 ? std::abs(std::log(v / f)) : std::abs(v - f);
        if (d < gap) {
            gap = d;
            best = i;
        }
    }
    return best;
}

int Solution::snapshotAt(double t) const
{
    int best = -1;
    double gap = INFINITY;
    for (int i = 0; i < int(a_snapshots.size()); ++i) {
        const double d = std::abs(a_snapshots[std::size_t(i)].time - t);
        if (d < gap) {
            gap = d;
            best = i;
        }
    }
    return best;
}

// ------------------------------------------------------------------ PointEvaluator

PointEvaluator::PointEvaluator(const Solution& solution) : a_s(solution)
{
    a_slots.assign(std::size_t(solution.pointScope().slotCount()), NaN);
    a_done.assign(a_slots.size(), 0);
    a_fields.resize(solution.fields().size());
    a_offset.assign(solution.fields().size(), 0);
}

void PointEvaluator::moveTo(int t, double xi, double eta)
{
    a_t = t;
    a_xi = xi;
    a_eta = eta;
    std::fill(a_done.begin(), a_done.end(), 0);
    for (FieldCache& c : a_fields) c.done = false;
    a_mapped = false;
}

int PointEvaluator::domain() const
{
    return a_t < 0 ? -1 : a_s.mesh().domain[std::size_t(a_t)];
}

void PointEvaluator::setFrequency(double f)
{
    a_frequency = f;
    std::fill(a_done.begin(), a_done.end(), 0);
}

double PointEvaluator::frequency() const
{
    return std::isnan(a_frequency) ? a_s.frequency() : a_frequency;
}

void PointEvaluator::perturb(int f, double du)
{
    if (f < 0 || f >= int(a_offset.size())) return;
    a_offset[std::size_t(f)] = du;
    std::fill(a_done.begin(), a_done.end(), 0);
}

void PointEvaluator::shift(int f, int c, int which, double delta)
{
    a_shift = delta == 0 ? Shift() : Shift{f, c, which, delta};
    std::fill(a_done.begin(), a_done.end(), 0);
}

QPointF PointEvaluator::point()
{
    if (!a_mapped) {
        // Where the finest space puts it (a quadratic one on an arc).
        const Space* best = nullptr;
        for (const Field& f : a_s.fields())
            if (!best || f.space->order() > best->order()) best = f.space.get();
        if (best) a_x = best->map(a_t, a_xi, a_eta).x;
        else {
            const auto& v = a_s.mesh().triangles[std::size_t(a_t)];
            const double s = a_s.mesh().unitScale;
            const QPointF p0 = a_s.mesh().nodes[std::size_t(v[0])] * s, p1 = a_s.mesh().nodes[std::size_t(v[1])] * s,
                          p2 = a_s.mesh().nodes[std::size_t(v[2])] * s;
            a_x = p0 + (p1 - p0) * a_xi + (p2 - p0) * a_eta;
        }
        a_mapped = true;
    }
    return a_x;
}

void PointEvaluator::component(int f, int comp, double& u, double& gx, double& gy)
{
    FieldCache& c = a_fields[std::size_t(f)];
    const Field& field = a_s.fields()[std::size_t(f)];
    if (!c.done) {
        const Space& sp = *field.space;
        const int d = a_s.mesh().domain[std::size_t(a_t)];
        if (field.solved && (d < 0 || !field.domains[std::size_t(d)])) {
            for (std::size_t k = 0; k < std::size(c.u); ++k) c.u[k] = c.gx[k] = c.gy[k] = NaN;
        } else {
            Shape s;
            shapeAt(sp.order(), a_xi, a_eta, s);
            const Space::Map m = sp.map(a_t, a_xi, a_eta);
            for (int k = 0; k < std::min(int(std::size(c.u)), field.count()); ++k) {
                double uu = 0, rx = 0, ry = 0;
                for (int i = 0; i < s.count; ++i) {
                    // (A node with two values: the one its triangle takes.)
                    const double v = field.valueAt(a_t, i, k);
                    uu += s.n[i] * v;
                    rx += s.dxi[i] * v;
                    ry += s.deta[i] * v;
                }
                c.u[k] = uu;
                Space::gradient(m, rx, ry, c.gx[k], c.gy[k]);
            }
            // Solved where its mesh had moved: the gradient there, F⁻ᵀ ∇.
            double F[2][2];
            if (field.motion(a_t, s, m, F)) {
                const double J = F[0][0] * F[1][1] - F[0][1] * F[1][0];
                for (int k = 0; k < std::min(int(std::size(c.u)), field.count()); ++k) {
                    const double gx = c.gx[k], gy = c.gy[k];
                    c.gx[k] = (F[1][1] * gx - F[1][0] * gy) / J;
                    c.gy[k] = (-F[0][1] * gx + F[0][0] * gy) / J;
                }
            }
            // Solved along a line of its own (a semiconductor in 1D, every
            // h1d): its V, n and p read there, not from this mesh's nodes,
            // up to some nm apart - V
            // linear between the line's nodes, the carriers in their
            // logarithm, as they were set on the nodes.
            // (Its carriers' own reading, semiconductorAt, the same.)
            double value[5], slope[5];
            if (field.along && field.along->read(m.x, value, slope))
                for (int k = 0; k < 3 && k < std::min(int(std::size(c.u)), field.count()); ++k) {
                    c.u[k] = value[k];
                    c.gx[k] = field.along->alongY ? 0.0 : slope[k];
                    c.gy[k] = field.along->alongY ? slope[k] : 0.0;
                }
        }
        c.done = true;
    }
    if (comp < 0 || comp >= std::min(int(std::size(c.u)), field.count())) {
        u = gx = gy = NaN;
        return;
    }
    u = c.u[comp] + (comp == 0 ? a_offset[std::size_t(f)] : 0.0) + shiftOf(f, comp, 0);
    gx = c.gx[comp] + shiftOf(f, comp, 1);
    gy = c.gy[comp] + shiftOf(f, comp, 2);
}

bool AlongLine::read(QPointF x, double value[5], double slope[5]) const
{
    if (c.size() < 2 || from.size() != c.size() - 1 || to.size() != from.size()) return false;
    const double at = std::clamp((alongY ? x.y() : x.x()) / scale, c.front(), c.back());
    const auto upper = std::upper_bound(c.begin(), c.end(), at);
    const std::size_t j = std::min<std::size_t>(std::size_t(std::max<std::ptrdiff_t>(upper - c.begin(), 1)) - 1, c.size() - 2);
    const double span = (c[j + 1] - c[j]) * scale, u = span > 0 ? std::clamp((at - c[j]) * scale / span, 0.0, 1.0) : 0.0;
    // (Its segment's own ends: across a heterojunction the carriers were
    // read from the other side's value at the node, 46 times too many 1.5 nm
    // into the AlGaAs.)
    for (int k = 0; k < 5; ++k) {
        const double a = from[j][std::size_t(k)], b = to[j][std::size_t(k)];
        value[k] = (1 - u) * a + u * b;
        slope[k] = span > 0 ? (b - a) / span : 0.0;
        if ((k == 1 || k == 2) && a > 0 && b > 0) {
            value[k] = std::exp((1 - u) * std::log(a) + u * std::log(b));
            slope[k] = span > 0 ? value[k] * (std::log(b) - std::log(a)) / span : 0.0;
        }
    }
    return true;
}

double PointEvaluator::coefficient(int f, const QString& name)
{
    const int dom = a_s.mesh().domain[std::size_t(a_t)];
    const Solution::Coefficients& coefs = a_s.coefficients()[std::size_t(f)];
    const std::vector<Expression>* list = &coefs.c;
    if (!name.isEmpty()) {
        auto it = coefs.named.find(name);
        if (it == coefs.named.end()) return NaN;
        list = &it->second;
    }
    if (dom < 0 || dom >= int(list->size()) || !(*list)[std::size_t(dom)].isValid() || a_depth >= 8) return NaN;
    ++a_depth;
    const double v = eval((*list)[std::size_t(dom)]);
    --a_depth;
    return v;
}

double PointEvaluator::value(int slot)
{
    if (slot < 0 || slot >= int(a_slots.size())) return NaN;
    if (a_done[std::size_t(slot)]) return a_slots[std::size_t(slot)];
    const Solution::VariableDef& d = a_s.definitions()[std::size_t(slot)];
    double v = NaN;
    switch (d.kind) {
    case K::X: v = point().x(); break;
    case K::Y: v = point().y(); break;
    case K::Time: v = a_s.time(); break;
    case K::Frequency: v = frequency(); break;
    case K::DomainNumber: v = a_s.mesh().domain[std::size_t(a_t)] + 1; break;
    case K::Size: {
        const auto& t = a_s.mesh().triangles[std::size_t(a_t)];
        const QPointF a = a_s.mesh().nodes[std::size_t(t[0])], b = a_s.mesh().nodes[std::size_t(t[1])], c = a_s.mesh().nodes[std::size_t(t[2])];
        const double area = std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y())) / 2;
        v = std::sqrt(4 * area / std::sqrt(3.0)) * a_s.mesh().unitScale;
        break;
    }
    case K::Value: case K::GradX: case K::GradY: case K::GradNorm: {
        double u = 0, gx = 0, gy = 0;
        component(d.field, d.component, u, gx, gy);
        // The electric field is minus the potential's gradient.
        const QString& type = a_s.fields()[std::size_t(d.field)].type;
        const double sign = type == QLatin1String("electrostatics") || type == QLatin1String("currents") ? -1 : 1;
        v = d.kind == K::Value ? u : d.kind == K::GradX ? sign * gx : d.kind == K::GradY ? sign * gy : std::hypot(gx, gy);
        break;
    }
    case K::Coefficient: v = coefficient(d.field, d.coefficient); break;
    case K::Derived:
        if (a_depth < 8) {
            ++a_depth;
            v = d.derived(*this);
            --a_depth;
        }
        break;
    }
    a_slots[std::size_t(slot)] = v;
    a_done[std::size_t(slot)] = 1;
    return v;
}

double PointEvaluator::eval(const Expression& e)
{
    if (e.isConstant()) return e.constant();
    for (int s : e.variables()) value(s);
    return e.eval(a_slots.data());
}

// ------------------------------------------------------------------ Value lists

namespace {

/// \a text split at its commas outside brackets.
QStringList topLevelItems(const QString& text)
{
    QStringList out;
    int depth = 0;
    QString current;
    for (QChar c : text) {
        if (c == QLatin1Char('(') || c == QLatin1Char('[')) ++depth;
        else if (c == QLatin1Char(')') || c == QLatin1Char(']')) --depth;
        if ((c == QLatin1Char(',') || c == QLatin1Char(';')) && depth == 0) {
            out << current.trimmed();
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.trimmed().isEmpty() || !out.isEmpty()) out << current.trimmed();
    out.removeAll(QString());
    return out;
}

} // namespace

std::optional<std::vector<double>> valueList(const QString& text, const Scope& scope, Dim* dimOut, QString* error)
{
    std::vector<double> out;
    std::optional<Dim> dim;
    auto fail = [&](const QString& why) -> std::optional<std::vector<double>> {
        if (error) *error = why;
        return std::nullopt;
    };
    auto value = [&](const QString& t, double* v, Dim* d) {
        const Expression e = Expression::compile(t, scope);
        if (!e.isValid()) {
            if (error) *error = tr("%1: %2").arg(t, e.error());
            return false;
        }
        if (!e.isConstant()) {
            if (error) *error = tr("%1 is not a constant").arg(t);
            return false;
        }
        *v = e.constant();
        *d = e.dim();
        // (Not a number, or infinite, refused: a transient's output time of
        // 0/0 ran a million steps, "stopped at t = NaN s"; a sweep's point
        // of it failed as "'nan' is not a parameter".)
        if (!std::isfinite(*v)) {
            if (error) *error = tr("%1 is not a finite number").arg(t);
            return false;
        }
        return true;
    };
    // (A plain 0 is 0 in whatever unit the others have.)
    auto agree = [&](const Dim& d, const QString& t, double v) {
        if (d.isNone() && v == 0) return true;
        if (!dim) {
            dim = d;
            return true;
        }
        if (!(*dim == d)) {
            if (error) *error = tr("%1 is in %2, where the others are in %3").arg(t, dimName(d), dimName(*dim));
            return false;
        }
        return true;
    };
    static const QRegularExpression call(QStringLiteral("^\\s*(range|linspace|logspace)\\s*\\((.*)\\)\\s*$"));
    for (const QString& item : topLevelItems(text)) {
        const QRegularExpressionMatch m = call.match(item);
        if (m.hasMatch()) {
            const QStringList args = topLevelItems(m.captured(2));
            if (args.size() != 3) return fail(tr("%1(...) takes three values: %2").arg(m.captured(1), item));
            double a = 0, b = 0, c = 0;
            Dim da, db, dc;
            if (!value(args[0], &a, &da) || !value(args[1], &b, &db) || !value(args[2], &c, &dc)) return std::nullopt;
            if (m.captured(1) == QLatin1String("range")) {
                // range(start, step, stop)
                if (!agree(da, args[0], a) || !agree(db, args[1], b) || !agree(dc, args[2], c)) return std::nullopt;
                if (b == 0 || (c - a) / b < 0) return fail(tr("%1: its step does not lead from its start to its stop").arg(item));
                const double n = std::floor((c - a) / b + 1e-9);
                if (n > 1e6) return fail(tr("%1: more than a million values").arg(item));
                for (int i = 0; i <= int(n); ++i) out.push_back(a + i * b);
            } else if (m.captured(1) == QLatin1String("logspace")) {
                // logspace(start, stop, count): evenly in their logarithms (the
                // values themselves, not their exponents: logspace(1[kHz], 1[GHz], 61))
                if (!agree(da, args[0], a) || !agree(db, args[1], b)) return std::nullopt;
                const int n = int(std::lround(c));
                if (n < 1 || n > 1000000) return fail(tr("%1: from 1 to a million values").arg(item));
                if (!(a > 0) || !(b > 0)) return fail(tr("%1: its start and stop must be more than 0").arg(item));
                for (int i = 0; i < n; ++i) out.push_back(n == 1 ? a : a * std::pow(b / a, double(i) / (n - 1)));
            } else {
                // linspace(start, stop, count)
                if (!agree(da, args[0], a) || !agree(db, args[1], b)) return std::nullopt;
                const int n = int(std::lround(c));
                if (n < 1 || n > 1000000) return fail(tr("%1: from 1 to a million values").arg(item));
                for (int i = 0; i < n; ++i) out.push_back(n == 1 ? a : a + (b - a) * i / (n - 1));
            }
            continue;
        }
        double v = 0;
        Dim d;
        if (!value(item, &v, &d)) return std::nullopt;
        if (!agree(d, item, v)) return std::nullopt;
        out.push_back(v);
    }
    if (out.empty()) return fail(tr("no values"));
    if (dimOut) *dimOut = dim.value_or(Dim());
    return out;
}

// ------------------------------------------------------------------ Studies

namespace {

using detail::Problem;
using detail::SolveOptions;

struct Step {
    Solution& s;
    const Node& node;
    std::vector<std::unique_ptr<Problem>> problems;
    std::vector<int> which;   // the fields, by problem
    SolveOptions options;
    int maxIterations = 50;
    double tolerance = 1e-6;
};

/// A step's progress told, the last of it kept: asked again whether to go
/// on - a long solve looks between its Newton steps - without moving it.
struct Telling {
    const std::function<bool(double, const QString&)>& to;
    double fraction = 0;
    QString what;
    bool operator()(double f, const QString& w)
    {
        fraction = f;
        what = w;
        return to(f, w);
    }
    bool stopped() { return !to(fraction, what); }
};

/// The problems of \a step: its physics (all of them when it names none);
/// with \a tell, asked whether to stop and telling as they set up.
bool setupStep(Step& st, QString* error, Telling* tell = nullptr)
{
    if (tell && !(*tell)(tell->fraction, tr("Setting up %1").arg(st.node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    QStringList tags = st.node.list(QStringLiteral("physics"));
    if (tags.isEmpty())
        for (const Field& f : st.s.fields()) tags << f.tag;
    QStringList errors;
    for (const QString& t : tags) {
        const int fi = st.s.fieldIndex(t);
        if (fi < 0) {
            *error = tr("%1: there is no physics %2 (enabled) to solve").arg(st.node.name(), t);
            return false;
        }
        st.which.push_back(fi);
        // Its choices one of theirs: an element order of 3 was taken as 2,
        // nothing said.
        for (const Node* node : st.s.model().physics())
            if (node->tag == t && node->kind())
                for (const PropertyDef& d : node->kind()->properties) {
                    if (d.kind != PropertyDef::Choice || d.choices.isEmpty() || !node->props.contains(d.key)) continue;
                    const QString v = node->text(d.key);
                    if (!v.isEmpty() && !d.choices.contains(v))
                        errors << tr("%1's %2 is %3 - one of %4").arg(node->name(), d.label, v, d.choices.join(QStringLiteral(", ")));
                }
        auto p = detail::makeProblem(st.s, fi);
        // (Asked whether to stop, and telling, while it sets up too - a
        // semiconductor's doping, edges and contacts on 349,000 nodes 2.4 s,
        // then its equilibrium's: a model closed meanwhile waited for them,
        // its progress the mesh's "Done".)
        if (tell) {
            Telling& tl = *tell;
            p->setCancelled([&tl] { return tl.stopped(); });
            p->setTold([&tl](const QString& w) { (void)tl.to(tl.fraction, w.isEmpty() ? tl.what : tl.what + QStringLiteral(" - ") + w); });
        }
        st.problems.push_back(std::move(p));
    }
    // Set up, its flows first: a heat transfer a turbulent one carries
    // takes its walls (Field::wallBoundaries) as it sets up.
    for (int pass = 0; pass < 2; ++pass)
        for (std::size_t i = 0; i < st.problems.size(); ++i) {
            if ((st.s.fields()[std::size_t(st.which[i])].type == QLatin1String("flow")) != (pass == 0)) continue;
            QString why;
            if (!st.problems[i]->setup(&why)) errors << why;
        }
    if (!errors.isEmpty()) {
        *error = errors.join(QLatin1Char('\n'));
        return false;
    }
    st.options.solver = st.node.text(QStringLiteral("solver"));
    st.options.nonlinear = st.node.text(QStringLiteral("nonlinear"));
    if (st.options.nonlinear.isEmpty()) st.options.nonlinear = QStringLiteral("auto");
    if (const std::optional<double> t = evaluateConstant(st.node.text(QStringLiteral("tolerance")), st.s.parameters().scope, Dim()); t && *t > 0)
        st.tolerance = *t;
    st.options.tolerance = st.tolerance;
    // (A step without a Maximum iterations - a mode analysis's before it
    // had one - keeps the default: not 0 clamped to 1, a single Newton step.)
    if (st.node.kind() && st.node.kind()->property(QStringLiteral("maxiter")))
        st.maxIterations = std::clamp(st.node.integer(QStringLiteral("maxiter")), 1, 1000);
    st.options.maxIterations = st.maxIterations;
    return true;
}

/// The step's problems (their setup too: a semiconductor's way to its
/// contacts' voltages) asked whether to stop, as its progress is - and
/// telling how far they are within it, after the step's words.
void cancelWith(Step& st, Telling& tell)
{
    for (auto& p : st.problems) {
        p->setCancelled([&tell] { return tell.stopped(); });
        p->setTold([&tell](const QString& w) { (void)tell.to(tell.fraction, w.isEmpty() ? tell.what : tell.what + QStringLiteral(" - ") + w); });
    }
}

/// Whether the step's physics must be solved in turn till they agree:
/// one reads another's field (or its own, when not by Newton).
bool coupled(const Step& st, const std::vector<int>& subset)
{
    for (int i : subset)
        for (int j : subset) {
            if (i == j && st.options.nonlinear != QLatin1String("picard")) continue;
            if (st.problems[std::size_t(i)]->reads(st.which[std::size_t(j)])) return true;
        }
    return false;
}

/// Solves the problems \a subset of \a st - a group no other of the step's
/// feeds back into - in turn till they agree: once where none reads another.
/// \a solved: each begun marked 1, solved at least once 2.
bool solveGroup(Step& st, const std::vector<int>& subset, const std::function<SolveOptions(int)>& optionsOf, bool log, std::vector<char>& solved,
                QString* error)
{
    const bool loop = coupled(st, subset);
    const int iterations = loop ? st.maxIterations : 1;
    // Each round's change. Solved in turn, the two feed each other: the
    // change falls by their loop gain a round - a thermoelectric under a
    // voltage drive's (S/R)(I R - S Tc)/(S I + K) - and past 1 grows: S
    // 2.8e-4 in a leg whose current is 0.24 A ended its 50 rounds at 2.9 A
    // and 473 K, and was kept with a warning as a slow solve's last round is.
    std::vector<double> changes;
    // (Said as not converged - a step in time takes a smaller step, a
    // laser's sweep keeps its points before - and as run away: a step at
    // rest or in frequency refuses it, where one not converged is a
    // warning. A thermoelectric's way out said where the physics solved
    // have one - not another of the model's.)
    auto ranAwayWhy = [&] {
        const std::size_t least = std::size_t(std::min_element(changes.begin() + 1, changes.end()) - changes.begin());
        bool thermo = false;
        for (int i : subset)
            if (const Node* p = st.problems[std::size_t(i)]->node())
                for (const Node& f : p->children) thermo = thermo || (f.enabled && f.type == QLatin1String("currents/thermoelectric"));
        const QString grew = (subset.size() == 1 ? tr("its change grew from %1 at iteration %2 to %3 at %4, and what it reached is not kept")
                                                 : tr("their change grew from %1 at iteration %2 to %3 at %4, and what they reached is not kept"))
                                 .arg(changes[least], 0, 'g', 3)
                                 .arg(least + 1)
                                 .arg(changes.back(), 0, 'g', 3)
                                 .arg(changes.size());
        detail::Problem& one = *st.problems[std::size_t(subset.front())];
        return (subset.size() == 1 ? tr("%1: %2 did not converge - it ran away: by Picard's iterations, %3")
                                         .arg(st.node.name(), one.node() ? one.node()->name() : one.field().tag, grew)
                                   : tr("%1: the coupled physics did not converge - they ran away: solved in turn, %2").arg(st.node.name(), grew))
            + (thermo ? tr(". A thermoelectric does so under a voltage drive where its S²T is large beside its resistance and its conductance "
                           "of heat (its ZT about 1 or more): drive it by a current")
                      : QString());
    };
    for (int it = 0; it < iterations; ++it) {
        double change = 0;
        for (int i : subset) {
            Field& f = st.s.fields()[std::size_t(st.which[std::size_t(i)])];
            const std::vector<double> before = f.values;
            solved[std::size_t(i)] = std::max(solved[std::size_t(i)], char(1));
            if (!st.problems[std::size_t(i)]->solve(optionsOf(i), error)) {
                // (Its own failing - a Newton's method stopped, a solution
                // not finite - after the change grew: the runaway's.)
                if (loop && detail::ranAway(changes, st.tolerance, true))
                    *error = ranAwayWhy() + QStringLiteral(" (at iteration %1: %2)").arg(it + 1).arg(*error);
                return false;
            }
            solved[std::size_t(i)] = 2;
            double num = 0, den = 0;
            for (std::size_t k = 0; k < f.values.size() && k < before.size(); ++k) {
                const double d = f.values[k] - before[k];
                num += d * d;
                den += f.values[k] * f.values[k];
            }
            change = std::max(change, den > 0 ? std::sqrt(num / den) : std::sqrt(num));
        }
        if (!loop) return true;
        if (log) st.s.log << tr("%1, iteration %2: relative change %3").arg(st.node.name()).arg(it + 1).arg(change, 0, 'g', 3);
        if (change < st.tolerance && it > 0) return true;
        changes.push_back(change);
    }
    if (detail::ranAway(changes, st.tolerance, false)) {
        *error = ranAwayWhy();
        return false;
    }
    // (Named: a step may have more than one group in turn.)
    QStringList names;
    for (int i : subset) {
        detail::Problem& p = *st.problems[std::size_t(i)];
        names << (p.node() ? p.node()->name() : p.field().tag);
    }
    const QString last = names.takeLast();
    *error = tr("%1: the coupled physics did not converge in %2 iterations: %3")
                 .arg(st.node.name())
                 .arg(st.maxIterations)
                 .arg(names.isEmpty() ? last : tr("%1 and %2").arg(names.join(QLatin1String(", ")), last));
    return false;
}

/// Solves the problems \a subset of \a st in the order of what they read:
/// each once after those it reads, those that read each other in turn till
/// they agree (solveOrder3()). In turn all together, a flow nothing fed back
/// into was solved again and again for the heat it carries - and stalled the
/// third time. \a optionsOf gives each one's options; \a log the rounds
/// said. With \a unsolved, what comes after physics solved but not agreed
/// (or that stop later on) is solved all the same; one that fails the first
/// time ends it, those not begun then named there.
bool solveTogether(Step& st, const std::vector<int>& subset, const std::function<SolveOptions(int)>& optionsOf, bool log, QString* error,
                   QStringList* unsolved = nullptr)
{
    std::vector<char> solved(st.problems.size(), 0);
    QString said;
    for (const std::vector<int>& group :
         solveOrder3(subset, [&st](int i, int j) { return st.problems[std::size_t(i)]->reads(st.which[std::size_t(j)]); })) {
        QString why;
        if (solveGroup(st, group, optionsOf, log, solved, &why)) continue;
        const bool goOn = unsolved && why.contains(QLatin1String("did not converge")) && !why.contains(QLatin1String("ran away"))
            && std::all_of(group.begin(), group.end(), [&solved](int i) { return solved[std::size_t(i)] == 2; });
        if (said.isEmpty() || !goOn) said = why;
        if (!goOn) break;
    }
    if (said.isEmpty()) return true;
    *error = said;
    if (unsolved)
        for (int i : subset)
            if (solved[std::size_t(i)] == 0) {
                detail::Problem& p = *st.problems[std::size_t(i)];
                *unsolved << (p.node() ? p.node()->name() : p.field().tag);
            }
    return false;
}

/// Whether the problems \a subset of \a st converged; else why, for a step
/// whose modes, states or eigenvalues would be of a field not solved.
bool solvedBefore(const Step& st, const std::vector<int>& subset, QString* error)
{
    for (int i : subset)
        if (!st.problems[std::size_t(i)]->converged()) {
            detail::Problem& p = *st.problems[std::size_t(i)];
            *error = tr("%1: %2 did not converge in %3 Newton steps - what it solves would be of a field not solved: raise the step's "
                        "Maximum iterations, or solve it in a Stationary step before")
                         .arg(st.node.name(), p.node() ? p.node()->name() : p.field().tag)
                         .arg(st.maxIterations);
            return false;
        }
    return true;
}

bool stationaryStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    // A field not solved before starts from its initial values (a step
    // before leaves its own as the next one's start).
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    const bool sweep = node.flag(QStringLiteral("sweep"));
    std::vector<int> all;
    for (int i = 0; i < int(st.problems.size()); ++i) all.push_back(i);
    if (!tell(0.1, tr("Solving %1").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    QString why;
    QStringList unsolved;
    if (!solveTogether(st, all, [&](int) { return st.options; }, true, &why, &unsolved)) {
        // (One not converged is kept, with a warning - but not where others
        // are then not solved at all: a heat after a turbulent flow was shown
        // at its initial temperature, as a result.)
        if (!unsolved.isEmpty() && why.contains(QLatin1String("did not converge"))) {
            *error = tr("%1. Not solved after it: %2").arg(why, unsolved.join(QLatin1String(", ")));
            return false;
        }
        if (why.contains(QLatin1String("did not converge")) && !why.contains(QLatin1String("ran away"))) *warnings << why;
        else {
            *error = why;
            return false;
        }
    }
    if (sweep) {
        // Once more with the terminals (coils) swept.
        SolveOptions o = st.options;
        o.sweep = true;
        for (auto& p : st.problems)
            if (p->field().type == QLatin1String("electrostatics") || p->field().type == QLatin1String("currents")
                || p->field().type == QLatin1String("magnetic"))
                if (!p->solve(o, error)) return false;
    }
    for (auto& p : st.problems) p->setGlobals();
    // After a step in time or frequency: its last solution with these.
    if (s.snapshotCount() > 0) s.replaceLastSnapshot();
    return true;
}

/// The mode of mode analysis \a tag a semiconductor's Optical Generation
/// is lit by (its number: 1 the highest index), 0 when none asks.
int litMode(const Solution& s, const QString& tag)
{
    for (const Node* p : s.model().physics()) {
        if (!p->enabled || p->type != QLatin1String("semiconductor")) continue;
        for (const Node& f : p->children) {
            if (!f.enabled || f.type != QLatin1String("semiconductor/optical")) continue;
            QString mode = f.text(QStringLiteral("mode")).trimmed();
            if (mode.isEmpty()) mode = QStringLiteral("emw");
            if (mode == tag) return std::max(1, f.integer(QStringLiteral("number")));
        }
    }
    return 0;
}

bool spectrumOptionsOf(const Node& node, const Scope& scope, detail::SpectrumOptions& o, int* photonAxis, QString* error, QStringList* warnings = nullptr);
void countsCapped(const Node& node, std::initializer_list<const char*> keys, int most, QStringList* warnings);

/// A spectrum's energies with the photon's \a photon among them - not again
/// when one is it to rounding (the spectrum's value there is the photon's:
/// spectrumAt() takes the nearest within 1e-9; two energies a rounding
/// apart made the Kramers-Kronig integral's interval between them of no
/// width).
void addPhoton(std::vector<double>& energies, double photon)
{
    for (double E : energies)
        if (std::abs(E - photon) <= 1e-9 * photon) return;
    energies.push_back(photon);
}

/// A laser's gain from its quantum wells, at its mode's photon energy
/// \a photon (J): the wells solved, their spectrum - a Spectrum step's
/// options - at each density asked, its TE (TM) gain -α there.
bool laserGainTable(Step& st, detail::Problem& laser, const detail::GainRequest& rq, double photon, QString* error)
{
    Solution& s = st.s;
    const Node* spectrum = nullptr;
    for (const Node* study : s.model().studies()) {
        bool mine = false;
        for (const Node& step : study->children) mine = mine || step.tag == st.node.tag;
        for (const Node& step : study->children)
            if (!spectrum && step.type == QLatin1String("spectrum") && (rq.spectrum.isEmpty() ? mine : step.tag == rq.spectrum)) spectrum = &step;
    }
    if (!spectrum) {
        *error = rq.spectrum.isEmpty() ? tr("%1: its laser's gain is its wells' spectrum, as a Spectrum step says - its states, broadening: give "
                                            "the study one (disabled: it is not solved, only read)")
                                             .arg(st.node.name())
                                       : tr("%1: there is no Spectrum step %2").arg(st.node.name(), rq.spectrum);
        return false;
    }
    detail::SpectrumOptions o;
    int axis = 1;
    QStringList capped;
    if (!spectrumOptionsOf(*spectrum, s.parameters().scope, o, &axis, error, &capped)) return false;
    for (const QString& w : capped)
        if (!s.log.contains(QStringLiteral("Warning: ") + w)) s.log << QStringLiteral("Warning: ") + w;
    o.solve = st.options;
    // (Its own energies with the photon's; its gain alone: no index.)
    addPhoton(o.energies, photon);
    o.kramersKronig = false;
    detail::Problem* qp = nullptr;
    for (auto& p : st.problems)
        if (p->field().tag == rq.wells && p->field().type == QLatin1String("quantum")) qp = p.get();
    if (!qp) {
        *error = tr("%1: the quantum wells %2 are not among its physics").arg(st.node.name(), rq.wells);
        return false;
    }
    // (What the wells say, each thing once - not at each density; their
    // index's window not: the gain is their absorption alone.)
    const qsizetype logged = s.log.size();
    if (!qp->solve(o.solve, error)) return false;
    auto table = std::make_shared<detail::GainTable>();
    table->photon = photon;
    for (int k = 0; k < rq.points; ++k) {
        const double N = rq.Nmin * std::pow(rq.Nmax / rq.Nmin, double(k) / (rq.points - 1));
        o.density = N;
        double v[4];
        if (qp->solveSpectrum(o, error) < 0) return false;
        if (!qp->spectrumAt(photon, v)) {
            *error = tr("%1: %2's spectrum has no value at the photon's energy").arg(st.node.name(), rq.wells);
            return false;
        }
        table->N.push_back(N);
        table->g.push_back(-v[rq.tm ? 1 : 0]);
    }
    table->prepare();
    {
        QStringList said;
        for (qsizetype k = logged; k < s.log.size(); ++k) {
            const QString& line = s.log[k];
            if (line.contains(QLatin1String("Kramers-Kronig")) || said.contains(line)) continue;
            if (line.startsWith(QLatin1String("Warning: "))) said << line;
        }
        s.log.erase(s.log.begin() + logged, s.log.end());
        s.log << said;
    }
    // (Its transparency: where the gain crosses nought, by the table.)
    double Ntr = NaN;
    for (std::size_t k = 0; k + 1 < table->N.size(); ++k)
        if (table->g[k] <= 0 && table->g[k + 1] > 0)
            Ntr = table->N[k] * std::pow(table->N[k + 1] / table->N[k], -table->g[k] / (table->g[k + 1] - table->g[k]));
    s.log << tr("%1: the wells %2's %3 gain at %4 eV, %5 densities from %6 to %7 per cm³: %8 to %9 per cm, transparency %10")
                 .arg(st.node.name(), rq.wells, rq.tm ? QStringLiteral("TM") : QStringLiteral("TE"), formatNumber(photon / 1.602176634e-19, 5))
                 .arg(rq.points)
                 .arg(formatNumber(rq.Nmin * 1e-6, 3), formatNumber(rq.Nmax * 1e-6, 3), formatNumber(table->g.front() / 100, 4),
                      formatNumber(table->g.back() / 100, 4),
                      std::isfinite(Ntr) ? formatNumber(Ntr * 1e-6, 4) + QStringLiteral(" per cm³") : tr("not reached"));
    laser.setGainTable(table);
    return true;
}

/// A laser's light against its current: the contact asked held at each
/// voltage, the physics at rest solved there (a semiconductor's lasing in
/// the mode its Eigenfrequency step kept, solved before) - each point a
/// solution, by voltage.
bool laserStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    // Its semiconductor that lases; the physics solved at each point (not
    // modes: the cavity's is its Eigenfrequency step's).
    detail::Problem* laser = nullptr;
    std::vector<int> solved;
    for (int i = 0; i < int(st.problems.size()); ++i) {
        detail::Problem& p = *st.problems[std::size_t(i)];
        if (!laser && !p.lasingMode().isEmpty()) laser = &p;
        if (!p.modal() && p.field().type != QLatin1String("quantum")) solved.push_back(i);
    }
    if (!laser) {
        *error = tr("%1: none of its physics lases - a semiconductor with a Lasing (Cavity Mode) on its gain region").arg(node.name());
        return false;
    }
    const QString mode = laser->lasingMode();
    if (!s.global(mode + QStringLiteral(".U")) || s.fieldIndex(mode) < 0 || !s.fields()[std::size_t(s.fieldIndex(mode))].solved) {
        *error = tr("%1: its laser's mode, %2's, is not solved - an Eigenfrequency step before it (the mode it keeps lases)").arg(node.name(), mode);
        return false;
    }
    // Its gain from quantum wells: tabulated at the mode's photon energy.
    if (const std::optional<detail::GainRequest> rq = laser->gainRequest()) {
        const double photon = 6.62607015e-34 * s.global(mode + QStringLiteral(".freq")).value_or(0.0);
        if (!laserGainTable(st, *laser, *rq, photon, error)) return false;
    }
    {
        QString cannot;
        if (!laser->readyToLase(&cannot)) {
            *error = tr("%1: %2").arg(node.name(), cannot);
            return false;
        }
    }
    const QString contact = node.text(QStringLiteral("contact")).trimmed();
    Dim dim;
    QString why;
    const std::optional<std::vector<double>> listed = valueList(node.text(QStringLiteral("voltages")), s.parameters().scope, &dim, &why);
    if (!listed || listed->empty()) {
        *error = tr("%1: the voltages: %2").arg(node.name(), listed ? tr("none") : why);
        return false;
    }
    if (!dim.isNone() && !(dim == Dim::voltage())) {
        *error = tr("%1: the voltages are in %2, not in V").arg(node.name(), dimName(dim));
        return false;
    }
    if (!laser->holdContact(contact, (*listed)[0])) {
        *error = tr("%1: %2 has no metal contact %3").arg(node.name(), laser->field().tag, contact);
        return false;
    }
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    // Its own series: the voltages.
    s.clearSnapshots();
    s.modeAnalysis = s.quantumStates = s.eigenfrequencies = s.frequencyDomain = s.timeDependent = false;
    s.photonAxis = 0;
    s.setMode(0);
    s.biasAxis = true;
    const std::vector<double>& volts = *listed;
    const QString semi = laser->field().tag + QLatin1Char('.');
    std::vector<double> current, light, net;   // by point: I, Pout, Gnet
    auto threshold = [&s, &node, &semi, &mode, &current, &light, &net, &volts, warnings]() {
        // Its threshold: the light's line above it (its points of net gain
        // nought to 1e-3 of 1/τp, the first left out - the knee), back to no
        // light; the voltage at that current. (Each case said as it is: two
        // points lasing were "below threshold at every point", every point
        // lasing gave NaN V, leakage a threshold of -58 mA: the update check
        // of 110e8b9.)
        const double rate = 1 / s.global(semi + QStringLiteral("tauph")).value_or(std::numeric_limits<double>::infinity());
        std::vector<std::size_t> above;
        for (std::size_t k = 0; k < current.size(); ++k)
            if (std::isfinite(net[k]) && std::isfinite(light[k]) && net[k] > -1e-3 * rate) above.push_back(k);
        if (current.empty()) return;
        if (above.empty()) {
            s.log << tr("%1: below threshold at every point (its net gain at the last %2 per second)").arg(node.name(), formatNumber(net.back(), 3));
            return;
        }
        if (!above.empty() && above.front() == 0)
            *warnings << tr("%1: it lases from its first point, %2: its threshold is below it - start the voltages lower")
                             .arg(node.name(), formatQuantity(volts.front(), Dim::voltage()));
        if (above.size() < 3) {
            s.log << tr("%1: lasing at its last %2 only - too few points above threshold to draw its line: more voltages above %3")
                         .arg(node.name(), above.size() == 1 ? tr("point") : tr("%1 points").arg(above.size()),
                              formatQuantity(volts[above.front()], Dim::voltage()));
            return;
        }
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        const std::size_t first = above[1];
        int n = 0;
        for (std::size_t k : above) {
            if (k < first) continue;
            sx += current[k];
            sy += light[k];
            sxx += current[k] * current[k];
            sxy += current[k] * light[k];
            ++n;
        }
        const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx), at = (sy - slope * sx) / n;
        const double Ith = -at / slope;
        const double photon = 6.62607015e-34 * s.global(mode + QStringLiteral(".freq")).value_or(0.0);
        const QString line = tr("slope %1 W/A, %2 of a photon an electron (ħω/q %3 V)")
                                 .arg(formatNumber(slope, 4), formatNumber(photon > 0 ? slope / (photon / 1.602176634e-19) : NaN, 4),
                                      formatNumber(photon / 1.602176634e-19, 5));
        if (!(Ith > 0) || !(slope > 0)) {
            s.log << tr("%1: its light's line reaches none at %2 - no threshold (a current that leaks past the gain region, or "
                        "points above too far from it); %3")
                         .arg(node.name(), formatQuantity(Ith, Dim::current()), line);
            return;
        }
        double Vth = NaN;
        for (std::size_t k = 0; k + 1 < current.size(); ++k)
            if ((current[k] - Ith) * (current[k + 1] - Ith) <= 0 && current[k + 1] != current[k])
                Vth = volts[k] + (volts[k + 1] - volts[k]) * (Ith - current[k]) / (current[k + 1] - current[k]);
        s.log << tr("%1: threshold %2 at %3 (its light's line back to none); %4")
                     .arg(node.name(), formatQuantity(Ith, Dim::current()),
                          std::isfinite(Vth) ? formatQuantity(Vth, Dim::voltage())
                                             : Ith < current.front() ? tr("a voltage below the first point's") : tr("a voltage above the last point's"),
                          line);
    };
    for (std::size_t k = 0; k < volts.size(); ++k) {
        if (!tell(double(k) / double(volts.size()), tr("%1: %2 at %3").arg(node.name(), contact, formatQuantity(volts[k], Dim::voltage())))) {
            laser->holdContact(contact, NaN);
            *error = tr("cancelled");
            return false;
        }
        laser->holdContact(contact, volts[k]);
        if (!solveTogether(st, solved, [&](int) { return st.options; }, false, &why)) {
            laser->holdContact(contact, NaN);
            // (The points before kept: the semiconductor says "failed to
            // converge" on its way to a voltage - this looked for "did not
            // converge" alone, and the whole curve was lost: the update
            // check of 110e8b9, 5.)
            if ((why.contains(QLatin1String("did not converge")) || why.contains(QLatin1String("failed to converge"))) && k > 0) {
                *warnings << tr("%1: stopped at %2 - %3").arg(node.name(), formatQuantity(volts[k], Dim::voltage()), why);
                threshold();
                return true;
            }
            *error = why;
            return false;
        }
        s.setTime(volts[k]);
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
        current.push_back(s.global(semi + QStringLiteral("I_") + contact).value_or(NaN));
        light.push_back(s.global(semi + QStringLiteral("Pout")).value_or(NaN));
        net.push_back(s.global(semi + QStringLiteral("Gnet")).value_or(NaN));
    }
    laser->holdContact(contact, NaN);
    threshold();
    return true;
}

/// The quantum wells' tables a mode analysis's features ask for, at
/// \a frequency: each wells solved again at fields from -Fmax to Fmax, its
/// spectrum - the study's Spectrum step's, the photon's energy among its -
/// read there; the wells left at their own field.
bool wellTables(Step& st, detail::Problem& modes, double frequency, QString* error)
{
    const std::vector<detail::WellRequest> asked = modes.wellRequests();
    if (asked.empty()) return true;
    Solution& s = st.s;
    const double photon = 6.62607015e-34 * frequency;
    for (const detail::WellRequest& w : asked) {
        // Its Spectrum step: the one named (anywhere, enabled or not), else
        // the mode step's study's first.
        const Node* spectrum = nullptr;
        for (const Node* study : s.model().studies()) {
            bool mine = false;
            for (const Node& step : study->children) mine = mine || step.tag == st.node.tag;
            for (const Node& step : study->children)
                if (!spectrum && step.type == QLatin1String("spectrum") && (w.spectrum.isEmpty() ? mine : step.tag == w.spectrum)) spectrum = &step;
        }
        if (!spectrum) {
            *error = w.spectrum.isEmpty() ? tr("%1: the wells' absorption is their spectrum's as a Spectrum step says - its energies the "
                                               "Kramers-Kronig window about the photon's, its broadening, excitons: give the study one")
                                                .arg(st.node.name())
                                          : tr("%1: there is no Spectrum step %2").arg(st.node.name(), w.spectrum);
            return false;
        }
        detail::SpectrumOptions o;
        int axis = 1;
        QStringList capped;
        if (!spectrumOptionsOf(*spectrum, s.parameters().scope, o, &axis, error, &capped)) return false;
        for (const QString& w : capped)
            if (!s.log.contains(QStringLiteral("Warning: ") + w)) s.log << QStringLiteral("Warning: ") + w;
        o.solve = st.options;
        const auto [lo, hi] = std::minmax_element(o.energies.begin(), o.energies.end());
        if (photon < *lo || photon > *hi) {
            *error = tr("%1: the photon's %2 eV is not within %3's energies (%4 to %5 eV): the Kramers-Kronig window must hold it")
                         .arg(st.node.name(), formatNumber(photon / 1.602176634e-19, 5), spectrum->name(), formatNumber(*lo / 1.602176634e-19, 4),
                              formatNumber(*hi / 1.602176634e-19, 4));
            return false;
        }
        addPhoton(o.energies, photon);
        detail::Problem* qp = nullptr;
        for (auto& p : st.problems)
            if (p->field().tag == w.wells && p->field().type == QLatin1String("quantum")) qp = p.get();
        if (!qp) {
            *error = tr("%1: the quantum wells %2 are not solved in it (among its physics)").arg(st.node.name(), w.wells);
            return false;
        }
        if (!(w.Fmax > 0) || !std::isfinite(w.Fmax)) {
            *error = tr("%1: the wells' largest field must be more than 0").arg(st.node.name());
            return false;
        }
        const int n = std::clamp(w.Fpoints, 2, 201);
        auto table = std::make_shared<detail::WellTable>();
        table->photon = photon;
        const double own = qp->wellField();
        for (int k = 0; k < n; ++k) {
            const double F = -w.Fmax + 2 * w.Fmax * k / (n - 1);
            qp->setWellField(F);
            double v[4];
            if (!qp->solve(o.solve, error) || qp->solveSpectrum(o, error) < 0) return false;
            if (!qp->spectrumAt(photon, v)) {
                *error = tr("%1: %2's spectrum has no value at the photon's energy").arg(st.node.name(), w.wells);
                return false;
            }
            table->F.push_back(F);
            table->alphaTE.push_back(v[0]);
            table->alphaTM.push_back(v[1]);
            table->nTE.push_back(v[2]);
            table->nTM.push_back(v[3]);
        }
        qp->setWellField(own);
        if (!qp->solve(o.solve, error) || qp->solveSpectrum(o, error) < 0) return false;
        const auto [least, most] = std::minmax_element(table->alphaTE.begin(), table->alphaTE.end());
        s.log << tr("%1: the wells %2 at %3 fields to ±%4 kV/cm, at %5 eV: α TE from %6 to %7 per cm")
                     .arg(st.node.name(), w.wells)
                     .arg(n)
                     .arg(formatNumber(w.Fmax / 1e5, 4), formatNumber(photon / 1.602176634e-19, 5), formatNumber(*least / 100, 4),
                          formatNumber(*most / 100, 4));
        modes.setWellTable(w.feature, table);
    }
    return true;
}

bool modeStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    // Frequencies, or free-space wavelengths.
    Dim dim;
    QString why;
    const std::optional<std::vector<double>> listed = valueList(node.text(QStringLiteral("frequency")), s.parameters().scope, &dim, &why);
    if (!listed) {
        *error = tr("%1: the frequency: %2").arg(node.name(), why);
        return false;
    }
    std::vector<double> frequencies;
    for (double v : *listed) {
        const double f = dim == Dim::length() ? (v > 0 ? 299792458.0 / v : 0) : v;
        if (!(f > 0) || !std::isfinite(f)) {
            *error = tr("%1: a frequency (or wavelength) of %2: it must be more than 0").arg(node.name(), formatNumber(v));
            return false;
        }
        frequencies.push_back(f);
    }
    if (!dim.isNone() && !(dim == Dim::of(0, 0, -1)) && !(dim == Dim::length())) {
        *error = tr("%1: the frequency is in %2: give Hz, or a wavelength in m").arg(node.name(), dimName(dim));
        return false;
    }
    const int count = std::clamp(node.integer(QStringLiteral("modes")), 1, 200);
    // The domains whose modes it keeps (none: those nearest the index).
    std::vector<char> track;
    {
        QString trackWhy;
        const QVector<int> picked = resolveSelection(s.topology(), s.model(), Level::Domain, node.value(QStringLiteral("track")).toObject(), &trackWhy);
        if (!trackWhy.isEmpty()) {
            *error = tr("%1: the domains it tracks: %2").arg(node.name(), trackWhy);
            return false;
        }
        if (!picked.isEmpty()) {
            track.assign(s.topology().domains.size(), 0);
            for (int d : picked) track[std::size_t(d)] = 1;
        }
    }
    // Which it keeps and which it chooses: above an index, below a loss
    // (dB/cm), of a polarization by its TE fraction.
    SolveOptions kept;
    kept.track = track;
    kept.polarization = node.text(QStringLiteral("polarization")) == QLatin1String("te")   ? 1
                        : node.text(QStringLiteral("polarization")) == QLatin1String("tm") ? 2
                                                                                            : 0;
    for (const auto& [key, member, what] :
         {std::tuple{QStringLiteral("minneff"), &SolveOptions::minNeff, tr("the effective index above")},
          std::tuple{QStringLiteral("maxloss"), &SolveOptions::maxAlpha, tr("the loss below (dB/cm)")},
          std::tuple{QStringLiteral("tefraction"), &SolveOptions::teFraction, tr("the TE fraction")}}) {
        if (node.text(key).trimmed().isEmpty()) continue;
        const std::optional<double> v = evaluateConstant(node.text(key), s.parameters().scope, Dim(), &why);
        if (!v || !(*v >= 0) || (key == QLatin1String("tefraction") && *v > 1)) {
            *error = tr("%1: %2: %3").arg(node.name(), what, v ? tr("from 0%1").arg(key == QLatin1String("tefraction") ? tr(" to 1") : QString()) : why);
            return false;
        }
        // (dB/cm: the power's per metre.)
        kept.*member = key == QLatin1String("maxloss") ? *v * 100 * std::log(10.0) / 10 : *v;
    }
    const QString choose = node.text(QStringLiteral("choose"));
    kept.choose = choose == QLatin1String("share") ? 1 : choose == QLatin1String("te") ? 2 : choose == QLatin1String("tm") ? 3 : 0;
    if (kept.choose == 1 && track.empty()) {
        *error = tr("%1: the mode most in the domains tracked is chosen of none: give it domains to track").arg(node.name());
        return false;
    }
    double guess = 0;
    if (!node.text(QStringLiteral("neff")).trimmed().isEmpty()) {
        const std::optional<double> g = evaluateConstant(node.text(QStringLiteral("neff")), s.parameters().scope, Dim(), &why);
        if (!g || !(*g > 0)) {
            *error = tr("%1: the effective index searched about: %2").arg(node.name(), g ? tr("it must be more than 0") : why);
            return false;
        }
        guess = *g;
    }
    std::vector<int> modal, quasi;
    for (int i = 0; i < int(st.problems.size()); ++i) (st.problems[std::size_t(i)]->modal() ? modal : quasi).push_back(i);
    if (modal.empty()) {
        *error = tr("%1: none of its physics has modes (Electromagnetic Waves, Mode Analysis has)").arg(node.name());
        return false;
    }
    if (modal.size() > 1) *warnings << tr("%1: the modes of its first mode analysis only").arg(node.name());
    // (A resonator's modes are an Eigenfrequency step's: a Mode Analysis
    // step on one was solved as such, nothing said.)
    if (st.problems[std::size_t(modal.front())]->field().type == QLatin1String("resonator")) {
        *error = tr("%1: %2 is a resonator - its modes are an Eigenfrequency step's (\"around\" a wavelength or frequency, "
                    "\"count\")")
                     .arg(node.name(), st.problems[std::size_t(modal.front())]->field().tag);
        return false;
    }
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    s.frequencyDomain = true;
    s.modeAnalysis = true;
    // (A choice given - "first" too - is the step's: a derived value's
    // "auto" its mode alone; "first" said once listed every mode.)
    s.modeChosen = s.modeChosen || kept.choose != 0 || (node.props.contains(QStringLiteral("choose")) && !node.props.value(QStringLiteral("choose")).toString().trimmed().isEmpty());
    detail::Problem& modes = *st.problems[std::size_t(modal.front())];
    const QString tag = modes.field().tag;
    // (One mode asked for: it is the branch followed. Several are the set
    // nearest the index - a dispersion's modes, kept as they are. Tracking
    // domains, the mode most in them is the branch - searched about the
    // step's own index: about the last one chosen, a ridge widened drifted
    // down to modes of half the share, 3.103 for 3.168.)
    const bool follow = node.flag(QStringLiteral("follow")) && count == 1 && track.empty();
    if (node.flag(QStringLiteral("follow")) && count == 1 && !track.empty() && s.modeCentres.value(tag, 0) > 0)
        s.log << tr("%1: the mode most in the domains tracked - searched about its own index, not followed").arg(node.name());
    if (follow && s.modeCentres.value(tag) > 0) guess = s.modeCentres.value(tag);
    for (std::size_t k = 0; k < frequencies.size(); ++k) {
        const double f = frequencies[k];
        if (!tell(double(k) / double(frequencies.size()), tr("%1: modes at %2").arg(node.name(), formatQuantity(f, Dim::of(0, 0, -1))))) {
            *error = tr("cancelled");
            return false;
        }
        s.setFrequency(f);
        if (!quasi.empty() && !solveTogether(st, quasi, [&](int) { return st.options; }, false, error)) return false;
        if (!solvedBefore(st, quasi, error)) return false;
        SolveOptions o = st.options;
        o.harmonic = true;
        o.frequency = f;
        o.track = kept.track;
        o.polarization = kept.polarization;
        o.teFraction = kept.teFraction;
        o.minNeff = kept.minNeff;
        o.maxAlpha = kept.maxAlpha;
        o.choose = kept.choose;
        o.keepLayers = node.flag(QStringLiteral("keeplayers"));
        if (!wellTables(st, modes, f, error)) return false;
        const int found = modes.solveModes(o, count, guess, error);
        if (found < 0) return false;
        if (found == 0) *warnings << tr("%1: no mode found at %2").arg(node.name(), formatQuantity(f, Dim::of(0, 0, -1)));
        double centre = 0;
        const int chosen = found > 0 ? std::clamp(modes.chosenMode(), 0, found - 1) : 0;
        for (int m = 0; m < found; ++m) {
            modes.selectMode(m);
            for (auto& p : st.problems) p->setGlobals();
            s.addSnapshot();
            if (m == chosen) s.chooseLastSnapshot();
            centre += s.global(tag + QStringLiteral(".neff")).value_or(0) / found;
        }
        // Where the next frequency (a sweep's next point) searches.
        if (found > 0 && centre > 0) {
            s.modeCentres.insert(tag, centre);
            if (follow) guess = centre;
        }
        // Left selected for the steps after: the mode a semiconductor's
        // Optical Generation asks for, else the one chosen - the first unless
        // the step says (each mode in turn left the last, the lowest index,
        // lighting a photodiode).
        if (found > 0) {
            const int asked = litMode(s, modes.field().tag);
            const int lit = asked > 0 ? std::clamp(asked, 1, found) : chosen + 1;
            if (lit < found) {
                modes.selectMode(lit - 1);
                for (auto& p : st.problems) p->setGlobals();
                // (Its fields that mode's snapshot's now, not the last's.)
                s.leaveAt(s.snapshotCount() - found + lit - 1);
            }
        }
    }
    return true;
}

bool eigenvalueStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    std::vector<int> pdes, others;
    for (int i = 0; i < int(st.problems.size()); ++i)
        (st.problems[std::size_t(i)]->field().type == QLatin1String("pde") ? pdes : others).push_back(i);
    if (pdes.empty()) {
        *error = tr("%1: none of its physics has eigenvalues (a PDE has)").arg(node.name());
        return false;
    }
    if (pdes.size() > 1) *warnings << tr("%1: its first PDE's eigenvalues only").arg(node.name());
    QString why;
    const std::optional<double> shift = evaluateConstant(node.text(QStringLiteral("shift")), s.parameters().scope, Dim(), &why);
    if (!shift) {
        *error = tr("%1: what it searches about: %2").arg(node.name(), why);
        return false;
    }
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    if (!tell(0.1, tr("%1: the eigenvalues").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    if (!others.empty() && !solveTogether(st, others, [&](int) { return st.options; }, false, error)) return false;
    if (!solvedBefore(st, others, error)) return false;
    s.frequencyDomain = true;
    s.modeAnalysis = true;
    detail::Problem& e = *st.problems[std::size_t(pdes.front())];
    const int found = e.solveModes(st.options, std::clamp(node.integer(QStringLiteral("count")), 1, 200), *shift, error);
    if (found < 0) return false;
    if (found == 0) *warnings << tr("%1: no eigenvalue found").arg(node.name());
    for (int k = 0; k < found; ++k) {
        e.selectMode(k);
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
    }
    return true;
}

/// A solid's natural frequencies, K x = ω² M x, the \a solids' first's
/// (the \a others at rest solved first, in turn till they agree): the
/// modes nearest the step's frequency (fshift), each a snapshot at its
/// eigenfrequency - the solid's field the mode, scaled to a largest
/// displacement of 1 -, its globals <tag>.freq, .omega, .omega2 and .mode.
/// The lowest is the one the steps after see.
bool solidModes(Step& st, const std::vector<int>& solids, const std::vector<int>& others, Telling& tell, QStringList* warnings, QString* error)
{
    Solution& s = st.s;
    const Node& node = st.node;
    if (solids.size() > 1) *warnings << tr("%1: its first solid's eigenfrequencies only").arg(node.name());
    const int count = node.integer(QStringLiteral("count"));
    if (count < 1 || count > 200) {
        *error = tr("%1: it finds from 1 to 200 modes, not %2").arg(node.name()).arg(count);
        return false;
    }
    double shift = 0;
    {
        QString why;
        const QString text = node.text(QStringLiteral("fshift")).trimmed();
        if (!text.isEmpty()) {
            const std::optional<double> v = evaluateConstant(text, s.parameters().scope, Dim::of(0, 0, -1), &why);
            if (!v) {
                *error = tr("%1: what it searches about: %2").arg(node.name(), why);
                return false;
            }
            shift = std::max(0.0, *v);
        }
    }
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    if (!tell(0.1, tr("%1: the eigenfrequencies").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    // Prestressed: the solid solved at rest first too (with what it reads),
    // its stress the geometric stiffness's.
    const bool prestress = node.flag(QStringLiteral("prestress"));
    std::vector<int> atRest = others;
    if (prestress) atRest.push_back(solids.front());
    if (!atRest.empty() && !solveTogether(st, atRest, [&](int) { return st.options; }, false, error)) return false;
    if (!solvedBefore(st, atRest, error)) return false;
    s.frequencyDomain = true;
    s.modeAnalysis = true;
    s.eigenfrequencies = true;
    detail::Problem& e = *st.problems[std::size_t(solids.front())];
    SolveOptions mo = st.options;
    mo.prestress = prestress;
    if (prestress) s.log << tr("%1: prestressed - %2 solved at rest first, its stress stiffening its modes").arg(node.name(), e.field().tag);
    const int found = e.solveModes(mo, count, shift, error);
    if (found < 0) return false;
    if (found == 0) *warnings << tr("%1: no eigenfrequency found").arg(node.name());
    const QString tag = e.field().tag + QLatin1Char('.');
    // (A frequency below 0: ω² below 0, buckled - its prestress past a
    // critical load; its frequency 0, said, ω² kept.)
    const auto globals = [&](int k) {
        e.selectMode(k);
        for (auto& p : st.problems) p->setGlobals();
        const std::vector<double>& extra = e.field().extra;
        const double fk = extra.size() > 1 ? extra[1] : s.frequency(), shown = std::max(fk, 0.0);
        const double w2 = (fk < 0 ? -1.0 : 1.0) * std::pow(2 * M_PI * fk, 2);
        s.setGlobal(tag + QStringLiteral("freq"), shown, Dim::of(0, 0, -1), tr("eigenfrequency"));
        s.setGlobal(tag + QStringLiteral("omega"), 2 * M_PI * shown, Dim::of(0, 0, -1), tr("angular eigenfrequency"));
        s.setGlobal(tag + QStringLiteral("omega2"), w2, Dim::of(0, 0, -2), tr("its eigenvalue ω² (below 0: buckled)"));
        s.setGlobal(tag + QStringLiteral("mode"), double(k + 1), Dim(), tr("the mode's number, lowest first"));
        return fk;
    };
    for (int k = 0; k < found; ++k) {
        const double fk = globals(k);
        s.addSnapshot();
        if (fk < 0) {
            const QString said = tr("%1: mode %2 has ω² = %3 below 0 - buckled, its prestress past a critical load (shown at 0 Hz)")
                                     .arg(node.name())
                                     .arg(k + 1)
                                     .arg(formatQuantity(-std::pow(2 * M_PI * fk, 2), Dim::of(0, 0, -2), 4));
            s.log << said;
            *warnings << said;
        } else
            s.log << tr("%1: mode %2 at %3").arg(node.name()).arg(k + 1).arg(formatQuantity(fk, Dim::of(0, 0, -1), 6));
    }
    // (The lowest the one the steps after see, and its globals said.)
    if (found > 0) {
        const int first = s.snapshotCount() - found;
        s.chooseSnapshot(first);
        if (found > 1) {
            globals(0);
            s.leaveAt(first);
        }
    }
    return true;
}

/// A resonator's eigenfrequencies about a frequency or a free-space
/// wavelength ("around"): each mode a solution, by frequency. Without a
/// resonator, a solid's natural frequencies (solidModes).
bool eigenfrequencyStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings,
                        QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    std::vector<int> resonators, solids, others;
    for (int i = 0; i < int(st.problems.size()); ++i) {
        const QString& type = st.problems[std::size_t(i)]->field().type;
        (type == QLatin1String("resonator") ? resonators : others).push_back(i);
        if (type == QLatin1String("solid")) solids.push_back(i);
    }
    if (resonators.empty() && !solids.empty()) {
        std::vector<int> rest;
        for (int i : others)
            if (st.problems[std::size_t(i)]->field().type != QLatin1String("solid")) rest.push_back(i);
        return solidModes(st, solids, rest, tell, warnings, error);
    }
    if (resonators.empty()) {
        *error = tr("%1: none of its physics has eigenfrequencies (Electromagnetic Waves, Eigenfrequency and Solid Mechanics have)").arg(node.name());
        return false;
    }
    if (resonators.size() > 1) *warnings << tr("%1: its first resonator's eigenfrequencies only").arg(node.name());
    // (A wavelength - a length - or a frequency.)
    const Expression around = Expression::compile(node.text(QStringLiteral("around")), s.parameters().scope);
    double frequency = NaN;
    if (around.isValid() && around.isConstant()) {
        if (around.dim() == Dim::length()) frequency = around.constant() > 0 ? 299792458.0 / around.constant() : NaN;
        else if (around.dim() == Dim::of(0, 0, -1)) frequency = around.constant();
    }
    if (!(frequency > 0)) {
        *error = tr("%1: what it searches about - a frequency (300[THz]) or a free-space wavelength (980[nm]): %2")
                     .arg(node.name(), around.isValid() ? node.text(QStringLiteral("around")) : around.error());
        return false;
    }
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    if (!tell(0.1, tr("%1: the eigenfrequencies").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    if (!others.empty() && !solveTogether(st, others, [&](int) { return st.options; }, false, error)) return false;
    if (!solvedBefore(st, others, error)) return false;
    s.frequencyDomain = true;
    s.modeAnalysis = true;
    s.eigenfrequencies = true;
    SolveOptions o = st.options;
    o.frequency = frequency;
    detail::Problem& e = *st.problems[std::size_t(resonators.front())];
    // (Its count from 1 to 200: 0 and -2 were taken as 1, 500 as 200.)
    const int count = node.integer(QStringLiteral("count"));
    if (count < 1 || count > 200) {
        *error = tr("%1: it finds from 1 to 200 modes, not %2").arg(node.name()).arg(count);
        return false;
    }
    const int found = e.solveModes(o, count, 0, error);
    if (found < 0) return false;
    if (found == 0) *warnings << tr("%1: no eigenfrequency found").arg(node.name());
    int kept = 0;
    double best = -1;
    for (int k = 0; k < found; ++k) {
        e.selectMode(k);
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
        const std::optional<double> q = s.global(e.field().tag + QStringLiteral(".Q"));
        if (q && *q > best) best = *q, kept = k;
    }
    // The mode the steps after see (a laser's): the one asked, else the one
    // of highest Q.
    const int asked = node.integer(QStringLiteral("keep"));
    // (-1 and -3 were taken as 0: the update check of 110e8b9.)
    if (asked < 0) {
        *error = tr("%1: the mode it keeps is 0 (the highest Q) or one of the %2 it found, not %3 (Mode kept for the steps after)")
                     .arg(node.name()).arg(found).arg(asked);
        return false;
    }
    if (asked > found) {
        *error = tr("%1: it keeps mode %2 of the %3 it found (Mode kept for the steps after)").arg(node.name()).arg(asked).arg(found);
        return false;
    }
    if (asked > 0) kept = asked - 1;
    // (Marked: fem_solve says its globals at it, not at the last mode - the
    // update check of 8bd5709.)
    if (found > 0) s.chooseSnapshot(s.snapshotCount() - found + kept);
    if (found > 0 && kept != found - 1) {
        e.selectMode(kept);
        for (auto& p : st.problems) p->setGlobals();
        s.leaveAt(s.snapshotCount() - found + kept);
    }
    if (found > 0) s.log << tr("%1: mode %2 kept for the steps after").arg(node.name()).arg(kept + 1);
    return true;
}

/// A step's quantum wells physics (by problem) and the others, solved first.
bool splitQuantum(const Step& st, std::vector<int>& quantum, std::vector<int>& others, QStringList* warnings, QString* error)
{
    for (int i = 0; i < int(st.problems.size()); ++i)
        (st.problems[std::size_t(i)]->field().type == QLatin1String("quantum") ? quantum : others).push_back(i);
    if (quantum.empty()) {
        *error = tr("%1: none of its physics has quantum states (Quantum Wells has)").arg(st.node.name());
        return false;
    }
    if (quantum.size() > 1) *warnings << tr("%1: its first quantum wells physics only").arg(st.node.name());
    return true;
}

bool statesStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    std::vector<int> quantum, others;
    if (!splitQuantum(st, quantum, others, warnings, error)) return false;
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    if (!tell(0.1, tr("%1: the states").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    // What the states read (a semiconductor's potential) first.
    if (!others.empty() && !solveTogether(st, others, [&](int) { return st.options; }, false, error)) return false;
    if (!solvedBefore(st, others, error)) return false;
    detail::Problem& q = *st.problems[std::size_t(quantum.front())];
    countsCapped(node, {"states"}, 100, warnings);
    const int count = std::clamp(node.integer(QStringLiteral("states")), 1, 100);
    // Self-consistent: the states, then the semiconductor's carriers moved
    // to theirs and it solved again, until those rest.
    if (node.flag(QStringLiteral("consistent"))) {
        const int most = std::max(1, node.integer(QStringLiteral("iterations")));
        QString why;
        const double tolerance = evaluateConstant(node.text(QStringLiteral("sptolerance")), s.parameters().scope, Dim(), &why).value_or(1e-4);
        double change = NaN;
        int turn = 0;
        for (turn = 1; turn <= most; ++turn) {
            if (q.solveModes(st.options, count, 0, error) < 0) return false;
            q.selectMode(0);
            change = 0;
            for (int i : others) {
                const double c = st.problems[std::size_t(i)]->quantumCorrection(error);
                if (std::isnan(c)) return false;
                change = std::max(change, c);
            }
            if (!tell(0.1 + 0.8 * turn / most, tr("%1: Schrödinger-Poisson, turn %2 (%3 Vt)").arg(node.name()).arg(turn).arg(change, 0, 'g', 3))) {
                *error = tr("cancelled");
                return false;
            }
            if (change <= tolerance) break;
            if (!solveTogether(st, others, [&](int) { return st.options; }, false, error)) return false;
        }
        if (change <= tolerance)
            s.log << tr("%1: Schrödinger-Poisson in %2 turns (the quantum potential's last change %3 Vt)").arg(node.name()).arg(turn).arg(change, 0, 'g', 3);
        else
            *warnings << tr("%1: Schrödinger-Poisson not at rest in %2 turns: the quantum potential still moving %3 Vt").arg(node.name()).arg(most).arg(change, 0, 'g', 3);
    }
    s.frequencyDomain = true;
    s.modeAnalysis = true;
    s.quantumStates = true;
    const int found = q.solveModes(st.options, count, 0, error);
    if (found < 0) return false;
    for (int k = 0; k < found; ++k) {
        q.selectMode(k);
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
    }
    return true;
}

/// A Spectrum step's options (\a node's) but its solve's: its photon
/// energies (\a photonAxis: 0 frequencies, 1 energies, 2 wavelengths),
/// broadening, excitons, carriers, subbands, what the absorption is per.
/// A step's counts taken as their most (said: "vstates" 120 was 50
/// without a word).
void countsCapped(const Node& node, std::initializer_list<const char*> keys, int most, QStringList* warnings)
{
    if (!warnings) return;
    for (const char* key : keys) {
        const QString k = QString::fromLatin1(key);
        if (node.text(k).trimmed().isEmpty()) continue;
        if (node.integer(k) > most)
            *warnings << tr("%1: its %2 %3 taken as %4, the most it takes").arg(node.name(), k).arg(node.integer(k)).arg(most);
    }
}

bool spectrumOptionsOf(const Node& node, const Scope& scope, detail::SpectrumOptions& o, int* photonAxis, QString* error, QStringList* warnings)
{
    countsCapped(node, {"states", "cstates", "vstates"}, 50, warnings);
    constexpr double q = 1.602176634e-19, h = 6.62607015e-34, c0 = 299792458.0;
    // Photon energies (eV, J), free-space wavelengths or frequencies.
    Dim dim;
    QString why;
    const std::optional<std::vector<double>> listed = valueList(node.text(QStringLiteral("energies")), scope, &dim, &why);
    if (!listed) {
        *error = tr("%1: the photon energies: %2").arg(node.name(), why);
        return false;
    }
    int& axis = *photonAxis;
    axis = 1;
    if (dim == Dim::length()) axis = 2;
    else if (dim == Dim::of(0, 0, -1)) axis = 0;
    else if (!dim.isNone() && !(dim == Dim::of(2, 1, -2))) {
        *error = tr("%1: the photon energies are in %2: give eV, a wavelength in m or a frequency in Hz").arg(node.name(), dimName(dim));
        return false;
    }
    for (double v : *listed) {
        const double E = axis == 2 ? (v > 0 ? h * c0 / v : 0) : axis == 0 ? h * v : dim.isNone() ? v * q : v;
        if (!(E > 0) || !std::isfinite(E)) {
            *error = tr("%1: a photon energy of %2: they must be more than 0").arg(node.name(), formatNumber(v));
            return false;
        }
        o.energies.push_back(E);
    }
    if (o.energies.empty()) {
        *error = tr("%1: give a photon energy at least").arg(node.name());
        return false;
    }
    // An energy: eV as a plain number or a voltage, J as such.
    auto energy = [&](const QString& key, const QString& what, double* out) {
        const Expression e = Expression::compile(node.text(key), scope);
        if (!e.isValid() || !e.isConstant() || !(e.constant() >= 0) || !std::isfinite(e.constant())) {
            *error = tr("%1: %2: %3").arg(node.name(), what, e.isValid() ? tr("it must be a constant of 0 or more") : e.error());
            return false;
        }
        *out = e.dim() == Dim::of(2, 1, -2) ? e.constant() : e.constant() * q;
        return true;
    };
    if (!energy(QStringLiteral("linewidth"), tr("its broadening"), &o.linewidth)) return false;
    const QString shape = node.text(QStringLiteral("lineshape"));
    o.lineshape = shape == QLatin1String("gaussian") ? 1 : shape == QLatin1String("sech") ? 2 : 0;
    o.excitons = node.flag(QStringLiteral("excitons"));
    const QString excitonModel = node.text(QStringLiteral("excitonmodel"));
    o.excitonModel = excitonModel == QLatin1String("bastard") ? 1 : excitonModel == QLatin1String("coupled") ? 2 : 0;
    o.excitonSize = node.integer(QStringLiteral("excitonsize"));
    o.excitonDrawn = node.flag(QStringLiteral("excitondrawn"));
    countsCapped(node, {"excitonpairs"}, 64, warnings);
    if (warnings && node.integer(QStringLiteral("excitonpairs")) < 0)
        *warnings << tr("%1: its excitonpairs %2 taken as 0, the defaults").arg(node.name()).arg(node.integer(QStringLiteral("excitonpairs")));
    o.excitonPairs = std::clamp(node.integer(QStringLiteral("excitonpairs")), 0, 64);
    if (o.excitonSize != 0 && (o.excitonSize < 100 || o.excitonSize > 20000)) {
        *error = tr("%1: the coupled excitons' size: a whole number from 100 to 20000").arg(node.name());
        return false;
    }
    o.continuum = node.text(QStringLiteral("continuum")) == QLatin1String("bound") ? 1 : 0;
    if (!energy(QStringLiteral("fade"), tr("its fade"), &o.fade)) return false;
    o.bulkExcitons = node.flag(QStringLiteral("bulkexcitons"));
    if (!node.text(QStringLiteral("urbach")).trimmed().isEmpty()) {
        // (With the continuum "states" the bulk's lines are its excitons'
        // alone: without them, nothing takes it.)
        if (warnings && o.continuum == 0 && !o.bulkExcitons)
            *warnings << tr("%1: its Urbach width is not used: with the continuum \"states\" it broadens the bulk's excitons' lines alone "
                            "(\"bulkexcitons\" off)").arg(node.name());
        if (!energy(QStringLiteral("urbach"), tr("its Urbach width"), &o.urbach)) return false;
        if (!(o.urbach > 0)) {
            *error = tr("%1: its Urbach width must be more than 0 (empty: the spectrum's line)").arg(node.name());
            return false;
        }
    }
    if (!node.text(QStringLiteral("dlinewidth")).trimmed().isEmpty()) {
        // (Energy per field: C m.)
        const std::optional<double> d = evaluateConstant(node.text(QStringLiteral("dlinewidth")), scope, Dim::of(1, 0, 1, 1), &why);
        if (!d || *d < 0) {
            *error = tr("%1: the broadening's growth with the field: %2").arg(node.name(), d ? tr("it must be 0 or more") : why);
            return false;
        }
        o.dlinewidth = *d;
    }
    if (!node.text(QStringLiteral("linewidthslope")).trimmed().isEmpty()) {
        const std::optional<double> d = evaluateConstant(node.text(QStringLiteral("linewidthslope")), scope, Dim(), &why);
        if (!d || !(*d >= 0 && *d <= 10)) {
            *error = tr("%1: the broadening's growth with the photon's energy: %2").arg(node.name(), d ? tr("it is from 0 to 10 (meV per meV)") : why);
            return false;
        }
        o.linewidthSlope = *d;
    }
    if (!node.text(QStringLiteral("epsr")).trimmed().isEmpty()) {
        const std::optional<double> e = evaluateConstant(node.text(QStringLiteral("epsr")), scope, Dim(), &why);
        if (!e || !(*e > 0)) {
            *error = tr("%1: the excitons' permittivity: %2").arg(node.name(), e ? tr("it must be more than 0") : why);
            return false;
        }
        o.epsr = *e;
    }
    const std::optional<double> density = evaluateConstant(node.text(QStringLiteral("density")), scope, Dim::of(-3), &why);
    if (!density || *density < 0) {
        *error = tr("%1: the carriers: %2").arg(node.name(), density ? tr("they must be 0 or more") : why);
        return false;
    }
    o.density = *density;
    if (!node.text(QStringLiteral("nr")).trimmed().isEmpty()) {
        const std::optional<double> n = evaluateConstant(node.text(QStringLiteral("nr")), scope, Dim(), &why);
        if (!n || !(*n > 0)) {
            *error = tr("%1: the refractive index: %2").arg(node.name(), n ? tr("it must be more than 0") : why);
            return false;
        }
        o.index = *n;
    }
    o.states = std::clamp(node.integer(QStringLiteral("states")), 1, 50);
    // The subbands that enter, and how they are chosen.
    o.cstates = node.text(QStringLiteral("cstates")).trimmed().isEmpty() ? 0 : std::clamp(node.integer(QStringLiteral("cstates")), 0, 50);
    o.vstates = node.text(QStringLiteral("vstates")).trimmed().isEmpty() ? 0 : std::clamp(node.integer(QStringLiteral("vstates")), 0, 50);
    for (const auto& [key, out] : {std::pair{QStringLiteral("cutoff_c"), &o.cutoffC}, std::pair{QStringLiteral("cutoff_v"), &o.cutoffV}}) {
        if (node.text(key).trimmed().isEmpty()) continue;
        const std::optional<double> c = evaluateConstant(node.text(key), scope, Dim(), &why);
        if (!c || *c < 0) {
            *error = tr("%1: its wall cutoff: %2").arg(node.name(), c ? tr("it must be 0 or more") : why);
            return false;
        }
        *out = *c;
    }
    o.select = node.text(QStringLiteral("select")) == QLatin1String("localized") ? 1 : 0;
    // (Given, the continuum "bound"'s too: a state its well holds in a field.)
    if (o.select == 1 || !node.text(QStringLiteral("pmin")).trimmed().isEmpty()) {
        const std::optional<double> p = evaluateConstant(node.text(QStringLiteral("pmin")), scope, Dim(), &why);
        if (!p || *p < 0 || *p > 1) {
            *error = tr("%1: the least share in the wells: %2").arg(node.name(), p ? tr("it must be between 0 and 1") : why);
            return false;
        }
        o.localized = *p;
    }
    o.broaden = node.text(QStringLiteral("broaden")) == QLatin1String("window") ? 1 : 0;
    if (o.broaden == 1 && !energy(QStringLiteral("window_ext"), tr("the window's extension"), &o.windowExt)) return false;
    {
        // (The wells', the stack's, or a length - as a choice, or as a length
        // written in its place.)
        const QString n = node.text(QStringLiteral("normalize")).trimmed();
        if (n.isEmpty() || n == QLatin1String("wells")) o.normalize = 0;
        else if (n == QLatin1String("stack")) o.normalize = 1;
        else {
            const std::optional<double> l = evaluateConstant(n == QLatin1String("length") ? node.text(QStringLiteral("normlength")) : n, scope, Dim::length(), &why);
            if (!l || !(*l > 0)) {
                *error = tr("%1: the absorption's length: %2").arg(node.name(), l ? tr("it must be more than 0") : why);
                return false;
            }
            o.normalize = 2;
            o.normLength = *l;
        }
    }
    // (The k·p bands' in-plane k grid.)
    o.kpoints = node.text(QStringLiteral("kpoints")).trimmed().isEmpty() ? 121 : std::clamp(node.integer(QStringLiteral("kpoints")), 11, 2000);
    return true;
}

bool spectrumStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    std::vector<int> quantum, others;
    if (!splitQuantum(st, quantum, others, warnings, error)) return false;
    constexpr double h = 6.62607015e-34;
    detail::SpectrumOptions o;
    o.solve = st.options;
    int axis = 1;
    if (!spectrumOptionsOf(node, s.parameters().scope, o, &axis, error, warnings)) return false;
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    if (!tell(0.1, tr("%1: the spectrum").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    if (!others.empty() && !solveTogether(st, others, [&](int) { return st.options; }, false, error)) return false;
    if (!solvedBefore(st, others, error)) return false;
    s.frequencyDomain = true;
    s.photonAxis = axis;
    detail::Problem& qp = *st.problems[std::size_t(quantum.front())];
    const int points = qp.solveSpectrum(o, error);
    if (points < 0) return false;
    s.setMode(0);
    for (int k = 0; k < points; ++k) {
        s.setFrequency(o.energies[std::size_t(k)] / h);
        qp.selectSpectrum(k);
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
    }
    return true;
}

bool bandsStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    std::vector<int> quantum, others;
    if (!splitQuantum(st, quantum, others, warnings, error)) return false;
    const Scope& scope = s.parameters().scope;
    QString why;
    detail::SpectrumOptions o;
    o.solve = st.options;
    const std::optional<double> kmax = evaluateConstant(node.text(QStringLiteral("kmax")), scope, Dim::of(-1), &why);
    if (!kmax || !(*kmax > 0)) {
        *error = tr("%1: the largest k: %2").arg(node.name(), kmax ? tr("it must be more than 0") : why);
        return false;
    }
    o.kmax = *kmax;
    o.kpoints = std::clamp(node.integer(QStringLiteral("points")), 2, 2000);
    countsCapped(node, {"states"}, 50, warnings);
    countsCapped(node, {"points"}, 2000, warnings);
    o.states = std::clamp(node.integer(QStringLiteral("states")), 1, 50);
    o.bound = node.flag(QStringLiteral("bound"));
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    if (!tell(0.1, tr("%1: the valence bands").arg(node.name()))) {
        *error = tr("cancelled");
        return false;
    }
    if (!others.empty() && !solveTogether(st, others, [&](int) { return st.options; }, false, error)) return false;
    if (!solvedBefore(st, others, error)) return false;
    s.frequencyDomain = true;
    s.photonAxis = 3;
    detail::Problem& qp = *st.problems[std::size_t(quantum.front())];
    const int points = qp.solveBands(o, error);
    if (points < 0) return false;
    s.setMode(0);
    for (int k = 0; k < points; ++k) {
        s.setFrequency(o.kpoints > 1 ? o.kmax * k / (o.kpoints - 1) : 0.0);
        qp.selectBands(k);
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
    }
    return true;
}

bool frequencyStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    Dim dim;
    QString why;
    // (A Wavelength Domain step's: free-space wavelengths, or frequencies.)
    const bool byWavelength = node.type == QLatin1String("wavelength");
    const std::optional<std::vector<double>> listed =
        valueList(node.text(byWavelength ? QStringLiteral("wavelengths") : QStringLiteral("frequencies")), s.parameters().scope, &dim, &why);
    if (!listed) {
        *error = (byWavelength ? tr("%1: the wavelengths: %2") : tr("%1: the frequencies: %2")).arg(node.name(), why);
        return false;
    }
    if (byWavelength && !(dim == Dim::length()) && !(dim == Dim::of(0, 0, -1))) {
        *error = tr("%1: the wavelengths are in %2: give lengths (1550[nm]), or frequencies in Hz").arg(node.name(), dim.isNone() ? tr("no unit") : dimName(dim));
        return false;
    }
    if (!byWavelength && !dim.isNone() && !(dim == Dim::of(0, 0, -1))) {
        *error = tr("%1: the frequencies are in %2, not in Hz").arg(node.name(), dimName(dim));
        return false;
    }
    std::vector<double> frequencies = *listed;
    if (byWavelength && dim == Dim::length())
        for (double& v : frequencies) {
            if (!(v > 0) || !std::isfinite(v)) {
                *error = tr("%1: a wavelength of %2: they must be more than 0").arg(node.name(), formatNumber(v));
                return false;
            }
            v = 299792458.0 / v;
        }
    for (double f : frequencies)
        if (!(f >= 0) || !std::isfinite(f)) {
            *error = tr("%1: a frequency of %2: they must be 0 or more").arg(node.name(), formatNumber(f));
            return false;
        }
    if (frequencies.empty()) {
        *error = tr("%1: give a frequency at least").arg(node.name());
        return false;
    }
    bool any = false;
    for (const auto& p : st.problems) any = any || p->harmonic();
    if (!any)
        *warnings << tr("%1: none of its physics has a frequency domain (magnetic fields have): each frequency is solved at rest")
                         .arg(node.name());
    for (auto& p : st.problems)
        if (!p->field().solved) p->initialize();
    // After a mode analysis whose light this step reads (a photodiode's,
    // modulated): its frequencies a series of their own, each with the mode's
    // fields and globals as they are - not after the mode's snapshot at the
    // light's own frequency.
    if (s.modeAnalysis) {
        s.clearSnapshots();
        s.modeAnalysis = s.quantumStates = s.eigenfrequencies = false;
        s.photonAxis = 0;
        s.setMode(0);
    }
    s.frequencyDomain = true;
    const bool sweep = node.flag(QStringLiteral("sweep"));
    std::vector<int> all;
    for (int i = 0; i < int(st.problems.size()); ++i) all.push_back(i);
    // A physics another solves with its own as one system (a piezoelectric
    // solid's electrostatics, a fluid on a solid): at each frequency but
    // nought given to it, not solved on its own - solved in turn, the two did
    // not converge near a resonance, and the potential's imaginary part was
    // lost.
    std::vector<std::pair<int, int>> together;
    for (int i = 0; i < int(st.problems.size()); ++i) {
        if (!st.problems[std::size_t(i)]->harmonic()) continue;
        for (const QString& tag : st.problems[std::size_t(i)]->solvesWith())
            for (int j = 0; j < int(st.problems.size()); ++j)
                if (j != i && st.problems[std::size_t(j)]->field().tag == tag) together.emplace_back(i, j);
    }
    for (std::size_t k = 0; k < frequencies.size(); ++k) {
        const double f = frequencies[k];
        if (!tell(double(k) / double(frequencies.size()), tr("%1: f = %2").arg(node.name(), formatQuantity(f, Dim::of(0, 0, -1))))) {
            *error = tr("cancelled");
            return false;
        }
        s.setFrequency(f);
        auto optionsOf = [&](int i) {
            SolveOptions o = st.options;
            if (st.problems[std::size_t(i)]->harmonic()) {
                o.harmonic = true;
                o.frequency = f;
                o.highestFrequency = *std::max_element(frequencies.begin(), frequencies.end());
                o.sweep = sweep;
            }
            return o;
        };
        std::vector<int> subset = all;
        for (const auto& [i, j] : together) st.problems[std::size_t(i)]->coupleWith(nullptr);
        if (f > 0)
            for (const auto& [i, j] : together) {
                st.problems[std::size_t(i)]->coupleWith(st.problems[std::size_t(j)].get());
                subset.erase(std::remove(subset.begin(), subset.end(), j), subset.end());
            }
        QString failed;
        QStringList unsolved;
        const bool solved = solveTogether(st, subset, optionsOf, false, &failed, &unsolved);
        // (As at rest: what reads physics that did not quite agree is solved
        // all the same - without the list it was not, and kept the field of
        // the frequency before.)
        if (!solved && !unsolved.isEmpty() && failed.contains(QLatin1String("did not converge")))
            failed = tr("%1. Not solved after it: %2").arg(failed, unsolved.join(QLatin1String(", ")));
        if (!solved && (!failed.contains(QLatin1String("did not converge")) || failed.contains(QLatin1String("ran away")) || !unsolved.isEmpty())) {
            for (const auto& [i, j] : together) st.problems[std::size_t(i)]->coupleWith(nullptr);
            *error = failed;
            return false;
        }
        if (!solved) *warnings << failed;
        for (auto& p : st.problems) p->setGlobals();
        s.addSnapshot();
    }
    for (const auto& [i, j] : together) st.problems[std::size_t(i)]->coupleWith(nullptr);
    s.log << tr("%1: %2 frequencies, from %3 to %4")
                 .arg(node.name())
                 .arg(frequencies.size())
                 .arg(formatQuantity(frequencies.front(), Dim::of(0, 0, -1)), formatQuantity(frequencies.back(), Dim::of(0, 0, -1)));
    return true;
}

bool transientStep(Solution& s, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings, QString* error)
{
    Telling tell{told, 0, node.name()};
    Step st{s, node, {}, {}, {}, 50, 1e-6};
    if (!setupStep(st, error, &tell)) return false;
    cancelWith(st, tell);
    Dim dim;
    QString why;
    std::optional<std::vector<double>> listed = valueList(node.text(QStringLiteral("times")), s.parameters().scope, &dim, &why);
    if (!listed) {
        *error = tr("%1: the output times: %2").arg(node.name(), why);
        return false;
    }
    std::vector<double> times = *listed;
    if (!dim.isNone() && !(dim == Dim::of(0, 0, 1))) {
        *error = tr("%1: the output times are in %2, not in seconds").arg(node.name(), dimName(dim));
        return false;
    }
    std::sort(times.begin(), times.end());
    times.erase(std::unique(times.begin(), times.end()), times.end());
    if (times.size() < 2) {
        *error = tr("%1: give two output times at least (a start and an end)").arg(node.name());
        return false;
    }
    const double t0 = times.front(), range = times.back() - t0;
    std::vector<int> stepped, quasi;
    for (int i = 0; i < int(st.problems.size()); ++i) (st.problems[std::size_t(i)]->hasMass() ? stepped : quasi).push_back(i);
    if (stepped.empty())
        *warnings << tr("%1: none of its physics changes in time (heat, a semiconductor's carriers, a PDE with a mass, a magnetic "
                        "field with conductors or coils, a solid with its inertia and pressure acoustics do): each output time is solved at rest")
                         .arg(node.name());
    double rtol = 1e-3;
    if (const std::optional<double> r = evaluateConstant(node.text(QStringLiteral("rtol")), s.parameters().scope, Dim()); r && *r > 0) rtol = *r;
    const bool euler = node.text(QStringLiteral("method")) == QLatin1String("euler");
    // The implicit midpoint rule (order 2, no damping - a wave keeps its
    // energy): backward Euler over half the step to v, then u(t + h) = 2v -
    // u(t). It takes fixed steps.
    const bool midpoint = node.text(QStringLiteral("method")) == QLatin1String("midpoint");
    const bool fixed = node.text(QStringLiteral("stepping")) == QLatin1String("fixed");
    if (midpoint && !fixed) {
        *error = tr("%1: the implicit midpoint rule takes fixed steps: set Steps to Fixed (and its time step)").arg(node.name());
        return false;
    }
    if (midpoint)
        for (int i : stepped)
            if (const QString refused = st.problems[std::size_t(i)]->midpointRefused(); !refused.isEmpty()) {
                *error = tr("%1: the implicit midpoint rule: %2").arg(node.name(), refused);
                return false;
            }
    double h = 0;
    if (!node.text(QStringLiteral("dt")).trimmed().isEmpty()) {
        const std::optional<double> d = evaluateConstant(node.text(QStringLiteral("dt")), s.parameters().scope, Dim::of(0, 0, 1), &why);
        if (!d || !(*d > 0)) {
            *error = tr("%1: the time step: %2").arg(node.name(), d ? tr("it must be more than 0") : why);
            return false;
        }
        h = *d;
    } else if (fixed) {
        *error = tr("%1: a fixed step needs its time step").arg(node.name());
        return false;
    } else {
        h = 1e-3 * (times[1] - times[0]);
    }
    const double fixedStep = h;
    const double hmin = 1e-12 * range;
    // After a mode analysis whose light this step reads (a photodiode's
    // pulse response): its times a series of their own, the mode's fields
    // and globals as they are.
    if (s.modeAnalysis) {
        s.clearSnapshots();
        s.modeAnalysis = s.quantumStates = s.eigenfrequencies = s.frequencyDomain = false;
        s.photonAxis = 0;
        s.setMode(0);
    }
    // The start: initial values; what is at rest solved with them (and a
    // stepped field with none of its own, at rest there: a magnetic field's
    // coils at their currents at t0).
    s.setTime(t0);
    for (auto& p : st.problems) p->initialize();
    std::vector<int> atStart = quasi;
    for (int i : stepped)
        if (st.problems[std::size_t(i)]->solvedAtRestFirst()) atStart.push_back(i);
    std::sort(atStart.begin(), atStart.end());
    if (!atStart.empty() && !solveTogether(st, atStart, [&](int) { return st.options; }, false, error)) return false;
    for (auto& p : st.problems) p->setGlobals();
    s.addSnapshot();
    s.timeDependent = true;
    // History of the stepped fields: (time, values, what else the step is
    // measured on) newest first.
    struct History {
        std::vector<double> t;
        std::vector<std::vector<double>> u, m;
    };
    auto monitorValues = [&st](int i) {
        std::vector<double> v;
        for (const Problem::StepMonitor& m : st.problems[std::size_t(i)]->stepMonitors()) v.push_back(m.value);
        return v;
    };
    std::vector<History> hist(st.problems.size());
    // (Each monitor's largest yet, monitorError()'s.)
    std::vector<std::vector<double>> monitorMost(st.problems.size());
    for (int i : stepped) {
        hist[std::size_t(i)].t.push_back(t0);
        hist[std::size_t(i)].u.push_back(st.problems[std::size_t(i)]->field().values);
        hist[std::size_t(i)].m.push_back(monitorValues(i));
        detail::keepLargest(monitorMost[std::size_t(i)], hist[std::size_t(i)].m.back());
    }
    std::vector<std::vector<double>> u0(st.problems.size());
    for (int i : stepped) u0[std::size_t(i)] = st.problems[std::size_t(i)]->field().values;
    double t = t0, hPrev = 0;
    int accepted = 0, rejected = 0;
    std::size_t out = 1;
    std::vector<std::vector<double>> histories(st.problems.size());
    std::vector<double> masses(st.problems.size(), 0);
    const int maxSteps = 1000000;
    while (out < times.size()) {
        if (accepted + rejected > maxSteps) {
            *error = tr("%1: more than a million steps; stopped at t = %2").arg(node.name(), formatQuantity(t, Dim::of(0, 0, 1)));
            return false;
        }
        const double target = times[out];
        if (fixed) h = fixedStep;
        // To the output time exactly, no sliver left before it: what is left
        // of it taken in one step, or in two halves (never a longer step than
        // asked, so a step made smaller stays so).
        if (t + h >= target - 1e-9 * range) h = target - t;
        else if (target - (t + h) < 0.2 * h) h = (target - t) / 2;
        const int order = euler || midpoint || accepted < 2 ? 1 : 2;
        const double omega = hPrev > 0 ? h / hPrev : 1;
        // (Backward Euler's step: the whole, or the midpoint rule's half.)
        const double hb = midpoint ? h / 2 : h;
        // Saved, to step again from here.
        std::vector<std::vector<double>> saved;
        for (const Field& f : s.fields()) saved.push_back(f.values);
        s.setTime(t + hb);
        for (int i : stepped) {
            const History& hi = hist[std::size_t(i)];
            const std::vector<double>& un = hi.u[0];
            std::vector<double>& hv = histories[std::size_t(i)];
            hv.resize(un.size());
            if (order == 1) {
                masses[std::size_t(i)] = 1 / hb;
                for (std::size_t k = 0; k < un.size(); ++k) hv[k] = un[k] / hb;
            } else {
                const std::vector<double>& um = hi.u[1];
                masses[std::size_t(i)] = (1 + 2 * omega) / ((1 + omega) * h);
                const double a1 = (1 + omega), a2 = omega * omega / (1 + omega);
                for (std::size_t k = 0; k < un.size(); ++k) hv[k] = (a1 * un[k] - a2 * um[k]) / h;
            }
        }
        QString failed;
        const bool ok = solveTogether(st, [&] {
            std::vector<int> all;
            for (int i = 0; i < int(st.problems.size()); ++i) all.push_back(i);
            return all;
        }(), [&](int i) {
            SolveOptions o = st.options;
            if (st.problems[std::size_t(i)]->hasMass()) {
                o.mass = masses[std::size_t(i)];
                o.history = &histories[std::size_t(i)];
            }
            return o;
        }, false, &failed);
        auto restore = [&] {
            for (std::size_t f = 0; f < saved.size(); ++f) s.fields()[f].values = saved[f];
            s.setTime(t);
        };
        if (!ok) {
            if (!fixed && h > 4 * hmin && failed.contains(QLatin1String("did not converge"))) {
                restore();
                ++rejected;
                h /= 4;
                continue;
            }
            *error = failed;
            return false;
        }
        if (midpoint) {
            // From the midpoint to the step's end: 2v - u(t); the physics at
            // rest solved there.
            for (int i : stepped) {
                std::vector<double>& v = st.problems[std::size_t(i)]->field().values;
                const std::vector<double>& un = hist[std::size_t(i)].u[0];
                for (std::size_t k = 0; k < v.size() && k < un.size(); ++k) v[k] = 2 * v[k] - un[k];
            }
            s.setTime(t + h);
            if (!quasi.empty() && !solveTogether(st, quasi, [&](int) { return st.options; }, false, error)) return false;
        }
        // The error of the step: the solution against a predictor of its
        // order (Milne's device).
        double err = 0;
        if (!fixed && accepted >= 1) {
            for (int i : stepped) {
                const History& hi = hist[std::size_t(i)];
                const std::vector<double>& uc = st.problems[std::size_t(i)]->field().values;
                const double h1 = hi.t[0] - hi.t[1];
                double ratio = 0;
                std::vector<double> pred(uc.size());
                if (order == 1 || hi.u.size() < 3) {
                    // Linear through the last two; BE's error h/(2h + h1) of the gap.
                    const double w = h / h1;
                    for (std::size_t k = 0; k < uc.size(); ++k) pred[k] = hi.u[0][k] + w * (hi.u[0][k] - hi.u[1][k]);
                    ratio = order == 1 ? h / (2 * h + h1) : 1.0 / 3;
                } else {
                    // Quadratic through the last three (Lagrange at t + h).
                    const double ta = hi.t[0], tb = hi.t[1], tc = hi.t[2], x = t + h;
                    const double la = (x - tb) * (x - tc) / ((ta - tb) * (ta - tc));
                    const double lb = (x - ta) * (x - tc) / ((tb - ta) * (tb - tc));
                    const double lc = (x - ta) * (x - tb) / ((tc - ta) * (tc - tb));
                    for (std::size_t k = 0; k < uc.size(); ++k) pred[k] = la * hi.u[0][k] + lb * hi.u[1][k] + lc * hi.u[2][k];
                    // BDF2's error constant over the predictor's and its own.
                    const double h2 = hi.t[1] - hi.t[2];
                    const double cc = (1 + omega) * (1 + omega) / (6 * omega * (1 + 2 * omega));
                    const double cp = (h + h1) * (h + h1 + h2) / (6 * h * h);
                    ratio = cc / (cp + cc);
                }
                double gap = 0, change = 0, size = 0;
                const std::vector<double>& first = u0[std::size_t(i)];
                const std::size_t measured = std::min(uc.size(), st.problems[std::size_t(i)]->steppedValues());
                for (std::size_t k = 0; k < measured; ++k) {
                    gap = std::max(gap, std::abs(uc[k] - pred[k]));
                    change = std::max(change, std::abs(uc[k] - first[k]));
                    size = std::max(size, std::abs(uc[k]));
                }
                const double scale = std::max(change, 1e-9 * size + 1e-300);
                err = std::max(err, ratio * gap / (rtol * scale));
                // Its monitors against the same predictor, each to rtol of
                // itself (monitorError()).
                err = std::max(err, detail::monitorError(st.problems[std::size_t(i)]->stepMonitors(), hi.m, hi.t, t + h, order, ratio, rtol,
                                                 monitorMost[std::size_t(i)]));
            }
        }
        if (!fixed && err > 1 && h > 4 * hmin) {
            restore();
            ++rejected;
            h *= std::max(0.1, 0.9 * std::pow(err, -1.0 / (order + 1)));
            continue;
        }
        // Taken.
        for (int i : stepped) {
            History& hi = hist[std::size_t(i)];
            hi.t.insert(hi.t.begin(), t + h);
            hi.u.insert(hi.u.begin(), st.problems[std::size_t(i)]->field().values);
            hi.m.insert(hi.m.begin(), monitorValues(i));
            detail::keepLargest(monitorMost[std::size_t(i)], hi.m.front());
            if (hi.t.size() > 3) {
                hi.t.pop_back();
                hi.u.pop_back();
                hi.m.pop_back();
            }
        }
        t += h;
        hPrev = h;
        ++accepted;
        if (std::abs(t - target) <= 1e-9 * range) {
            t = target;
            s.setTime(t);
            for (auto& p : st.problems) p->setGlobals();
            s.addSnapshot();
            ++out;
        }
        if (!fixed) h *= err > 0 ? std::clamp(0.9 * std::pow(err, -1.0 / (order + 1)), 0.2, 2.0) : 2.0;
        if (h < hmin) {
            *error = tr("%1: the time step became too small at t = %2").arg(node.name(), formatQuantity(t, Dim::of(0, 0, 1)));
            return false;
        }
        if (!tell(0.05 + 0.9 * (t - t0) / range, tr("%1: t = %2").arg(node.name(), formatQuantity(t, Dim::of(0, 0, 1))))) {
            *error = tr("cancelled");
            return false;
        }
    }
    s.log << tr("%1: %2 steps taken, %3 taken again with a smaller one; %4 output times")
                 .arg(node.name())
                 .arg(accepted)
                 .arg(rejected)
                 .arg(times.size());
    return true;
}

} // namespace

/// The light and the carriers in turn: \a mode, the Mode Analysis whose
/// light a semiconductor absorbs, and \a node, the stationary step after
/// it, solved again until each semiconductor's pairs made, its Gop, change
/// by less than the step's light tolerance - the mode absorbed in the lit
/// device's own field (Franz-Keldysh), carriers and temperature, the
/// device lit by it. (The first pass was the steps' own.)
bool lightLoop(Solution& s, const Node& mode, const Node& node, const std::function<bool(double, const QString&)>& told, QStringList* warnings,
               QString* error)
{
    QStringList names;
    for (const Field& f : s.fields())
        if (f.type == QLatin1String("semiconductor") && s.global(f.tag + QStringLiteral(".Gop"))) names << f.tag + QStringLiteral(".Gop");
    if (names.isEmpty()) {
        *error = tr("%1: the light and the carriers in turn - no semiconductor is lit by %2 (an Optical Generation)").arg(node.name(), mode.name());
        return false;
    }
    auto pairs = [&s, &names]() {
        std::vector<double> v;
        for (const QString& n : names) v.push_back(s.global(n).value_or(0.0));
        return v;
    };
    double tolerance = 1e-4;
    if (const std::optional<double> t = evaluateConstant(node.text(QStringLiteral("lighttol")), s.parameters().scope, Dim()); t && *t > 0)
        tolerance = *t;
    const int most = node.kind() && node.kind()->property(QStringLiteral("lightmax")) ? std::clamp(node.integer(QStringLiteral("lightmax")), 1, 200) : 20;
    std::vector<double> before = pairs();
    double change = 0;
    int passes = 0;
    while (passes < most) {
        ++passes;
        if (!modeStep(s, mode, told, warnings, error) || !stationaryStep(s, node, told, warnings, error)) return false;
        const std::vector<double> after = pairs();
        change = 0;
        for (std::size_t k = 0; k < after.size(); ++k) {
            const double scale = std::max({std::abs(after[k]), std::abs(before[k]), 1e-300});
            change = std::max(change, std::abs(after[k] - before[k]) / scale);
        }
        before = after;
        if (change < tolerance) break;
    }
    QStringList made;
    for (int k = 0; k < names.size(); ++k) made << QStringLiteral("%1 %2 /s").arg(names[k], formatNumber(before[std::size_t(k)], 6));
    const QString line = tr("%1: the light and the carriers in turn, %2 more passes of %3 and the step: %4, the last pass's change %5")
                             .arg(node.name())
                             .arg(passes)
                             .arg(mode.name(), made.join(QStringLiteral(", ")), formatNumber(change, 3));
    s.log << line;
    if (!(change < tolerance))
        *warnings << tr("%1: the light and the carriers did not settle in %2 passes (the pairs made changed %3 in the last, the tolerance %4)")
                         .arg(node.name())
                         .arg(passes)
                         .arg(formatNumber(change, 3), formatNumber(tolerance, 3));
    return true;
}

StudyResult solveStudy(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Mesh> mesh,
                       const QString& studyTag, const Progress& progress, const Solution* start)
{
    StudyResult out;
    QElapsedTimer timer;
    const SolverUse used = solverUse();
    timer.start();
    if (!mesh || !mesh->topology) {
        out.error = tr("there is no mesh");
        return out;
    }
    const Node* study = nullptr;
    for (const Node* s : model.studies())
        if (studyTag.isEmpty() ? !study : s->tag == studyTag) study = s;
    if (!study) {
        out.error = studyTag.isEmpty() ? tr("the model has no study") : tr("there is no study %1").arg(studyTag);
        return out;
    }
    if (!parameters->errors.isEmpty()) {
        QStringList list;
        for (auto it = parameters->errors.cbegin(); it != parameters->errors.cend(); ++it) list << tr("%1: %2").arg(it.key(), it.value());
        out.error = tr("the parameters: %1").arg(list.join(QLatin1String("; ")));
        return out;
    }
    auto solution = std::make_shared<Solution>(model, parameters, mesh);
    solution->studyTag = study->tag;
    if (solution->fields().empty()) {
        out.error = tr("the model has no physics to solve");
        return out;
    }
    if (start) solution->modeCentres = start->modeCentres;
    if (start && start->meshPtr() == mesh)
        for (Field& f : solution->fields()) {
            if (f.type != QLatin1String("semiconductor")) continue;
            const int from = start->fieldIndex(f.tag);
            if (from < 0) continue;
            const Field& g = start->fields()[std::size_t(from)];
            // (The same space: a semiconductor's values, solved, are seven
            // arrays by node - V, n, p, the doping, the bands' - a field
            // made fresh has only its unknowns' room, and compared so none
            // was taken: each point solved from equilibrium again.)
            if (!g.solved || g.type != f.type || !g.space || !f.space || g.space->size() != f.space->size()) continue;
            f.values = g.values;
            f.terminals = g.terminals;
            f.line = g.line;
            f.walkedFrom = g.walkedFrom;
            f.walkedFromVolts = g.walkedFromVolts;
            f.walkedStep = g.walkedStep;
            f.solved = true;
        }
    if (solution->axisymmetric()) {
        const QRectF b = mesh->bounds();
        if (b.left() < -1e-9 * std::max(b.width(), b.height())) {
            out.error = tr("an axisymmetric model lies where r ≥ 0: its geometry reaches x = %1").arg(formatNumber(b.left(), 6));
            return out;
        }
    }
    std::vector<const Node*> steps;
    bool inTime = false, inFrequency = false;
    for (const Node& step : study->children)
        if (step.enabled && step.type != QLatin1String("sweep")) {
            steps.push_back(&step);
            // (A mode analysis before a step in time is its light: a
            // photodiode's pulse response. After one, it is a frequency's.)
            inFrequency = inFrequency || step.type == QLatin1String("frequency") || step.type == QLatin1String("wavelength")
                          || (step.type == QLatin1String("mode") && inTime)
                          || step.type == QLatin1String("states") || step.type == QLatin1String("spectrum") || step.type == QLatin1String("bands")
                          || step.type == QLatin1String("eigenvalue") || step.type == QLatin1String("eigenfrequency");
            inTime = inTime || step.type == QLatin1String("transient");
        }
    if (steps.empty()) {
        out.error = tr("%1 has no step to solve").arg(study->name());
        return out;
    }
    if (inTime && inFrequency) {
        out.error = tr("%1 steps in time and in frequency: a study has one or the other").arg(study->name());
        return out;
    }
    for (std::size_t k = 0; k < steps.size(); ++k) {
        const Node& step = *steps[k];
        auto tell = [&](double f, const QString& what) {
            return !progress || progress((double(k) + std::clamp(f, 0.0, 1.0)) / double(steps.size()), what);
        };
        QString why;
        bool ok = false;
        if (step.type == QLatin1String("stationary")) ok = stationaryStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("transient")) ok = transientStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("frequency") || step.type == QLatin1String("wavelength"))
            ok = frequencyStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("mode")) ok = modeStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("states")) ok = statesStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("eigenvalue")) ok = eigenvalueStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("eigenfrequency")) ok = eigenfrequencyStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("laser")) ok = laserStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("spectrum")) ok = spectrumStep(*solution, step, tell, &out.warnings, &why);
        else if (step.type == QLatin1String("bands")) ok = bandsStep(*solution, step, tell, &out.warnings, &why);
        else why = tr("%1: a %2 step is not solved yet").arg(study->name(), step.name());
        if (ok && step.type == QLatin1String("stationary") && step.flag(QStringLiteral("lightloop"))) {
            // (The mode analysis before it, the nearest.)
            const Node* mode = nullptr;
            for (std::size_t j = k; j-- > 0;)
                if (steps[j]->type == QLatin1String("mode")) {
                    mode = steps[j];
                    break;
                }
            if (!mode) {
                why = tr("%1: the light and the carriers in turn - no Mode Analysis step before it").arg(step.name());
                ok = false;
            } else
                ok = lightLoop(*solution, *mode, step, tell, &out.warnings, &why);
        }
        if (!ok) {
            out.error = why;
            return out;
        }
    }
    // What the physics said in the log as warnings (a Newton's method that
    // did not converge): the study's warnings too.
    for (const QString& line : solution->log)
        if (line.startsWith(QLatin1String("Warning: ")) && !out.warnings.contains(line.mid(9))) out.warnings << line.mid(9);
    solution->seconds = timer.elapsed() / 1000.0;
    int dofs = 0;
    for (const Field& f : solution->fields())
        if (f.solved) dofs += f.unknowns >= 0 ? f.unknowns : f.space->size() * f.count();
    // (and by which solver: Accelerate's or Eigen's, Multiphysics > Settings…)
    const QString with = solverUseText(used, solverUse());
    solution->log << (with.isEmpty() ? tr("Solved %1 degrees of freedom in %2 s").arg(dofs).arg(solution->seconds, 0, 'f', 2)
                                     : tr("Solved %1 degrees of freedom in %2 s with %3").arg(dofs).arg(solution->seconds, 0, 'f', 2).arg(with));
    if (progress) progress(1.0, tr("Done"));
    out.solution = solution;
    return out;
}

double Field::valueAt(int t, int i, int c) const
{
    const std::size_t per = std::size_t(space->perElement()), at = std::size_t(t) * per + std::size_t(i);
    if (twins && c == 0 && at < twins->size()) {
        const int x = (*twins)[at];
        if (x >= 0 && std::size_t(x) < values.size()) return values[std::size_t(x)];
    }
    return values[std::size_t(c) * std::size_t(space->size()) + std::size_t(space->dofs(t)[i])];
}

std::vector<double> errorIndicators(const Solution& s, int fi)
{
    const Field& f = s.fields()[std::size_t(fi)];
    if (f.edges || !f.space) return {};
    const Space& sp = *f.space;
    const Mesh& mesh = s.mesh();
    const int nt = sp.elements();
    const int nn = int(mesh.nodes.size());
    const int comps = std::min(2, f.count());
    // The gradient recovered at each corner node, by domain: the triangles'
    // gradients there weighed by their areas.
    std::map<std::pair<int, int>, std::array<double, 5>> recovered;   // (node, domain): Σ a gx, gy (each component), Σ a
    auto gradientAt = [&](int t, double xi, double eta, int c, double& gx, double& gy) {
        Shape sh;
        shapeAt(sp.order(), xi, eta, sh);
        const Space::Map m = sp.map(t, xi, eta);
        double rx = 0, ry = 0;
        for (int i = 0; i < sh.count; ++i) {
            const double v = f.valueAt(t, i, c);
            rx += sh.dxi[i] * v;
            ry += sh.deta[i] * v;
        }
        Space::gradient(m, rx, ry, gx, gy);
    };
    static const double corner[3][2] = {{0, 0}, {1, 0}, {0, 1}};
    for (int t = 0; t < nt; ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        const double area = std::abs(sp.map(t, 1.0 / 3, 1.0 / 3).det) / 2;
        for (int k = 0; k < 3; ++k) {
            std::array<double, 5>& r = recovered[{mesh.triangles[std::size_t(t)][std::size_t(k)], d}];
            for (int c = 0; c < comps; ++c) {
                double gx = 0, gy = 0;
                gradientAt(t, corner[k][0], corner[k][1], c, gx, gy);
                r[std::size_t(2 * c)] += area * gx;
                r[std::size_t(2 * c + 1)] += area * gy;
            }
            r[4] += area;
        }
    }
    (void)nn;
    std::vector<double> eta(std::size_t(nt), 0.0);
    const TriangleRule& rule = triangleRule(4);
    for (int t = 0; t < nt; ++t) {
        const int d = mesh.domain[std::size_t(t)];
        if (d < 0 || !f.domains[std::size_t(d)]) continue;
        double e2 = 0;
        const auto& tri = mesh.triangles[std::size_t(t)];
        for (const auto& q : rule.points) {
            const double lambda[3] = {1 - q[0] - q[1], q[0], q[1]};
            const double w = q[2] * std::abs(sp.map(t, q[0], q[1]).det);
            for (int c = 0; c < comps; ++c) {
                double gx = 0, gy = 0;
                gradientAt(t, q[0], q[1], c, gx, gy);
                double Gx = 0, Gy = 0;
                for (int k = 0; k < 3; ++k) {
                    const std::array<double, 5>& r = recovered[{tri[std::size_t(k)], d}];
                    Gx += lambda[k] * r[std::size_t(2 * c)] / r[4];
                    Gy += lambda[k] * r[std::size_t(2 * c + 1)] / r[4];
                }
                e2 += w * ((gx - Gx) * (gx - Gx) + (gy - Gy) * (gy - Gy));
            }
        }
        eta[std::size_t(t)] = std::sqrt(e2);
    }
    return eta;
}

namespace {

/// A study solved, its mesh made finer where the error indicator of its
/// adaptive step's physics is largest (the triangles that hold half of the
/// squared error, at half their size), and solved again, as often as that
/// step asks. (In frequency: the last frequency's error.)
StudyResult solveAdaptive(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Mesh> mesh,
                          const QString& studyTag, const Progress& progress, const Solution* start = nullptr)
{
    const Node* study = nullptr;
    for (const Node* s : model.studies())
        if (studyTag.isEmpty() ? !study : s->tag == studyTag) study = s;
    const Node* adaptive = nullptr;
    if (study)
        for (const Node& step : study->children)
            if (step.enabled && (step.type == QLatin1String("stationary") || step.type == QLatin1String("frequency"))
                && step.flag(QStringLiteral("adaptive")))
                adaptive = &step;
    const int rounds = adaptive ? std::clamp(adaptive->integer(QStringLiteral("adaptsteps")), 1, 20) : 0;
    auto part = [&](int r) {
        return Progress([&, r](double f, const QString& w) {
            return !progress || progress((r + f) / (rounds + 1), rounds ? tr("mesh %1 of %2: %3").arg(r + 1).arg(rounds + 1).arg(w) : w);
        });
    };
    StudyResult r = solveStudy(model, parameters, mesh, studyTag, part(0), start);
    if (!adaptive || !r.solution) return r;
    QString why;
    MeshSizes sizes = meshSizes(model, *parameters, *mesh->topology, &why);
    QStringList said;
    for (int round = 1; round <= rounds; ++round) {
        Solution& s = *r.solution;
        // Its physics: the one named, else the first solved.
        int fi = -1;
        const QStringList names = adaptive->list(QStringLiteral("adaptphysics"));
        for (int i = 0; i < int(s.fields().size()); ++i)
            if (s.fields()[std::size_t(i)].solved && (names.isEmpty() ? fi < 0 : names.contains(s.fields()[std::size_t(i)].tag))) fi = i;
        if (fi < 0) {
            r.warnings << tr("%1: no physics to refine the mesh by").arg(adaptive->name());
            break;
        }
        const std::vector<double> eta = errorIndicators(s, fi);
        if (eta.empty()) {
            r.warnings << tr("%1: %2's error is not estimated (edge elements): the mesh is not refined").arg(adaptive->name(), s.fields()[std::size_t(fi)].tag);
            break;
        }
        const Mesh& m = s.mesh();
        double total = 0;
        std::vector<int> order;
        for (int t = 0; t < int(eta.size()); ++t) {
            total += eta[std::size_t(t)] * eta[std::size_t(t)];
            if (eta[std::size_t(t)] > 0) order.push_back(t);
        }
        said << tr("%1 triangles, error %2").arg(m.triangles.size()).arg(std::sqrt(total), 0, 'g', 3);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return eta[std::size_t(a)] != eta[std::size_t(b)] ? eta[std::size_t(a)] > eta[std::size_t(b)] : a < b; });
        double marked = 0;
        for (int t : order) {
            if (marked >= 0.5 * total) break;
            marked += eta[std::size_t(t)] * eta[std::size_t(t)];
            const auto& tri = m.triangles[std::size_t(t)];
            const QPointF a = m.nodes[std::size_t(tri[0])], b = m.nodes[std::size_t(tri[1])], c = m.nodes[std::size_t(tri[2])];
            const double area = std::abs((b.x() - a.x()) * (c.y() - a.y()) - (c.x() - a.x()) * (b.y() - a.y())) / 2;
            const double h = std::sqrt(4 * area / std::sqrt(3.0));
            const QPointF centre = (a + b + c) / 3.0;
            sizes.points.push_back({centre.x(), centre.y(), h / 2});
        }
        const MeshBuild finer = buildMesh(m.topology, sizes, part(round));
        if (!finer.mesh) {
            r.warnings << tr("%1: the finer mesh: %2").arg(adaptive->name(), finer.error);
            break;
        }
        StudyResult next = solveStudy(model, parameters, finer.mesh, studyTag, part(round));
        if (!next.solution) {
            r.warnings << tr("%1: on the finer mesh: %2").arg(adaptive->name(), next.error);
            break;
        }
        r = next;
    }
    said << tr("%1 triangles at last").arg(r.solution->mesh().triangles.size());
    r.solution->log << tr("Adaptive mesh refinement: %1").arg(said.join(QLatin1String("; ")));
    return r;
}

/// Whether a parameter named one of \a names is in \a node (an identifier in
/// any of its texts).
bool mentions(const QJsonValue& value, const QSet<QString>& names)
{
    if (names.isEmpty()) return false;
    const QString text = value.isObject() ? QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact))
                         : value.isArray() ? QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact))
                                           : value.toVariant().toString();
    static const QRegularExpression identifier(QStringLiteral("[A-Za-z_][A-Za-z0-9_]*"));
    auto it = identifier.globalMatch(text);
    while (it.hasNext())
        if (names.contains(it.next().captured(0))) return true;
    return false;
}

/// A value as a parameter's expression: in SI, its unit after it.
QString valueText(double v, const Dim& dim)
{
    const QString number = QString::number(v, 'g', 17);
    return dim.isNone() ? number : number + QLatin1Char('[') + dimName(dim) + QLatin1Char(']');
}

} // namespace

/// What of \a node (and its children) its kind does not take: a choice
/// none of its choices', a number not whole where a whole one is asked -
/// refused; a key its kind has not - said (not read). (A mode step's
/// "choose": "bogus" ran as "first", a feature's "constitutive": "abc" as
/// its default, a count of 2.5 was said to be 0: the update check of
/// 8bd5709.)
static void checkProperties(const Node& node, QStringList* errors, QStringList* warnings)
{
    if (!node.enabled) return;
    if (const NodeKind* kind = node.kind()) {
        for (auto it = node.props.begin(); it != node.props.end(); ++it) {
            const PropertyDef* def = kind->property(it.key());
            if (!def) {
                // (A material's library keys its kind lists not - its
                // semiconductor models' parameters, nrange, the
                // free-carrier cross-sections - are read where a physics
                // takes them from it, the models a device uses not among
                // them or not: a library Silicon said 59 of them "not
                // read".)
                if (node.type == QLatin1String("material") && isMaterialKey(it.key())) continue;
                *warnings << tr("%1: it has no property %2 - not read").arg(node.name(), it.key());
                continue;
            }
            const QJsonValue v = it.value();
            // (A Choice that takes a value too - Absorption per's length - is
            // its step's to read and check.)
            if (def->kind == PropertyDef::Choice && !def->choices.isEmpty() && !def->orValue) {
                const QString text = v.isString() ? v.toString() : v.isDouble() ? formatNumber(v.toDouble(), 15) : QString();
                if (!(v.isString() || v.isDouble()) || (!text.trimmed().isEmpty() && !def->choices.contains(text)))
                    *errors << tr("%1: its %2 is %3 - one of %4").arg(node.name(), def->label.isEmpty() ? def->key : def->label,
                                                                       v.isString() || v.isDouble() ? QLatin1Char('"') + text + QLatin1Char('"') : tr("not a text"),
                                                                       def->choices.join(QLatin1String(", ")));
            } else if (def->kind == PropertyDef::Integer) {
                bool whole = false;
                if (v.isDouble()) whole = std::isfinite(v.toDouble()) && v.toDouble() == std::floor(v.toDouble()) && std::abs(v.toDouble()) < 2147483648.0;
                else if (v.isString()) v.toString().trimmed().toInt(&whole);
                if (!whole)
                    *errors << tr("%1: its %2 is %3 - a whole number").arg(node.name(), def->label.isEmpty() ? def->key : def->label,
                                                                           v.isDouble() ? formatNumber(v.toDouble(), 15) : v.isString() ? v.toString() : tr("not a number"));
            }
        }
    }
    for (const Node& c : node.children) checkProperties(c, errors, warnings);
}

/// \a model with its flags given as expressions read with \a ps, each
/// point's own (a parameter as a flag - "bulkexcitons": "ex" - was false at
/// every point, said nowhere); null and
/// \a error where one is not a constant.
static std::shared_ptr<const Model> flagsRead(const Model& model, const ParameterScope& ps, const QString& study, QString* error)
{
    auto read = std::make_shared<Model>(model);
    QStringList errors;
    // (The studied nodes' alone: a disabled one's, a plot's, another study's
    // mistake not this one's. The results' flags
    // are read where they are used, with the solution's parameters.)
    readExpressionFlags(read->root, ps.scope, study, false, &errors);
    if (!errors.isEmpty()) {
        *error = errors.join(QLatin1String("; "));
        return nullptr;
    }
    return read;
}

/// A plot of a field a waves physics' polarization leaves nought - Ez, Hx,
/// Hy under Hz; Hz, Ex, Ey under Ez -: said, with the field it solves.
/// (Its default plot group, Ez, stayed when Hz was chosen: a plot of
/// nought, the update check of 48d5fa8.)
static void checkPlottedFields(const Model& model, QStringList* warnings)
{
    for (const Node& physics : model.component().children) {
        if (physics.type != QLatin1String("waves") || !physics.enabled) continue;
        const bool hz = physics.text(QStringLiteral("polarization")) == QLatin1String("hz");
        const QStringList nought = hz ? QStringList{QStringLiteral("Ez"), QStringLiteral("Hx"), QStringLiteral("Hy")}
                                      : QStringList{QStringLiteral("Hz"), QStringLiteral("Ex"), QStringLiteral("Ey")};
        const QRegularExpression field(QStringLiteral("(?<![A-Za-z0-9_.])%1\\.(%2)(?:_im|_re|_abs)?(?![A-Za-z0-9_])")
                                           .arg(QRegularExpression::escape(physics.tag), nought.join(QLatin1Char('|'))));
        const QString solved = hz ? tr("%1.Hz (out of the plane), %1.Ex and %1.Ey").arg(physics.tag)
                                  : tr("%1.Ez (out of the plane), %1.Hx and %1.Hy").arg(physics.tag);
        std::function<void(const Node&, const Node*)> visit = [&](const Node& node, const Node* group) {
            if (node.type == QLatin1String("plotgroup") || node.type == QLatin1String("plotgroup1d")) group = &node;
            if (group && node.enabled && &node != group) {
                const QString text = QString::fromUtf8(QJsonDocument(node.props).toJson(QJsonDocument::Compact));
                if (const QRegularExpressionMatch m = field.match(text); m.hasMatch())
                    *warnings << tr("%1: it shows %2, nought under the %3 polarization of %4 (%5) - it solves %6")
                                     .arg(group->name(), m.captured(0), hz ? QStringLiteral("Hz") : QStringLiteral("Ez"), physics.name(),
                                          physics.tag, solved);
            }
            for (const Node& c : node.children) visit(c, group);
        };
        visit(model.results(), nullptr);
    }
}

/// After a sweep of a spectrum: each point's absorption against the first
/// point's. Its sum over the photons' window (∫α dE) said where it is not
/// kept - a state left out in a field, a box's states above the barriers
/// moving: the index between the points moves with it (11 % lost at 150 kV/cm, Δn the wrong sign). Its window
/// "dnwindow" given, the index between the points local to it (qw.dnTEloc,
/// qw.dnTMloc), each point's area there the first's where "conservearea"
/// asks (7b).
static void spectraAgainstTheFirst(const Node& study, StudyRun& run)
{
    const Node* step = nullptr;
    for (const Node& c : study.children)
        if (c.enabled && c.type == QLatin1String("spectrum")) step = &c;
    if (!step || run.solutions.empty()) return;
    Solution& first = *run.solutions.front();
    if (!first.frequencyDomain || first.photonAxis <= 0 || first.photonAxis == 3 || first.snapshotCount() < 3) return;
    const QJsonArray rawWindow = step->value(QStringLiteral("dnwindow")).toArray();
    bool windowGiven = false;
    for (const QJsonValue& v : rawWindow) windowGiven = windowGiven || (v.isDouble() || !v.toString().trimmed().isEmpty());
    // (A window and no sweep: said - nothing was made, nothing said.)
    if (run.solutions.size() < 2) {
        if (windowGiven)
            run.warnings << QObject::tr("%1: its local index's window (\"dnwindow\") is a sweep's - the index between each point and the "
                                        "first: none made without a sweep")
                                .arg(step->name());
        return;
    }
    constexpr double h = 6.62607015e-34, c0 = 299792458.0, q = 1.602176634e-19;
    // A point's photon energies (J) ascending, and a series of its by them.
    auto energies = [](const Solution& s, std::vector<int>* order) {
        order->resize(std::size_t(s.snapshotCount()));
        for (int i = 0; i < s.snapshotCount(); ++i) (*order)[std::size_t(i)] = i;
        std::sort(order->begin(), order->end(), [&s](int a, int b) { return s.snapshotFrequency(a) < s.snapshotFrequency(b); });
        std::vector<double> e;
        for (int i : *order) e.push_back(s.snapshotFrequency(i) * h);
        return e;
    };
    std::vector<int> order;
    const std::vector<double> E = energies(first, &order);
    // Its series on the first point's energies: interpolated where its own
    // differ - they may move with the sweep -, NaN past its own. (By index,
    // a point 0.1 eV higher read as the first's: Δn 0.037.)
    bool moved = false;
    auto series = [&](const Solution& s, const QString& name) {
        Dim d;
        QString why;
        const std::vector<double> raw = s.globalSeries(name, &d, &why);
        std::vector<int> own;
        const std::vector<double> e = energies(s, &own);
        std::vector<double> v;
        for (int i : own) v.push_back(i < int(raw.size()) ? raw[std::size_t(i)] : std::nan(""));
        std::vector<double> out(E.size(), std::nan(""));
        const bool same = e.size() == E.size() && std::equal(e.begin(), e.end(), E.begin(), [](double a, double b) {
                              return std::abs(a - b) <= 1e-9 * std::max(std::abs(a), std::abs(b));
                          });
        if (same) return v;
        moved = true;
        for (std::size_t k = 0; k < E.size(); ++k) {
            if (e.empty() || E[k] < e.front() || E[k] > e.back()) continue;
            const auto it = std::lower_bound(e.begin(), e.end(), E[k]);
            const std::size_t j = std::size_t(it - e.begin());
            if (j == 0 || e[j] == E[k]) {
                out[k] = v[j];
                continue;
            }
            const double r = (E[k] - e[j - 1]) / (e[j] - e[j - 1]);
            out[k] = v[j - 1] + r * (v[j] - v[j - 1]);
        }
        return out;
    };
    // Over [lo, hi], where both are known: their areas alike.
    auto areas = [&E](const std::vector<double>& a, const std::vector<double>& b, double lo, double hi) {
        double sa = 0, sb = 0;
        for (std::size_t k = 1; k < E.size(); ++k)
            if (E[k - 1] >= lo && E[k] <= hi && std::isfinite(a[k]) && std::isfinite(a[k - 1]) && std::isfinite(b[k]) && std::isfinite(b[k - 1])) {
                sa += 0.5 * (a[k] + a[k - 1]) * (E[k] - E[k - 1]);
                sb += 0.5 * (b[k] + b[k - 1]) * (E[k] - E[k - 1]);
            }
        return std::pair{sa, sb};
    };
    // The local window, J: an energy, a free-space wavelength or a frequency
    // (a length was taken as a number of eV, the window empty, nothing said).
    double lo = NaN, hi = NaN;
    if (windowGiven && rawWindow.size() != 2) {
        run.warnings << QObject::tr("%1: its local index's window (\"dnwindow\") wants two energies, it has %2 - none made")
                            .arg(step->name())
                            .arg(rawWindow.size());
    } else if (windowGiven) {
        const QStringList window = step->pair(QStringLiteral("dnwindow"));
        double v[2] = {NaN, NaN};
        bool length = false;
        QString bad;
        for (int i = 0; i < 2; ++i) {
            const Expression e = Expression::compile(window[i], first.parameters().scope);
            if (!e.isValid() || !e.isConstant() || !std::isfinite(e.constant())) {
                bad = window[i];
                continue;
            }
            if (e.dim() == Dim::of(2, 1, -2)) v[i] = e.constant();
            else if (e.dim() == Dim()) v[i] = e.constant() * q;
            else if (e.dim() == Dim::length() && e.constant() > 0) {
                v[i] = h * c0 / e.constant();
                length = true;
            }
            else if (e.dim() == Dim::of(0, 0, -1) && e.constant() > 0) v[i] = h * e.constant();
            else bad = window[i];
        }
        if (!bad.isEmpty()) {
            run.warnings << QObject::tr("%1: its local index's window: \"%2\" is not a photon energy, wavelength or frequency - none made")
                                .arg(step->name(), bad);
        } else {
            // (Wavelengths descend: taken either way round, but for one of
            // no width.)
            if (length && v[0] > v[1]) std::swap(v[0], v[1]);
            // (Its ends taken in to rounding: a window given at the
            // spectrum's own energies holds them.)
            const double slack = 1e-9 * std::max(std::abs(v[0]), std::abs(v[1]));
            int inside = 0;
            for (double e : E) inside += e >= v[0] - slack && e <= v[1] + slack;
            if (!(v[0] < v[1]))
                run.warnings << QObject::tr("%1: its local index's window \"%2\" to \"%3\": two energies, the first the lower - none made")
                                    .arg(step->name(), window[0], window[1]);
            else if (inside < 3)
                run.warnings << QObject::tr("%1: its local index's window, %2 to %3 eV, holds %4 of the spectrum's photon energies (%5 to %6 eV), "
                                            "three at least wanted - none made")
                                    .arg(step->name(), formatNumber(v[0] / q, 4), formatNumber(v[1] / q, 4))
                                    .arg(inside)
                                    .arg(formatNumber(E.front() / q, 4), formatNumber(E.back() / q, 4));
            else {
                lo = v[0] - slack;
                hi = v[1] + slack;
            }
        }
    }
    // (An expression of the parameters: the first point's.)
    const bool conserve = flagIn(*step, QStringLiteral("conservearea"), first.parameters().scope);
    QStringList tags;
    for (const Variable& v : first.globals())
        if (v.name.endsWith(QLatin1String(".alphaTE"))) tags << v.name.chopped(int(QStringLiteral("alphaTE").size()));
    for (const QString& tag : tags) {
        const std::vector<double> refTE = series(first, tag + QStringLiteral("alphaTE")), refTM = series(first, tag + QStringLiteral("alphaTM"));
        double worst = 0, worstRatio = 1;
        QString worstAt, worstPol;
        QStringList unscaled;
        // (Does the field change along the sweep? The warning's cause is said
        // by it - a sweep of the carriers was told of a field.)
        bool fieldMoves = false;
        const std::optional<double> F0 = first.global(tag + QStringLiteral("Fw"));
        for (const auto& one : run.solutions) {
            const std::optional<double> F = one->global(tag + QStringLiteral("Fw"));
            if (F0 && F && std::abs(*F - *F0) > 1e-9 * std::max({std::abs(*F), std::abs(*F0), 1.0})) fieldMoves = true;
        }
        for (std::size_t p = 0; p < run.solutions.size(); ++p) {
            Solution& s = *run.solutions[p];
            const std::vector<double> te = series(s, tag + QStringLiteral("alphaTE")), tm = series(s, tag + QStringLiteral("alphaTM"));
            // Its sum against the first's, over the energies both have.
            for (const auto& [pol, a, ref] : {std::tuple{QStringLiteral("TE"), &te, &refTE}, std::tuple{QStringLiteral("TM"), &tm, &refTM}}) {
                const auto [own, theirs] = areas(*a, *ref, E.front(), E.back());
                if (!(std::abs(theirs) > 0)) continue;
                const double ratio = own / theirs;
                if (std::abs(ratio - 1) > worst) {
                    worst = std::abs(ratio - 1);
                    worstRatio = ratio;
                    worstAt = s.label;
                    worstPol = pol;
                }
            }
            // The local index: Δα over the window, by Kramers and Kronig.
            if (!std::isfinite(lo)) continue;
            std::vector<double> x;
            std::vector<std::size_t> inside;
            for (std::size_t k = 0; k < E.size(); ++k)
                if (E[k] >= lo && E[k] <= hi && std::isfinite(te[k]) && std::isfinite(tm[k])) {
                    x.push_back(E[k]);
                    inside.push_back(k);
                }
            if (x.size() < 3) {
                if (p > 0) unscaled << QObject::tr("%1 (its energies leave the window)").arg(s.label);
                continue;
            }
            for (const auto& [name, a, ref] : {std::tuple{QStringLiteral("dnTEloc"), &te, &refTE}, std::tuple{QStringLiteral("dnTMloc"), &tm, &refTM}}) {
                const auto [own, theirs] = areas(*a, *ref, lo, hi);
                // (The first absorbing nothing there: not scaled to nothing -
                // every Δn was 0, said nowhere.)
                double scale = 1.0;
                if (conserve && std::abs(own) > 0) {
                    if (std::abs(theirs) > 1e-9 * std::abs(own)) scale = theirs / own;
                    else if (p > 0 && !unscaled.contains(s.label)) unscaled << s.label;
                }
                std::vector<double> delta;
                for (std::size_t k : inside) delta.push_back(scale * (*a)[k] - (*ref)[k]);
                // At the point's own energies (the first's, unless they move):
                // Δα between the window's, interpolated.
                std::vector<int> ownOrder;
                const std::vector<double> Es = energies(s, &ownOrder);
                std::vector<double> values(std::size_t(s.snapshotCount()), 0.0);
                for (std::size_t j = 0; j < Es.size(); ++j) {
                    double aE = 0;
                    if (Es[j] >= x.front() && Es[j] <= x.back()) {
                        const std::size_t i = std::size_t(std::lower_bound(x.begin(), x.end(), Es[j]) - x.begin());
                        aE = i == 0 || x[i] == Es[j] ? delta[i] : delta[i - 1] + (Es[j] - x[i - 1]) / (x[i] - x[i - 1]) * (delta[i] - delta[i - 1]);
                    }
                    values[std::size_t(ownOrder[j])] = p == 0 ? 0.0 : detail::kramersKronig(x, delta, Es[j], aE);
                }
                s.setSeriesGlobal(tag + name, values, Dim(),
                                  QObject::tr("the index between this point and the sweep's first by Kramers and Kronig of their absorptions' "
                                              "difference over the local window alone (%1)%2")
                                      .arg(name.startsWith(QLatin1String("dnTE")) ? QStringLiteral("TE") : QStringLiteral("TM"),
                                           conserve ? QObject::tr(", its area the first's") : QString()));
            }
        }
        // (Its physics by its tag, not "qw.:".)
        const QString physics = tag.endsWith(QLatin1Char('.')) ? tag.chopped(1) : tag;
        if (!unscaled.isEmpty())
            run.warnings << QObject::tr("%1: \"conservearea\" over the local window: the first point absorbs nothing there (or the point's "
                                        "energies leave it), so its area is not kept at %2 - the index there of the difference as it is")
                                .arg(physics, unscaled.join(QLatin1String("; ")));
        if (moved)
            run.warnings << QObject::tr("%1: the points' photon energies differ (they move with the sweep): each point's absorption "
                                        "compared with the first's at the first's energies, interpolated - past its own, left out")
                                .arg(physics);
        if (worst > 0.03)
            run.warnings << (fieldMoves ? QObject::tr("%1: the absorption's sum over the photons' window (∫α dE) at %2 is %3 of the first point's "
                                                      "(%4): its strength not kept - a state's partners in a field past the subbands taken "
                                                      "(more keep them: \"cstates\", \"vstates\"), or a box's states above the barriers moving. "
                                                      "The index between the points (%5dnTE, %5dnTM) moves with it, not with the field's shift "
                                                      "alone; a local one: \"dnwindow\", \"conservearea\"")
                                        : QObject::tr("%1: the absorption's sum over the photons' window (∫α dE) at %2 is %3 of the first point's "
                                                      "(%4), the field the same at each: what the sweep changes changes it (the carriers filling "
                                                      "the states, the temperature, the excitons). The index between the points (%5dnTE, %5dnTM) "
                                                      "is that change's"))
                                .arg(physics, worstAt, formatNumber(worstRatio, 3), worstPol, tag);
    }
}

QStringList sweepProblems(const Model& model)
{
    QStringList out;
    std::shared_ptr<ParameterScope> ps;
    for (const Node& study : model.root.children) {
        if (study.type != QLatin1String("study")) continue;
        for (const Node& step : study.children) {
            if (!step.enabled || step.type != QLatin1String("sweep")) continue;
            if (!ps) ps = evaluateParameters(model);
            QString why;
            if (!sweepPlan(model, step, *ps, &why)) out << why;
        }
    }
    return out;
}

std::optional<SweepPlan> sweepPlan(const Model& model, const Node& sweep, const ParameterScope& ps, QString* error)
{
    SweepPlan plan;
    const ParameterScope* parameters = &ps;
    struct Swept {
        QString name;
        std::vector<double> values;
        Dim dim;
        QString unitText;              // the unit its plain numbers were given in (else empty)
        double scale = 1, offset = 0;  // that unit's
    };
    std::vector<Swept> lists;
    QStringList known;
    for (const Model::Parameter& p : model.parameters()) known << p.name.trimmed();
    for (const QJsonValue& row : sweep.value(QStringLiteral("parameters")).toArray()) {
        const QJsonArray r = row.toArray();
        const QString name = r.at(0).toString().trimmed();
        if (name.isEmpty()) continue;
        if (!known.contains(name)) {
            *error = tr("%1: there is no parameter %2").arg(sweep.name(), name);
            return std::nullopt;
        }
        QString why;
        Dim dim;
        std::optional<std::vector<double>> values = valueList(r.at(1).toString(), parameters->scope, &dim, &why);
        if (!values) {
            *error = tr("%1: %2's values: %3").arg(sweep.name(), name, why);
            return std::nullopt;
        }
        // Plain numbers in the unit given, else in the parameter's own.
        const QString unitText = r.at(2).toString().trimmed();
        const Dim own = parameters->dims.value(name);
        if (dim.isNone() && !unitText.isEmpty()) {
            const std::optional<Unit> u = parseUnit(unitText, &why);
            if (!u) {
                *error = tr("%1: %2's unit: %3").arg(sweep.name(), name, why);
                return std::nullopt;
            }
            for (double& v : *values) v = v * u->scale + u->offset;
            dim = u->dim;
            lists.push_back({name, *values, dim, unitText, u->scale, u->offset});
            plan.swept << name;
            continue;
        } else if (dim.isNone() && !own.isNone()) {
            *error = tr("%1: %2 is in %3: give its values a unit (2[mm]), or the row one").arg(sweep.name(), name, dimName(own));
            return std::nullopt;
        }
        lists.push_back({name, *values, dim, QString(), 1, 0});
        plan.swept << name;
    }
    if (lists.empty()) {
        *error = tr("%1 sweeps no parameter: name one and its values").arg(sweep.name());
        return std::nullopt;
    }
    std::vector<std::vector<double>> points;   // each a value of each list
    if (sweep.text(QStringLiteral("combination")) == QLatin1String("specified")) {
        const std::size_t n = lists.front().values.size();
        for (const Swept& l : lists)
            if (l.values.size() != n) {
                *error = tr("%1: in specified combinations every parameter has as many values (%2 has %3, %4 has %5)")
                                .arg(sweep.name(), lists.front().name)
                                .arg(n)
                                .arg(l.name)
                                .arg(l.values.size());
                return std::nullopt;
            }
        for (std::size_t k = 0; k < n; ++k) {
            std::vector<double> p;
            for (const Swept& l : lists) p.push_back(l.values[k]);
            points.push_back(p);
        }
    } else {
        // Every combination; the last parameter changes fastest.
        std::size_t total = 1;
        for (const Swept& l : lists) total *= l.values.size();
        if (total > 10000) {
            *error = tr("%1: %2 combinations; 10000 at most").arg(sweep.name()).arg(total);
            return std::nullopt;
        }
        for (std::size_t k = 0; k < total; ++k) {
            std::vector<double> p(lists.size());
            std::size_t rest = k;
            for (int i = int(lists.size()) - 1; i >= 0; --i) {
                const std::size_t n = lists[std::size_t(i)].values.size();
                p[std::size_t(i)] = lists[std::size_t(i)].values[rest % n];
                rest /= n;
            }
            points.push_back(p);
        }
    }
    // Each parameter's figures in the points' names: as many as tell its
    // values apart, 4 at least (21.542937, 21.543037 and 21.543137 were each
    // "theta = 21.54", one name for three points: the update check of
    // 8bd5709).
    // A value as its point's name says it: in SI with a prefix, or - nought,
    // or where SI says it only with an exponent - in the unit the sweep gave
    // (a length's nought in mm was "0 m", a doping in 1/cm³ "1e+22 1/m³").
    static const QRegularExpression exponent(QStringLiteral("\\de[+-]?\\d"));
    auto said = [&lists](std::size_t i, double v, int d) {
        const Swept& l = lists[i];
        const QString t = formatQuantity(v, l.dim, d);
        if (l.unitText.isEmpty() || !(l.scale != 0) || (v != 0 && !exponent.match(t).hasMatch())) return t;
        return QStringLiteral("%1 %2").arg(formatNumber((v - l.offset) / l.scale, d), l.unitText);
    };
    std::vector<int> figures(lists.size(), 4);
    for (std::size_t i = 0; i < lists.size(); ++i)
        for (int d = 4; d <= 15; ++d) {
            QHash<QString, double> named;
            bool apart = true;
            for (double v : lists[i].values) {
                const QString t = said(i, v, d);
                const auto it = named.constFind(t);
                if (it != named.constEnd() && *it != v) apart = false;
                named.insert(t, v);
            }
            figures[i] = d;
            if (apart) break;
        }
    plan.points = points;
    plan.inner = lists.back().values.size();
    for (std::size_t k = 0; k < points.size(); ++k) {
        QHash<QString, QString> overrides;
        QStringList label;
        QHash<QString, double> values;
        for (std::size_t i = 0; i < lists.size(); ++i) {
            overrides.insert(lists[i].name, valueText(points[k][i], lists[i].dim));
            label << QStringLiteral("%1 = %2").arg(lists[i].name, said(i, points[k][i], figures[i]));
            values.insert(lists[i].name, points[k][i]);
        }
        plan.overrides.push_back(overrides);
        plan.labels << label.join(QLatin1String(", "));
        plan.values.push_back(values);
    }
    // What shapes the geometry and the mesh.
    const QJsonObject whole = model.toObject();
    const QJsonObject component = whole.value(QStringLiteral("components")).toArray().first().toObject();
    plan.shaping.insert(QStringLiteral("geometry"), component.value(QStringLiteral("geometry")));
    plan.shaping.insert(QStringLiteral("mesh"), component.value(QStringLiteral("mesh")));
    plan.shaping.insert(QStringLiteral("functions"), whole.value(QStringLiteral("functions")));
    return plan;
}

bool SweepPlan::reshapes(const QSet<QString>& changed) const
{
    return mentions(shaping, changed);
}

StudyRun runStudy(const Model& model, std::shared_ptr<ParameterScope> parameters, std::shared_ptr<const Topology> topology,
                  std::shared_ptr<const Mesh> mesh, const QString& studyTag, const Progress& progress,
                  const std::vector<std::shared_ptr<Solution>>& resume)
{
    StudyRun run;
    run.mesh = mesh;
    const Node* study = nullptr;
    for (const Node* s : model.studies())
        if (studyTag.isEmpty() ? !study : s->tag == studyTag) study = s;
    if (!study) {
        run.error = studyTag.isEmpty() ? tr("the model has no study") : tr("there is no study %1").arg(studyTag);
        return run;
    }
    {
        // Its component and its own steps, as their kinds take them.
        QStringList errors;
        checkProperties(model.component(), &errors, &run.warnings);
        checkProperties(*study, &errors, &run.warnings);
        checkPlottedFields(model, &run.warnings);
        if (!errors.isEmpty()) {
            run.error = errors.join(QLatin1String("; "));
            return run;
        }
    }
    const Node* sweep = nullptr;
    for (const Node& c : study->children)
        if (c.type == QLatin1String("sweep") && c.enabled) sweep = &c;
    // (Flags given as expressions: read at each point - flagsRead().)
    const bool flagged = hasExpressionFlags(model.root, study->tag, false);
    auto meshOf = [&](const ParameterScope& ps, std::shared_ptr<const Topology> topo, const Progress& p,
                      std::shared_ptr<const Mesh>* out) {
        if (!topo) {
            // (A process flow's progress told: Cancel stops it in its anneal.)
            const GeometryBuild g = buildGeometry(model, ps, {}, p);
            if (!g.ok()) {
                const Node* n = model.find(g.failedAt);
                run.error = tr("the geometry: %1: %2").arg(n ? n->name() : g.failedAt, g.errors.value(g.failedAt));
                return false;
            }
            topo = g.topology;
        }
        const MeshBuild m = buildMesh(model, ps, topo, p);
        if (!m.mesh) {
            run.error = tr("the mesh: %1").arg(m.error);
            return false;
        }
        run.warnings << m.warnings;
        *out = m.mesh;
        return true;
    };
    if (!sweep) {
        if (!run.mesh && !meshOf(*parameters, topology, [&](double f, const QString& w) { return !progress || progress(0.3 * f, w); }, &run.mesh))
            return run;
        const double from = mesh ? 0 : 0.3;
        std::shared_ptr<const Model> read;
        if (flagged && !(read = flagsRead(model, *parameters, study->tag, &run.error))) return run;
        const StudyResult r = solveAdaptive(read ? *read : model, parameters, run.mesh, study->tag,
                                         [&](double f, const QString& w) { return !progress || progress(from + (1 - from) * f, w); });
        run.warnings << r.warnings;
        if (!r.solution) {
            run.error = r.error;
            return run;
        }
        run.log = r.solution->log;
        run.solutions.push_back(r.solution);
        // (A local window without a sweep: said.)
        spectraAgainstTheFirst(*study, run);
        return run;
    }
    // The sweep's points.
    const std::optional<SweepPlan> plan = sweepPlan(model, *sweep, *parameters, &run.error);
    if (!plan) return run;
    run.swept = plan->swept;
    const std::vector<std::vector<double>>& points = plan->points;
    std::shared_ptr<const Mesh> base = mesh;
    std::shared_ptr<const Solution> previous;
    // Each point's solution, by its place among the points (where the next
    // outer value's first point starts from).
    std::vector<std::shared_ptr<const Solution>> solvedAt(points.size());
    const bool everyCombination = sweep->text(QStringLiteral("combination")) != QLatin1String("specified");
    // (Stopped before, the model as it was since: its points kept, on from
    // the next - solved again it began at its first, the 7 points kept of a
    // diode's sweep solved again.)
    std::size_t first = 0;
    if (!resume.empty() && resume.size() < points.size()) {
        bool same = true;
        for (std::size_t k = 0; k < resume.size() && same; ++k)
            for (std::size_t i = 0; i < plan->swept.size() && same; ++i)
                same = resume[k] && resume[k]->sweptValues.value(plan->swept.at(int(i)), NAN) == points[k][i];
        if (same) {
            first = resume.size();
            run.solutions = resume;
            previous = resume.back();
            for (std::size_t k = 0; k < resume.size(); ++k) solvedAt[k] = resume[k];
            run.log << tr("%1: on from point %2 of %3, its %4 points before kept as they were").arg(sweep->name()).arg(first + 1).arg(points.size()).arg(first);
        }
    }
    // Points at once (the sweep's "parallel"): not where a point starts from
    // the one before - a semiconductor walks from the last point's
    // solution, a mode followed or tracked searches about its index.
    int atOnce = 1;
    if (sweep->props.contains(QStringLiteral("parallel"))) atOnce = std::clamp(sweep->integer(QStringLiteral("parallel")), 1, 64);
    if (atOnce > 1) {
        QString starts;
        std::function<void(const Node&)> look = [&look, &starts](const Node& n) {
            if (!n.enabled) return;
            if (n.type == QLatin1String("semiconductor") && starts.isEmpty()) starts = n.name();
            for (const Node& c : n.children) look(c);
        };
        look(model.component());
        // (A mode step follows the mode from the point before where it asks
        // for one mode, Follow on, no domains tracked - as modeStep reads it.)
        for (const Node& st : study->children) {
            if (!st.enabled || st.type != QLatin1String("mode") || !starts.isEmpty()) continue;
            const QJsonObject t = st.value(QStringLiteral("track")).toObject();
            const bool tracking = !(t.isEmpty() || (t.size() == 1 && t.contains(QStringLiteral("numbers")) && t.value(QStringLiteral("numbers")).toArray().isEmpty()));
            if (flagIn(st, QStringLiteral("follow"), parameters->scope) && st.integer(QStringLiteral("modes")) == 1 && !tracking) starts = st.name();
        }
        if (!starts.isEmpty()) {
            run.log << tr("%1: one point after another - %2 starts from the point before").arg(sweep->name(), starts);
            atOnce = 1;
        }
    }
    // A point made ready: its parameters, its name, its mesh.
    struct Ready {
        std::shared_ptr<ParameterScope> ps;
        QString where;
        QHash<QString, double> values;
        std::shared_ptr<const Mesh> mesh;
        std::shared_ptr<const Model> model;   // its flags read (flagsRead), else none: the model's
    };
    std::mutex told;
    QElapsedTimer wall;
    wall.start();
    // A point that finds no solution - cancelled, Newton's method failed, its
    // geometry or mesh not made -: after the first, the sweep stops there,
    // its points before kept and where and why said (the Lumerical APD's
    // review: a Cancel at -9.5 V lost the 20 points of 42 minutes before
    // it). True: stopped so; false: the first, run.error.
    auto stopAt = [&run, &points, sweep](std::size_t k, const QString& where, const QString& why) {
        if (run.solutions.empty()) {
            run.error = tr("%1: %2").arg(where, why);
            return false;
        }
        // ("its 1 points" said for one.)
        const QString kept = run.solutions.size() == 1 ? tr("its point before kept") : tr("its %1 points before kept").arg(run.solutions.size());
        run.stopped = tr("%1 stopped at %2 (point %3 of %4): %5 - %6").arg(sweep->name(), where).arg(k + 1).arg(points.size()).arg(why, kept);
        run.error.clear();
        return true;
    };
    for (std::size_t batch = first; batch < points.size() && atOnce > 1 && run.stopped.isEmpty(); batch += std::size_t(atOnce)) {
        const std::size_t end = std::min(points.size(), batch + std::size_t(atOnce));
        std::vector<Ready> ready;
        std::optional<std::tuple<std::size_t, QString, QString>> meshFailed;   // a point not made ready - its mesh, its parameters: where, why
        for (std::size_t k = batch; k < end; ++k) {
            Ready r;
            r.values = plan->values[k];
            r.where = plan->labels.at(int(k));
            r.ps = evaluateParameters(model, plan->overrides[k]);
            if (!r.ps->errors.isEmpty()) {
                // (As a mesh not made: the points before kept - they were
                // lost.)
                QStringList list;
                for (auto it = r.ps->errors.cbegin(); it != r.ps->errors.cend(); ++it) list << tr("%1: %2").arg(it.key(), it.value());
                meshFailed = {k, r.where, tr("the parameters: %1").arg(list.join(QLatin1String("; ")))};
                break;
            }
            if (flagged) {
                QString why;
                if (!(r.model = flagsRead(model, *r.ps, study->tag, &why))) {
                    meshFailed = {k, r.where, why};
                    break;
                }
            }
            QSet<QString> changed;
            for (auto it = r.ps->values.cbegin(); it != r.ps->values.cend(); ++it)
                if (!parameters->values.contains(it.key()) || parameters->values.value(it.key()) != it.value()) changed.insert(it.key());
            const double from = double(k) / double(points.size());
            const Progress meshing([&progress, &told, from, &r](double, const QString& w) {
                std::lock_guard<std::mutex> lock(told);
                return !progress || progress(from, QStringLiteral("%1: %2").arg(r.where, w));
            });
            if (plan->reshapes(changed)) {
                if (!meshOf(*r.ps, nullptr, meshing, &r.mesh)) {
                    // (The batch's points before it solved first.)
                    meshFailed = {k, r.where, run.error};
                    run.error.clear();
                    break;
                }
            } else {
                if (!base && !meshOf(*parameters, topology, meshing, &base)) return run;
                run.mesh = base;
                r.mesh = base;
            }
            ready.push_back(std::move(r));
        }
        // Each on its own thread; what each tells, one at a time.
        std::vector<StudyResult> results(ready.size());
        detail::Threads pool;
        for (std::size_t i = 0; i < ready.size(); ++i)
            pool.start([&model, &ready, &results, &progress, &told, study, i, batch, n = points.size()] {
                const Ready& r = ready[i];
                const double from = double(batch + i) / double(n), span = 1.0 / double(n);
                const Progress tell([&progress, &told, &r, from, span, i, batch, n](double f, const QString& w) {
                    std::lock_guard<std::mutex> lock(told);
                    return !progress || progress(from + span * f, tr("%1 (point %2 of %3): %4").arg(r.where).arg(batch + i + 1).arg(n).arg(w));
                });
                results[i] = solveAdaptive(r.model ? *r.model : model, r.ps, r.mesh, study->tag, tell, nullptr);
            });
        pool.join();
        for (std::size_t i = 0; i < ready.size(); ++i) {
            const StudyResult& r = results[i];
            for (const QString& w : r.warnings)
                if (!run.warnings.contains(w)) run.warnings << w;
            if (!r.solution) {
                if (stopAt(batch + i, ready[i].where, r.error)) break;
                return run;
            }
            r.solution->label = ready[i].where;
            r.solution->sweptValues = ready[i].values;
            run.log << QStringLiteral("%1: %2").arg(ready[i].where, r.solution->log.join(QLatin1String("; ")));
            run.solutions.push_back(r.solution);
        }
        if (run.stopped.isEmpty() && meshFailed) {
            const auto& [k, where, why] = *meshFailed;
            if (!stopAt(k, where, why)) return run;
        }
    }
    if (atOnce > 1)
        for (const auto& one : run.solutions) {
            one->atOnce = atOnce;
            one->sweepSeconds = double(wall.elapsed()) / 1000;
        }
    for (std::size_t k = first; k < points.size() && atOnce == 1; ++k) {
        const QHash<QString, double>& values = plan->values[k];
        const QStringList label{plan->labels.at(int(k))};
        const std::shared_ptr<ParameterScope> ps = evaluateParameters(model, plan->overrides[k]);
        if (!ps->errors.isEmpty()) {
            QStringList list;
            for (auto it = ps->errors.cbegin(); it != ps->errors.cend(); ++it) list << tr("%1: %2").arg(it.key(), it.value());
            if (stopAt(k, label.join(QLatin1String(", ")), tr("the parameters: %1").arg(list.join(QLatin1String("; "))))) break;
            return run;
        }
        std::shared_ptr<const Model> read;
        if (flagged) {
            QString why;
            if (!(read = flagsRead(model, *ps, study->tag, &why))) {
                if (stopAt(k, label.join(QLatin1String(", ")), why)) break;
                return run;
            }
        }
        // The parameters it changes, and whether they shape the geometry.
        QSet<QString> changed;
        for (auto it = ps->values.cbegin(); it != ps->values.cend(); ++it)
            if (!parameters->values.contains(it.key()) || parameters->values.value(it.key()) != it.value()) changed.insert(it.key());
        const double from = double(k) / double(points.size()), span = 1.0 / double(points.size());
        const QString where = label.join(QLatin1String(", "));
        // (Its place among the points told: "Vc = -9.5 V: Solving
        // Stationary" alone said nothing of the 21 done of 34 - the Lumerical
        // APD's review.)
        const QString told = tr("%1 (point %2 of %3)").arg(where).arg(k + 1).arg(points.size());
        auto sub = [&](double a, double b) {
            return Progress([&, a, b](double f, const QString& w) {
                return !progress || progress(from + span * (a + (b - a) * f), QStringLiteral("%1: %2").arg(told, w));
            });
        };
        std::shared_ptr<const Mesh> m;
        if (plan->reshapes(changed)) {
            if (!meshOf(*ps, nullptr, sub(0, 0.3), &m)) {
                if (stopAt(k, where, run.error)) break;
                return run;
            }
        } else {
            if (!base && !meshOf(*parameters, topology, sub(0, 0.3), &base)) return run;
            run.mesh = base;
            m = base;
        }
        // Where it starts: the point before's solution - but an outer value's
        // first point (every combination, the last list the innermost) that
        // inner value's at the outer value before, not the inner's last: a
        // sweep of Nb outer, Va inner - Nb's next first point, at 0 V, walked
        // from -10 V and found no equilibrium in 200 steps.
        const Solution* start = previous.get();
        if (everyCombination && plan->swept.size() > 1 && k > 0) {
            bool outer = false;
            for (std::size_t i = 0; i + 1 < plan->swept.size(); ++i) outer = outer || points[k][i] != points[k - 1][i];
            const std::size_t inner = plan->inner;
            if (outer) start = k >= inner && solvedAt[k - inner] ? solvedAt[k - inner].get() : nullptr;
        }
        StudyResult r = solveAdaptive(read ? *read : model, ps, m, study->tag, sub(0.3, 1), start);
        // No solution from there: once more from nothing before the sweep
        // stops there.
        if (!r.solution && start && !r.error.contains(tr("cancelled"))) {
            StudyResult again = solveAdaptive(read ? *read : model, ps, m, study->tag, sub(0.3, 1), nullptr);
            if (again.solution) {
                again.warnings.prepend(tr("%1: no solution from the point before (%2): solved from the start").arg(where, r.error.section(QLatin1Char('\n'), 0, 0).left(200)));
                r = std::move(again);
            }
        }
        // (Each once, not once a point: the update check of 8bd5709.)
        for (const QString& w : r.warnings)
            if (!run.warnings.contains(w)) run.warnings << w;
        if (!r.solution) {
            if (stopAt(k, where, r.error)) break;
            return run;
        }
        previous = r.solution;
        solvedAt[k] = r.solution;
        r.solution->label = where;
        r.solution->sweptValues = values;
        run.log << QStringLiteral("%1: %2").arg(where, r.solution->log.join(QLatin1String("; ")));
        run.solutions.push_back(r.solution);
        // (The point before's walk's last line, taken by this one: let go -
        // kept, a vector of the unknowns beside each point's values, 43 %
        // more a point.)
        if (run.solutions.size() > 1)
            for (Field& f : run.solutions[run.solutions.size() - 2]->fields()) {
                f.walkedFrom.reset();
                f.walkedFromVolts.clear();
                f.walkedStep = 0;
            }
    }
    if (!run.mesh) run.mesh = base;
    spectraAgainstTheFirst(*study, run);
    return run;
}

bool terminalMatrices(const Solution& solution, const QString& tag, const QStringList& terminals, bool vacuum, TerminalMatrices* out, QString* error)
{
    Solution& s = const_cast<Solution&>(solution);
    const int fi = s.fieldIndex(tag);
    if (fi < 0) {
        if (error) *error = tr("there is no physics %1").arg(tag);
        return false;
    }
    const QString key = QStringLiteral("%1|%2|%3").arg(tag, terminals.join(QLatin1Char(',')),
                                                       vacuum ? QStringLiteral("vacuum")
                                                              : QStringLiteral("%1|%2").arg(s.selected()).arg(s.frequency(), 0, 'g', 17));
    if (const auto it = s.terminalCache.find(key); it != s.terminalCache.end()) {
        *out = it->second;
        return true;
    }
    if (!detail::scalarTerminalMatrices(s, fi, terminals, vacuum, out, error)) return false;
    s.terminalCache[key] = *out;
    return true;
}

} // namespace qucs_s::fem
