/*
 * test_fem3_var.cpp - light through a layered 3D device in 2.5D by the
 *                     variational effective-index method, against what is
 *                     known: a slab's modes against their equations, a
 *                     uniform stack's index its slab's, a wire's power
 *                     kept, its S reciprocal, a half of it the whole; its
 *                     refusals; the model's own way - a Wavelength Domain
 *                     step, its globals and field
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem3_geometry.h"
#include "fem3_mesh.h"
#include "fem3_solver.h"
#include "fem3_var.h"
#include "fem_solver.h"

#include <QJsonArray>
#include <QtTest>

#include <cmath>
#include <complex>

using namespace qucs_s::fem;

namespace {

using cd = std::complex<double>;
constexpr double C0 = 299792458.0;
constexpr double nSi = 3.476, nOx = 1.444;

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

void addMaterial(Model& m, const QString& label, double n, const QStringList& on)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    mat.props.insert(QStringLiteral("n"), QString::number(n, 'g', 17));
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

Solved solve(const Model& m, const std::vector<double>& lambdas)
{
    Solved s;
    s.parameters = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *s.parameters);
    if (!g.ok()) qFatal("geometry: %s", qPrintable(QStringList(g.errors.values()).join(QLatin1String("; "))));
    s.topology = g.topology;
    if (!readWave25Settings(m, *physicsOf(m), *s.topology, *s.parameters, &s.settings, &s.error)) return s;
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
        for (const QString pol : {QStringLiteral("te"), QStringLiteral("tm")}) {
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

    // A wire: the plan's guide its core column's N, its cladding's below the
    // oxide's (the variational form's), its port's index near the 3D mode's
    // (2.39 against a 3D mode solver's 2.44 at 1550 nm: the reduction's own
    // error); no loss, its S reciprocal; a half of it, walled where it was
    // cut, the whole.
    void aWireKeepsItsPower()
    {
        const double L = 2, w = 1.5;
        const Solved full = solve(wire(L, w, false, QStringLiteral("te")), {1.55e-6, 1.5e-6});
        QVERIFY2(full.run.ok(), qPrintable(full.run.error));
        QCOMPARE(int(full.run.results.size()), 2);
        const PlanReduction& red = full.run.reductions.front();
        QCOMPARE(red.classes, 2);
        // (The cladding's N² the slab's n_r² less (ε_Si - ε_ox) Γ, Γ the
        // reference mode's share in the core: near nought for silicon - at
        // 1550 nm some 0.01, below nought past some 1570 nm.)
        const cd nCore = red.classIndex[std::size_t(red.referenceClass)];
        const cd n2Clad = red.epsilon[std::size_t(red.columnClass[0] == red.referenceClass ? 1 : 0)];
        const cd gamma = red.reference.I0[1];
        qInfo("wire: N core %.5f, cladding N² %.5f (core's share of X² %.4f)", nCore.real(), n2Clad.real(), gamma.real());
        QVERIFY(std::abs(nCore - red.nRef) < 1e-9);
        QVERIFY(std::abs(n2Clad - (red.nRef * red.nRef + (nOx * nOx - nSi * nSi) * gamma)) < 1e-9);
        QVERIFY(n2Clad.real() < nOx * nOx);
        QVERIFY(red.log.join(QLatin1Char('\n')).contains(QStringLiteral("N² ")));
        for (const EmeResult& e : full.run.results) {
            const double n = e.portModes[0].neff.real();
            const double p1 = std::norm(e.S(0, 0)) + std::norm(e.S(1, 0)), p2 = std::norm(e.S(0, 1)) + std::norm(e.S(1, 1));
            qInfo("at %.0f nm: port beta/k0 %.5f, |S21| %.6f, balance %.6f %.6f, |S21 - S12| %.1e", C0 / e.frequency * 1e9, n,
                  std::abs(e.S(1, 0)), p1, p2, std::abs(e.S(1, 0) - e.S(0, 1)));
            QVERIFY(std::abs(p1 - 1) < 2e-3 && std::abs(p2 - 1) < 2e-3);
            QVERIFY(std::abs(e.S(1, 0) - e.S(0, 1)) < 1e-6);
            QVERIFY(n > nOx && n < nCore.real());
        }
        const double n1550 = full.run.results.front().portModes[0].neff.real();
        QVERIFY(std::abs(n1550 - 2.44) < 0.06);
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
        for (const QString pol : {QStringLiteral("te"), QStringLiteral("tm")}) {
            const Solved whole = pol == QLatin1String("te") ? full : solve(wire(L, w, false, pol), {1.55e-6});
            const Solved half = solve(wire(L, w, true, pol), {1.55e-6});
            QVERIFY2(whole.run.ok(), qPrintable(whole.run.error));
            QVERIFY2(half.run.ok(), qPrintable(half.run.error));
            const EmeResult &a = whole.run.results.front(), &b = half.run.results.front();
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
        for (const QString method : {QStringLiteral("variational"), QStringLiteral("plain")}) {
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
            n.push_back(e.portModes[0].neff.real());
        }
        // (2.540 and 2.600: the variational one below - its cladding's N
        // the lower -, as for the wire.)
        QVERIFY(n[0] < n[1] && n[1] - n[0] < 0.1);
    }

    // What it refuses, said: a port on a floor, a reference point in no
    // plan domain, a variational permittivity at or below nought.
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
    }

    // The model's own way: a Wavelength Domain step of two wavelengths over
    // a 2.5D physics, solved as a 3D study is - its globals (ewv.S21,
    // ewv.T), its estimate, its field |E| = |X(z) E(x, y)| in the core of 1 W
    // fed, nought in the oxide far out.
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
        QVERIFY2(run.log.join(QLatin1Char('\n')).contains(QLatin1String("Estimated: ewv")), qPrintable(run.log.join(QLatin1Char('\n'))));
        const std::shared_ptr<Solution3> s = run.solutions.back();
        QVERIFY(s->spectral);
        QCOMPARE(s->snapshotCount(), 2);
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
    }
};

QTEST_GUILESS_MAIN(TestFem3Var)
#include "test_fem3_var.moc"
