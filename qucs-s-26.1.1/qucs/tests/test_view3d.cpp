/*
 * test_view3d.cpp - Multiphysics 3D's view: drawn by the CPU, and by the
 *                   GPU - the same picture, a turn of the camera no buffers
 *                   made again; a curved face's light smooth, its edges
 *                   kept; the perspective's near parts larger; see-through
 *                   triangles blended back to front, clicked through
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * The GPU's tests need a window system's GPU (Qt's RHI): skipped on the
 * offscreen platform the suite runs on (QT_QPA_PLATFORM=cocoa, xcb or windows
 * runs them, a window shown a moment). QUCS_VIEW_SAVE=<folder>: the GPU's
 * and the CPU's pictures there. QUCS_VIEW_BENCH=1: a frame's time on each.
 */
#include "view3d.h"
#include "gpurendering.h"

#include "isolated_settings.h"

#include <QActionEvent>
#include <QContextMenuEvent>
#include <QElapsedTimer>
#include <QMenu>
#include <QRhiWidget>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <algorithm>
#include <cmath>

using qucs_s::fem::Box3;
using qucs_s::fem::Vec3;

namespace {

QRhiWidget* canvasOf(View3D& view) { return view.findChild<QRhiWidget*>(QStringLiteral("view3dCanvas")); }

/// Of two pictures, the share of pixels apart by more than \a by in a channel.
double differing(const QImage& a, const QImage& b, int by)
{
    const QImage x = a.convertToFormat(QImage::Format_RGB32), y = b.convertToFormat(QImage::Format_RGB32).scaled(x.size());
    qint64 off = 0;
    for (int j = 0; j < x.height(); ++j)
        for (int i = 0; i < x.width(); ++i) {
            const QRgb p = x.pixel(i, j), q = y.pixel(i, j);
            if (std::abs(qRed(p) - qRed(q)) > by || std::abs(qGreen(p) - qGreen(q)) > by || std::abs(qBlue(p) - qBlue(q)) > by) ++off;
        }
    return double(off) / (double(x.width()) * x.height());
}

/// The same, of the pixels where \a a is smooth - its 5 by 5 round each
/// within 12 of it in each channel: the faces and the field, not the edges
/// and lines, whose antialiasing the two draw differently.
double differingInside(const QImage& a, const QImage& b, int by)
{
    const QImage x = a.convertToFormat(QImage::Format_RGB32), y = b.convertToFormat(QImage::Format_RGB32).scaled(x.size());
    qint64 off = 0, inside = 0;
    for (int j = 2; j + 2 < x.height(); ++j)
        for (int i = 2; i + 2 < x.width(); ++i) {
            const QRgb p = x.pixel(i, j);
            bool smooth = true;
            for (int dj = -2; dj <= 2 && smooth; ++dj)
                for (int di = -2; di <= 2 && smooth; ++di) {
                    const QRgb r = x.pixel(i + di, j + dj);
                    smooth = std::abs(qRed(p) - qRed(r)) <= 12 && std::abs(qGreen(p) - qGreen(r)) <= 12 && std::abs(qBlue(p) - qBlue(r)) <= 12;
                }
            if (!smooth) continue;
            ++inside;
            const QRgb q = y.pixel(i, j);
            if (std::abs(qRed(p) - qRed(q)) > by || std::abs(qGreen(p) - qGreen(q)) > by || std::abs(qBlue(p) - qBlue(q)) > by) ++off;
        }
    return inside > 0 ? double(off) / double(inside) : 1;
}

/// A box's six faces (two triangles each, a colour a face), its twelve
/// edges, its corners' dots; on its top a field over an n by n grid (each
/// corner its colour, blended); \a cells of the grid its mesh's lines.
View3D::Scene boxScene(int n)
{
    View3D::Scene s;
    const double x0 = 0, x1 = 2, y0 = 0, y1 = 1, z0 = 0, z1 = 0.6;
    const Vec3 c[8] = {{x0, y0, z0}, {x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0}, {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}};
    const int faces[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}};
    const QColor colors[6] = {QColor(180, 180, 190), QColor(120, 160, 220), QColor(220, 140, 90), QColor(140, 200, 120), QColor(200, 200, 90), QColor(170, 120, 200)};
    for (int f = 0; f < 6; ++f) {
        View3D::Triangle a, b;
        a.p = {c[faces[f][0]], c[faces[f][1]], c[faces[f][2]]};
        b.p = {c[faces[f][0]], c[faces[f][2]], c[faces[f][3]]};
        a.color = b.color = colors[f];
        a.id = b.id = f;
        s.triangles.push_back(a);
        s.triangles.push_back(b);
    }
    // A field just above the top: x a hue, y its brightness.
    auto field = [](const Vec3& p) { return QColor::fromHsvF(std::fmod(0.7 * p.x / 2, 1.0), 0.8, 0.5 + 0.5 * p.y); };
    const double z = z1 + 0.05;
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const Vec3 p00{x1 * i / n, y1 * j / n, z}, p10{x1 * (i + 1) / n, y1 * j / n, z}, p11{x1 * (i + 1) / n, y1 * (j + 1) / n, z},
                p01{x1 * i / n, y1 * (j + 1) / n, z};
            for (const auto& tri : {std::array<Vec3, 3>{p00, p10, p11}, std::array<Vec3, 3>{p00, p11, p01}}) {
                View3D::Triangle t;
                t.p = tri;
                t.shaded = true;
                t.colors = {field(tri[0]), field(tri[1]), field(tri[2])};
                t.id = 100;
                s.triangles.push_back(t);
            }
            View3D::Line l;
            l.a = p00;
            l.b = p10;
            l.color = QColor(30, 30, 30);
            s.lines.push_back(l);
        }
    const int edges[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6}, {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
    for (const auto& e : edges) {
        View3D::Line l;
        l.a = c[e[0]];
        l.b = c[e[1]];
        l.color = Qt::black;
        l.width = 2;
        s.lines.push_back(l);
    }
    for (const Vec3& p : c) {
        View3D::Dot d;
        d.p = p;
        d.color = QColor(214, 48, 49);
        d.radius = 3;
        s.dots.push_back(d);
    }
    return s;
}

/// A cylinder along z of \a sides flat sides, its two caps, all of one id
/// (\a id): a curved face's triangles and two flat ones round it.
View3D::Scene cylinderScene(int sides, int id = 7)
{
    View3D::Scene s;
    const double r = 1, z0 = -1, z1 = 1;
    for (int i = 0; i < sides; ++i) {
        const double a = 2 * M_PI * i / sides, b = 2 * M_PI * (i + 1) / sides;   // (the last side's end a hair from the first's start)
        const Vec3 p0{r * std::cos(a), r * std::sin(a), z0}, p1{r * std::cos(b), r * std::sin(b), z0};
        const Vec3 q0{p0.x, p0.y, z1}, q1{p1.x, p1.y, z1};
        for (const auto& tri : {std::array<Vec3, 3>{p0, p1, q1}, std::array<Vec3, 3>{p0, q1, q0}, std::array<Vec3, 3>{Vec3{0, 0, z1}, q0, q1},
                                std::array<Vec3, 3>{Vec3{0, 0, z0}, p1, p0}}) {
            View3D::Triangle t;
            t.p = tri;
            t.color = QColor(170, 170, 180);
            t.id = id;
            s.triangles.push_back(t);
        }
    }
    return s;
}

/// A square of \a color across x and z at \a y, from \a z0 to \a z0 + 1 and x
/// -1 to 1, its id \a id; see-through by \a opacity.
void addSquare(View3D::Scene& s, double y, double z0, const QColor& color, int id, float opacity = 1)
{
    const Vec3 a{-1, y, z0}, b{1, y, z0}, c{1, y, z0 + 1}, d{-1, y, z0 + 1};
    for (const auto& tri : {std::array<Vec3, 3>{a, b, c}, std::array<Vec3, 3>{a, c, d}}) {
        View3D::Triangle t;
        t.p = tri;
        t.color = color;
        t.id = id;
        t.opacity = opacity;
        s.triangles.push_back(t);
    }
}

/// Two see-through squares one behind the other, across x and z, seen from
/// the front: blue at y -1, green at y 1, each \a opacity; in the scene's
/// order front first, or (\a reversed) behind first.
View3D::Scene layeredScene(bool reversed, float opacity = 0.5f)
{
    View3D::Scene s;
    addSquare(s, -1, -0.5, QColor(40, 60, 230), 1, opacity);
    addSquare(s, 1, -0.5, QColor(40, 200, 60), 2, opacity);
    if (reversed) std::reverse(s.triangles.begin(), s.triangles.end());
    return s;
}

/// Whether two colours are within \a by in each channel.
bool near(QRgb a, QRgb b, int by)
{
    return std::abs(qRed(a) - qRed(b)) <= by && std::abs(qGreen(a) - qGreen(b)) <= by && std::abs(qBlue(a) - qBlue(b)) <= by;
}

QString rgbText(QRgb c)
{
    return QStringLiteral("(%1, %2, %3)").arg(qRed(c)).arg(qGreen(c)).arg(qBlue(c));
}

/// How many pixels of \a image are \a color's, each channel within 40.
int pixelsOf(const QImage& image, QRgb color)
{
    int n = 0;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x) n += near(image.pixel(x, y), color, 40);
    return n;
}

/// The box round \a image's pixels of \a color, each channel within 40.
QRect boxOf(const QImage& image, QRgb color)
{
    QRect r;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
            if (near(image.pixel(x, y), color, 40)) r |= QRect(x, y, 1, 1);
    return r;
}

/// How many pixels of row \a y are not the background's.
int widthAt(const QImage& image, int y, QRgb background)
{
    int n = 0;
    for (int x = 0; x < image.width(); ++x) n += (image.pixel(x, y) & 0xffffff) != (background & 0xffffff);
    return n;
}

} // namespace

class TestView3D : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath(QStringLiteral("settings")));
    }

    // Its setting: a key of its own (Settings… > Viewers, Multiphysics 3D >
    // Settings…, the view's menu), the CPU's unless chosen; a view told when
    // it changes. Without a GPU (the offscreen platform) the CPU draws,
    // asked for one or not.
    void itsSetting()
    {
        using qucs_s::gpu::Viewer;
        QCOMPARE(qucs_s::gpu::settingKey(Viewer::Multiphysics3D), QStringLiteral("Viewers/multiphysics3dGpu"));
        QCOMPARE(qucs_s::gpu::viewerName(Viewer::Multiphysics3D), QStringLiteral("Multiphysics 3D view"));
        QVERIFY(!qucs_s::gpu::wanted(Viewer::Multiphysics3D));
        if (View3D::gpuAvailable()) QSKIP("a GPU here: theGpuDrawsAsTheCpu");
        View3D view;
        view.setScene(boxScene(4), true);
        qucs_s::gpu::setWanted(Viewer::Multiphysics3D, true);
        QVERIFY(qucs_s::gpu::wanted(Viewer::Multiphysics3D));
        QVERIFY(!view.gpu());
        QVERIFY(canvasOf(view) == nullptr);
        QCOMPARE(view.gpuFrames(), 0);
        View3D other;
        QVERIFY(!other.gpu());
        qucs_s::gpu::setWanted(Viewer::Multiphysics3D, false);
        QVERIFY(!view.gpu());
        // (The CPU's picture: the box drawn, not the background alone.)
        view.resize(320, 240);
        view.fit();
        const QImage cpu = view.picture();
        const QColor background = view.palette().color(QPalette::Base);
        QVERIFY(cpu.pixelColor(160, 120) != background);
    }

    // QUCS_GPU=0: the CPU draws whatever asks for the GPU - the setting, the
    // view's own menu -; the menu's item, "Draw with the GPU", unchecked and
    // off.
    void qucsGpu0KeepsTheCpu()
    {
        qputenv("QUCS_GPU", "0");
        struct Unset {
            ~Unset()
            {
                qunsetenv("QUCS_GPU");
                qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Multiphysics3D, false);
            }
        } unset;
        QVERIFY(!View3D::gpuAvailable());
        View3D view;
        view.setScene(boxScene(4), true);
        view.resize(300, 200);
        view.show();
        (void)QTest::qWaitForWindowExposed(&view, 1000);
        view.setGpu(true);
        QVERIFY(!view.gpu());
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Multiphysics3D, true);
        QVERIFY(!view.gpu());
        QVERIFY(canvasOf(view) == nullptr);
        bool seen = false;
        struct Watch : QObject {
            bool* seen;
            explicit Watch(bool* s) : seen(s) {}
            bool eventFilter(QObject* o, QEvent* e) override
            {
                if (e->type() == QEvent::ChildAdded) {
                    static_cast<QChildEvent*>(e)->child()->installEventFilter(this);
                } else if (e->type() == QEvent::ActionAdded || e->type() == QEvent::ActionChanged) {
                    const QAction* a = static_cast<QActionEvent*>(e)->action();
                    if (a->text() == QLatin1String("Draw with the GPU")) *seen = a->isCheckable() && !a->isChecked() && !a->isEnabled();
                    QTimer::singleShot(0, o, [o] {
                        if (auto* menu = qobject_cast<QMenu*>(o)) menu->close();
                    });
                }
                return false;
            }
        } watch(&seen);
        view.installEventFilter(&watch);
        QContextMenuEvent e(QContextMenuEvent::Mouse, QPoint(20, 20), view.mapToGlobal(QPoint(20, 20)));
        QCoreApplication::sendEvent(&view, &e);
        view.removeEventFilter(&watch);
        QVERIFY(seen);
        QVERIFY(!view.gpu());
    }

    // A curved face's triangles lit smooth: its corners' normals the
    // surface's (radial, within a degree, with 48 sides), a cap's kept flat
    // (90° from the sides: an edge, not smoothed across, though of the same
    // id), a scene of an id a side faceted; seen from the front, across its
    // middle no step of light at a side's edge as large as the faceted's;
    // from the top, its cap's light the same across it.
    void curvedFacesLitSmooth()
    {
        View3D view;
        view.resize(400, 300);
        view.setScene(cylinderScene(48), true);
        const auto& normals = view.normals();
        QCOMPARE(normals.size(), view.scene().triangles.size());
        double worstSide = 1, worstCap = 1;
        for (std::size_t i = 0; i < normals.size(); ++i) {
            const auto& t = view.scene().triangles[i];
            for (int k = 0; k < 3; ++k) {
                const Vec3& p = t.p[std::size_t(k)];
                const Vec3& n = normals[i][std::size_t(k)];
                if (i % 4 < 2) worstSide = std::min(worstSide, n.dot(Vec3{p.x, p.y, 0}.normalized()));
                else worstCap = std::min(worstCap, std::abs(n.z));
            }
        }
        QVERIFY(worstSide > std::cos(M_PI / 180));
        QCOMPARE(worstCap, 1.0);
        View3D::Scene faceted = cylinderScene(48);
        for (std::size_t i = 0; i < faceted.triangles.size(); ++i) faceted.triangles[i].id = int(i / 4);
        View3D flat;
        flat.resize(400, 300);
        flat.setScene(faceted, true);
        QVERIFY(std::abs(flat.normals()[0][0].dot(flat.normals()[0][1]) - 1) < 1e-12);
        QVERIFY(flat.normals()[0][0].dot(view.normals()[0][0]) < std::cos(M_PI / 180));
        // (Its pictures: the largest change of light from a pixel to the
        // next across the side's middle 70 %, away from its outline.)
        const QRgb background = view.palette().color(QPalette::Base).rgb();
        auto largestStep = [background](const QImage& image) {
            const int y = image.height() / 2;
            int x0 = image.width(), x1 = -1;
            for (int x = 0; x < image.width(); ++x)
                if ((image.pixel(x, y) & 0xffffff) != (background & 0xffffff)) {
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                }
            const int from = x0 + (x1 - x0) * 15 / 100, to = x1 - (x1 - x0) * 15 / 100;
            int largest = 0;
            for (int x = from + 1; x <= to; ++x) {
                const QRgb p = image.pixel(x, y), q = image.pixel(x - 1, y);
                largest = std::max(largest, std::abs(qRed(p) + qGreen(p) + qBlue(p) - qRed(q) - qGreen(q) - qBlue(q)));
            }
            return largest;
        };
        view.viewFrom(View3D::Preset::Front);
        flat.viewFrom(View3D::Preset::Front);
        const int a = largestStep(view.picture()), b = largestStep(flat.picture());
        qInfo("largest step across the cylinder: %d smooth, %d faceted", a, b);
        QVERIFY(2 * a < b);
        view.viewFrom(View3D::Preset::Top);
        const QImage top = view.picture();
        QCOMPARE(top.pixel(200, 150), top.pixel(200 + 40, 150 + 30));
    }

    // A part a model of 1e30 µm made, in a view framed on a part of a few:
    // its triangles, lines and dots far off the picture left out, the near
    // part drawn as before. Their pixels were cast to an int at -4.8e30
    // (UBSan) - and not a number, NaN.
    void aPartFarOffThePictureIsLeftOut()
    {
        View3D view;
        view.resize(400, 300);
        view.setScene(boxScene(2), true);
        const QImage before = view.picture();
        View3D::Scene s = boxScene(2);
        const double far = 1e30, nan = std::numeric_limits<double>::quiet_NaN();
        for (const Vec3& at : {Vec3{far, far, 0}, Vec3{-far, 0, far}, Vec3{nan, 0, 0}}) {
            View3D::Triangle t;
            t.p = {at, at + Vec3{far, 0, 0}, at + Vec3{0, far, far}};
            t.color = QColor(200, 30, 30);
            s.triangles.push_back(t);
            View3D::Triangle small = t;
            small.p = {at, at + Vec3{1, 0, 0}, at + Vec3{0, 1, 0}};
            small.opacity = 0.5;
            s.triangles.push_back(small);
            s.lines.push_back({at, at + Vec3{1, 1, 1}, QColor(30, 200, 30), 1, -1});
            s.lines.push_back({Vec3{1, 0.5, 0.3}, at, QColor(30, 200, 30), 1, -1});
            s.dots.push_back({at, QColor(30, 30, 200), 2, -1});
        }
        s.bounds = boxScene(2).bounds;
        view.setScene(s, false);
        const QImage after = view.picture();
        QVERIFY(!after.isNull());
        QCOMPARE(after.pixel(200, 150), before.pixel(200, 150));
    }

    // Perspective: the eye at 1.75 diagonals, near parts larger - a square
    // in front a third wider than one as wide behind it, seen from the
    // front, where orthographic they are as wide -; Fit keeps all in view;
    // its own menu's Perspective sets it, said.
    void perspective()
    {
        View3D view;
        view.resize(400, 300);
        View3D::Scene s;
        addSquare(s, -1, 0, QColor(220, 60, 60), 1);    // near, above
        addSquare(s, 1, -1, QColor(60, 60, 220), 2);    // far, below
        view.setScene(s, true);
        view.viewFrom(View3D::Preset::Front);
        const QRgb background = view.palette().color(QPalette::Base).rgb();
        QImage ortho = view.picture();
        const int nearRow = 150 - 40, farRow = 150 + 40;
        QCOMPARE(widthAt(ortho, nearRow, background), widthAt(ortho, farRow, background));
        QSignalSpy said(&view, &View3D::perspectiveChanged);
        view.setPerspective(true);
        QCOMPARE(said.count(), 1);
        QVERIFY(view.perspective());
        view.fit();
        const QImage persp = view.picture();
        const int nearWidth = widthAt(persp, nearRow, background), farWidth = widthAt(persp, farRow, background);
        qInfo("in perspective: %d pixels wide near, %d far", nearWidth, farWidth);
        QVERIFY(nearWidth > 1.3 * farWidth);
        // (Fit: nothing at the picture's border.)
        for (int x = 0; x < persp.width(); ++x) {
            QCOMPARE(persp.pixel(x, 0) & 0xffffff, background & 0xffffff);
            QCOMPARE(persp.pixel(x, persp.height() - 1) & 0xffffff, background & 0xffffff);
        }
        // Its menu: Perspective, checked; unchecked, it is off.
        QContextMenuEvent e(QContextMenuEvent::Mouse, QPoint(20, 20), view.mapToGlobal(QPoint(20, 20)));
        QCoreApplication::sendEvent(&view, &e);
        QMenu* menu = view.findChild<QMenu*>();
        QVERIFY(menu != nullptr);
        QAction* item = nullptr;
        for (QAction* a : menu->actions())
            if (a->text() == QLatin1String("Perspective")) item = a;
        QVERIFY(item && item->isCheckable() && item->isChecked());
        item->trigger();
        menu->close();
        QVERIFY(!view.perspective());
        QCOMPARE(said.count(), 2);
    }

    // See-through triangles: an opaque square seen through one in front,
    // blended by its opacity (each channel within 2 of opacity × front +
    // the rest × behind's lit colour); the same whatever their order in
    // the scene (drawn farthest first); a click through it the square
    // behind's, beside it - on the see-through one alone - its own; an
    // opacity of 1 hides what is behind.
    void seeThrough()
    {
        auto picture = [](const View3D::Scene& s, View3D* keep = nullptr) {
            View3D view;
            View3D& v = keep ? *keep : view;
            v.resize(400, 300);
            v.setScene(s, true);
            v.viewFrom(View3D::Preset::Front);
            return v.picture();
        };
        View3D::Scene behind, front;
        addSquare(behind, 1, 0, QColor(220, 40, 40), 1);
        addSquare(front, -1, -0.5, QColor(40, 40, 220), 2);
        // (Each alone: their lit colours.)
        View3D::Scene both = behind;
        for (View3D::Triangle t : front.triangles) {
            t.opacity = 0.4f;
            both.triangles.push_back(t);
        }
        View3D::Scene reversed;
        reversed.triangles.assign(both.triangles.rbegin(), both.triangles.rend());
        View3D view;
        const QImage blended = picture(both, &view);
        QCOMPARE(picture(reversed), blended);
        // A pixel where both are: the front's 0.4 over the behind's.
        const int x = 200, y = 150;
        const QImage a = picture(behind), b = picture(front);
        const QRgb pa = a.pixel(x, y), pb = b.pixel(x, y), pc = blended.pixel(x, y);
        const std::array<int (*)(QRgb), 3> channels{[](QRgb v) { return qRed(v); }, [](QRgb v) { return qGreen(v); },
                                                    [](QRgb v) { return qBlue(v); }};
        for (auto ch : channels)
            QVERIFY2(std::abs(ch(pc) - (0.4 * ch(pb) + 0.6 * ch(pa))) <= 2,
                     qPrintable(QStringLiteral("%1 %2 %3").arg(ch(pa)).arg(ch(pb)).arg(ch(pc))));
        // Clicked through it; beside, on it alone, its own.
        QCOMPARE(view.idAt(QPoint(x, y)), 1);
        bool found = false;
        for (int yy = 0; yy < 300 && !found; ++yy)
            if (view.idAt(QPoint(x, yy)) == 2) found = true;
        QVERIFY(found);
        // Opaque: the behind one hidden.
        View3D::Scene solid = behind;
        for (const View3D::Triangle& t : front.triangles) solid.triangles.push_back(t);
        QCOMPARE(picture(solid).pixel(x, y), b.pixel(x, y));
    }

    // Two see-through layers over each other: the farther drawn first - the
    // pixel as the formula has it, opacity × the front's lit colour over the
    // rest × (opacity × the back's over the background), within 2 -, the
    // same in either order in the scene; drawn nearest first, it would be
    // the back's over the front's.
    void seeThroughLayersFarthestFirst()
    {
        auto pictureOf = [](const View3D::Scene& s) {
            View3D v;
            v.resize(400, 300);
            v.setScene(s, true);
            v.viewFrom(View3D::Preset::Front);
            return v.picture();
        };
        View3D::Scene front, back;
        addSquare(front, -1, -0.5, QColor(40, 60, 230), 1);
        addSquare(back, 1, -0.5, QColor(40, 200, 60), 2);
        const int x = 200, y = 150;
        const QRgb f = pictureOf(front).pixel(x, y), b = pictureOf(back).pixel(x, y);
        const QRgb bg = View3D().palette().color(QPalette::Base).rgb();
        auto over = [](QRgb top, QRgb under, double a) {
            auto mix = [a](int t, int u) { return int(std::lround(a * t + (1 - a) * u)); };
            return qRgb(mix(qRed(top), qRed(under)), mix(qGreen(top), qGreen(under)), mix(qBlue(top), qBlue(under)));
        };
        const QRgb expected = over(f, over(b, bg, 0.5), 0.5), wrong = over(b, over(f, bg, 0.5), 0.5);
        QVERIFY(!near(expected, wrong, 10));
        for (bool reversed : {false, true}) {
            const QRgb got = pictureOf(layeredScene(reversed)).pixel(x, y);
            QVERIFY2(near(got, expected, 2), qPrintable(QStringLiteral("%1 against %2").arg(rgbText(got), rgbText(expected))));
        }
    }

    // In perspective what is blended across a triangle is weighed by 1 / its
    // distance: a floor going away from the eye, its colour from red near to
    // blue far, drawn as two triangles as it is drawn as 64 strips (each
    // strip's corners their own colours) - within 4 of it at all but 0.5 %
    // of its smooth pixels; blended as the picture is, the middle of it
    // tens apart.
    void perspectiveBlendsByDistance()
    {
        auto floor = [](int strips) {
            View3D::Scene s;
            auto colorAt = [](double u) { return QColor::fromRgbF(1 - u, 0.1, u); };
            for (int i = 0; i < strips; ++i) {
                const double u0 = double(i) / strips, u1 = double(i + 1) / strips, y0 = -1 + 4 * u0, y1 = -1 + 4 * u1;
                const Vec3 a{-1, y0, 0}, b{1, y0, 0}, c{1, y1, 0}, d{-1, y1, 0};
                for (const auto& [tri, us] : {std::pair{std::array<Vec3, 3>{a, b, c}, std::array<double, 3>{u0, u0, u1}},
                                              std::pair{std::array<Vec3, 3>{a, c, d}, std::array<double, 3>{u0, u1, u1}}}) {
                    View3D::Triangle t;
                    t.p = tri;
                    t.shaded = true;
                    t.colors = {colorAt(us[0]), colorAt(us[1]), colorAt(us[2])};
                    s.triangles.push_back(t);
                }
            }
            return s;
        };
        auto pictureOf = [](const View3D::Scene& s) {
            View3D v;
            v.resize(400, 300);
            v.setScene(s, true);
            v.setDirection(-90, 25);
            v.setPerspective(true);
            v.fit();
            return v.picture();
        };
        const QImage whole = pictureOf(floor(1)), strips = pictureOf(floor(64));
        const double apart = differingInside(strips, whole, 4);
        qInfo("the floor as two triangles: %.3f %% of its smooth pixels more than 4 from it as strips", 100 * apart);
        QVERIFY(apart < 0.005);
    }

    // In perspective a line on a face, and a dot, drawn toward the eye as
    // orthographic: a tilted face's line across it shown at all but 5 % of
    // the pixels it has alone, its dot all of them.
    void linesOnFacesShowInPerspective()
    {
        const QRgb lineColor = qRgb(250, 0, 250), dotColor = qRgb(0, 230, 230);
        auto sceneOf = [&](bool withFace) {
            View3D::Scene s;
            // A face tilted about x: y = z.
            const Vec3 a{-1, -1, -1}, b{1, -1, -1}, c{1, 1, 1}, d{-1, 1, 1};
            if (withFace)
                for (const auto& tri : {std::array<Vec3, 3>{a, b, c}, std::array<Vec3, 3>{a, c, d}}) {
                    View3D::Triangle t;
                    t.p = tri;
                    t.color = QColor(150, 150, 150);
                    s.triangles.push_back(t);
                }
            View3D::Line l;
            l.a = Vec3{-0.9, -0.3, -0.3};
            l.b = Vec3{0.9, 0.4, 0.4};
            l.color = QColor::fromRgb(lineColor);
            s.lines.push_back(l);
            View3D::Dot dot;
            dot.p = Vec3{0.2, 0.6, 0.6};
            dot.color = QColor::fromRgb(dotColor);
            dot.radius = 3;
            s.dots.push_back(dot);
            s.bounds.add(a);
            s.bounds.add(c);
            return s;
        };
        auto pictureOf = [](const View3D::Scene& s) {
            View3D v;
            v.resize(400, 300);
            v.setScene(s, true);
            v.setDirection(-70, 20);
            v.setPerspective(true);
            v.fit();
            return v.picture();
        };
        const QImage alone = pictureOf(sceneOf(false)), on = pictureOf(sceneOf(true));
        const int lineAlone = pixelsOf(alone, lineColor), lineOn = pixelsOf(on, lineColor);
        const int dotAlone = pixelsOf(alone, dotColor), dotOn = pixelsOf(on, dotColor);
        qInfo("on the face: the line %d of its %d pixels, the dot %d of %d", lineOn, lineAlone, dotOn, dotAlone);
        QVERIFY(lineAlone > 100 && dotAlone > 10);
        QVERIFY(lineOn >= 0.95 * lineAlone);
        QCOMPARE(dotOn, dotAlone);
    }

    // Fit in perspective centres what is drawn, its near corners larger: an
    // elongated box from a corner, its margins left and right, top and
    // bottom, within 2 pixels of each other (the axes' corner left out).
    void perspectiveFitCentred()
    {
        View3D view;
        view.resize(400, 300);
        View3D::Scene s = boxScene(1);
        for (View3D::Triangle& t : s.triangles)
            for (Vec3& p : t.p) p = Vec3{p.x * 2, p.y, p.z};
        s.lines.clear();
        s.dots.clear();
        view.setScene(s, true);
        view.setDirection(-20, 35);
        view.setPerspective(true);
        view.fit();
        const QImage image = view.picture();
        const QRgb background = view.palette().color(QPalette::Base).rgb();
        int x0 = image.width(), x1 = -1, y0 = image.height(), y1 = -1;
        for (int y = 0; y < image.height(); ++y)
            for (int x = 0; x < image.width(); ++x) {
                if (x < 100 && y > image.height() - 100) continue;
                if ((image.pixel(x, y) & 0xffffff) == (background & 0xffffff)) continue;
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
            }
        const int left = x0, right = image.width() - 1 - x1, top = y0, bottom = image.height() - 1 - y1;
        qInfo("margins: left %d, right %d, top %d, bottom %d", left, right, top, bottom);
        QVERIFY(std::abs(left - right) <= 2);
        QVERIFY(std::abs(top - bottom) <= 2);
    }

    // Its words over the picture: two legends one under the other, each its
    // own colours; the Cut's words at the bottom, beside the axes - nothing
    // above the first legend's title, where they were drawn over it.
    void overlayLegendsAndCut()
    {
        View3D view;
        view.resize(400, 300);
        view.setScene(View3D::Scene{}, true);
        View3D::Legend legend;
        legend.title = QStringLiteral("T (K)");
        legend.low = QStringLiteral("1");
        legend.high = QStringLiteral("2");
        legend.table = std::vector<QRgb>(8, qRgb(230, 20, 20));
        legend.shown = true;
        View3D::Legend lines = legend;
        lines.title = QStringLiteral("|q| (W/m²)");
        lines.table = std::vector<QRgb>(8, qRgb(20, 20, 230));
        legend.more.push_back(lines);
        view.setLegend(legend);
        view.setClip(1, 0.5);
        const QImage image = view.picture();
        const QRgb background = view.palette().color(QPalette::Base).rgb() & 0xffffff;
        auto inked = [&image, background](int x0, int y0, int x1, int y1) {
            int n = 0;
            for (int y = std::max(0, y0); y < std::min(image.height(), y1); ++y)
                for (int x = std::max(0, x0); x < std::min(image.width(), x1); ++x) n += (image.pixel(x, y) & 0xffffff) != background;
            return n;
        };
        // (The bars: 40 to 118 and 152 to 230 of 300 high, at 14 from the right
        // edge's 30.)
        const QColor upper = image.pixelColor(view.width() - 23, 80), lower = image.pixelColor(view.width() - 23, 190);
        QVERIFY2(upper.red() > 200 && upper.blue() < 60, qPrintable(upper.name()));
        QVERIFY2(lower.blue() > 200 && lower.red() < 60, qPrintable(lower.name()));
        QVERIFY2(inked(0, 0, view.width(), 16) == 0, qPrintable(QString::number(inked(0, 0, view.width(), 16))));
        QVERIFY(inked(84, view.height() - 30, view.width() / 2, view.height() - 12) > 20);
    }

    // The GPU draws what the CPU draws: a box's faces, a field's blended
    // colours over its top, the mesh's and the box's edges, its corners'
    // dots, the axes and the cut's words over them - from the corner, the
    // top and the front, and cut half away - their pictures alike but for
    // the edges' and lines' antialiasing (the GPU's 4 samples a pixel, the
    // CPU's none: under 4 % of the pixels more than 40 apart in a channel,
    // the most where the mesh's lines fill the view), and where the CPU's is
    // smooth - the faces, their light, the field's colours - the same to
    // 0.2 % of those pixels; turned, panned and zoomed, the GPU's frames and no
    // buffers made again; a new scene its buffers once; told so, the CPU
    // again, and a view made after drawn by it.
    void theGpuDrawsAsTheCpu()
    {
        if (!View3D::gpuAvailable()) QSKIP("no GPU backend here (the offscreen platform)");
        struct Off {
            ~Off() { qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Multiphysics3D, false); }
        } off;
        View3D view;
        view.setGpu(true);
        QVERIFY(view.gpu());
        view.resize(720, 540);
        view.setScene(boxScene(24), true);
        view.setVisible(true);
        (void)QTest::qWaitForWindowExposed(&view, 1000);
        QRhiWidget* canvas = canvasOf(view);
        QVERIFY(canvas != nullptr);
        QCOMPARE(canvas->geometry(), view.rect());
        QVERIFY(!canvas->grabFramebuffer().isNull());
        auto compare = [&](const QString& what) {
            const QImage gpu = canvas->grabFramebuffer();
            const QImage cpu = view.picture(view.devicePixelRatioF());
            const double apart = differing(cpu, gpu, 40), inside = differingInside(cpu, gpu, 24);
            qInfo("%s: %.2f %% of the pixels apart, %.3f %% of the smooth ones", qPrintable(what), 100 * apart, 100 * inside);
            if (qEnvironmentVariableIsSet("QUCS_VIEW_SAVE")) {
                gpu.save(QStringLiteral("%1/view3d-%2-gpu.png").arg(qEnvironmentVariable("QUCS_VIEW_SAVE"), what));
                cpu.save(QStringLiteral("%1/view3d-%2-cpu.png").arg(qEnvironmentVariable("QUCS_VIEW_SAVE"), what));
            }
            return inside < 0.002 ? apart : 1.0;
        };
        QVERIFY(compare(QStringLiteral("iso")) < 0.04);
        view.viewFrom(View3D::Preset::Top);
        QVERIFY(compare(QStringLiteral("top")) < 0.04);
        view.viewFrom(View3D::Preset::Front);
        QVERIFY(compare(QStringLiteral("front")) < 0.04);
        view.viewFrom(View3D::Preset::Iso);
        view.setClip(0, 0.5);
        QVERIFY(compare(QStringLiteral("cut")) < 0.04);
        view.setClip(-1, 0.5);
        // Turned, panned, zoomed: frames, no buffers made again.
        const int builds = view.gpuBuilds(), frames = view.gpuFrames();
        QCOMPARE(builds, 1);
        for (int k = 0; k < 8; ++k) {
            view.setDirection(-55 + 10 * k, 30 + 3 * k);
            view.zoomBy(1.05);
            QVERIFY(!canvas->grabFramebuffer().isNull());
        }
        QCOMPARE(view.gpuBuilds(), builds);
        QVERIFY(view.gpuFrames() > frames);
        QVERIFY(compare(QStringLiteral("turned")) < 0.04);
        // A new scene: its buffers made once.
        view.setScene(boxScene(8));
        QVERIFY(!canvas->grabFramebuffer().isNull());
        QCOMPARE(view.gpuBuilds(), builds + 1);
        QVERIFY(compare(QStringLiteral("coarser")) < 0.04);
        if (qEnvironmentVariableIsSet("QUCS_VIEW_BENCH")) {
            view.setScene(boxScene(400), true);
            (void)canvas->grabFramebuffer();
            QElapsedTimer t;
            t.start();
            for (int k = 0; k < 10; ++k) {
                view.setDirection(-55 + 3 * k, 30);
                (void)canvas->grabFramebuffer();
            }
            const double gpuMs = t.elapsed() / 10.0;
            t.restart();
            for (int k = 0; k < 10; ++k) {
                view.setDirection(-55 + 3 * k, 30);
                (void)view.picture(view.devicePixelRatioF());
            }
            qInfo("%zu triangles: a frame %.1f ms on the GPU (grabbed), %.1f ms on the CPU", view.scene().triangles.size(), gpuMs, t.elapsed() / 10.0);
            t.restart();
            view.setScene(boxScene(400));
            (void)canvas->grabFramebuffer();
            qInfo("a new scene of as many: %lld ms (its normals smoothed, its buffers made)", t.elapsed());
        }
        // In perspective, and a see-through box round a cylinder: the same.
        view.setScene(boxScene(8), true);
        view.setPerspective(true);
        view.fit();
        QVERIFY(compare(QStringLiteral("perspective")) < 0.04);
        View3D::Scene glass = cylinderScene(32);
        for (View3D::Triangle t : boxScene(1).triangles) {
            if (t.shaded) continue;
            for (Vec3& p : t.p) p = Vec3{p.x * 1.6 - 1.6, p.y * 3 - 1.5, p.z * 4 - 1.2};
            t.opacity = 0.35f;
            glass.triangles.push_back(t);
        }
        view.setScene(glass, true);
        QVERIFY(compare(QStringLiteral("glass-perspective")) < 0.04);
        view.setPerspective(false);
        view.setDirection(-30, 20);
        QVERIFY(compare(QStringLiteral("glass")) < 0.04);
        // Two see-through layers over each other, in either order in the
        // scene: the middle pixel the CPU's, within 4. A new see-through
        // scene, the camera not turned: put in order all the same.
        auto middle = [&](const QString& what) {
            const QImage gpu = canvas->grabFramebuffer(), cpu = view.picture(view.devicePixelRatioF());
            const QRgb g = gpu.pixel(gpu.width() / 2, gpu.height() / 2), c = cpu.pixel(cpu.width() / 2, cpu.height() / 2);
            qInfo("%s: the middle %s on the GPU, %s on the CPU", qPrintable(what), qPrintable(rgbText(g)), qPrintable(rgbText(c)));
            return near(g, c, 4);
        };
        view.viewFrom(View3D::Preset::Front);
        QVERIFY(!canvas->grabFramebuffer().isNull());
        view.setScene(layeredScene(false), true);
        QVERIFY(middle(QStringLiteral("layers")));
        view.setScene(layeredScene(true), true);
        QVERIFY(middle(QStringLiteral("layers reversed")));
        // A line across the Cut in perspective: cut where it crosses, as the
        // CPU cuts it - the box round its pixels the CPU's within 4 device
        // pixels a side (the CPU's square brush, the GPU's quad).
        View3D::Scene crossing;
        View3D::Line l;
        l.a = Vec3{-1, -1, -1};
        l.b = Vec3{1, 1, 1};
        l.color = QColor(255, 200, 0);
        l.width = 3;
        crossing.lines.push_back(l);
        view.setScene(crossing, true);
        view.viewFrom(View3D::Preset::Front);
        view.setPerspective(true);
        view.fit();
        view.setClip(0, 0.5);
        {
            const QImage gpu = canvas->grabFramebuffer(), cpu = view.picture(view.devicePixelRatioF());
            const QRect g = boxOf(gpu, qRgb(255, 200, 0)), c = boxOf(cpu, qRgb(255, 200, 0));
            qInfo("a line across the Cut in perspective: from (%d, %d) to (%d, %d) on the GPU, (%d, %d) to (%d, %d) on the CPU", g.left(), g.top(),
                  g.right(), g.bottom(), c.left(), c.top(), c.right(), c.bottom());
            QVERIFY(c.width() > 100 && c.height() > 100);
            QVERIFY(std::abs(g.left() - c.left()) <= 4 && std::abs(g.right() - c.right()) <= 4);
            QVERIFY(std::abs(g.top() - c.top()) <= 4 && std::abs(g.bottom() - c.bottom()) <= 4);
        }
        view.setClip(-1, 0.5);
        view.setPerspective(false);
        // Off: the CPU's, a view made after too.
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Multiphysics3D, false);
        QVERIFY(!view.gpu());
        QVERIFY(canvasOf(view) == nullptr);
        View3D other;
        QVERIFY(!other.gpu());
    }
};

QTEST_MAIN(TestView3D)
#include "test_view3d.moc"
