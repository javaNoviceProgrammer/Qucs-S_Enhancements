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
 *                      graded index bending a ray on its catenary, its
 *                      optical path the integral of n ds, entered and left
 *                      through air its polarization kept across it; a point
 *                      shining alike every way, a sixth of it on a cube's
 *                      face; rays from a face, evenly over it; a Gaussian
 *                      beam's spot; each wavelength its own index and the
 *                      release's whole power; a material's κ; a stopping
 *                      detector; many levels not stopping a ray, reflections
 *                      counted; a snapshot's rays its own; what is refused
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

void addMaterial(Model& m, const QString& label, double n, const QStringList& on, double kappa = 0)
{
    Node mat = m.make(QStringLiteral("material"));
    mat.label = label;
    mat.props.insert(QStringLiteral("n"), num(n));
    if (kappa != 0) mat.props.insert(QStringLiteral("kappa"), num(kappa));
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
        // (Each total reflection an interaction: at most 2, the ray stopped
        // after its second - its start and two floors.)
        m.find(tag)->props.insert(QStringLiteral("maxinteractions"), 2);
        const Solved two = solve(m);
        QVERIFY2(two.error.isEmpty(), qPrintable(two.error));
        const std::vector<RayPath3> cut = rayPaths3(two.s().fields().front());
        QCOMPARE(cut.size(), std::size_t(1));
        qInfo("at most 2 interactions: %d points, status %d", int(cut[0].points.size()), cut[0].status);
        QCOMPARE(int(cut[0].points.size()), 3);
        QCOMPARE(cut[0].status, 0);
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
        Model m = model3d(0.5);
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
        double integral = 0, moment = 0;
        for (int el = 0; el < sp.elements(); ++el) {
            if (t.domains[std::size_t(sol.mesh().domain[std::size_t(el)])].owner != owner) continue;
            for (const auto& p : prismRule(2, 2).points) {
                const Space3::Map mp = sp.map(el, p[0], p[1], p[2]);
                ev.at(el, p[0], p[1], p[2], mp.x);
                integral += p[3] * std::abs(mp.det) * ev.eval(q);
                moment += p[3] * std::abs(mp.det) * ev.eval(q) * mp.x.x;
            }
        }
        // (Its spread along the rays: where it is absorbed, by power, 1/α -
        // L e^-αL/(1 - e^-αL) into the block.)
        const double depth = moment / integral - 3e-3, wantDepth = 1 / alpha - L * std::exp(-alpha * L) / (1 - std::exp(-alpha * L));
        qInfo("absorbed %.6g mm into the block by power (Beer-Lambert %.6g mm)", depth * 1e3, wantDepth * 1e3);
        QVERIFY(std::abs(depth - wantDepth) < 0.02e-3);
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
    /// (n0/g)(cosh(g x/n0) - 1) - the ray equation by RK4. The same ray
    /// whatever the mesh: its optical path by RK4's own weights, its last
    /// step shortened to end on the block's face. (Its path summed by the
    /// trapezoid, its steps a third of the mesh's mean prism, and its last
    /// step cut along its chord, it was 1e-8 m off and moved with the mesh -
    /// by 6e-8 m from the block 1.1 mm wider in y - and a Linux build's
    /// mesh failed it.)
    void aGradedIndexBends()
    {
        const double n0 = 1.5, g = 20;   // 1/m
        for (const auto& [hmax, y0] : {std::pair{1.0, -5.0}, std::pair{1.0, -4.7}, std::pair{1.0, -6.1}, std::pair{0.97, -5.0}, std::pair{2.0, -5.0}}) {
        Model m = model3d(hmax);
        addBox(m, QStringLiteral("block"), 0, 10, y0, 5, -5, 5);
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
        // (Its optical path ∫ n ds: n cos θ = n0 along it, n = n0 cosh(g x/n0),
        // ds = cosh(g x/n0) dx.)
        const double opl = n0 * (x / 2 + n0 / (4 * g) * std::sinh(2 * g * x / n0));
        qInfo("hmax %g mm, the block from y %g mm: bent %.12g mm (catenary %.12g mm), its optical path %.12g mm (%.12g)", hmax, y0, got * 1e3, z * 1e3,
              global(sol, tag + QStringLiteral(".opl_end")) * 1e3, opl * 1e3);
        QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
        QVERIFY(std::abs(got - z) < 1e-11);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".opl_end")) - opl) < 1e-11);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".y_end"))) < 1e-12);
        }
        // The block in two, one medium in both - at x 5 mm, and at z 0.3 mm,
        // across n's gradient: the same catenary across the face between
        // them, n and its gradient there its own, one-sided where the other
        // side is not the domain. (n's gradient on the face by a point
        // either side, the one beyond nudged back in - from elsewhere on the
        // face, ∇n there wrong - the ray bent there.)
        for (bool acrossX : {true, false}) {
            Model m = model3d(1);
            if (acrossX) {
                addBox(m, QStringLiteral("a"), 0, 5, -5, 5, -5, 5);
                addBox(m, QStringLiteral("b"), 5, 10, -5, 5, -5, 5);
            } else {
                addBox(m, QStringLiteral("a"), 0, 10, -5, 5, -5, 0.3);
                addBox(m, QStringLiteral("b"), 0, 10, -5, 5, 0.3, 5);
            }
            addMaterial(m, QStringLiteral("Glass"), n0, {QStringLiteral("a"), QStringLiteral("b")});
            const QString tag = addRays(m);
            Node medium = m.make(QStringLiteral("rays/medium"));
            medium.props.insert(QStringLiteral("selection"), objects({QStringLiteral("a"), QStringLiteral("b")}));
            medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            medium.props.insert(QStringLiteral("n"), QStringLiteral("%1 + %2[1/m]*z").arg(num(n0), num(g)));
            m.add(tag, medium);
            addBeam(m, tag, triple(0.5, 0, 0), triple(1, 0, 0));
            addDetector(m, tag, QStringLiteral("end"), plane("x", 10));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double x = 9.5e-3, z = n0 / g * (std::cosh(g * x / n0) - 1);
            const double opl = n0 * (x / 2 + n0 / (4 * g) * std::sinh(2 * g * x / n0));
            const double got = global(sol, tag + QStringLiteral(".z_end")), gotOpl = global(sol, tag + QStringLiteral(".opl_end"));
            qInfo("in two at %s: bent %.12g mm (catenary %.12g mm), its optical path %.12g mm (%.12g)", acrossX ? "x 5 mm" : "z 0.3 mm", got * 1e3, z * 1e3,
                  gotOpl * 1e3, opl * 1e3);
            QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
            QVERIFY(std::abs(got - z) < 1e-11);
            QVERIFY(std::abs(gotOpl - opl) < 1e-11);
        }
    }

    /// n = 1.5 + 20 y/m, a ray along x bending in y on its catenary, past
    /// four small blocks of the same medium (the whole height), each one's
    /// corner toward the ray 1e-8 m beyond it at x 3, 4.5, 6 and 7.5 mm, its
    /// faces behind the corner: the ray passes them all. A step's chord on
    /// the curve's inner side, up to κh²/8 from it, one spanning a corner
    /// meets the block's floor, the curve does not, and no landing is found:
    /// the step taken again at half its length until its chord passes the
    /// corner too. (Cut along the chord, the ray was put on a face it never
    /// reached.)
    void aRayPassesACornerItsChordClips()
    {
        const double n0 = 1.5, g = 20, gap = 1e-8;   // 1/m, m
        auto catenary = [&](double x) { return n0 / g * (std::cosh(g * (x - 0.5e-3) / n0) - 1); };
        Model m = model3d(1);
        addBox(m, QStringLiteral("block"), 0, 10, -5, 5, -2, 2);
        QStringList all = {QStringLiteral("block")};
        for (double xc : {3.0, 4.5, 6.0, 7.5}) {
            const double yc = catenary(xc * 1e-3) * 1e3 + gap * 1e3;
            const QString name = QStringLiteral("o%1").arg(int(xc * 10));
            addBox(m, name, xc - 0.5, xc, yc, yc + 0.5, -2, 2);
            all << name;
        }
        addMaterial(m, QStringLiteral("Glass"), n0, all);
        const QString tag = addRays(m);
        Node medium = m.make(QStringLiteral("rays/medium"));
        medium.props.insert(QStringLiteral("selection"), objects(all));
        medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
        medium.props.insert(QStringLiteral("n"), QStringLiteral("%1 + %2[1/m]*y").arg(num(n0), num(g)));
        m.add(tag, medium);
        addBeam(m, tag, triple(0.5, 0, 0), triple(1, 0, 0));
        addDetector(m, tag, QStringLiteral("end"), plane("x", 10));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        const double x = 9.5e-3, y = catenary(10e-3), opl = n0 * (x / 2 + n0 / (4 * g) * std::sinh(2 * g * x / n0));
        const double got = global(sol, tag + QStringLiteral(".y_end")), gotOpl = global(sol, tag + QStringLiteral(".opl_end"));
        qInfo("past the corners: %g at the far face, bent %.12g mm (catenary %.12g mm), its optical path %.12g mm (%.12g)",
              global(sol, tag + QStringLiteral(".N_end")), got * 1e3, y * 1e3, gotOpl * 1e3, opl * 1e3);
        QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
        QVERIFY(std::abs(got - y) < 1e-11);
        QVERIFY(std::abs(gotOpl - opl) < 1e-11);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".z_end"))) < 1e-12);
    }

    /// aRayPassesACornerItsChordClips's corners 1e-9 m beyond the catenary:
    /// a step's chord, halved, still meets the floor - the step halved
    /// again, two or three times, until it passes. Then the medium in slabs,
    /// split 0.01, 0.03 or 0.04 mm past each corner, a face the curve does
    /// cross: a clipped step's landing rounds swing between the floor its
    /// chord meets and the split its extension does - found only where the
    /// step's own chord meets a face at its end, else taken again at half
    /// its length - and a halved step lands on the split. (The last of the
    /// swinging rounds taken as found, the ray was left short of both, as
    /// through the split: 4.7e-4 m off at the far face, or lost. At 0.01 mm
    /// a last step went past a face, its chord meeting one before its end:
    /// taken as found, the ray was put there along the chord, 3.4e-7 m
    /// off.) Within 1e-13 m: the RK4 steps' own error here 3e-15 m.
    void aRayPassesCornersNearerItsCurve()
    {
        const double n0 = 1.5, g = 20, gap = 1e-9;   // 1/m, m
        auto catenary = [&](double x) { return n0 / g * (std::cosh(g * (x - 0.5e-3) / n0) - 1); };
        const double corners[] = {3.0, 4.5, 6.0, 7.5};
        for (const auto& [split, hmax] : {std::pair{0.0, 1.0}, std::pair{0.04, 1.0}, std::pair{0.03, 1.5}, std::pair{0.03, 2.0}, std::pair{0.01, 1.0}}) {
            Model m = model3d(hmax);
            QStringList all;
            double from = 0;
            if (split > 0)
                for (double xc : corners) {
                    const QString name = QStringLiteral("s%1").arg(int(xc * 10));
                    addBox(m, name, from, xc + split, -5, 5, -2, 2);
                    all << name;
                    from = xc + split;
                }
            addBox(m, QStringLiteral("block"), from, 10, -5, 5, -2, 2);
            all << QStringLiteral("block");
            for (double xc : corners) {
                const double yc = catenary(xc * 1e-3) * 1e3 + gap * 1e3;
                const QString name = QStringLiteral("o%1").arg(int(xc * 10));
                addBox(m, name, xc - 0.5, xc, yc, yc + 0.5, -2, 2);
                all << name;
            }
            addMaterial(m, QStringLiteral("Glass"), n0, all);
            const QString tag = addRays(m);
            Node medium = m.make(QStringLiteral("rays/medium"));
            medium.props.insert(QStringLiteral("selection"), objects(all));
            medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            medium.props.insert(QStringLiteral("n"), QStringLiteral("%1 + %2[1/m]*y").arg(num(n0), num(g)));
            m.add(tag, medium);
            addBeam(m, tag, triple(0.5, 0, 0), triple(1, 0, 0));
            addDetector(m, tag, QStringLiteral("end"), plane("x", 10));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double x = 9.5e-3, y = catenary(10e-3), opl = n0 * (x / 2 + n0 / (4 * g) * std::sinh(2 * g * x / n0));
            const double got = global(sol, tag + QStringLiteral(".y_end")), gotOpl = global(sol, tag + QStringLiteral(".opl_end"));
            qInfo("split %g mm past each corner, hmax %g mm: %g at the far face, bent %.12g mm (catenary %.12g mm), its optical path %.12g mm (%.12g)",
                  split, hmax, global(sol, tag + QStringLiteral(".N_end")), got * 1e3, y * 1e3, gotOpl * 1e3, opl * 1e3);
            QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
            QVERIFY(std::abs(got - y) < 1e-13);
            QVERIFY(std::abs(gotOpl - opl) < 1e-13);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".z_end"))) < 1e-12);
        }
    }

    /// n = √(n0² + a z), n itself curved (n'' = -a²/4n³): a ray set off
    /// along x keeps n cos θ = n0 - the parabola z = a Δx²/(4 n0²), its
    /// optical path n0 Δx + a² Δx³/(12 n0³). The block whole, and in two at
    /// x 2 mm and at z 0.3 mm (across the gradient): n's gradient on the
    /// face one-sided where the other side is not the domain - to second
    /// order (to first, 2e-11 m off at the far face).
    void aCurvedGradedIndexAcrossSplits()
    {
        const double n0 = 1.5, a = 600;   // 1/m
        for (const char* split : {"none", "x", "z"}) {
            Model m = model3d(0.5);
            QStringList all;
            if (qstrcmp(split, "none") == 0) {
                addBox(m, QStringLiteral("b"), 0, 4, -2, 2, -1, 5);
                all = {QStringLiteral("b")};
            } else if (qstrcmp(split, "x") == 0) {
                addBox(m, QStringLiteral("a"), 0, 2, -2, 2, -1, 5);
                addBox(m, QStringLiteral("b"), 2, 4, -2, 2, -1, 5);
                all = {QStringLiteral("a"), QStringLiteral("b")};
            } else {
                addBox(m, QStringLiteral("a"), 0, 4, -2, 2, -1, 0.3);
                addBox(m, QStringLiteral("b"), 0, 4, -2, 2, 0.3, 5);
                all = {QStringLiteral("a"), QStringLiteral("b")};
            }
            addMaterial(m, QStringLiteral("Glass"), n0, all);
            const QString tag = addRays(m);
            Node medium = m.make(QStringLiteral("rays/medium"));
            medium.props.insert(QStringLiteral("selection"), objects(all));
            medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            medium.props.insert(QStringLiteral("n"), QStringLiteral("sqrt(2.25 + %1[1/m]*z)").arg(num(a)));
            m.add(tag, medium);
            addBeam(m, tag, triple(0.5, 0, 0), triple(1, 0, 0));
            addDetector(m, tag, QStringLiteral("end"), plane("x", 4));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            const double dx = 3.5e-3, z = a * dx * dx / (4 * n0 * n0), opl = n0 * dx + a * a * dx * dx * dx / (12 * n0 * n0 * n0);
            const double got = global(sol, tag + QStringLiteral(".z_end")), gotOpl = global(sol, tag + QStringLiteral(".opl_end"));
            qInfo("split %s: bent %.12g mm (parabola %.12g mm), its optical path %.12g mm (%.12g)", split, got * 1e3, z * 1e3, gotOpl * 1e3, opl * 1e3);
            QCOMPARE(global(sol, tag + QStringLiteral(".N_end")), 1.0);
            QVERIFY(std::abs(got - z) < 3e-12);
            QVERIFY(std::abs(gotOpl - opl) < 3e-12);
        }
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
        // (Evenly over the face's 6 by 4 mm: its rms about the middle
        // √((6² + 4²)/12).)
        const double rms = global(sol, tag + QStringLiteral(".rms_far")), want = std::sqrt((36.0 + 16.0) / 12) * 1e-3;
        qInfo("far: rms %.6g mm (evenly %.6g)", rms * 1e3, want * 1e3);
        QVERIFY(std::abs(rms - want) < 0.01 * want);
    }

    /// A Gaussian beam, waist 1 mm, cut at 2 mm: its spot's rms the truncated
    /// e^(-2r²/w²)'s, √(1/a - R² e^(-aR²)/(1 - e^(-aR²))), a = 2/w².
    void aGaussianBeamsSpot()
    {
        Model m = model3d(2);
        addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
        const QString tag = addRays(m);
        addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0), 2, 4000);
        for (Node& c : m.find(tag)->children)
            if (c.type == QLatin1String("rays/beam")) {
                c.props.insert(QStringLiteral("profile"), QStringLiteral("gaussian"));
                c.props.insert(QStringLiteral("waist"), QStringLiteral("1[mm]"));
            }
        addDetector(m, tag, QStringLiteral("screen"), plane("x", 10));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double a = 2.0, R2 = 4.0;   // (mm)
        const double want = std::sqrt(1 / a - R2 * std::exp(-a * R2) / (1 - std::exp(-a * R2))) * 1e-3;
        const double rms = global(sv.s(), tag + QStringLiteral(".rms_screen"));
        qInfo("a Gaussian beam's spot: rms %.7g mm (the truncated Gaussian's %.7g)", rms * 1e3, want * 1e3);
        QVERIFY(std::abs(rms - want) < 2e-4 * want);
        QVERIFY(std::abs(global(sv.s(), tag + QStringLiteral(".P_screen")) - 1) < 1e-12);
    }

    /// Two wavelengths through a dispersive slab at 30° (n = 1.5 + 0.004
    /// µm²/λ0²): each its own index - the screen's centroid the exits'
    /// power-weighted mean, its optical path too -, each the release's
    /// whole power.
    void eachWavelengthItsOwnIndex()
    {
        const double theta = 30 * M_PI / 180, c = std::cos(theta), s = std::sin(theta);
        Model m = model3d();
        addBox(m, QStringLiteral("air"), 0, 10, -20, 20, -20, 20);
        addBox(m, QStringLiteral("glass"), 3, 6, -20, 20, -20, 20);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air"), QStringLiteral("glass")});
        const QString tag = addRays(m, false);
        Node medium = m.make(QStringLiteral("rays/medium"));
        medium.props.insert(QStringLiteral("selection"), objects({QStringLiteral("glass")}));
        medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
        medium.props.insert(QStringLiteral("n"), QStringLiteral("1.5 + 0.004[um^2]/lambda0^2"));
        m.add(tag, medium);
        addBeam(m, tag, triple(1, 0, -10), triple(c, 0, s));
        for (Node& b : m.find(tag)->children)
            if (b.type == QLatin1String("rays/beam")) b.props.insert(QStringLiteral("lambda0"), QStringLiteral("0.5[um], 1[um]"));
        addDetector(m, tag, QStringLiteral("out"), plane("x", 10));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        double P = 0, Pz = 0, Popl = 0;
        for (double lam : {0.5, 1.0}) {
            const double n = 1.5 + 0.004 / (lam * lam);
            const double tt = std::asin(s / n);
            const auto [Rs, Rp] = fresnel(1, n, theta);
            const double through = 0.5 * ((1 - Rs) * (1 - Rs) + (1 - Rp) * (1 - Rp));
            const double z = -10e-3 + (6 * std::tan(theta) + 3 * std::tan(tt)) * 1e-3;
            const double opl = (6 / c + 3 * n / std::cos(tt)) * 1e-3;
            P += through;
            Pz += through * z;
            Popl += through * opl;
        }
        qInfo("two wavelengths: power in %.12g, out %.12g (%.12g), z %.12g mm (%.12g)", global(sol, tag + QStringLiteral(".Pin")),
              global(sol, tag + QStringLiteral(".P_out")), P, global(sol, tag + QStringLiteral(".z_out")) * 1e3, Pz / P * 1e3);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".Pin")) - 2) < 1e-12);
        QCOMPARE(global(sol, tag + QStringLiteral(".N_out")), 2.0);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_out")) - P) < 1e-12);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".z_out")) - Pz / P) < 1e-12);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".opl_out")) - Popl / P) < 1e-12);
        // (Its paths: each wavelength its own.)
        const std::vector<RayPath3> paths = rayPaths3(sol.fields().front());
        QCOMPARE(paths.size(), std::size_t(2));
        QVERIFY(std::abs(paths[0].lambda - paths[1].lambda) > 0.4e-6);
    }

    /// A block of a material whose κ is its own (no Medium Properties): its
    /// power absorbed Beer-Lambert's.
    void aMaterialsKappaAbsorbs()
    {
        const double L = 3e-3, lambda = 1e-6, alpha = 1 / L;
        Model m = model3d(1);
        addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
        addBox(m, QStringLiteral("block"), 3, 6, -5, 5, -5, 5);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
        addMaterial(m, QStringLiteral("Dark"), 1, {QStringLiteral("block")}, alpha * lambda / (4 * M_PI));
        const QString tag = addRays(m);
        addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const double pabs = global(sv.s(), tag + QStringLiteral(".Pabs"));
        qInfo("a material's kappa: absorbed %.12g (Beer-Lambert %.12g)", pabs, 1 - std::exp(-alpha * L));
        QVERIFY(std::abs(pabs - (1 - std::exp(-alpha * L))) < 1e-6);
    }

    /// A graded block (n = 1.5 + 20 z/m) between air on either side, entered
    /// along x at z = 0 and left at an angle, E along z: in at Fresnel's
    /// 0.96, its catenary, out at Fresnel's p transmittance there (E turned
    /// with the ray across the block, p still), on through the air as Snell
    /// says.
    void aGradedBlockEnteredAndLeft()
    {
        const double n0 = 1.5, g = 20, X = 9e-3;
        Model m = model3d(1);
        addBox(m, QStringLiteral("air"), 0, 12, -5, 5, -5, 5);
        addBox(m, QStringLiteral("block"), 1, 10, -5, 5, -5, 5);
        addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
        addMaterial(m, QStringLiteral("Glass"), n0, {QStringLiteral("block")});
        const QString tag = addRays(m, false);
        Node medium = m.make(QStringLiteral("rays/medium"));
        medium.props.insert(QStringLiteral("selection"), objects({QStringLiteral("block")}));
        medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
        medium.props.insert(QStringLiteral("n"), QStringLiteral("%1 + %2[1/m]*z").arg(num(n0), num(g)));
        m.add(tag, medium);
        addBeam(m, tag, triple(0.5, 0, 0), triple(1, 0, 0), 0, 1, triple(0, 0, 1));
        addDetector(m, tag, QStringLiteral("screen"), plane("x", 12));
        const Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        const Solution3& sol = sv.s();
        const double u = g * X / n0, ze = n0 / g * (std::cosh(u) - 1), ne = n0 * std::cosh(u);
        const double si = std::tanh(u), ci = 1 / std::cosh(u), st = ne * si, ct = std::sqrt(1 - st * st);
        const double rp = (1 * ci - ne * ct) / (1 * ci + ne * ct);
        const double in = 1 - std::pow((n0 - 1) / (n0 + 1), 2), want = in * (1 - rp * rp);
        const double zWant = ze + 2e-3 * st / ct;
        const double P = global(sol, tag + QStringLiteral(".P_screen")), z = global(sol, tag + QStringLiteral(".z_screen"));
        qInfo("a graded block entered and left: power %.9g (Fresnel's %.9g), z %.9g mm (%.9g), dop %.9g", P, want, z * 1e3, zWant * 1e3,
              global(sol, tag + QStringLiteral(".dop_screen")));
        QCOMPARE(global(sol, tag + QStringLiteral(".N_screen")), 1.0);
        QVERIFY(std::abs(P - want) < 1e-5);
        QVERIFY(std::abs(z - zWant) < 1e-3 * zWant);
        QVERIFY(std::abs(global(sol, tag + QStringLiteral(".dop_screen")) - 1) < 1e-9);
    }

    /// A detector that stops the rays across the middle (a face between
    /// two domains alike): nothing beyond it; one that lets them by: all of
    /// it beyond too.
    void aStoppingDetectorStops()
    {
        for (bool stopping : {true, false}) {
            Model m = model3d(2);
            addBox(m, QStringLiteral("a"), 0, 5, -5, 5, -5, 5);
            addBox(m, QStringLiteral("b"), 5, 10, -5, 5, -5, 5);
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("a"), QStringLiteral("b")});
            const QString tag = addRays(m);
            addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0), 2, 20);
            addDetector(m, tag, QStringLiteral("mid"), plane("x", 5), stopping);
            addDetector(m, tag, QStringLiteral("far"), plane("x", 10));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const Solution3& sol = sv.s();
            qInfo("a detector %s: mid %.12g W, far %.12g W", stopping ? "stopping" : "letting by", global(sol, tag + QStringLiteral(".P_mid")),
                  global(sol, tag + QStringLiteral(".P_far")));
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_mid")) - 1) < 1e-12);
            QCOMPARE(global(sol, tag + QStringLiteral(".N_far")), stopping ? 0.0 : 20.0);
            QVERIFY(std::abs(global(sol, tag + QStringLiteral(".P_far")) - (stopping ? 0.0 : 1.0)) < 1e-12);
        }
    }

    /// A ray up through air beside 50 thin plates - 100 levels - meets
    /// nothing but the top: not stopped by the most interactions (100),
    /// which counts what it is reflected or split at. Between two mirrors
    /// it is stopped after that many reflections.
    void manyLevelsDoNotStopARay()
    {
        {
            Model m = model3d(2);
            addBox(m, QStringLiteral("air"), 0, 10, 0, 10, 0, 102);
            QStringList plates;
            for (int k = 0; k < 50; ++k) {
                const QString name = QStringLiteral("plate%1").arg(k);
                addBox(m, name, 6, 9, 0, 10, 2 * k + 0.5, 2 * k + 1.5);
                plates << name;
            }
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
            addMaterial(m, QStringLiteral("Glass"), nGlass, plates);
            const QString tag = addRays(m);
            addBeam(m, tag, triple(2, 5, 0.2), triple(0, 0, 1));
            addDetector(m, tag, QStringLiteral("top"), plane("z", 102));
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            QVERIFY(sv.s().topology().levels.size() >= 100);
            const std::vector<RayPath3> paths = rayPaths3(sv.s().fields().front());
            QCOMPARE(paths.size(), std::size_t(1));
            qInfo("up beside 50 plates (%d levels): at the top %g ray, %.12g W; its path %d points, its end at z %.6g mm, status %d",
                  int(sv.s().topology().levels.size()), global(sv.s(), tag + QStringLiteral(".N_top")), global(sv.s(), tag + QStringLiteral(".P_top")),
                  int(paths[0].points.size()), paths[0].points.back()[2] * 1e3, paths[0].status);
            QCOMPARE(global(sv.s(), tag + QStringLiteral(".N_top")), 1.0);
            QVERIFY(std::abs(global(sv.s(), tag + QStringLiteral(".P_top")) - 1) < 1e-12);
        }
        {
            Model m = model3d(2);
            addBox(m, QStringLiteral("air"), 0, 10, -5, 5, -5, 5);
            addMaterial(m, QStringLiteral("Air"), 1, {QStringLiteral("air")});
            const QString tag = addRays(m);
            m.find(tag)->props.insert(QStringLiteral("maxinteractions"), 7);
            addBeam(m, tag, triple(5, 0, 0), triple(1, 0, 0));
            for (double x : {0.0, 10.0}) {
                Node mirror = m.make(QStringLiteral("rays/mirror"));
                mirror.props.insert(QStringLiteral("selection"), plane("x", x));
                mirror.props.insert(QStringLiteral("R"), QStringLiteral("1"));
                m.add(tag, mirror);
            }
            const Solved sv = solve(m);
            QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
            const std::vector<RayPath3> paths = rayPaths3(sv.s().fields().front());
            QCOMPARE(paths.size(), std::size_t(1));
            qInfo("between two mirrors, at most 7: %d points, status %d", int(paths[0].points.size()), paths[0].status);
            // (Its start and its 7 reflections.)
            QCOMPARE(int(paths[0].points.size()), 8);
            QCOMPARE(paths[0].status, 0);
        }
    }

    /// A snapshot's rays its own: two snapshots - the rays, then none -
    /// each selected gives back its own.
    void snapshotsKeepTheirRays()
    {
        QString tag;
        Model m = slabInAir(6, &tag, false);
        addBeam(m, tag, triple(1, 0, 0), triple(1, 0, 0));
        Solved sv = solve(m);
        QVERIFY2(sv.error.isEmpty(), qPrintable(sv.error));
        Solution3& sol = *sv.r.solution;
        const std::size_t traced = rayPaths3(sol.fields().front()).size();
        QVERIFY(traced > 0);
        sol.addSnapshot();
        sol.fields().front().extra.clear();
        sol.addSnapshot();
        sol.select(0);
        QCOMPARE(rayPaths3(sol.fields().front()).size(), traced);
        sol.select(1);
        QCOMPARE(rayPaths3(sol.fields().front()).size(), std::size_t(0));
        sol.select(0);
        QCOMPARE(rayPaths3(sol.fields().front()).size(), traced);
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
