/*
 * test_fem3_rays.cpp - geometrical optics in a 3D model against what is
 *                      known: Snell's law through a slab's walls and
 *                      through a layer's floors, its lateral shift and
 *                      optical path; Fresnel's reflectance at normal
 *                      incidence and a slab's sum of its reflections;
 *                      Brewster's angle, its p light all through, its s
 *                      light's share and the degree of polarization it
 *                      leaves; total internal reflection's phase turning
 *                      linear light elliptical; a cylinder's round wall
 *                      refracting as a circle, not its mesh; Beer-Lambert's
 *                      absorption and its power density's integral; a
 *                      graded index bending a ray on its catenary; a point
 *                      shining alike every way, a sixth of it on a cube's
 *                      face; rays from a face; what is refused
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
#include "fem3_results.h"
#include "fem3_solver.h"
#include "fem_solver.h"

#include <QJsonArray>
#include <QtTest>

#include <cmath>

using namespace qucs_s::fem;

namespace {

constexpr double nGlass = 1.5;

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

QString num(double v)
{
    return QString::number(v, 'g', 17);
}

QString triple(double x, double y, double z)
{
    return QStringLiteral("%1, %2, %3").arg(num(x), num(y), num(z));
}

/// A 3D model in mm, its mesh \a h at most.
Model model3d(double h = 2)
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), num(h));
    return m;
}

void addBox(Model& m, const QString& label, double x0, double x1, double y0, double y1, double z0, double z1)
{
    Node n = m.make(QStringLiteral("box"));
    n.label = label;
    n.props.insert(QStringLiteral("position"), pairOf(x0, y0));
    n.props.insert(QStringLiteral("size"), pairOf(x1 - x0, y1 - y0));
    n.props.insert(QStringLiteral("z"), num(z0));
    n.props.insert(QStringLiteral("height"), num(z1 - z0));
    m.add(m.geometry().tag, n);
}

void addCylinder(Model& m, const QString& label, double x, double y, double r, double z0, double z1)
{
    Node n = m.make(QStringLiteral("cylinder"));
    n.label = label;
    n.props.insert(QStringLiteral("center"), pairOf(x, y));
    n.props.insert(QStringLiteral("radius"), num(r));
    n.props.insert(QStringLiteral("z"), num(z0));
    n.props.insert(QStringLiteral("height"), num(z1 - z0));
    m.add(m.geometry().tag, n);
}

void addMaterial(Model& m, const QString& label, double n, const QStringList& on)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    mat.props.insert(QStringLiteral("n"), num(n));
    mat.props.insert(QStringLiteral("selection"), objects(on));
    m.add(m.materials().tag, mat);
}

/// The model's geometrical optics, its tag.
QString addRays(Model& m, bool reflections = true, double threshold = 1e-10)
{
    Node p = m.make(QStringLiteral("rays"));
    p.props.insert(QStringLiteral("reflections"), reflections);
    p.props.insert(QStringLiteral("threshold"), num(threshold));
    const QString tag = p.tag;
    m.add(m.component().tag, p);
    return tag;
}

/// A beam of \a count rays along \a d from \a at (mm), a disc \a radius
/// (mm) across, 1 W, at 1 µm; \a evector its E (linear) or none
/// (unpolarized).
void addBeam(Model& m, const QString& tag, const QString& at, const QString& d, double radius = 0, int count = 1,
             const QString& evector = QString())
{
    Node b = m.make(QStringLiteral("rays/beam"));
    b.props.insert(QStringLiteral("origin"), at);
    b.props.insert(QStringLiteral("direction"), d);
    b.props.insert(QStringLiteral("radius"), QStringLiteral("%1[mm]").arg(num(radius)));
    b.props.insert(QStringLiteral("count"), count);
    b.props.insert(QStringLiteral("lambda0"), QStringLiteral("1[um]"));
    if (!evector.isEmpty()) {
        b.props.insert(QStringLiteral("polarization"), QStringLiteral("linear"));
        b.props.insert(QStringLiteral("evector"), evector);
    }
    m.add(tag, b);
}

void addDetector(Model& m, const QString& tag, const QString& name, const QJsonObject& selection, bool stop = false)
{
    Node d = m.make(QStringLiteral("rays/detector"));
    d.props.insert(QStringLiteral("name"), name);
    d.props.insert(QStringLiteral("stop"), stop);
    d.props.insert(QStringLiteral("selection"), selection);
    m.add(tag, d);
}

struct Solved {
    std::shared_ptr<const Mesh3> mesh;
    StudyResult3 r;
    QString error;
    const Solution3& s() const { return *r.solution; }
};

Solved solve(const Model& m)
{
    Solved out;
    const std::shared_ptr<ParameterScope> ps = evaluateParameters(m);
    const GeometryBuild3 g = buildGeometry3(m, *ps);
    if (!g.ok()) {
        out.error = QStringLiteral("geometry: ") + g.errors.value(g.failedAt);
        return out;
    }
    const Mesh3Build mb = buildMesh3(m, *ps, g.topology);
    if (!mb.mesh) {
        out.error = QStringLiteral("mesh: ") + mb.error;
        return out;
    }
    out.mesh = mb.mesh;
    out.r = solveStudy3(m, ps, mb.mesh);
    out.error = out.r.error;
    return out;
}

double global(const Solution3& s, const QString& name)
{
    return s.global(name).value_or(std::nan(""));
}

/// Fresnel's power reflectances, s and p, from index \a n1 to \a n2 at
/// incidence \a i (rad).
std::pair<double, double> fresnel(double n1, double n2, double i)
{
    const double ci = std::cos(i), st = n1 / n2 * std::sin(i), ct = std::sqrt(1 - st * st);
    const double rs = (n1 * ci - n2 * ct) / (n1 * ci + n2 * ct), rp = (n2 * ci - n1 * ct) / (n2 * ci + n1 * ct);
    return {rs * rs, rp * rp};
}

/// An air box 0..10 mm in x, ±20 in y and z, a glass slab in it from x 3
/// to \a x1 (its walls normal to x).
Model slabInAir(double x1, QString* tag, bool reflections = true)
{
    Model m = model3d();
    addBox(m, QStringLiteral("air"), 0, 10, -20, 20, -20, 20);
    addBox(m, QStringLiteral("glass"), 3, x1, -20, 20, -20, 20);
    addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
    addMaterial(m, QStringLiteral("Glass"), nGlass, {QStringLiteral("glass")});
    *tag = addRays(m, reflections);
    addDetector(m, *tag, QStringLiteral("back"), plane("x", 0));
    addDetector(m, *tag, QStringLiteral("front"), plane("x", 10));
    return m;
}

} // namespace

class TestFem3Rays : public QObject
{
    Q_OBJECT

private slots:
    /// A ray at 30° through a slab's walls (normal to x) and, turned, a
    /// layer's floors (normal to z): where it comes out Snell's law's, its
    /// optical path the sum of n L, its power Fresnel's twice - s and p
    /// apart, unpolarized light their mean.
    void snellThroughWallsAndFloors()
    {
        const double theta = 30 * M_PI / 180, thetaT = std::asin(std::sin(theta) / nGlass);
        const auto [Rs, Rp] = fresnel(1, nGlass, theta);
        const double through = 0.5 * ((1 - Rs) * (1 - Rs) + (1 - Rp) * (1 - Rp));
        for (int floors = 0; floors < 2; ++floors) {
            Model m = model3d();
            QString tag;
            if (!floors) {
                // From (1, 0, -10) in x and z; the slab 3..6 in x.
                addBox(m, QStringLiteral("air"), 0, 10, -20, 20, -20, 20);
                addBox(m, QStringLiteral("glass"), 3, 6, -20, 20, -20, 20);
            } else {
                // From (-10, 0, 1) in z and x; the layer 3..6 in z.
                addBox(m, QStringLiteral("air"), -20, 20, -20, 20, 0, 10);
                addBox(m, QStringLiteral("glass"), -20, 20, -20, 20, 3, 6);
            }
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
            addMaterial(m, QStringLiteral("Glass"), nGlass, {QStringLiteral("glass")});
            tag = addRays(m, false);
            const double c = std::cos(theta), s = std::sin(theta);
            if (!floors) {
                addBeam(m, tag, triple(1, 0, -10), triple(c, 0, s));
                addDetector(m, tag, QStringLiteral("out"), plane("x", 10));
            } else {
                addBeam(m, tag, triple(-10, 0, 1), triple(s, 0, c));
                addDetector(m, tag, QStringLiteral("out"), plane("z", 10));
            }
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            // Along the beam, 2 mm of air, 3 of glass, 4 of air: across it
            // 2 tan θ + 3 tan θt + 4 tan θ.
            const double across = (6 * std::tan(theta) + 3 * std::tan(thetaT)) * 1e-3;
            const double opl = (6 / c + 3 * nGlass / std::cos(thetaT)) * 1e-3;
            const double at = floors ? global(sol, tag + QStringLiteral(".x_out")) - -10e-3 : global(sol, tag + QStringLiteral(".z_out")) - -10e-3;
            qInfo("%s: across %.9g mm (Snell %.9g), path %.9g mm (%.9g), power %.9g (%.9g)", floors ? "floors" : "walls", at * 1e3, across * 1e3,
                  global(sol, tag + QStringLiteral(".opl_out")) * 1e3, opl * 1e3, global(sol, tag + QStringLiteral(".P_out")), through);
            QCOMPARE(global(sol, tag + QStringLiteral(".N_out")), 1.0);
            QVERIFY(std::abs(at - across) < 1e-12);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".opl_out")) - opl) < 1e-12);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_out")) - through) < 1e-12);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".Pin")) - 1) < 1e-15);
            // (Its path: kept, its points where it met the walls.)
            const std::vector<RayPath3> paths = rayPaths3(sol.fields().front());
            QCOMPARE(paths.size(), std::size_t(1));
            QCOMPARE(paths[0].points.size(), std::size_t(4));
            QVERIFY(std::abs(paths[0].lambda - 1e-6) < 1e-20);
        }
    }

    /// Normal incidence on a slab, reflections kept: each face's
    /// ((n - 1)/(n + 1))², the slab's sum of its reflections 2R/(1 + R)
    /// back and (1 - R)/(1 + R) through - all the power somewhere.
    void fresnelAtNormalIncidence()
    {
        QString tag;
        Model m = slabInAir(6, &tag);
        addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        const double R = std::pow((nGlass - 1) / (nGlass + 1), 2);
        const double back = global(sol, tag + QStringLiteral(".P_back")), front = global(sol, tag + QStringLiteral(".P_front"));
        qInfo("back %.12g (%.12g), front %.12g (%.12g), %g rays", back, 2 * R / (1 + R), front, (1 - R) / (1 + R),
              global(sol, tag + QStringLiteral(".Ntraced")));
        QVERIFY(std::abs(back - 2 * R / (1 + R)) < 1e-9);
        QVERIFY(std::abs(front - (1 - R) / (1 + R)) < 1e-9);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".Pwall")) - 1) < 1e-9);
        QCOMPARE(global(sol, tag + QStringLiteral(".Pabs")), 0.0);
    }

    /// At Brewster's angle p light goes all through and none comes back;
    /// s light's share is Fresnel's; unpolarized light comes out partly
    /// polarized, its degree (1 - Ts)/(1 + Ts) - Ts the slab's for s.
    void brewstersAngle()
    {
        const double thetaB = std::atan(nGlass);
        const double c = std::cos(thetaB), s = std::sin(thetaB);
        const double Rs = fresnel(1, nGlass, thetaB).first;
        const double Ts = (1 - Rs) / (1 + Rs);
        // (p: E in the plane of incidence, x and z - its part across the
        // ray; s: along y.)
        for (const char* pol : {"p", "s", "unpolarized"}) {
            QString tag;
            Model m = slabInAir(4, &tag);
            const QString e = QLatin1String(pol) == QLatin1String("p") ? triple(0, 0, 1)
                              : QLatin1String(pol) == QLatin1String("s") ? triple(0, 1, 0)
                                                                          : QString();
            addBeam(m, tag, triple(1, 0, -15), triple(c, 0, s), 0, 1, e);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double back = global(sol, tag + QStringLiteral(".P_back")), front = global(sol, tag + QStringLiteral(".P_front"));
            const double dop = global(sol, tag + QStringLiteral(".dop_front"));
            qInfo("%s: back %.12g, front %.12g, degree of polarization %.12g", pol, back, front, dop);
            if (QLatin1String(pol) == QLatin1String("p")) {
                QVERIFY(back < 1e-20);
                QVERIFY(std::abs(front - 1) < 1e-12);
                QVERIFY(std::abs(dop - 1) < 1e-9);
            } else if (QLatin1String(pol) == QLatin1String("s")) {
                QVERIFY(std::abs(back - 2 * Rs / (1 + Rs)) < 1e-9);
                QVERIFY(std::abs(front - Ts) < 1e-9);
                QVERIFY(std::abs(dop - 1) < 1e-9);
            } else {
                QVERIFY(std::abs(front - (1 + Ts) / 2) < 1e-9);
                QVERIFY(std::abs(dop - (1 - Ts) / (1 + Ts)) < 1e-9);
                // (What comes back: s alone.)
                QVERIFY(std::abs(global(sol, tag + QStringLiteral(".dop_back")) - 1) < 1e-9);
            }
        }
    }

    /// A mirror of R 0.81 on the far face sends 81 % back where the law of
    /// reflection says, the rest stopped by it; an absorber on the slab's
    /// face stops it all; an anti-reflection coating on its first face lets
    /// it all in, its second face's reflection all back out: R back, 1 - R
    /// through.
    void mirrorsAbsorbersAndCoatings()
    {
        {
            const double theta = 20 * M_PI / 180;
            Model m = model3d();
            addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
            const QString tag = addRays(m);
            addBeam(m, tag, triple(1, 0, -3), triple(std::cos(theta), 0, std::sin(theta)));
            Node mirror = m.make(QStringLiteral("rays/mirror"));
            mirror.props.insert(QStringLiteral("selection"), plane("x", 10));
            mirror.props.insert(QStringLiteral("R"), QStringLiteral("0.81"));
            m.add(tag, mirror);
            addDetector(m, tag, QStringLiteral("back"), plane("x", 0));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double z = (-3 + 19 * std::tan(theta)) * 1e-3;
            qInfo("mirror: back %.12g W at z %.9g mm (%.9g)", global(sol, tag + QStringLiteral(".P_back")),
                  global(sol, tag + QStringLiteral(".z_back")) * 1e3, z * 1e3);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_back")) - 0.81) < 1e-12);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".z_back")) - z) < 1e-12);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".Pwall")) - 1) < 1e-12);
        }
        for (const char* kind : {"rays/absorber", "rays/coating"}) {
            QString tag;
            Model m = slabInAir(6, &tag);
            addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0));
            Node face = m.make(QLatin1String(kind));
            face.props.insert(QStringLiteral("selection"), plane("x", 3));
            m.add(tag, face);
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double back = global(sol, tag + QStringLiteral(".P_back")), front = global(sol, tag + QStringLiteral(".P_front"));
            qInfo("%s: back %.12g, front %.12g, walls %.12g", kind, back, front, global(sol, tag + QStringLiteral(".Pwall")));
            const double R = QLatin1String(kind) == QLatin1String("rays/coating") ? std::pow((nGlass - 1) / (nGlass + 1), 2) : 0.0;
            const double in = QLatin1String(kind) == QLatin1String("rays/coating") ? 1.0 : 0.0;
            QVERIFY(std::abs(back - R) < 1e-12);
            QVERIFY(std::abs(front - (in - R)) < 1e-12);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".Pwall")) - 1) < 1e-12);
        }
    }

    /// Linear light at 45° to the plane of incidence, totally reflected
    /// three times between a glass layer's floors: s and p apart by Δ each
    /// time, tan(Δ/2) = cos θ √(sin²θ - 1/n²)/sin²θ - its degree of linear
    /// polarization |cos 3Δ|, its power all kept.
    void totalInternalReflectionsPhase()
    {
        const double theta = 60 * M_PI / 180;
        Model m = model3d();
        addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
        addBox(m, QStringLiteral("glass"), 0, 10, -5, 5, -1, 1);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
        addMaterial(m, QStringLiteral("Glass"), nGlass, {QStringLiteral("glass")});
        const QString tag = addRays(m);
        // (Up at 60° from the floors' normal in x and z: s along y, p in x
        // and z across the ray; E their sum.)
        const double c = std::cos(theta), s = std::sin(theta);
        addBeam(m, tag, triple(0.5, 0, 0), triple(s, 0, c), 0, 1, triple(-c, 1, s));
        addDetector(m, tag, QStringLiteral("end"), plane("x", 10));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        const double delta = 2 * std::atan(c * std::sqrt(s * s - 1 / (nGlass * nGlass)) / (s * s));
        const double dop = global(sol, tag + QStringLiteral(".dop_end"));
        qInfo("after three reflections: power %.12g, degree of linear polarization %.12g (|cos 3Δ| %.12g, Δ %.6g°)",
              global(sol, tag + QStringLiteral(".P_end")), dop, std::abs(std::cos(3 * delta)), delta * 180 / M_PI);
        QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_end")) - 1) < 1e-12);
        QVERIFY(std::abs(dop - std::abs(std::cos(3 * delta))) < 1e-9);
        // (Its path: from its start, three floors, the end.)
        const std::vector<RayPath3> paths = rayPaths3(sol.fields().front());
        QCOMPARE(paths.size(), std::size_t(1));
        QCOMPARE(paths[0].points.size(), std::size_t(5));
    }

    /// A ray through a glass cylinder (a round wall, its plan an arc) at
    /// height h: where it meets a plane beyond it a circle's - traced here
    /// - to a micrometre's millionth, not the mesh's polygon's.
    void aCylinderRefractsAsACircle()
    {
        const double R = 3, h = 1.2, X = 10;
        Model m = model3d(1.5);
        addBox(m, QStringLiteral("air"), -10, X, -10, 10, -5, 5);
        addCylinder(m, QStringLiteral("rod"), 0, 0, R, -5, 5);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
        addMaterial(m, QStringLiteral("Glass"), nGlass, {QStringLiteral("rod")});
        const QString tag = addRays(m, false);
        addBeam(m, tag, triple(-8, h, 0), triple(1, 0, 0));
        addDetector(m, tag, QStringLiteral("screen"), plane("x", X));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        // The circle's: in at (-√(R² - h²), h), refracted, out where it meets
        // it again, refracted back.
        auto refract = [](double dx, double dy, double nx, double ny, double eta, double* ox, double* oy) {
            const double ci = -(dx * nx + dy * ny), ct = std::sqrt(1 - eta * eta * (1 - ci * ci));
            *ox = eta * dx + (eta * ci - ct) * nx;
            *oy = eta * dy + (eta * ci - ct) * ny;
        };
        const double x1 = -std::sqrt(R * R - h * h);
        double dx = 0, dy = 0;
        refract(1, 0, x1 / R, h / R, 1 / nGlass, &dx, &dy);
        const double sIn = -2 * (x1 * dx + h * dy);
        const double qx = x1 + sIn * dx, qy = h + sIn * dy;
        double ex = 0, ey = 0;
        refract(dx, dy, -qx / R, -qy / R, nGlass, &ex, &ey);
        const double yAt = qy + (X - qx) * ey / ex;
        const double got = global(sol, tag + QStringLiteral(".y_screen")) * 1e3;
        qInfo("at x = %g mm: y %.12g mm (a circle's %.12g)", X, got, yAt);
        QVERIFY(std::abs(got - yAt) < 1e-9);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".z_screen"))) < 1e-15);
    }

    /// A block absorbing as κ says, index-matched (no reflection): its
    /// power Pin (1 - e^(-αL)), α = 4πκ/λ; gop.Q over the block that power,
    /// and heat's source made of it heat's power.
    void beerLambert()
    {
        const double L = 3e-3, lambda = 1e-6, alpha = 1 / L;
        const double kappa = alpha * lambda / (4 * M_PI);
        Model m = model3d(1);
        addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
        addBox(m, QStringLiteral("block"), 3, 6, -5, 5, -5, 5);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air"), QStringLiteral("block")});
        const QString tag = addRays(m);
        Node medium = m.make(QStringLiteral("rays/medium"));
        medium.props.insert(QStringLiteral("selection"), objects({QStringLiteral("block")}));
        medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
        medium.props.insert(QStringLiteral("n"), QStringLiteral("1"));
        medium.props.insert(QStringLiteral("kappa"), num(kappa));
        m.add(tag, medium);
        addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0), 2, 50);
        addDetector(m, tag, QStringLiteral("front"), plane("x", 10));
        Node heat = m.make(QStringLiteral("heat"));
        const QString ht = heat.tag;
        m.add(m.component().tag, heat);
        for (Node& c : m.find(ht)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("k"), QStringLiteral("1[W/(m*K)]"));
            }
        Node source = m.make(QStringLiteral("heat/source"));
        source.props.insert(QStringLiteral("selection"), objects({QStringLiteral("block")}));
        source.props.insert(QStringLiteral("Q0"), tag + QStringLiteral(".Q"));
        m.add(ht, source);
        Node cold = m.make(QStringLiteral("heat/temperature"));
        cold.props.insert(QStringLiteral("selection"), plane("x", 0));
        m.add(ht, cold);
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        const double absorbed = 1 - std::exp(-alpha * L);
        const double pabs = global(sol, tag + QStringLiteral(".Pabs"));
        // ∫ gop.Q over the block.
        const Topology3& t = sol.topology();
        const int owner = int(t.objectNames.indexOf(QStringLiteral("block")));
        const Expression q = Expression::compile(tag + QStringLiteral(".Q"), sol.pointScope());
        QVERIFY2(q.isValid(), qPrintable(q.error()));
        const Space3& sp = *sol.fields().front().space;
        PointEvaluator3 ev(sol);
        double integral = 0;
        for (int el = 0; el < sp.elements(); ++el) {
            if (t.domains[std::size_t(sol.mesh().domain[std::size_t(el)])].owner != owner) continue;
            for (const auto& p : prismRule(2, 2).points) {
                const Space3::Map mp = sp.map(el, p[0], p[1], p[2]);
                ev.at(el, p[0], p[1], p[2], mp.x);
                integral += p[3] * std::abs(mp.det) * ev.eval(q);
            }
        }
        qInfo("absorbed %.12g (Beer-Lambert %.12g), ∫Q dV %.12g W, through %.12g", pabs, absorbed, integral,
              global(sol, tag + QStringLiteral(".P_front")));
        QVERIFY(std::abs(pabs - absorbed) < 1e-9);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_front")) - (1 - absorbed)) < 1e-9);
        QVERIFY(std::abs(integral - pabs) < 1e-9 * std::max(1.0, pabs));
        // (The beam's 50 rays evenly over its disc of 2 mm: their rms
        // radius R/√2.)
        const double rms = global(sol, tag + QStringLiteral(".rms_front"));
        qInfo("the beam's rms radius %.6g mm (R/√2 %.6g)", rms * 1e3, 2 / std::sqrt(2.0));
        QVERIFY(std::abs(rms - 2e-3 / std::sqrt(2.0)) < 0.01e-3);
        QCOMPARE(q.dim(), Dim::of(-1, 1, -3));
        qInfo("heat's power %.12g W, its hottest %.6g K above", global(sol, ht + QStringLiteral(".P")), global(sol, ht + QStringLiteral(".Tmax")) - 293.15);
        QVERIFY(std::abs(global(sol, ht + QStringLiteral(".P")) - pabs) < 1e-9 * std::max(1.0, pabs));
        QVERIFY(global(sol, ht + QStringLiteral(".Tmax")) > 293.15);
    }

    /// n = n0 + g z: a ray set off along x bends on a catenary, z =
    /// (n0/g)(cosh(g x/n0) - 1) - the ray equation by RK4.
    void aGradedIndexBends()
    {
        const double n0 = 1.5, g = 20;   // 1/m
        Model m = model3d(1);
        addBox(m, QStringLiteral("block"), 0, 10, -5, 5, -5, 5);
        addMaterial(m, QStringLiteral("Glass"), n0, {QStringLiteral("block")});
        const QString tag = addRays(m);
        Node medium = m.make(QStringLiteral("rays/medium"));
        medium.props.insert(QStringLiteral("selection"), objects({QStringLiteral("block")}));
        medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
        medium.props.insert(QStringLiteral("n"), QStringLiteral("%1 + %2[1/m]*z").arg(num(n0), num(g)));
        m.add(tag, medium);
        addBeam(m, tag, triple(0.5, 0, 0), triple(1, 0, 0));
        addDetector(m, tag, QStringLiteral("end"), plane("x", 10));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        const double x = 9.5e-3, z = n0 / g * (std::cosh(g * x / n0) - 1);
        const double got = global(sol, tag + QStringLiteral(".z_end"));
        qInfo("bent %.9g mm (catenary %.9g mm)", got * 1e3, z * 1e3);
        QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
        QVERIFY(std::abs(got - z) < 1e-3 * z);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".y_end"))) < 1e-12);
    }

    /// A point in a cube's middle shining every way: a sixth of its power
    /// on each face; a cone of 30° about x on the +x face alone, its rays
    /// within its circle.
    void aPointShinesEveryWay()
    {
        for (double spread : {180.0, 30.0}) {
            Model m = model3d(2);
            addBox(m, QStringLiteral("cube"), -5, 5, -5, 5, -5, 5);
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("cube")});
            const QString tag = addRays(m);
            Node pt = m.make(QStringLiteral("rays/point"));
            pt.props.insert(QStringLiteral("origin"), triple(0, 0, 0));
            pt.props.insert(QStringLiteral("direction"), triple(1, 0, 0));
            pt.props.insert(QStringLiteral("spread"), num(spread));
            pt.props.insert(QStringLiteral("count"), 6000);
            m.add(tag, pt);
            addDetector(m, tag, QStringLiteral("px"), plane("x", 5));
            addDetector(m, tag, QStringLiteral("pz"), plane("z", 5));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double px = global(sol, tag + QStringLiteral(".P_px")), pz = global(sol, tag + QStringLiteral(".P_pz"));
            qInfo("spread %g°: +x %.6g, +z %.6g, rms on +x %.6g mm", spread, px, pz, global(sol, tag + QStringLiteral(".rms_px")) * 1e3);
            QCOMPARE(global(sol, tag + QStringLiteral(".N")), 6000.0);
            if (spread == 180) {
                QVERIFY(std::abs(px - 1.0 / 6) < 2e-3);
                QVERIFY(std::abs(pz - 1.0 / 6) < 2e-3);
            } else {
                QVERIFY(std::abs(px - 1) < 1e-12);
                QCOMPARE(pz, 0.0);
                // (Evenly over the cap: the rms radius on the face, by solid
                // angle, 5 tan of its angle averaged - under 5 tan 30°.)
                QVERIFY(global(sol, tag + QStringLiteral(".rms_px")) < 5e-3 * std::tan(30 * M_PI / 180));
                QVERIFY(std::abs(global(sol, tag + QStringLiteral(".x_px")) - 5e-3) < 1e-12);
            }
        }
    }

    /// Rays from a face, normal to it, evenly by area: all on the face
    /// across, their centroid its middle.
    void raysFromAFace()
    {
        Model m = model3d(2);
        addBox(m, QStringLiteral("box"), 0, 10, -2, 4, -1, 3);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("box")});
        const QString tag = addRays(m);
        Node rel = m.make(QStringLiteral("rays/boundary"));
        rel.props.insert(QStringLiteral("selection"), plane("x", 0));
        rel.props.insert(QStringLiteral("count"), 400);
        m.add(tag, rel);
        addDetector(m, tag, QStringLiteral("far"), plane("x", 10));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        qInfo("far: %g rays, %.9g W at (%.6g, %.6g) mm", global(sol, tag + QStringLiteral(".N_far")), global(sol, tag + QStringLiteral(".P_far")),
              global(sol, tag + QStringLiteral(".y_far")) * 1e3, global(sol, tag + QStringLiteral(".z_far")) * 1e3);
        QCOMPARE(global(sol, tag + QStringLiteral(".N_far")), 400.0);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_far")) - 1) < 1e-12);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".y_far")) - 1e-3) < 0.05e-3);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".z_far")) - 1e-3) < 0.05e-3);
    }

    /// What is refused: s or p light (a plane's) in 3D, a direction of
    /// nought, E along the rays, a domain with no index.
    void itRefusesWhatItCannot()
    {
        struct Case {
            const char* what;
            std::function<void(Model&, const QString&)> change;
            const char* said;
        };
        const std::vector<Case> cases = {
            {"s light", [](Model& m, const QString& tag) {
                 addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0));
                 m.find(m.find(tag)->children.back().tag)->props.insert(QStringLiteral("polarization"), QStringLiteral("s"));
             },
             "plane's polarizations"},
            {"no direction", [](Model& m, const QString& tag) { addBeam(m, tag, triple(1, 0, 0), triple(0, 0, 0)); }, "direction is nought"},
            {"E along the ray", [](Model& m, const QString& tag) { addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0), 0, 1, triple(2, 0, 0)); },
             "lies along a ray"},
            {"no rays", [](Model&, const QString&) {}, "releases no rays"},
        };
        for (const Case& c : cases) {
            Model m = model3d();
            addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
            const QString tag = addRays(m);
            c.change(m, tag);
            const Solved sv = solve(m);
            qInfo("%s: %s", c.what, qPrintable(sv.error));
            QVERIFY2(sv.error.contains(QLatin1String(c.said)), qPrintable(sv.error));
        }
        // (A domain of no material, nor an index of its own.)
        Model m = model3d();
        addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
        const QString tag = addRays(m);
        addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.contains(QLatin1String("no material")), qPrintable(sv.error));
    }
};

QTEST_GUILESS_MAIN(TestFem3Rays)
#include "test_fem3_rays.moc"
