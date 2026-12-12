/*
 * test_fem3_var.cpp - light through a layered 3D device in 2.5D by the
 *                     variational effective-index method, against what is
 *                     known: a slab's modes against their equations, a
 *                     uniform stack's index its slab's (slab-TM's plan
 *                     between both kinds of wall), a wire's power kept, its
 *                     S reciprocal, a half of it the whole; a lossy stack's
 *                     loss, a column of a void slab, a PML's; its refusals
 *                     and Cancel; the model's own way - a Wavelength Domain
 *                     step, its estimate, globals and field, the height its
 *                     plan's field is seen at; two guiding layers said (a
 *                     substrate not one); a twin beside a full wave, its
 *                     ports compared with the full wave's on their plane
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_estimate.h"
#include "fem3_export.h"
#include "fem3_fe.h"
#include "fem3_geometry.h"
#include "fem3_mesh.h"
#include "fem3_solver.h"
#include "fem3_var.h"
#include "fem3_wave.h"
#include "fem_solver.h"

#include <QJsonArray>
#include <QtTest>

#include <cmath>
#include <complex>
#include <map>

using namespace qucs_s::fem;

namespace {

using cd = std::complex<double>;
constexpr double C0 = 299792458.0;
constexpr double nSi = 3.476, nOx = 1.444;
const double NaN = std::numeric_limits<double>::quiet_NaN();

QJsonArray pairOf(double a, double b)
{
    return QJsonArray{QString::number(a, 'g', 17), QString::number(b, 'g', 17)};
}

QJsonObject objects(const QStringList& names)
{
    QJsonArray of;
    for (const QString& n : names) of.append(n);
    return QJsonObject{{QStringLiteral("objects"), of}};
}

QJsonObject plane(const char* axis, double at)
{
    return QJsonObject{{QStringLiteral("plane"), QJsonObject{{QLatin1String(axis), at}}}};
}

/// A 3D model in µm, its mesh \a h at most.
Model model3d(double h)
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("um"));
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QString::number(h, 'g', 17));
    return m;
}

void addBox(Model& m, const QString& label, double x0, double x1, double y0, double y1, double z0, double z1)
{
    Node n = m.make(QStringLiteral("box"));
    n.label = label;
    n.props.insert(QStringLiteral("position"), pairOf(x0, y0));
    n.props.insert(QStringLiteral("size"), pairOf(x1 - x0, y1 - y0));
    n.props.insert(QStringLiteral("z"), QString::number(z0, 'g', 17));
    n.props.insert(QStringLiteral("height"), QString::number(z1 - z0, 'g', 17));
    m.add(m.geometry().tag, n);
}

void addMaterial(Model& m, const QString& label, double n, const QStringList& on, double kappa = 0)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    mat.props.insert(QStringLiteral("n"), QString::number(n, 'g', 17));
    if (kappa != 0) mat.props.insert(QStringLiteral("kappa"), QString::number(kappa, 'g', 17));
    mat.props.insert(QStringLiteral("selection"), objects(on));
    m.add(m.materials().tag, mat);
}

/// The fundamental index of a symmetric slab \a d thick (core \a n2,
/// cladding \a n1) at \a lambda: tan(κ d/2) = r γ/κ, r 1 (TE) or n2²/n1²
/// (TM) - by bisection, its one branch below π/2.
double slabIndex(double n1, double n2, double d, double lambda, bool tm)
{
    const double k0 = 2 * M_PI / lambda, r = tm ? n2 * n2 / (n1 * n1) : 1.0;
    auto f = [&](double N) {
        const double kappa = k0 * std::sqrt(n2 * n2 - N * N), gamma = k0 * std::sqrt(N * N - n1 * n1);
        return std::tan(kappa * d / 2) - r * gamma / kappa;
    };
    double lo = n1 + 1e-12, hi = n2 - 1e-12;
    for (int i = 0; i < 200; ++i) {
        const double mid = (lo + hi) / 2;
        (f(mid) > 0 ? lo : hi) = mid;
    }
    return (lo + hi) / 2;
}

/// A silicon wire 500 nm by 220 nm in oxide, \a L long in x, its oxide
/// \a w each side (a half: y from 0, the plane of symmetry at y = 0 a
/// wall); a 2.5D physics of \a polarization and \a method, ports at its
/// ends.
Model wire(double L, double w, bool half, const QString& polarization, const QString& method = QStringLiteral("variational"))
{
    Model m = model3d(0.6);
    addBox(m, QStringLiteral("ox"), 0, L, half ? 0 : -w, w, -1.2, 1.42);
    addBox(m, QStringLiteral("core"), 0, L, half ? 0 : -0.25, 0.25, 0, 0.22);
    addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
    addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
    Node ewv = m.make(QStringLiteral("waves25"));
    ewv.props.insert(QStringLiteral("polarization"), polarization);
    ewv.props.insert(QStringLiteral("method"), method);
    const QString tag = ewv.tag;
    m.add(m.component().tag, ewv);
    for (int k = 0; k < 2; ++k) {
        Node port = m.make(QStringLiteral("waves25/port"));
        port.props.insert(QStringLiteral("name"), QString::number(k + 1));
        port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : L));
        m.add(tag, port);
    }
    if (half) {
        // (Slab-TE: the wire's E across it, normal to the plane - an
        // electric wall; slab-TM: E along z, in it - a magnetic one.)
        Node wall = m.make(polarization == QLatin1String("tm") ? QStringLiteral("waves25/pmc") : QStringLiteral("waves25/pec"));
        wall.props.insert(QStringLiteral("selection"), plane("y", 0));
        m.add(tag, wall);
    }
    return m;
}

/// A stack alike everywhere - 220 nm of silicon (its κ \a kappa) in
/// oxide, x 0 to \a L, y -1 to 1 µm -, ports at its ends, walls at y = ±1
/// of \a walls ("pmc"; else the outside's, metal).
Model uniformStack(double L, const QString& polarization, const QString& walls = QString(), double kappa = 0)
{
    Model m = model3d(0.8);
    addBox(m, QStringLiteral("ox"), 0, L, -1, 1, -1.2, 1.42);
    addBox(m, QStringLiteral("slab"), 0, L, -1, 1, 0, 0.22);
    addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
    addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("slab")}, kappa);
    Node ewv = m.make(QStringLiteral("waves25"));
    ewv.props.insert(QStringLiteral("polarization"), polarization);
    const QString tag = ewv.tag;
    m.add(m.component().tag, ewv);
    for (int k = 0; k < 2; ++k) {
        Node port = m.make(QStringLiteral("waves25/port"));
        port.props.insert(QStringLiteral("name"), QString::number(k + 1));
        port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : L));
        m.add(tag, port);
    }
    if (!walls.isEmpty())
        for (double y : {-1.0, 1.0}) {
            Node wall = m.make(QStringLiteral("waves25/") + walls);
            wall.props.insert(QStringLiteral("selection"), plane("y", y));
            m.add(tag, wall);
        }
    return m;
}

Node* physicsIn(Model& m)
{
    for (Node& p : m.component().children)
        if (p.type == QLatin1String("waves25")) return &p;
    return nullptr;
}

/// \a m, its 2.5D physics' cladding variational and solved near ε = 0
/// all the same - the method's own form, a silicon wire's oxide near nought.
Model variationalCladding(Model m)
{
    Node* p = physicsIn(m);
    p->props.insert(QStringLiteral("cladding"), QStringLiteral("variational"));
    p->props.insert(QStringLiteral("force"), true);
    return m;
}

const Node* physicsOf(const Model& m)
{
    for (const Node* p : m.physics())
        if (p->type == QLatin1String("waves25")) return p;
    return nullptr;
}

struct Solved {
    std::shared_ptr<ParameterScope> parameters;
    std::shared_ptr<const Topology3> topology;
    Wave25Settings settings;
    Wave25Run run;
    QString error;   ///< its settings'
};

Solved solve(const Model& m, const std::vector<double>& lambdas, const std::function<void(Wave25Settings&)>& adjust = {})
{
    Solved s;
    s.parameters = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *s.parameters);
    if (!g.ok()) qFatal("geometry: %s", qPrintable(QStringList(g.errors.values()).join(QLatin1String("; "))));
    s.topology = g.topology;
    if (!readWave25Settings(m, *physicsOf(m), *s.topology, *s.parameters, &s.settings, &s.error)) return s;
    if (adjust) adjust(s.settings);
    std::vector<double> f;
    for (double l : lambdas) f.push_back(C0 / l);
    s.run = solveWave25(m, s.parameters, *s.topology, s.settings, f, nullptr);
    return s;
}

} // namespace

class TestFem3Var : public QObject {
    Q_OBJECT

private slots:
    // A slab's fundamental mode, slab-TE and slab-TM, against its equation:
    // 220 nm of silicon in oxide, metal 2 µm out (its field e^-40 there); its
    // index to 1e-7 by quadratic elements, to 1e-3 by linear; ∫ X² dz 1.
    void aSlabModeIsItsEquations()
    {
        const double lambda = 1.55e-6, k0 = 2 * M_PI / lambda, d = 0.22e-6, c = 2e-6;
        const std::vector<double> levels{-d / 2 - c, -d / 2, d / 2, d / 2 + c};
        SlabColumn col;
        col.eps = {nOx * nOx, nSi * nSi, nOx * nOx};
        col.solid = {1, 1, 1};
        for (bool tm : {false, true}) {
            const double want = slabIndex(nOx, nSi, d, lambda, tm);
            for (int order : {2, 1}) {
                QString why;
                const SlabMode m = solveSlabMode(levels, col, k0, tm, order, order == 2 ? 5e-9 : 2e-9, &why);
                QVERIFY2(why.isEmpty(), qPrintable(why));
                qInfo("slab-%s order %d: n %.9f, equation's %.9f (%d iterations, |X| %.1e at its ends)", tm ? "TM" : "TE", order,
                      m.neff().real(), want, m.iterations, m.edge);
                QVERIFY(m.guided);
                QVERIFY(std::abs(m.neff().imag()) < 1e-12);
                QVERIFY(std::abs(m.neff().real() - want) < (order == 2 ? 1e-7 : 1e-3));
                cd total = 0;
                for (const cd& v : m.I0) total += v;
                QVERIFY(std::abs(total - 1.0) < 1e-12);
                // (Most of it in the core and evenly about its middle.)
                QVERIFY(m.I0[1].real() > 0.5);
                QVERIFY(std::abs(m.I0[0] - m.I0[2]) < 1e-9);
                QVERIFY(std::abs(m.at(0).real()) > std::abs(m.at(d)));
                // (X' its slope: a central difference within its elements.)
                for (double z : {-d / 2 - 0.3013e-6, 0.0307e-6, d / 2 + 0.2011e-6}) {   // (off the elements' ends)
                    const double dz = 1e-13;
                    const cd slope = (m.at(z + dz) - m.at(z - dz)) / (2 * dz);
                    QVERIFY(std::abs(m.derivative(z) - slope) < 1e-5 * std::abs(slope) + 1e-3);
                }
                QVERIFY(m.edge < (tm ? 1e-6 : 1e-9));   // (slab-TM's dies slower: e^-12 there)
            }
        }
        // A lossy core: its index's loss, about the core's share.
        col.eps[1] = cd(nSi, -1e-3) * cd(nSi, -1e-3);
        QString why;
        const SlabMode lossy = solveSlabMode(levels, col, k0, false, 2, 5e-9, &why);
        QVERIFY(why.isEmpty());
        QVERIFY(lossy.neff().imag() < -1e-4 && lossy.neff().imag() > -1e-3);
        // No solid, no mode; a thin column of oxide guides none.
        col.solid = {0, 0, 0};
        solveSlabMode(levels, col, k0, false, 2, 5e-9, &why);
        QVERIFY(!why.isEmpty());
        col.eps = {1.0, nOx * nOx, 1.0};
        col.solid = {1, 1, 1};
        why.clear();
        const SlabMode none = solveSlabMode(levels, col, k0, false, 2, 5e-9, &why);
        QVERIFY(why.isEmpty());
        QVERIFY(none.guided);   // (a symmetric slab always guides one)
    }

    // A stack alike everywhere: its plan's index its slab's (slab-TE: N² = n_r²
    // as it stands; slab-TM: ε2 µ2 = n_r²), the plan's TEM between its walls
    // e^-j k0 N L from port to port.
    void aUniformStackIsItsSlab()
    {
        const double L = 3;
        for (const QString& pol : {QStringLiteral("te"), QStringLiteral("tm")}) {
            Model m = model3d(0.8);
            addBox(m, QStringLiteral("ox"), 0, L, -1, 1, -1.2, 1.42);
            addBox(m, QStringLiteral("slab"), 0, L, -1, 1, 0, 0.22);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("slab")});
            Node ewv = m.make(QStringLiteral("waves25"));
            QCOMPARE(ewv.tag, QStringLiteral("ewv"));
            ewv.props.insert(QStringLiteral("polarization"), pol);
            m.add(m.component().tag, ewv);
            for (int k = 0; k < 2; ++k) {
                Node port = m.make(QStringLiteral("waves25/port"));
                port.props.insert(QStringLiteral("name"), QString::number(k + 1));
                port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : L));
                m.add(QStringLiteral("ewv"), port);
            }
            auto ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            Wave25Settings st;
            QString why;
            QVERIFY2(readWave25Settings(m, *physicsOf(m), *g.topology, *ps, &st, &why), qPrintable(why));
            QCOMPARE(int(st.ports.size()), 2);
            PlanReduction r;
            QVERIFY2(reducePlan(m, *ps, *g.topology, st, C0 / 1.55e-6, &r, &why), qPrintable(why));
            QCOMPARE(r.classes, 1);
            const double want = slabIndex(nOx, nSi, 0.22e-6, 1.55e-6, pol == QLatin1String("tm"));
            qInfo("slab-%s: N %.9f, n_r %.9f, the equation's %.9f; mu %.6f", qPrintable(pol), r.classIndex[0].real(), r.nRef.real(), want, r.mu[0].real());
            QVERIFY(std::abs(r.classIndex[0] - r.nRef) < 1e-9);
            QVERIFY(std::abs(r.nRef.real() - want) < 1e-6);
            QVERIFY(pol == QLatin1String("tm") ? r.mu[0].real() < 1 : r.mu[0] == cd(1.0));
            QVERIFY(r.log.join(QLatin1Char('\n')).contains(QLatin1String("Column class 1")));
            if (pol == QLatin1String("tm")) continue;
            const Solved s = solve(m, {1.55e-6});
            QVERIFY2(s.run.ok(), qPrintable(s.run.error));
            const EmeResult& e = s.run.results.front();
            const cd s21 = e.S(1, 0), wantS = std::exp(cd(0, -2 * M_PI / 1.55e-6 * L * 1e-6 * want));
            qInfo("uniform: |S21| %.6f, |S11| %.1e, phase error %.2e rad, port beta/k0 %.6f", std::abs(s21), std::abs(e.S(0, 0)),
                  std::abs(std::arg(s21 / wantS)), e.portModes[0].neff.real());
            QVERIFY(std::abs(std::abs(s21) - 1) < 1e-3);
            QVERIFY(std::abs(e.S(0, 0)) < 1e-2);
            QVERIFY(std::abs(std::arg(s21 / wantS)) < 1e-2);
            QVERIFY(std::abs(e.portModes[0].neff.real() - want) < 1e-4);
        }
    }

    // A wire: the plan's guide its core column's N, its cladding's the
    // oxide's (its bulk; variational, near nought), its port's index near
    // the 3D mode's (2.49 against a 3D mode solver's 2.44 at 1550 nm, 2.39
    // its cladding variational: the reduction's own error); no loss, its S
    // reciprocal; a half of it, walled where it was cut, the whole.
    void aWireKeepsItsPower()
    {
        const double L = 2, w = 1.5;
        const Solved full = solve(wire(L, w, false, QStringLiteral("te")), {1.55e-6, 1.5e-6});
        QVERIFY2(full.run.ok(), qPrintable(full.run.error));
        QCOMPARE(int(full.run.results.size()), 2);
        const PlanReduction& red = full.run.reductions.front();
        QCOMPARE(red.classes, 2);
        // (The cladding, guiding no slab mode of its own, its bulk: its own
        // ε weighed by the reference's mode - oxide alone, the oxide's. Its
        // variational N², the slab's n_r² less (ε_Si - ε_ox) Γ, Γ the
        // reference mode's share in the core, said beside it: near nought
        // for silicon - at 1550 nm some 0.01, below nought past some
        // 1570 nm.)
        const cd nCore = red.classIndex[std::size_t(red.referenceClass)];
        const int clad = red.columnClass[0] == red.referenceClass ? 1 : 0;
        const cd n2Clad = red.epsilon[std::size_t(clad)];
        const cd gamma = red.reference.I0[1];
        const cd n2Var = red.nRef * red.nRef + (nOx * nOx - nSi * nSi) * gamma;
        qInfo("wire: N core %.5f, cladding N² %.5f (variational %.5f; core's share of X² %.4f)", nCore.real(), n2Clad.real(), n2Var.real(), gamma.real());
        QVERIFY(std::abs(nCore - red.nRef) < 1e-9);
        QVERIFY(std::abs(n2Clad - nOx * nOx) < 1e-9);
        QVERIFY(red.log.join(QLatin1Char('\n')).contains(QStringLiteral("N² %1 (its bulk: its own ε weighed by the reference's mode; variational 0.0")
                                                             .arg(nOx * nOx, 0, 'f', 4)));
        {
            // (Variational, forced: that N².)
            const Solved v = solve(variationalCladding(wire(L, w, false, QStringLiteral("te"))), {1.55e-6});
            QVERIFY2(v.run.ok(), qPrintable(v.run.error));
            const PlanReduction& vr = v.run.reductions.front();
            const cd n2 = vr.epsilon[std::size_t(vr.columnClass[0] == vr.referenceClass ? 1 : 0)];
            QVERIFY(std::abs(n2 - n2Var) < 1e-9);
            QVERIFY(n2.real() > 0 && n2.real() < 0.01 * std::norm(vr.nRef));
            // (2.39 against a 3D mode solver's 2.44: its oxide's N² below
            // the bulk one, the lateral contrast the larger.)
            const double nv = v.run.results.front().portModes[0].neff.real();
            qInfo("wire, its cladding variational: port beta/k0 %.5f", nv);
            QVERIFY(std::abs(nv - 2.39) < 0.02);
        }
        for (const EmeResult& e : full.run.results) {
            const double n = e.portModes[0].neff.real();
            const double p1 = std::norm(e.S(0, 0)) + std::norm(e.S(1, 0)), p2 = std::norm(e.S(0, 1)) + std::norm(e.S(1, 1));
            qInfo("at %.0f nm: port beta/k0 %.5f, |S21| %.6f, balance %.6f %.6f, |S21 - S12| %.1e", C0 / e.frequency * 1e9, n,
                  std::abs(e.S(1, 0)), p1, p2, std::abs(e.S(1, 0) - e.S(0, 1)));
            QVERIFY(std::abs(p1 - 1) < 2e-3 && std::abs(p2 - 1) < 2e-3);
            // (Kept with its S, as an eigenmode expansion's: what the summary
            // says of each fed port - left out, it read past an empty list.)
            QCOMPARE(int(e.balance.size()), 2);
            QVERIFY(std::abs(e.balance[0] - p1) < 1e-15 && std::abs(e.balance[1] - p2) < 1e-15);
            QVERIFY(std::abs(e.S(1, 0) - e.S(0, 1)) < 1e-6);
            QVERIFY(n > nOx && n < nCore.real());
        }
        // (2.49 against a 3D mode solver's 2.44 at 1550 nm: the reduction's
        // own error, its cladding bulk.)
        const double n1550 = full.run.results.front().portModes[0].neff.real();
        QVERIFY(std::abs(n1550 - 2.49) < 0.02);
        // (Its dispersion: shorter, more of it in the core.)
        QVERIFY(full.run.results[1].portModes[0].neff.real() > n1550);
        QVERIFY(full.run.results.front().log.join(QLatin1Char('\n')).contains(QLatin1String("the fed port's core")));
        // The plain method: the cladding guides no slab mode of its own (a
        // uniform oxide column) - refused, said why.
        {
            const Solved plain = solve(wire(L, w, false, QStringLiteral("te"), QStringLiteral("plain")), {1.55e-6});
            QVERIFY(!plain.run.ok());
            QVERIFY2(plain.run.error.contains(QLatin1String("plain method")), qPrintable(plain.run.error));
        }
        // A half, slab-TE (an electric wall at y = 0) and slab-TM (a
        // magnetic one): the whole's S and port index.
        for (const QString& pol : {QStringLiteral("te"), QStringLiteral("tm")}) {
            const Solved whole = pol == QLatin1String("te") ? full : solve(wire(L, w, false, pol), {1.55e-6});
            const Solved half = solve(wire(L, w, true, pol), {1.55e-6});
            QVERIFY2(whole.run.ok(), qPrintable(whole.run.error));
            QVERIFY2(half.run.ok(), qPrintable(half.run.error));
            const EmeResult &a = whole.run.results.front(), &b = half.run.results.front();
            // (Slab-TM's cladding bulk: µ 1, ε ∫ X² / ∫ X²/ε - the oxide's.)
            const PlanReduction& wr = whole.run.reductions.front();
            const int wc = wr.columnClass[0] == wr.referenceClass ? 1 : 0;
            QVERIFY(std::abs(wr.epsilon[std::size_t(wc)] - nOx * nOx) < 1e-9 && wr.mu[std::size_t(wc)] == cd(1.0));
            qInfo("slab-%s: whole beta/k0 %.6f, S21 %.5f%+.5fj; half %.6f, %.5f%+.5fj", qPrintable(pol), a.portModes[0].neff.real(), a.S(1, 0).real(),
                  a.S(1, 0).imag(), b.portModes[0].neff.real(), b.S(1, 0).real(), b.S(1, 0).imag());
            QVERIFY(std::abs(a.portModes[0].neff - b.portModes[0].neff) < 2e-3);
            QVERIFY(std::abs(a.S(1, 0) - b.S(1, 0)) < 2e-2);
        }
    }

    // A rib - 220 nm of silicon over a 90 nm slab: every column guides, so
    // both methods solve it; their port indices between the slabs' own and
    // near each other, the plain method's cladding its slab's own index.
    void aRibByBothMethods()
    {
        const double L = 2, w = 1.5;
        std::vector<double> n;
        for (const QString& method : {QStringLiteral("variational"), QStringLiteral("plain")}) {
            Model m = model3d(0.6);
            addBox(m, QStringLiteral("ox"), 0, L, -w, w, -1.2, 1.42);
            addBox(m, QStringLiteral("slab"), 0, L, -w, w, 0, 0.09);
            addBox(m, QStringLiteral("core"), 0, L, -0.25, 0.25, 0, 0.22);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("slab"), QStringLiteral("core")});
            Node ewv = m.make(QStringLiteral("waves25"));
            ewv.props.insert(QStringLiteral("method"), method);
            m.add(m.component().tag, ewv);
            for (int k = 0; k < 2; ++k) {
                Node port = m.make(QStringLiteral("waves25/port"));
                port.props.insert(QStringLiteral("name"), QString::number(k + 1));
                port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : L));
                m.add(QStringLiteral("ewv"), port);
            }
            const Solved s = solve(m, {1.55e-6});
            QVERIFY2(s.run.ok(), qPrintable(s.run.error));
            const PlanReduction& red = s.run.reductions.front();
            QCOMPARE(red.classes, 2);
            const int clad = 1 - red.referenceClass;
            const EmeResult& e = s.run.results.front();
            qInfo("rib, %s: N core %.5f, cladding %.5f (its own slab's %.5f); port beta/k0 %.5f, |S21| %.6f", qPrintable(method),
                  red.classIndex[std::size_t(red.referenceClass)].real(), red.classIndex[std::size_t(clad)].real(), red.classOwn[std::size_t(clad)].real(),
                  e.portModes[0].neff.real(), std::abs(e.S(1, 0)));
            if (method == QLatin1String("plain")) QVERIFY(std::abs(red.classIndex[std::size_t(clad)] - red.classOwn[std::size_t(clad)]) < 1e-12);
            else QVERIFY(red.classIndex[std::size_t(clad)].real() < red.classOwn[std::size_t(clad)].real());
            QVERIFY(e.portModes[0].neff.real() > red.classOwn[std::size_t(clad)].real());
            QVERIFY(e.portModes[0].neff.real() < red.nRef.real());
            QVERIFY(std::abs(std::abs(e.S(1, 0)) - 1) < 2e-3);
            // (Its cladding's N² some 5: not near nought, nothing said.)
            QVERIFY2(!e.warnings.join(QLatin1Char('\n')).contains(QLatin1String("near nought")), qPrintable(e.warnings.join(QLatin1Char('\n'))));
            n.push_back(e.portModes[0].neff.real());
        }
        // (2.540 and 2.600: the variational one below - its cladding's N
        // the lower -, as for the wire.)
        QVERIFY(n[0] < n[1] && n[1] - n[0] < 0.1);
    }

    // What it refuses, said: a port on a floor, a reference point in no
    // plan domain, a reference column guiding no mode; a plan N² near
    // nought (the wire's cladding variational), unless forced; forced, a
    // variational permittivity of nought (the wire's cladding's N²
    // crossing it near 1567 nm, found by bisection) - a hair to either side
    // solved, below nought too.
    void itRefusesWhatItCannot()
    {
        {
            Model m = wire(2, 1.5, false, QStringLiteral("te"));
            for (Node& p : m.component().children)
                if (p.type == QLatin1String("waves25"))
                    for (Node& c : p.children)
                        if (c.type == QLatin1String("waves25/port")) {
                            c.props.insert(QStringLiteral("selection"), plane("z", -1.2));
                            break;
                        }
            const Solved s = solve(m, {1.55e-6});
            QVERIFY2(s.error.contains(QLatin1String("on a floor")), qPrintable(s.error));
        }
        {
            Model m = wire(2, 1.5, false, QStringLiteral("te"));
            for (Node& p : m.component().children)
                if (p.type == QLatin1String("waves25")) {
                    p.props.insert(QStringLiteral("reference"), QStringLiteral("point"));
                    p.props.insert(QStringLiteral("refx"), QStringLiteral("1"));
                    p.props.insert(QStringLiteral("refy"), QStringLiteral("9"));
                }
            const Solved s = solve(m, {1.55e-6});
            QVERIFY(s.error.isEmpty());
            QVERIFY(!s.run.ok());
            QVERIFY2(s.run.error.contains(QLatin1String("in no plan domain")), qPrintable(s.run.error));
        }
        // The reference at a point of the cladding: its slab mode the
        // oxide's own, the core then weighed by it.
        {
            Model m = wire(2, 1.5, false, QStringLiteral("te"));
            for (Node& p : m.component().children)
                if (p.type == QLatin1String("waves25")) {
                    p.props.insert(QStringLiteral("reference"), QStringLiteral("point"));
                    p.props.insert(QStringLiteral("refx"), QStringLiteral("1"));
                    p.props.insert(QStringLiteral("refy"), QStringLiteral("1"));
                }
            const Solved s = solve(m, {1.55e-6});
            // (Oxide between metal plates guides no mode above its own
            // index: refused, another asked for.)
            QVERIFY(!s.run.ok());
            QVERIFY2(s.run.error.contains(QLatin1String("reference column")), qPrintable(s.run.error));
        }
        // Its cladding variational: near nought at 1550 nm (some 0.01, under
        // 1 % of n_r²), refused - its plan domains, N² and wavelength said,
        // and what to take instead; forced, solved and said.
        {
            Model m = wire(2, 1.5, false, QStringLiteral("te"));
            physicsIn(m)->props.insert(QStringLiteral("cladding"), QStringLiteral("variational"));
            const Solved s = solve(m, {1.55e-6});
            QVERIFY(s.error.isEmpty());
            QVERIFY(!s.run.ok());
            qInfo("%s", qPrintable(s.run.error));
            QVERIFY2(s.run.error.startsWith(QStringLiteral("plan domains 1, 3: the plan's N² 0.0")) && s.run.error.contains(QStringLiteral(" at 1.55 µm, near nought (under 1 % of the reference's n_r² 8.1"))
                         && s.run.error.endsWith(QLatin1String("take its cladding bulk (they guide no slab mode of their own), or force it")),
                     qPrintable(s.run.error));
            // (Forced: solved, said.)
            const Solved forced = solve(variationalCladding(wire(2, 1.5, false, QStringLiteral("te"))), {1.55e-6});
            QVERIFY2(forced.run.ok(), qPrintable(forced.run.error));
            QVERIFY(forced.run.results.front().warnings.join(QLatin1Char('\n')).contains(QStringLiteral("the plan's permittivity N² near nought")));
        }
        {
            Model m = variationalCladding(wire(2, 1.5, false, QStringLiteral("te")));
            // (Its slab's elements fixed: N² smooth in λ.)
            physicsIn(m)->props.insert(QStringLiteral("zmesh"), QStringLiteral("0.005"));
            auto ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            Wave25Settings st;
            QString why;
            QVERIFY2(readWave25Settings(m, *physicsOf(m), *g.topology, *ps, &st, &why), qPrintable(why));
            auto cladding = [&](double lambda, QString* error) -> cd {
                PlanReduction r;
                error->clear();
                if (!reducePlan(m, *ps, *g.topology, st, C0 / lambda, &r, error)) return NaN;
                return r.epsilon[std::size_t(r.columnClass[0] == r.referenceClass ? 1 : 0)];
            };
            double lo = 1.55e-6, hi = 1.6e-6;
            QString error;
            QVERIFY(cladding(lo, &error).real() > 0 && cladding(hi, &error).real() < 0);
            double at = 0;
            for (int i = 0; i < 200 && at == 0; ++i) {
                const double mid = 0.5 * (lo + hi);
                const cd n2 = cladding(mid, &error);
                if (!error.isEmpty()) at = mid;
                else (n2.real() > 0 ? lo : hi) = mid;
            }
            qInfo("the cladding's N² nought at %.9f nm: %s", at * 1e9, qPrintable(error));
            QVERIFY(at > 0);
            QVERIFY2(error.contains(QLatin1String("is nought")), qPrintable(error));
            for (double side : {1 - 1e-7, 1 + 1e-7}) {
                const cd n2 = cladding(at * side, &error);
                QVERIFY2(error.isEmpty(), qPrintable(error));
                QVERIFY(std::abs(n2) > 1e-9 && std::abs(n2) < 1e-4);
            }
        }
    }

    // The wire's cladding's N² variational, forced, near nought over
    // 1500-1600 nm (0.035 down to -0.013, crossing it near 1567 nm): said
    // once, its band and its crossing; a band short of it, the band near it
    // alone. A port column carrying out more than is fed said, its
    // wavelengths, its worst and each.
    void aPlanNearEpsilonZeroIsSaid()
    {
        auto said = [](const Solved& s) {
            QStringList near;
            for (const EmeResult& e : s.run.results)
                for (const QString& w : e.warnings)
                    if (w.contains(QStringLiteral("the plan's permittivity N² "))) near << w;
            return near;
        };
        auto at = [&](const std::vector<double>& lambdas) {
            const Solved s = solve(variationalCladding(wire(2, 1.5, false, QStringLiteral("te"))), lambdas);
            [&] { QVERIFY2(s.run.ok(), qPrintable(s.run.error)); }();
            const QStringList near = said(s);
            [&] { QCOMPARE(near.size(), 1); }();
            qInfo("%s", near.isEmpty() ? "-" : qPrintable(near.front()));
            [&] { QVERIFY(near.isEmpty() || s.run.results.front().warnings.contains(near.front())); }();
            return near.isEmpty() ? QString() : near.front();
        };
        {
            // Over the band, 50 nm apart: its N² range, its crossing said
            // between the two wavelengths either side (a line through them
            // 50 nm apart no estimate of it); its plan domains, counted from
            // one (the wire's cladding 1 and 3).
            const QString w = at({1.5e-6, 1.55e-6, 1.6e-6});
            QVERIFY2(w.startsWith(QStringLiteral("plan domains 1, 3: the plan's permittivity N² near nought (-0.0")), qPrintable(w));
            QVERIFY2(w.contains(QStringLiteral(" to 0.0")) && w.contains(QStringLiteral(" over 1.5 µm to 1.6 µm), crossing it between 1.55 µm and 1.6 µm - ")),
                     qPrintable(w));
        }
        {
            // The same wavelengths given out of order: said as in order.
            const QString w = at({1.6e-6, 1.5e-6, 1.55e-6});
            QVERIFY2(w.contains(QStringLiteral(" over 1.5 µm to 1.6 µm), crossing it between 1.55 µm and 1.6 µm - ")), qPrintable(w));
        }
        {
            // 5 nm apart about it: its crossing near the line's (the
            // bisection's 1.567 µm).
            const QString w = at({1.56e-6, 1.565e-6, 1.57e-6, 1.575e-6});
            const int i = w.indexOf(QLatin1String("crossing it near "));
            QVERIFY2(i > 0, qPrintable(w));
            const double crossing = w.mid(i + 17).section(QLatin1Char(' '), 0, 0).toDouble();
            QVERIFY2(crossing > 1.565 && crossing < 1.57, qPrintable(w));
        }
        {
            // Short of the crossing: near it, no crossing said.
            const QString w = at({1.5e-6, 1.52e-6});
            QVERIFY2(!w.contains(QLatin1String("crossing")) && w.contains(QStringLiteral(" over 1.5 µm to 1.52 µm)")), qPrintable(w));
        }
        {
            // One wavelength near: its N² at it, no band of one.
            const QString w = at({1.3e-6, 1.4e-6, 1.45e-6});
            QVERIFY2(w.contains(QStringLiteral("near nought (0.0")) && w.contains(QStringLiteral(" at 1.45 µm)")) && !w.contains(QLatin1String(" over ")),
                     qPrintable(w));
        }
        {
            // Crossing it with neither wavelength near (N² 0.19 and -0.087,
            // past 1 % of n_r² either way): the crossing alone, between them -
            // no empty band.
            const QString w = at({1.3e-6, 1.8e-6});
            QVERIFY2(w.contains(QStringLiteral("the plan's permittivity N² crossing nought between 1.3 µm and 1.8 µm - ")), qPrintable(w));
            QVERIFY2(!w.contains(QLatin1String("near nought")) && !w.contains(QLatin1String("(-")), qPrintable(w));
        }
        // Power: some fed column past one, at two of three wavelengths.
        std::vector<EmeResult> results(3);
        for (int w = 0; w < 3; ++w) {
            results[std::size_t(w)].frequency = C0 / (1.5e-6 + 0.05e-6 * w);
            results[std::size_t(w)].S = Eigen::MatrixXcd::Zero(2, 2);
            results[std::size_t(w)].S(1, 0) = 1;
            results[std::size_t(w)].S(0, 1) = 1;
        }
        QVERIFY(powerGained(results).isEmpty());
        results[0].S(0, 1) = 1.002;
        results[2].S(1, 1) = 0.5;
        results[2].S(0, 0) = 0.5;  // (two columns over: one wavelength)
        const QString gained = powerGained(results);
        qInfo("%s", qPrintable(gained));
        QVERIFY2(gained.startsWith(QLatin1String("at 2 of the 3 wavelengths")), qPrintable(gained));
        QVERIFY2(gained.contains(QStringLiteral("(most: 1.250 times, at 1.6 µm; each: 1.5 µm 1.004, 1.6 µm 1.250) - ")), qPrintable(gained));
        {
            const std::vector<std::pair<int, double>> at = powerGainedAt(results);
            QCOMPARE(int(at.size()), 2);
            QVERIFY(at[0].first == 0 && std::abs(at[0].second - 1.002 * 1.002) < 1e-12);
            QVERIFY(at[1].first == 2 && std::abs(at[1].second - 1.25) < 1e-12);
        }
        QVERIFY(powerGained(results, 0.3).isEmpty());
        results[1].S(0, 0) = std::numeric_limits<double>::quiet_NaN();
        QVERIFY(powerGained(results, 0.3).isEmpty());
        // A wavelength's columns unequal, the smaller first: its most the
        // larger, still one wavelength.
        results[1].S(0, 0) = 0;
        results[1].S(1, 0) = 1.005;
        results[1].S(1, 1) = std::sqrt(0.5);
        const QString unequal = powerGained(results);
        qInfo("%s", qPrintable(unequal));
        QVERIFY2(unequal.startsWith(QLatin1String("at 3 of the 3 wavelengths")), qPrintable(unequal));
        QVERIFY2(unequal.contains(QStringLiteral("most: 1.500 times, at 1.55 µm; each: 1.5 µm 1.004, 1.55 µm 1.500, 1.6 µm 1.250)")), qPrintable(unequal));
        // (The larger first.)
        results[1].S(1, 0) = std::sqrt(1.5);
        results[1].S(0, 1) = 1.005;
        results[1].S(1, 1) = 0;
        QVERIFY2(powerGained(results).contains(QStringLiteral("most: 1.500 times, at 1.55 µm")), qPrintable(powerGained(results)));
    }

    // A silicon wire in oxide over 1500-1600 nm, its cladding bulk: every
    // column's N² the oxide's at least (variational, near nought - the
    // plan's cladding nearly ε = 0, resonating, its PMLs giving out power
    // past what is fed), every wavelength's ports carrying out no more than
    // is fed, S21 smooth, S11 small, nothing said. A width step - its plan
    // radiating into the cladding, a PML beside it -: none carrying out more
    // than is fed either.
    void aSiliconDeviceInOxideKeepsItsPower()
    {
        auto passive = [](const Solved& s) {
            for (const EmeResult& e : s.run.results)
                for (int j = 0; j < int(e.S.cols()); ++j)
                    if (!(e.S.col(j).squaredNorm() <= 1 + 1e-3)) return false;
            return powerGained(s.run.results).isEmpty();
        };
        auto said = [](const Solved& s) {
            QStringList all;
            for (const EmeResult& e : s.run.results) all << e.warnings;
            return all.join(QLatin1Char('\n'));
        };
        {
            std::vector<double> lambdas;
            for (int k = 0; k <= 10; ++k) lambdas.push_back(1.5e-6 + 10e-9 * k);
            const Solved s = solve(wire(2, 1.5, false, QStringLiteral("te")), lambdas);
            QVERIFY2(s.run.ok(), qPrintable(s.run.error));
            double previous = NaN, step = 0, back = -std::numeric_limits<double>::infinity();
            for (std::size_t w = 0; w < lambdas.size(); ++w) {
                const PlanReduction& r = s.run.reductions[w];
                for (const cd& n2 : r.epsilon) QVERIFY(n2.real() >= nOx * nOx - 1e-9);
                const EmeResult& e = s.run.results[w];
                const double s21 = 20 * std::log10(std::abs(e.S(1, 0)));
                if (std::isfinite(previous)) step = std::max(step, std::abs(s21 - previous));
                previous = s21;
                back = std::max(back, 20 * std::log10(std::abs(e.S(0, 0))));
            }
            qInfo("wire, 1500-1600 nm: S21 steps at most %.2e dB, S11 at most %.1f dB", step, back);
            QVERIFY(passive(s));
            QVERIFY(step < 0.05);
            QVERIFY(back < -30);
            QVERIFY2(!said(s).contains(QLatin1String("near nought")), qPrintable(said(s)));
        }
        auto device = [] {
            Model m = model3d(0.6);
            addBox(m, QStringLiteral("ox"), 0, 6, 0, 2.5, -1.2, 1.42);
            addBox(m, QStringLiteral("pml"), 0, 6, 2.5, 3.5, -1.2, 1.42);
            addBox(m, QStringLiteral("in"), 0, 2, 0, 0.25, 0, 0.22);
            addBox(m, QStringLiteral("wide"), 2, 4, 0, 1.0, 0, 0.22);
            addBox(m, QStringLiteral("out"), 4, 6, 0, 0.25, 0, 0.22);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox"), QStringLiteral("pml")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("in"), QStringLiteral("wide"), QStringLiteral("out")});
            Node ewv = m.make(QStringLiteral("waves25"));
            const QString tag = ewv.tag;
            m.add(m.component().tag, ewv);
            for (int k = 0; k < 2; ++k) {
                Node port = m.make(QStringLiteral("waves25/port"));
                port.props.insert(QStringLiteral("name"), QString::number(k + 1));
                port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 6.0));
                m.add(tag, port);
            }
            Node wall = m.make(QStringLiteral("waves25/pec"));
            wall.props.insert(QStringLiteral("selection"), plane("y", 0));
            m.add(tag, wall);
            Node pml = m.make(QStringLiteral("waves25/pml"));
            pml.props.insert(QStringLiteral("selection"), objects({QStringLiteral("pml")}));
            m.add(tag, pml);
            return m;
        };
        std::vector<double> lambdas;
        for (int k = 0; k <= 20; ++k) lambdas.push_back(1.5e-6 + 5e-9 * k);
        const Solved s = solve(device(), lambdas);
        QVERIFY2(s.run.ok(), qPrintable(s.run.error));
        double least = 1;
        for (const EmeResult& e : s.run.results) least = std::min(least, e.S.col(0).squaredNorm());
        qInfo("a width step, 1500-1600 nm: its ports carry out %.3f of what is fed at least", least);
        QVERIFY(passive(s));
        QVERIFY2(!said(s).contains(QLatin1String("near nought")), qPrintable(said(s)));
        // (Variational, refused; forced, said near nought.)
        const Solved refused = solve(variationalCladding(device()), {1.55e-6}, [](Wave25Settings& st) { st.force = false; });
        QVERIFY2(!refused.run.ok() && refused.run.error.contains(QLatin1String("take its cladding bulk")), qPrintable(refused.run.error));
        const Solved forced = solve(variationalCladding(device()), {1.55e-6});
        QVERIFY2(forced.run.ok(), qPrintable(forced.run.error));
        QVERIFY2(said(forced).contains(QStringLiteral("the plan's permittivity N² near nought")), qPrintable(said(forced)));
    }

    // Slab-TM's plan of a uniform stack: ε2 µ2 = n_r², its µ2 below one - its
    // TEM between magnetic walls e^-j k0 n_r L, between electric ones (Ez
    // nought there) the plan's first mode, β² = k0² ε2 µ2 - (π/W)² - each
    // only where the plan has its µ2.
    void slabTmPlanIsItsSlab()
    {
        const double L = 3, W = 2e-6, lambda = 1.55e-6, k0 = 2 * M_PI / lambda;
        const double nr = slabIndex(nOx, nSi, 0.22e-6, lambda, true);
        for (const QString& walls : {QStringLiteral("pmc"), QString()}) {
            const Solved s = solve(uniformStack(L, QStringLiteral("tm"), walls), {lambda});
            QVERIFY2(s.error.isEmpty(), qPrintable(s.error));
            QVERIFY2(s.run.ok(), qPrintable(s.run.error));
            const PlanReduction& r = s.run.reductions.front();
            const EmeResult& e = s.run.results.front();
            const double want = walls.isEmpty() ? std::sqrt(nr * nr - std::pow(M_PI / (W * k0), 2)) : nr;
            const cd s21 = e.S(1, 0), wantS = std::exp(cd(0, -k0 * L * 1e-6 * want));
            qInfo("slab-TM between %s walls: port beta/k0 %.7f, want %.7f (eps2 %.6f, mu2 %.6f); |S21| %.6f, phase error %.1e rad",
                  walls.isEmpty() ? "electric" : "magnetic", e.portModes[0].neff.real(), want, r.epsilon[0].real(), r.mu[0].real(), std::abs(s21),
                  std::abs(std::arg(s21 / wantS)));
            QVERIFY(r.mu[0].real() < 0.99);
            QVERIFY(std::abs(e.portModes[0].neff.real() - want) < 1e-5);
            QVERIFY(std::abs(std::abs(s21) - 1) < 1e-3);
            QVERIFY(std::abs(std::arg(s21 / wantS)) < 1e-2);
        }
    }

    // A lossy core (κ 1e-3): each column's N² takes its own loss - the
    // reference's Im N² = Im ε ∫core X², the oxide's none (no gain) -; a
    // uniform stack's S21 e^-j k0 N L, its loss too (slab-TM's in ε2 and
    // µ2 both); a wire's power lost, not gained.
    void aLossyStackLosesItsColumnsLoss()
    {
        const double L = 3, lambda = 1.55e-6, k0 = 2 * M_PI / lambda, kappa = 1e-3;
        const cd epsSi = cd(nSi, -kappa) * cd(nSi, -kappa);
        for (const QString& pol : {QStringLiteral("te"), QStringLiteral("tm")}) {
            const Solved s = solve(uniformStack(L, pol, pol == QLatin1String("tm") ? QStringLiteral("pmc") : QString(), kappa), {lambda});
            QVERIFY2(s.run.ok(), qPrintable(s.run.error));
            const PlanReduction& r = s.run.reductions.front();
            const EmeResult& e = s.run.results.front();
            // (Its weights the lossless slab's.)
            QVERIFY(std::abs(r.nRef.real() - slabIndex(nOx, nSi, 0.22e-6, lambda, pol == QLatin1String("tm"))) < 1e-6);
            QVERIFY(std::abs(r.nRef.imag()) < 1e-12);
            QVERIFY(r.log.join(QLatin1Char('\n')).contains(QLatin1String("without its losses")));
            const cd N = r.classIndex[0];
            if (pol == QLatin1String("te")) QVERIFY(std::abs((r.epsilon[0] - r.nRef * r.nRef) - cd(0, epsSi.imag()) * r.reference.I0[1]) < 1e-12);
            else {
                QVERIFY(r.epsilon[0].imag() < 0);
                QVERIFY(r.mu[0].imag() < 0);
            }
            const double lossWanted = k0 * L * 1e-6 * N.imag(), loss = std::log(std::abs(e.S(1, 0)));
            qInfo("lossy slab-%s: N %.7f%+.3ej; ln|S21| %.6f, want %.6f; |S11| %.1e", qPrintable(pol), N.real(), N.imag(), loss, lossWanted, std::abs(e.S(0, 0)));
            QVERIFY(N.imag() < -1e-4);
            QVERIFY(std::abs(loss - lossWanted) < 0.03 * std::abs(lossWanted));
        }
        // The wire: its cladding lossless, its power lost.
        Model m = wire(2, 1.5, false, QStringLiteral("te"));
        for (Node& mat : m.materials().children)
            if (mat.label == QLatin1String("silicon")) mat.props.insert(QStringLiteral("kappa"), QString::number(kappa));
        const Solved s = solve(m, {lambda});
        QVERIFY2(s.run.ok(), qPrintable(s.run.error));
        const PlanReduction& r = s.run.reductions.front();
        const int clad = 1 - r.referenceClass;
        const EmeResult& e = s.run.results.front();
        const double balance = std::norm(e.S(0, 0)) + std::norm(e.S(1, 0));
        qInfo("lossy wire: cladding N² %.6f%+.1ej, core N² %.6f%+.3ej; |S21| %.6f, balance %.6f", r.epsilon[std::size_t(clad == r.columnClass[0] ? 0 : 1)].real(),
              r.classIndex[std::size_t(clad)].imag(), (r.classIndex[std::size_t(r.referenceClass)] * r.classIndex[std::size_t(r.referenceClass)]).real(),
              (r.classIndex[std::size_t(r.referenceClass)] * r.classIndex[std::size_t(r.referenceClass)]).imag(), std::abs(e.S(1, 0)), balance);
        QVERIFY(std::abs(r.classIndex[std::size_t(clad)].imag()) < 1e-12);
        QVERIFY((r.classIndex[std::size_t(r.referenceClass)] * r.classIndex[std::size_t(r.referenceClass)]).imag() < -1e-3);
        QVERIFY(balance < 0.999 && balance > 0.97);
        QVERIFY(std::abs(e.S(1, 0)) < 0.999);
        auto gainSaid = [](const EmeResult& r) {
            for (const QString& w : r.warnings)
                if (w.contains(QLatin1String("more power than is fed"))) return true;
            return false;
        };
        // (What it loses not said as power gained.)
        QVERIFY(!gainSaid(e));
    }

    // A column with no solid where the reference has one (the wire's top
    // oxide over its core alone): taken as the reference there, said - its
    // bulk N² the oxide's, its variational one the wire's, n_r² + (ε_ox -
    // ε_Si) ∫core X².
    void aVoidSlabIsTakenAsTheReference()
    {
        Model m = model3d(0.6);
        addBox(m, QStringLiteral("ox"), 0, 2, -1.5, 1.5, -1.2, 0.22);
        addBox(m, QStringLiteral("core"), 0, 2, -0.25, 0.25, 0, 0.22);
        addBox(m, QStringLiteral("top"), 0, 2, -0.25, 0.25, 0.22, 1.42);
        addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox"), QStringLiteral("top")});
        addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
        Node ewv = m.make(QStringLiteral("waves25"));
        const QString tag = ewv.tag;
        m.add(m.component().tag, ewv);
        for (int k = 0; k < 2; ++k) {
            Node port = m.make(QStringLiteral("waves25/port"));
            port.props.insert(QStringLiteral("name"), QString::number(k + 1));
            port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 2.0));
            m.add(tag, port);
        }
        auto ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        Wave25Settings st;
        QString why;
        QVERIFY2(readWave25Settings(m, *physicsOf(m), *g.topology, *ps, &st, &why), qPrintable(why));
        for (bool bulk : {true, false}) {
            st.bulkCladding = bulk;
            st.force = !bulk;
            PlanReduction r;
            QVERIFY2(reducePlan(m, *ps, *g.topology, st, C0 / 1.55e-6, &r, &why), qPrintable(why));
            QCOMPARE(r.classes, 2);
            QCOMPARE(int(r.reference.I0.size()), 3);
            const int clad = 1 - r.referenceClass;
            cd n2 = 0;
            for (int d = 0; d < int(r.columnClass.size()); ++d)
                if (r.columnClass[std::size_t(d)] == clad) n2 = r.epsilon[std::size_t(d)];
            const cd want = bulk ? cd(nOx * nOx) : r.nRef * r.nRef + (nOx * nOx - nSi * nSi) * r.reference.I0[1];
            qInfo("a void over the cladding, %s: N² %.9f, the reference's there %.9f (the top's share of X² %.4f)", bulk ? "bulk" : "variational",
                  n2.real(), want.real(), r.reference.I0[2].real());
            QVERIFY(r.reference.I0[2].real() > 0.01);
            QVERIFY(std::abs(n2 - want) < 1e-9);
            QVERIFY2(r.warnings.join(QLatin1Char('\n')).contains(QLatin1String("have no solid where")), qPrintable(r.warnings.join(QLatin1Char('\n'))));
        }
    }

    // Each column as the reduction weighs it. A core with nothing over it -
    // a top cover drawn over half the wire -: guiding no slab mode of its
    // own (no solid above its silicon), but as weighed (its void taken as
    // the reference's oxide) the reference itself - its N² n_r², the wire
    // running on unchanged: both ports alike, nothing back; the oxide
    // beside it, with nothing over it either, its bulk. A 20 nm core too,
    // below the cutoff of oxide, silicon and air - guided only with oxide
    // over it, as weighed: its void taken as air, its N² would be its bulk
    // and its port's mode another. Slab-TM's bulk of
    // a cladding of two solids: ε ∫ X² / ∫ X²/ε, µ 1 - not ∫ ε X² / ∫ X².
    void aColumnIsTakenAsItIsWeighed()
    {
        for (const double t : {0.22, 0.02}) {
            qInfo("a %.0f nm core, the top oxide over half of it:", t * 1e3);   // (each check's failure under its core)
            Model m = model3d(0.6);
            addBox(m, QStringLiteral("box"), 0, 4, -1.5, 1.5, -1.2, 0);
            addBox(m, QStringLiteral("top"), 0, 2, -1.5, 1.5, 0, 1.42);
            addBox(m, QStringLiteral("side"), 2, 4, -1.5, 1.5, 0, t);
            addBox(m, QStringLiteral("core"), 0, 4, -0.25, 0.25, 0, t);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("box"), QStringLiteral("top"), QStringLiteral("side")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
            Node ewv = m.make(QStringLiteral("waves25"));
            const QString tag = ewv.tag;
            m.add(m.component().tag, ewv);
            for (int k = 0; k < 2; ++k) {
                Node port = m.make(QStringLiteral("waves25/port"));
                port.props.insert(QStringLiteral("name"), QString::number(k + 1));
                port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 4.0));
                m.add(tag, port);
            }
            const Solved s = solve(m, {1.55e-6});
            QVERIFY2(s.error.isEmpty() && s.run.ok(), qPrintable(s.error + s.run.error));
            const PlanReduction& r = s.run.reductions.front();
            QCOMPARE(r.classes, 4);
            // (By its N²: the two cores at n_r², the two oxides at ε_ox.)
            int cores = 0, oxides = 0;
            for (int c = 0; c < r.classes; ++c) {
                cd n2 = NaN;
                for (int d = 0; d < int(r.columnClass.size()); ++d)
                    if (r.columnClass[std::size_t(d)] == c) n2 = r.epsilon[std::size_t(d)] * r.mu[std::size_t(d)];
                qInfo("class %d: N² %.9f, its own slab index %.5f", c + 1, n2.real(), r.classOwn[std::size_t(c)].real());
                if (std::abs(n2 - r.nRef * r.nRef) < 1e-9) ++cores;
                else if (std::abs(n2 - nOx * nOx) < 1e-9) ++oxides;
            }
            QCOMPARE(cores, 2);
            QCOMPARE(oxides, 2);
            QVERIFY2(r.warnings.join(QLatin1Char('\n')).contains(QLatin1String("taken as the reference column there")), qPrintable(r.warnings.join(QLatin1Char('\n'))));
            const EmeResult& e = s.run.results.front();
            const double n1 = e.portModes[0].neff.real(), n2 = e.portModes[1].neff.real();
            qInfo("a %.0f nm core with nothing over half of it: ports' beta/k0 %.6f, %.6f; S11 %.1f dB, |S21| %.6f", t * 1e3, n1, n2,
                  20 * std::log10(std::abs(e.S(0, 0))), std::abs(e.S(1, 0)));
            QVERIFY(std::abs(n1 - n2) < 1e-4);
            QVERIFY(std::abs(e.S(0, 0)) < 1e-2);
            QVERIFY(std::abs(std::abs(e.S(1, 0)) - 1) < 2e-3);
        }
        {
            // Slab-TM: oxide under z 0.11 µm, a polymer (n 1.3) over it, the
            // core through both.
            const double nP = 1.3;
            Model m = model3d(0.6);
            addBox(m, QStringLiteral("ox"), 0, 2, -1.5, 1.5, -1.2, 0.11);
            addBox(m, QStringLiteral("poly"), 0, 2, -1.5, 1.5, 0.11, 1.42);
            addBox(m, QStringLiteral("core"), 0, 2, -0.25, 0.25, 0, 0.22);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
            addMaterial(m, QStringLiteral("polymer"), nP, {QStringLiteral("poly")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
            Node ewv = m.make(QStringLiteral("waves25"));
            ewv.props.insert(QStringLiteral("polarization"), QStringLiteral("tm"));
            const QString tag = ewv.tag;
            m.add(m.component().tag, ewv);
            Node port = m.make(QStringLiteral("waves25/port"));
            port.props.insert(QStringLiteral("selection"), plane("x", 0.0));
            m.add(tag, port);
            auto ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            Wave25Settings st;
            QString why;
            QVERIFY2(readWave25Settings(m, *physicsOf(m), *g.topology, *ps, &st, &why), qPrintable(why));
            PlanReduction r;
            QVERIFY2(reducePlan(m, *ps, *g.topology, st, C0 / 1.55e-6, &r, &why), qPrintable(why));
            QCOMPARE(r.classes, 2);
            const std::vector<cd>& I0 = r.reference.I0;
            QCOMPARE(int(I0.size()), 4);   // (z -1.2, 0, 0.11, 0.22, 1.42)
            const double eo = nOx * nOx, ep = nP * nP;
            const cd C = I0[0] + I0[1] + I0[2] + I0[3];
            const cd harmonic = C / (I0[0] / eo + I0[1] / eo + I0[2] / ep + I0[3] / ep);
            const cd mean = (eo * (I0[0] + I0[1]) + ep * (I0[2] + I0[3])) / C;
            int d = 0;
            while (r.columnClass[std::size_t(d)] == r.referenceClass) ++d;
            qInfo("slab-TM, a cladding of two solids: ε %.9f (harmonic %.9f, arithmetic %.9f), µ %.6f", r.epsilon[std::size_t(d)].real(), harmonic.real(),
                  mean.real(), r.mu[std::size_t(d)].real());
            QVERIFY(std::abs(harmonic - mean) > 1e-3);
            QVERIFY(std::abs(r.epsilon[std::size_t(d)] - harmonic) < 1e-9);
            QCOMPARE(r.mu[std::size_t(d)], cd(1.0));
        }
    }

    // A rib ending in its slab, one port: a PML through the far columns' whole
    // height takes what leaves - |S11| well below one -; one above the slab
    // alone is no region of the plan (said), the plan closed and lossless,
    // |S11| one.
    void aPmlTakesWhatLeaves()
    {
        std::vector<double> back;
        for (bool whole : {true, false}) {
            Model m = model3d(0.8);
            addBox(m, QStringLiteral("ox"), 0, 5, -2, 2, -1.2, 1.42);
            addBox(m, QStringLiteral("slab"), 0, 5, -2, 2, 0, 0.09);
            addBox(m, QStringLiteral("core"), 0, 2, -0.25, 0.25, 0, 0.22);
            addBox(m, QStringLiteral("pml"), 4, 5, -2, 2, whole ? -1.2 : 0.5, 1.42);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox"), QStringLiteral("pml")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("slab"), QStringLiteral("core")});
            Node ewv = m.make(QStringLiteral("waves25"));
            const QString tag = ewv.tag;
            m.add(m.component().tag, ewv);
            Node port = m.make(QStringLiteral("waves25/port"));
            port.props.insert(QStringLiteral("name"), QStringLiteral("1"));
            port.props.insert(QStringLiteral("selection"), plane("x", 0.0));
            m.add(tag, port);
            Node pml = m.make(QStringLiteral("waves25/pml"));
            pml.props.insert(QStringLiteral("selection"), objects({QStringLiteral("pml")}));
            m.add(tag, pml);
            const Solved s = solve(m, {1.55e-6});
            QVERIFY2(s.error.isEmpty(), qPrintable(s.error));
            QVERIFY2(s.run.ok(), qPrintable(s.run.error));
            const EmeResult& e = s.run.results.front();
            const QString log = s.run.log.join(QLatin1Char('\n'));
            qInfo("a rib's end, its PML %s: |S11| %.6f", whole ? "through the whole height" : "above the slab alone", std::abs(e.S(0, 0)));
            QCOMPARE(log.contains(QLatin1String("no region of the plan")), !whole);
            back.push_back(std::abs(e.S(0, 0)));
        }
        QVERIFY(back[0] < 0.8);
        QVERIFY(std::abs(back[1] - 1) < 2e-3);
    }

    /// Ports before PMLs, as a crossing's: fed on their planes, the PMLs
    /// behind taking what passes (|S21| 1, |S11| nought). One whose plane
    /// also crosses a face between two PMLs - a side PML meeting the corner
    /// one -: that face left out, as a full wave leaves it, its mode the
    /// waveguide's (β/k0 port 1's), not one of the PMLs'.
    void aPortLeavesOutFacesBetweenPmls()
    {
        auto build = [&](bool coreRunsOn) {
        Model m = model3d(0.6);
        addBox(m, QStringLiteral("ox"), 0, 3, -1.5, 1.5, -1.2, 1.42);
        addBox(m, QStringLiteral("core"), coreRunsOn ? -1 : 0, coreRunsOn ? 4 : 3, -0.25, 0.25, 0, 0.22);
        addBox(m, QStringLiteral("pmlW"), -1, 0, -1.5, 1.5, -1.2, 1.42);
        addBox(m, QStringLiteral("pmlE"), 3, 4, -1.5, 1.5, -1.2, 1.42);
        addBox(m, QStringLiteral("pmlN"), -1, 3, 1.5, 2, -1.2, 1.42);
        addBox(m, QStringLiteral("pmlNE"), 3, 4, 1.5, 2, -1.2, 1.42);
        const QStringList pmls{QStringLiteral("pmlW"), QStringLiteral("pmlE"), QStringLiteral("pmlN"), QStringLiteral("pmlNE")};
        addMaterial(m, QStringLiteral("oxide"), nOx, QStringList{QStringLiteral("ox")} + pmls);
        addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
        Node ewv = m.make(QStringLiteral("waves25"));
        const QString tag = ewv.tag;
        m.add(m.component().tag, ewv);
        for (int k = 0; k < 2; ++k) {
            Node port = m.make(QStringLiteral("waves25/port"));
            port.props.insert(QStringLiteral("name"), QString::number(k + 1));
            port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 3.0));
            m.add(tag, port);
        }
        Node pml = m.make(QStringLiteral("waves25/pml"));
        pml.props.insert(QStringLiteral("selection"), objects(pmls));
        m.add(tag, pml);
        return m;
        };
        // (Its cladding variational, forced: near nought, said.)
        Model m = variationalCladding(build(true));
        const Solved s = solve(m, {1.55e-6});
        QVERIFY2(s.error.isEmpty() && s.run.ok(), qPrintable(s.error + s.run.error));
        QCOMPARE(s.settings.ports[0].betweenPmls, 0);
        QCOMPARE(s.settings.ports[1].betweenPmls, 1);
        const EmeResult& e = s.run.results.front();
        const QString log = e.log.join(QLatin1Char('\n'));
        QVERIFY2(log.contains(QLatin1String("Port 2: 1 of its faces between PMLs left out")), qPrintable(log));
        const double n1 = e.portModes[0].neff.real(), n2 = e.portModes[1].neff.real();
        qInfo("ports' β/k0 %.6f, %.6f; |S21| %.6f", n1, n2, std::abs(e.S(1, 0)));
        QVERIFY(std::abs(n1 - n2) < 1e-3);
        // (Both ports before PMLs - fed there, the PML behind taking what
        // passes -: all through, nothing back.)
        qInfo("|S11| %.3g", std::abs(e.S(0, 0)));
        QVERIFY(std::abs(e.S(1, 0)) > 0.999);
        QVERIFY(std::abs(e.S(0, 0)) < 1e-2);
        // Its cladding's N² near nought: said of its plan domains outside
        // the PMLs alone - fewer than its class's.
        QString near;
        for (const QString& w : e.warnings)
            if (w.contains(QStringLiteral("the plan's permittivity N² near nought"))) near = w;
        QVERIFY2(!near.isEmpty(), qPrintable(e.warnings.join(QLatin1Char('\n'))));
        const QStringList saidOf = near.section(QLatin1Char(':'), 0, 0).mid(QStringLiteral("plan domains ").size()).split(QStringLiteral(", "));
        QStringList ofClass;
        const QRegularExpression column(QStringLiteral("^Column class \\d+ \\(plan domains ([0-9, ]+), [0-9.]+ % of the plan\\)"));
        for (const QString& l : e.log)
            if (const QRegularExpressionMatch mm = column.match(l); mm.hasMatch()) {
                const QStringList ds = mm.captured(1).split(QStringLiteral(", "));
                if (ds.contains(saidOf.front())) ofClass = ds;
            }
        qInfo("near nought said of plan domains %s, its class's %s", qPrintable(saidOf.join(QLatin1Char(' '))), qPrintable(ofClass.join(QLatin1Char(' '))));
        QVERIFY(!ofClass.isEmpty());
        for (const QString& d : saidOf) QVERIFY(ofClass.contains(d));
        QVERIFY(saidOf.size() < ofClass.size());
        // Its PMLs 1 µm deep behind the ports, under a wavelength: the plan's
        // solve says so, passed on as the plan's.
        int shallow = 0;
        for (const QString& w : e.warnings)
            if (w.startsWith(QStringLiteral("the plan's solve: the PML behind port ")) && w.contains(QStringLiteral(" is 1 µm deep, under a wavelength (1.55 µm)")))
                ++shallow;
        QVERIFY2(shallow == 2, qPrintable(e.warnings.join(QLatin1Char('\n'))));
        // Over three wavelengths, given out of order, the PMLs under each:
        // said once a port, as at the longest - the plan's warnings from its
        // longest wavelength's solve alone.
        {
            const Solved s3 = solve(m, {1.5e-6, 1.6e-6, 1.55e-6});
            QVERIFY2(s3.error.isEmpty() && s3.run.ok(), qPrintable(s3.error + s3.run.error));
            QStringList said3;
            for (const QString& w : s3.run.results.front().warnings)
                if (w.startsWith(QStringLiteral("the plan's solve: the PML behind port "))) said3 << w;
            QVERIFY2(said3.size() == 2, qPrintable(said3.join(QLatin1Char('\n'))));
            for (const QString& w : said3) QVERIFY2(w.contains(QStringLiteral(" is 1 µm deep, under a wavelength (1.6 µm)")), qPrintable(w));
        }
        // The core stopping at the ports, the PMLs behind plain oxide:
        // refused at the plan's solve, its wavelength said once.
        {
            const Solved facet = solve(build(false), {1.55e-6});
            const QString err = facet.error + facet.run.error;
            QVERIFY2(err.contains(QStringLiteral("is before a PML of another medium on ")) && err.count(QStringLiteral("1.55 µm")) == 1, qPrintable(err));
        }
    }

    /// A port half on the model's edge and half before a PML - a PML ending
    /// short of the port's far end -: refused, as neither.
    void aPortHalfBeforeAPmlIsRefused()
    {
        Model m = model3d(0.6);
        addBox(m, QStringLiteral("ox"), 0, 3, -1.5, 1.5, -1.2, 1.42);
        addBox(m, QStringLiteral("core"), 0, 4, -0.25, 0.25, 0, 0.22);
        addBox(m, QStringLiteral("pmlE"), 3, 4, -1.5, 0.5, -1.2, 1.42);
        addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox"), QStringLiteral("pmlE")});
        addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
        Node ewv = m.make(QStringLiteral("waves25"));
        const QString tag = ewv.tag;
        m.add(m.component().tag, ewv);
        for (int k = 0; k < 2; ++k) {
            Node port = m.make(QStringLiteral("waves25/port"));
            port.props.insert(QStringLiteral("name"), QString::number(k + 1));
            port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 3.0));
            m.add(tag, port);
        }
        Node pml = m.make(QStringLiteral("waves25/pml"));
        pml.props.insert(QStringLiteral("selection"), objects({QStringLiteral("pmlE")}));
        m.add(tag, pml);
        const Solved s = solve(m, {1.55e-6});
        QVERIFY2(s.error.isEmpty(), qPrintable(s.error));
        QVERIFY2(!s.run.ok() && s.run.error.contains(QLatin1String("port 2 is partly on the model's edge and partly before a PML")),
                 qPrintable(s.run.error));
    }

    // Cancel: asked after the first wavelength, the rest not solved - said
    // "cancelled".
    void cancelStopsIt()
    {
        bool asked = false;
        int told = 0;
        const Solved s = solve(wire(2, 1.5, false, QStringLiteral("te")), {1.5e-6, 1.55e-6, 1.6e-6}, [&](Wave25Settings& st) {
            st.threads = 1;
            st.cancelled = [&] { return asked; };
            st.progress = [&](double, const QString&) {
                ++told;
                asked = true;
            };
        });
        QVERIFY(s.error.isEmpty());
        QCOMPARE(s.run.error, QStringLiteral("cancelled"));
        QCOMPARE(told, 1);
        QVERIFY(s.run.results.empty() || s.run.fields.empty());
    }

    // The estimate the study's: its shortest wavelength - a length as one, a
    // plain number or a frequency as one in Hz, as the step reads them -,
    // the study found by its tag in a copy of the model; its memory that of
    // its wavelengths at once; past the limit, the plan's advice.
    void theEstimateIsTheStudys()
    {
        Model m = wire(2, 1.5, false, QStringLiteral("te"));
        Node* study = nullptr;
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) study = &c;
        QVERIFY(study);
        auto ps = evaluateParameters(m);
        auto shortest = [&](const QString& list, int parallel, int* atOnce = nullptr) {
            study->children.clear();
            Node step = m.make(QStringLiteral("wavelength"));
            step.props.insert(QStringLiteral("wavelengths"), list);
            step.props.insert(QStringLiteral("parallel"), parallel);
            study->children.push_back(step);
            return shortestWavelength(m, ps->scope, study, atOnce);
        };
        QVERIFY(std::abs(shortest(QStringLiteral("1500[nm], 1600[nm]"), 0) - 1.5e-6) < 1e-15);
        QVERIFY(std::abs(shortest(QStringLiteral("193.41449e12"), 0) - C0 / 193.41449e12) < 1e-15);
        QVERIFY(std::abs(shortest(QStringLiteral("193.41449[THz]"), 0) - C0 / 193.41449e12) < 1e-15);
        int atOnce = 0;
        shortest(QStringLiteral("1500[nm], 1520[nm], 1540[nm], 1560[nm], 1580[nm], 1600[nm]"), 3, &atOnce);
        QCOMPARE(atOnce, 3);
        shortest(QStringLiteral("1500[nm], 1600[nm]"), 5, &atOnce);
        QCOMPARE(atOnce, 2);
        // (The study of a copy of the model: found by its tag.)
        const Model copy = m;
        QVERIFY(std::abs(shortestWavelength(copy, ps->scope, study) - 1.5e-6) < 1e-15);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Estimate3 one = estimateWave25(m, *ps, *g.topology, *physicsOf(m), 1.5e-6, 1);
        const Estimate3 three = estimateWave25(m, *ps, *g.topology, *physicsOf(m), 1.5e-6, 3);
        QVERIFY(one.unknowns > 1000);
        QCOMPARE(three.unknowns, one.unknowns);
        QVERIFY(std::abs(three.directBytes - 3 * one.directBytes) < 1e-6 * three.directBytes);
        QVERIFY(estimateText(three).contains(QLatin1String("3 wavelengths at once")));
        const QString past = pastTheLimit({three}, three.bytes() / 4);
        qInfo("past the limit: %s", qPrintable(past));
        QVERIFY(past.contains(QLatin1String("Elements per wavelength")));
        QVERIFY(past.contains(QLatin1String("Wavelengths at once: 3")));
        QVERIFY(!past.contains(QLatin1String("Distribution in z")));
    }

    // The 3D field of slab-TM, H = X(z) H(x, y): its E across the layers X
    // ε2 Ez/ε - ε Ez / X alike up a column, inside the core and in the oxide
    // over it, its jump at the core's top ε_Si/ε_ox -; slab-TE's E = X E(x,
    // y) - E / X alike up a column, through the levels -, nought across the
    // layers.
    void theFieldIsTheMethods()
    {
        for (const QString& pol : {QStringLiteral("tm"), QStringLiteral("te")}) {
            const bool tm = pol == QLatin1String("tm");
            Model m = wire(2, 1.5, false, pol);
            // (The 3D mesh fine enough for nodes inside the core: 0.1 µm.)
            m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("0.1"));
            auto ps = evaluateParameters(m);
            const GeometryBuild3 g = buildGeometry3(m, *ps);
            QVERIFY(g.ok());
            const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
            QVERIFY2(mb.mesh, qPrintable(mb.error));
            const Space3 nodes(mb.mesh, 1);
            Wave25Settings st;
            QString why;
            QVERIFY2(readWave25Settings(m, *physicsOf(m), *g.topology, *ps, &st, &why), qPrintable(why));
            const Wave25Run run = solveWave25(m, ps, *g.topology, st, {C0 / 1.55e-6}, &nodes);
            QVERIFY2(run.ok(), qPrintable(run.error));
            QCOMPARE(int(run.fields.size()), 1);
            const auto& E = run.fields.front();
            const PlanReduction& r = run.reductions.front();
            const SlabMode& X = r.reference;
            const Mesh& plan = *mb.mesh->plan;
            const double scale = mb.mesh->unitScale;
            // The plan node nearest a point (of those \a allowed), its nodes up
            // the column.
            auto column = [&](double x, double y, const std::function<bool(QPointF)>& allowed = {}) {
                int best = -1;
                for (int i = 0; i < int(plan.nodes.size()); ++i)
                    if ((!allowed || allowed(plan.nodes[std::size_t(i)]))
                        && (best < 0 || std::hypot(plan.nodes[std::size_t(i)].x() - x, plan.nodes[std::size_t(i)].y() - y)
                                            < std::hypot(plan.nodes[std::size_t(best)].x() - x, plan.nodes[std::size_t(best)].y() - y)))
                        best = i;
                std::map<double, int> up;
                for (int i = 0; i < nodes.size(); ++i)
                    if (mb.mesh->nodeOrigin[std::size_t(i)].first == best) up[nodes.point(i).z] = i;
                return std::make_pair(plan.nodes[std::size_t(best)], up);
            };
            auto onLevel = [&](double z) {
                for (double l : g.topology->levels)
                    if (std::abs(z - l * scale) < 1e-12) return true;
                return false;
            };
            if (tm) {
                // ε Ez / X up the core's middle column, off the levels.
                const auto [at, up] = column(1.0, 0.0);
                QVERIFY(std::abs(at.y()) < 0.2);
                std::vector<cd> d;
                cd below = 0, above = 0;
                for (const auto& [z, i] : up) {
                    if (onLevel(z) || std::abs(X.at(z)) < 1e-2 * std::abs(X.at(0.11e-6))) continue;
                    const bool core = z > 0 && z < 0.22e-6;
                    const double eps = core ? nSi * nSi : nOx * nOx;
                    d.push_back(eps * E[std::size_t(i)][2] / X.at(z));
                    QVERIFY(std::abs(E[std::size_t(i)][0]) < std::abs(E[std::size_t(i)][2]));
                    if (core) below = E[std::size_t(i)][2] / X.at(z);
                    else if (z > 0.22e-6 && above == cd(0)) above = E[std::size_t(i)][2] / X.at(z);
                }
                QVERIFY(d.size() >= 4);
                double spread = 0;
                for (const cd& v : d) spread = std::max(spread, std::abs(v / d.front() - 1.0));
                qInfo("slab-TM: eps Ez / X alike up the column to %.1e (%d nodes); Ez/X over the core's top over under it %.4f (eps ratio %.4f)",
                      spread, int(d.size()), std::abs(above / below), nSi * nSi / (nOx * nOx));
                QVERIFY(spread < 1e-3);
                QVERIFY(std::abs(std::abs(above / below) / (nSi * nSi / (nOx * nOx)) - 1) < 1e-6);
                // Its E along the layers X' ∂x Ez/(k0² µ2 ε): ε Ex / X' alike
                // up the column (X' each side's mean, as the prisms').
                std::vector<cd> a;
                double steepest = 0;
                for (const auto& [z, i] : up) steepest = std::max(steepest, std::abs(X.derivative(z)));
                for (const auto& [z, i] : up) {
                    const cd dx = 0.5 * (X.derivative(z - 1e-12) + X.derivative(z + 1e-12));
                    if (onLevel(z) || std::abs(dx) < 1e-2 * steepest) continue;
                    const double eps = z > 0 && z < 0.22e-6 ? nSi * nSi : nOx * nOx;
                    a.push_back(eps * E[std::size_t(i)][0] / dx);
                }
                QVERIFY(a.size() >= 4);
                QVERIFY(std::abs(a.front()) > 0);
                double alongSpread = 0;
                for (const cd& v : a) alongSpread = std::max(alongSpread, std::abs(v / a.front() - 1.0));
                // At the core's top - a level, X' jumping there (X'/ε whole) -
                // the mean of each side's prisms, each its own X' and ε.
                int topNode = -1;
                for (const auto& [z, i] : up)
                    if (std::abs(z - 0.22e-6) < 1e-12) topNode = i;
                QVERIFY(topNode >= 0);
                const cd top = E[std::size_t(topNode)][0];
                const cd want = a.front() * 0.5 * (X.derivative(0.22e-6 - 1e-12) / (nSi * nSi) + X.derivative(0.22e-6 + 1e-12) / (nOx * nOx));
                qInfo("slab-TM: eps Ex / X' alike up the column to %.1e (%d nodes); Ex at the core's top %.6g, its sides' mean %.6g", alongSpread,
                      int(a.size()), std::abs(top), std::abs(want));
                QVERIFY(alongSpread < 1e-3);
                QVERIFY(std::abs(top / want - 1.0) < 1e-3);
            } else {
                // E / X alike up the core's middle column, through the
                // levels too (no ε in it); its E across the layers nought.
                const auto [at, up] = column(1.0, 0.0);
                std::vector<cd> d;
                for (const auto& [z, i] : up) {
                    if (std::abs(X.at(z)) < 1e-2 * std::abs(X.at(0.11e-6))) continue;
                    d.push_back(E[std::size_t(i)][1] / X.at(z));
                }
                QVERIFY(d.size() >= 8);
                double spread = 0, across = 0;
                for (const cd& v : d) spread = std::max(spread, std::abs(v / d.front() - 1.0));
                for (const auto& e : E) across = std::max(across, std::abs(e[2]));
                // (Across the sidewall, at the nodes nearest it each side: the
                // plan's Ey jumps by its N² ratio at the wall itself, but its
                // cladding's N² near nought - Hz nearly nought there - leaves
                // both sides' alike a few tens of nm off it.)
                const int clad = 1 - r.referenceClass;
                cd n2Core = 0, n2Clad = 0;
                for (int dd = 0; dd < int(r.columnClass.size()); ++dd)
                    (r.columnClass[std::size_t(dd)] == clad ? n2Clad : n2Core) = r.epsilon[std::size_t(dd)];
                const auto [inAt, inUp] = column(1.0, 0.25, [](QPointF p) { return p.y() < 0.25 - 1e-6; });
                const auto [outAt, outUp] = column(1.0, 0.25, [](QPointF p) { return p.y() > 0.25 + 1e-6; });
                double zMid = 0;
                for (const auto& [z, i] : inUp)
                    if (z > 0 && z < 0.22e-6 && std::abs(z - 0.11e-6) < std::abs(zMid - 0.11e-6)) zMid = z;
                QVERIFY(inUp.count(zMid) && outUp.count(zMid));
                qInfo("slab-TE: Ey / X alike up the column to %.1e (%d nodes), Ez %.1g; Ey outside the sidewall (y %.3f um) over inside (y %.3f um) %.3f, "
                      "the plan's N² ratio %.0f at the wall itself",
                      spread, int(d.size()), across, outAt.y(), inAt.y(), std::abs(E[std::size_t(outUp.at(zMid))][1] / E[std::size_t(inUp.at(zMid))][1]),
                      std::abs(n2Core / n2Clad));
                QVERIFY(spread < 1e-3);
                QCOMPARE(across, 0.0);
            }
        }
    }

    // The model's own way: a Wavelength Domain step of two wavelengths over
    // a 2.5D physics, solved as a 3D study is - its globals (ewv.S21,
    // ewv.T), its estimate, its field |E| = |X(z) E(x, y)| in the core of 1 W
    // fed, nought in the oxide far out.
    /// Silicon nitride 1 µm over a silicon slab, each guiding a slab mode
    /// alone: said, the two layers' heights given. The silicon alone not;
    /// nor nitride as the column's top, guiding nothing alone (no mode's
    /// index above its own).
    void twoGuidingLayersAreSaid()
    {
        for (int variant : {0, 1, 2}) {
            const bool nitride = variant != 1, cap = variant == 2;
            Model m = model3d(0.8);
            addBox(m, QStringLiteral("ox"), 0, 2, -1, 1, -1.2, 2.6);
            addBox(m, QStringLiteral("slab"), 0, 2, -1, 1, 0, 0.22);
            addBox(m, QStringLiteral("sin"), 0, 2, -1, 1, cap ? 2.2 : 1.0, cap ? 2.6 : 1.4);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
            addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("slab")});
            addMaterial(m, QStringLiteral("nitride"), nitride ? 2.0 : nOx, {QStringLiteral("sin")});
            Node ewv = m.make(QStringLiteral("waves25"));
            const QString tag = ewv.tag;
            m.add(m.component().tag, ewv);
            for (int k = 0; k < 2; ++k) {
                Node port = m.make(QStringLiteral("waves25/port"));
                port.props.insert(QStringLiteral("name"), QString::number(k + 1));
                port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 2.0));
                m.add(tag, port);
            }
            const Solved s = solve(m, {1.55e-6});
            QVERIFY2(s.run.ok(), qPrintable(s.error + s.run.error));
            const QString said = s.run.reductions.front().warnings.join(QLatin1Char('\n'));
            qInfo("%s: %s", cap ? "a nitride cap" : nitride ? "nitride over silicon" : "silicon alone", qPrintable(said));
            QCOMPARE(said.contains(QLatin1String("layers that each guide light alone")), variant == 0);
            if (variant == 0) QVERIFY2(said.contains(QStringLiteral("0 m to 220 nm")) && said.contains(QStringLiteral("1 µm to 1.4 µm")), qPrintable(said));
        }
    }

    /// A 2.5D twin beside a full wave: its ports (names, faces, fed) and PML
    /// the full wave's, the study that solves the full wave copied to solve
    /// it; solved, each port's β/k0 beside the full wave's TE0 neff on its
    /// plane - a 500 by 220 nm wire's, 2.39 in the plan against some 2.44.
    void aTwinBesideAFullWave()
    {
        Model m = model3d(0.6);
        addBox(m, QStringLiteral("ox"), 0, 2, -1.5, 1.5, -1.2, 1.42);
        addBox(m, QStringLiteral("core"), 0, 2, -0.25, 0.25, 0, 0.22);
        addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
        addMaterial(m, QStringLiteral("silicon"), nSi, {QStringLiteral("core")});
        Node ewfd = m.make(QStringLiteral("waves3"));
        const QString fw = ewfd.tag;
        m.add(m.component().tag, ewfd);
        for (int k = 0; k < 2; ++k) {
            Node port = m.make(QStringLiteral("waves3/port"));
            port.props.insert(QStringLiteral("name"), QString::number(k + 1));
            port.props.insert(QStringLiteral("excite"), k == 0);
            port.props.insert(QStringLiteral("selection"), plane("x", k == 0 ? 0.0 : 2.0));
            m.add(fw, port);
        }
        Node pml = m.make(QStringLiteral("waves3/pml"));
        pml.props.insert(QStringLiteral("selection"), objects({QStringLiteral("ox")}));
        pml.props.insert(QStringLiteral("reflection"), QStringLiteral("1e-5"));
        pml.enabled = false;
        m.add(fw, pml);
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                Node step = m.make(QStringLiteral("wavelength"));
                step.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1550[nm]"));
                step.props.insert(QStringLiteral("physics"), fw);
                c.children.push_back(step);
            }
        const int studies = int(m.studies().size());
        QStringList said;
        QString why;
        QVERIFY(addWave25Twin(m, QStringLiteral("nothing"), &said, &why).isEmpty());
        QVERIFY2(why.contains(QLatin1String("not an Electromagnetic Waves")), qPrintable(why));
        const QString twin = addWave25Twin(m, fw, &said, &why);
        QVERIFY2(!twin.isEmpty(), qPrintable(why));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
        const Node* t = m.find(twin);
        QVERIFY(t && t->type == QLatin1String("waves25"));
        QStringList kinds;
        for (const Node& c : t->children) {
            kinds << c.type;
            if (c.type == QLatin1String("waves25/port")) {
                const bool first = c.text(QStringLiteral("name")) == QLatin1String("1");
                QCOMPARE(c.flag(QStringLiteral("excite")), first);
                QCOMPARE(c.props.value(QStringLiteral("selection")).toObject(), plane("x", first ? 0.0 : 2.0));
            } else {
                QCOMPARE(c.text(QStringLiteral("reflection")), QStringLiteral("1e-5"));
                QVERIFY(!c.enabled);
            }
        }
        QCOMPARE(kinds, (QStringList{"waves25/port", "waves25/port", "waves25/pml"}));
        QCOMPARE(int(m.studies().size()), studies + 1);
        const Node* copy = m.studies().back();
        QVERIFY(copy->label.endsWith(QLatin1String(" - 2.5D")));
        QCOMPARE(copy->children.front().list(QStringLiteral("physics")), QStringList{twin});
        QVERIFY(copy->children.front().value(QStringLiteral("physics")).isString());   // (written as it was)
        QCOMPARE(m.studies().front()->children.front().list(QStringLiteral("physics")), QStringList{fw});
        // Solved: each port's β/k0 beside the full wave's TE0 on its plane.
        const Solved s = solve(m, {1.55e-6});
        QVERIFY2(s.run.ok(), qPrintable(s.error + s.run.error));
        // (Its balance: the fed port's power out, the unfed one's nought.)
        {
            const EmeResult& e = s.run.results.front();
            QCOMPARE(int(e.balance.size()), 2);
            qInfo("port 1 fed, its power out %.6f; port 2 not fed: %g", e.balance[0], e.balance[1]);
            QVERIFY(std::abs(e.balance[0] - e.S.col(0).squaredNorm()) < 1e-15 && std::abs(e.balance[0] - 1) < 2e-3);
            QCOMPARE(e.balance[1], 0.0);
        }
        const QStringList log = s.run.results.front().log;
        int compared = 0;
        for (const QString& l : log)
            if (l.contains(QLatin1String("the full wave's port"))) {
                // (Each port beside the full wave's on its own plane.)
                const QString n = QString::number(compared + 1);
                QVERIFY2(l.startsWith(QStringLiteral("Port %1: the full wave's port %1 ").arg(n)), qPrintable(l));
                qInfo("%s", qPrintable(l));
                // (2.44 and 2.49: its cladding bulk; variational, 2.39.)
                QVERIFY2(l.contains(QLatin1String("TE0 neff 2.4")) && l.contains(QStringLiteral("the plan's β/k0 2.49")) && l.endsWith(QLatin1String("apart"))
                         && l.contains(QLatin1String(": 0.04")), qPrintable(l));
                ++compared;
            }
        QCOMPARE(compared, 2);
        // (Its plan's field seen at the core's middle.)
        qInfo("the plan's height %.4g µm", s.run.planeHeight * 1e6);
        QVERIFY(std::abs(s.run.planeHeight - 0.11e-6) < 0.015e-6);
        // Its study run: estimated, and limited, by the twin alone - not the
        // full wave beside it, which it does not solve.
        const StudyRun3 run = runStudy3(m, s.parameters, s.topology, nullptr, copy->tag, {});
        QVERIFY2(run.ok(), qPrintable(run.error));
        QStringList estimated;
        for (const Estimate3& e : run.estimates) estimated << e.physics;
        QCOMPARE(estimated, QStringList{twin});
        QCOMPARE(int(estimate3(m, run.mesh, {}, copy).size()), 1);
        QCOMPARE(int(estimate3(m, run.mesh, {}, m.studies().front()).size()), 1);
        QCOMPARE(int(estimate3(m, run.mesh).size()), 2);
    }

    /// Its studies where a Wavelength Domain step names no physics (as a new
    /// study's does, solving every enabled light physics): copied, the copy
    /// naming the twin and the other light the step solved; the original,
    /// and every other study's such step, naming what it solved before - the
    /// twin added to none. A second twin's copy labelled apart. A full wave
    /// disabled: its study, naming none, not copied.
    void aTwinOfAStudyNamingNone()
    {
        auto make = [](bool enabled, QString* fw, QString* eme) {
            Model m = model3d(0.6);
            addBox(m, QStringLiteral("ox"), 0, 2, -1.5, 1.5, -1.2, 1.42);
            addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
            Node ewfd = m.make(QStringLiteral("waves3"));
            ewfd.enabled = enabled;
            *fw = ewfd.tag;
            m.add(m.component().tag, ewfd);
            Node port = m.make(QStringLiteral("waves3/port"));
            port.props.insert(QStringLiteral("name"), QStringLiteral("1"));
            port.props.insert(QStringLiteral("selection"), plane("x", 0.0));
            m.add(*fw, port);
            Node e = m.make(QStringLiteral("eme"));
            *eme = e.tag;
            m.add(m.component().tag, e);
            // (Two studies: one naming none, one naming the expansion alone.)
            for (Node& c : m.root.children)
                if (c.type == QLatin1String("study")) {
                    c.children.clear();
                    Node step = m.make(QStringLiteral("wavelength"));
                    step.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1550[nm]"));
                    c.children.push_back(step);
                }
            Node other = m.make(QStringLiteral("study"));
            other.label = QStringLiteral("Expansion");
            other.children.clear();
            m.add(m.root.tag, other);
            Node step = m.make(QStringLiteral("wavelength"));
            step.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1550[nm]"));
            step.props.insert(QStringLiteral("physics"), QJsonArray{*eme});
            m.add(m.studies().back()->tag, step);
            return m;
        };
        QString fw, eme, why;
        Model m = make(true, &fw, &eme);
        QCOMPARE(int(m.studies().size()), 2);
        const QString first = m.studies().front()->name();
        QStringList said;
        const QString twin = addWave25Twin(m, fw, &said, &why);
        QVERIFY2(!twin.isEmpty(), qPrintable(why));
        qInfo("%s", qPrintable(said.join(QLatin1String("; "))));
        QCOMPARE(int(m.studies().size()), 3);
        auto chosen = [](const Node* st) { return st->children.front().list(QStringLiteral("physics")); };
        // (The original: what it solved, the twin not; its copy: the twin in
        // the full wave's place; the expansion's study as it was.)
        QCOMPARE(chosen(m.studies()[0]), (QStringList{fw, eme}));
        // (Written as the step had it: a new step's an empty list.)
        QVERIFY(m.studies()[0]->children.front().value(QStringLiteral("physics")).isArray());
        QCOMPARE(chosen(m.studies()[1]), QStringList{eme});
        QVERIFY(m.studies()[1]->children.front().value(QStringLiteral("physics")).isArray());
        const Node* copy = m.studies()[2];
        QCOMPARE(copy->label, first + QStringLiteral(" - 2.5D"));
        QCOMPARE(chosen(copy), (QStringList{twin, eme}));
        QVERIFY(!copy->tag.isEmpty() && copy->tag != m.studies()[0]->tag);
        QVERIFY(!copy->children.front().tag.isEmpty() && copy->children.front().tag != m.studies()[0]->children.front().tag);
        QVERIFY2(said.join(QLatin1Char(' ')).contains(QStringLiteral("a Wavelength Domain step naming no physics now names the light physics it solved (%1, %2, disabled ones too): the twin not added to it").arg(fw, eme)),
                 qPrintable(said.join(QLatin1Char(' '))));
        // A second twin: its own copy of the full wave's study, labelled
        // apart; nothing left naming none.
        said.clear();
        const QString twin2 = addWave25Twin(m, fw, &said, &why);
        QVERIFY2(!twin2.isEmpty(), qPrintable(why));
        QCOMPARE(int(m.studies().size()), 4);
        QCOMPARE(m.studies()[3]->label, first + QStringLiteral(" - 2.5D (2)"));
        QCOMPARE(chosen(m.studies()[3]), (QStringList{twin2, eme}));
        QCOMPARE(chosen(m.studies()[2]), (QStringList{twin, eme}));
        QVERIFY(!said.join(QLatin1Char(' ')).contains(QLatin1String("naming no physics")));
        // A disabled full wave (the twin made to be solved in its place): its
        // study copied all the same, the copy solving the twin; the original
        // named the light it passed by or solved, the twin not.
        Model d = make(false, &fw, &eme);
        const QString twin3 = addWave25Twin(d, fw, nullptr, &why);
        QVERIFY2(!twin3.isEmpty(), qPrintable(why));
        QCOMPARE(int(d.studies().size()), 3);
        QCOMPARE(chosen(d.studies()[0]), (QStringList{fw, eme}));
        QCOMPARE(d.studies()[2]->label, first + QStringLiteral(" - 2.5D"));
        QCOMPARE(chosen(d.studies()[2]), (QStringList{twin3, eme}));
        // The disabled full wave the only light: its steps naming it, not
        // left naming none (where they would solve the twin); two such steps
        // said as two; each study copied for the twin, and a second twin's
        // copies the first's.
        {
            Model alone = make(false, &fw, &eme);
            QVERIFY(alone.remove(eme));
            for (Node& st : alone.root.children)
                if (st.type == QLatin1String("study") && st.label == QLatin1String("Expansion")) st.children.front().props.insert(QStringLiteral("physics"), QJsonArray{fw});
            Node second = alone.make(QStringLiteral("wavelength"));
            second.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1310[nm]"));
            QVERIFY(alone.add(alone.studies()[1]->tag, second));
            QStringList saidAlone;
            const QString twin4 = addWave25Twin(alone, fw, &saidAlone, &why);
            QVERIFY2(!twin4.isEmpty(), qPrintable(why));
            QCOMPARE(int(alone.studies().size()), 4);
            QCOMPARE(chosen(alone.studies()[0]), QStringList{fw});
            QCOMPARE(alone.studies()[1]->children.back().list(QStringLiteral("physics")), QStringList{fw});
            QVERIFY2(saidAlone.join(QLatin1Char(' ')).contains(QStringLiteral("2 Wavelength Domain steps naming no physics now name the light physics they solved (%1, disabled ones too)").arg(fw)),
                     qPrintable(saidAlone.join(QLatin1Char(' '))));
            for (int k = 0; k < 2; ++k)
                for (const Node& step : alone.studies()[k]->children)
                    if (step.type == QLatin1String("wavelength")) QVERIFY(!step.list(QStringLiteral("physics")).contains(twin4));
            for (int k = 2; k < 4; ++k)
                for (const Node& step : alone.studies()[k]->children)
                    if (step.type == QLatin1String("wavelength")) QCOMPARE(step.list(QStringLiteral("physics")), QStringList{twin4});
            const QString twin5 = addWave25Twin(alone, fw, nullptr, &why);
            QVERIFY2(!twin5.isEmpty(), qPrintable(why));
            QCOMPARE(int(alone.studies().size()), 6);
            QCOMPARE(chosen(alone.studies()[4]), QStringList{twin5});
            QCOMPARE(alone.studies()[4]->label, first + QStringLiteral(" - 2.5D (2)"));
            QCOMPARE(alone.studies()[5]->label, QStringLiteral("Expansion - 2.5D (2)"));
        }
        // An expansion disabled at the twin's moment: named too, so enabled
        // later it is solved as before.
        {
            Model later = make(true, &fw, &eme);
            for (Node& p : later.component().children)
                if (p.tag == eme) p.enabled = false;
            QVERIFY(!addWave25Twin(later, fw, nullptr, &why).isEmpty());
            QCOMPARE(chosen(later.studies()[0]), (QStringList{fw, eme}));
        }
    }

    // The time domain's transit: the largest index of a material a domain
    // has - one no domain has (another taking its domain after it) not
    // counted.
    void theTransitIsTheDomains()
    {
        Model m = model3d(0.6);
        addBox(m, QStringLiteral("ox"), 0, 2, -1.5, 1.5, -1.2, 1.42);
        addMaterial(m, QStringLiteral("unused"), 4, {QStringLiteral("ox")});
        addMaterial(m, QStringLiteral("oxide"), nOx, {QStringLiteral("ox")});
        Node ewt = m.make(QStringLiteral("waves3t"));
        m.add(m.component().tag, ewt);
        auto ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const Wave3TimeAsk ask = wave3TimeAsk(m, ps->scope, *g.topology, *m.find(ewt.tag));
        const Box3& b = g.topology->bounds;
        const double across = 2 * std::max(b.x1 - b.x0, b.y1 - b.y0) * g.topology->unitScale / C0;
        qInfo("transit %.4g fs, %.4f times vacuum's", ask.transit * 1e15, ask.transit / across);
        QVERIFY(std::abs(ask.transit / across - nOx) < 1e-9);
    }

    void aWavelengthStepSolvesIt()
    {
        Model m = wire(2, 1.5, false, QStringLiteral("te"));
        for (Node& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                Node step = m.make(QStringLiteral("wavelength"));
                step.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1500[nm], 1600[nm]"));
                c.children.push_back(step);
            }
        QVERIFY(nodeKind(QStringLiteral("waves25")) && (nodeKind(QStringLiteral("waves25"))->spaces & Spaces::ThreeD));
        QVERIFY(!(nodeKind(QStringLiteral("waves25"))->spaces & Spaces::TwoD));
        QVERIFY(childKinds(m.component(), Spaces::ThreeD).contains(QStringLiteral("waves25")));
        auto ps = evaluateParameters(m);
        const GeometryBuild3 g = buildGeometry3(m, *ps);
        QVERIFY(g.ok());
        const StudyRun3 run = runStudy3(m, ps, g.topology, nullptr, QString(), {});
        QVERIFY2(run.ok(), qPrintable(run.error));
        // (Its estimate at the step's shortest wavelength, 1500 nm - not
        // 1550 nm, where none is found.)
        int atOnce = 1;
        QVERIFY(std::abs(shortestWavelength(m, ps->scope, nullptr, &atOnce) - 1.5e-6) < 1e-15);
        Estimate3 e = estimateWave25(m, *ps, *g.topology, *physicsOf(m), 1.5e-6, atOnce);
        e.physics = QStringLiteral("ewv");
        QVERIFY(e.unknowns != estimateWave25(m, *ps, *g.topology, *physicsOf(m), 1.55e-6, atOnce).unknowns);
        QVERIFY2(run.log.join(QLatin1Char('\n')).contains(QStringLiteral("Estimated: ") + estimateText(e)), qPrintable(run.log.join(QLatin1Char('\n'))));
        const std::shared_ptr<Solution3> s = run.solutions.back();
        QVERIFY(s->spectral);
        QCOMPARE(s->snapshotCount(), 2);
        // (Its plan's field seen at the core's middle, in µm.)
        QCOMPARE(int(s->optics.size()), 1);
        QVERIFY2(std::abs(s->optics.front().planeHeight - 0.11) < 0.015, qPrintable(QString::number(s->optics.front().planeHeight)));
        const Solved direct = solve(m, {1.5e-6, 1.6e-6});
        QVERIFY2(direct.run.ok(), qPrintable(direct.run.error));
        for (int k = 0; k < 2; ++k) {
            s->select(k);
            const cd s21(*s->global(QStringLiteral("ewv.S21")), *s->global(QStringLiteral("ewv.S21_im")));
            qInfo("at %.0f nm: S21 %.5f%+.5fj, T %.6f", C0 / s->snapshotFrequency(k) * 1e9, s21.real(), s21.imag(), *s->global(QStringLiteral("ewv.T")));
            QVERIFY(std::abs(s21 - direct.run.results[std::size_t(k)].S(1, 0)) < 1e-9);
            QVERIFY(*s->global(QStringLiteral("ewv.T")) > 0.99);
            const Expression e = Expression::compile(QStringLiteral("ewv.normE"), s->pointScope());
            QVERIFY(e.isValid());
            PointEvaluator3 ev(*s);
            QVERIFY(ev.at(Vec3{1e-6, 0, 0.11e-6}));
            const double core = ev.eval(e);
            QVERIFY(ev.at(Vec3{1e-6, 1.4e-6, 1.3e-6}));
            const double far = ev.eval(e);
            qInfo("|E| at the core's centre %.3g V/m, far out %.3g", core, far);
            QVERIFY(core > 1e7 && core < 1e9);
            QVERIFY(far < 1e-2 * core);
        }
        // Its Touchstone file: passive, nothing said; a wavelength whose
        // ports carry out more than is fed (its S made so), said in its
        // comments - its wavelength, frequency and how much - and its
        // summary, so that a circuit simulator's user does not take it.
        Node ts = m.make(QStringLiteral("touchstone"));
        const Export3 plain = export3(run.solutions, ts, QStringLiteral("wire"));
        QVERIFY2(plain.main.error.isEmpty(), qPrintable(plain.main.error));
        QVERIFY(!plain.main.text.contains(QLatin1String("Not passive")) && !plain.main.summary.contains(QLatin1String("not passive")));
        // (Its method named: it was said an eigenmode expansion's.)
        QVERIFY2(plain.main.text.contains(QLatin1String("\n! Optical S-parameters by the 2.5D variational method (")), qPrintable(plain.main.text));
        QVERIFY(!plain.main.text.contains(QLatin1String("eigenmode expansion")));
        s->optics.front().results[1].S *= 1.1;
        const Export3 gained = export3(run.solutions, ts, QStringLiteral("wire"));
        QVERIFY2(gained.main.error.isEmpty(), qPrintable(gained.main.error));
        qInfo("%s", qPrintable(gained.main.summary));
        QVERIFY2(gained.main.text.contains(QStringLiteral("! Not passive at 1 of the 2 wavelengths: the ports carry out more power than is fed - ")), qPrintable(gained.main.text));
        QVERIFY2(gained.main.text.contains(QStringLiteral("\n!   1.6 µm (187.4 THz): 1.2100 times what is fed\n")), qPrintable(gained.main.text));
        QVERIFY(!gained.main.text.contains(QStringLiteral("1.5 µm (")));
        QVERIFY2(gained.main.summary.endsWith(QLatin1String(" - not passive at 1 of them, listed in its comments")), qPrintable(gained.main.summary));
        // (Its rows as before: comments alone added.)
        const auto rows = [](const QString& t) { return t.split(QLatin1Char('\n')).filter(QRegularExpression(QStringLiteral("^[0-9]"))).size(); };
        QCOMPARE(rows(gained.main.text), rows(plain.main.text));
    }
};

QTEST_GUILESS_MAIN(TestFem3Var)
#include "test_fem3_var.moc"
