/*
 * view3d.h - a 3D view: triangles lit by a light at the eye and a key light
 *            above it to the left, with a highlight, their normals smoothed
 *            across a curved face's triangles; lines and dots over them, each
 *            hidden where something is in front; triangles see-through where
 *            asked, blended back to front; an orthographic or a perspective
 *            camera orbited, panned and zoomed by the mouse, set from the top,
 *            the front, the side or a corner; a half-space clipped away. Drawn
 *            by the CPU (a depth buffer of our own) or, chosen, by the GPU
 *            (view3dgpu.h: Qt's RHI). Drawn on with the pen, its strokes
 *            laid on the model's faces, turning with it; measured with the
 *            ruler, in the screen's plane or between points of the model
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_VIEW3D_H
#define QUCS_VIEW3D_H

#include "fem3_geometry.h"
#include "markup.h"

#include <QColor>
#include <QHash>
#include <QImage>
#include <QWidget>

class QPainter;
class View3DCanvas;

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

class View3D : public QWidget
{
    Q_OBJECT

public:
    struct Triangle {
        std::array<qucs_s::fem::Vec3, 3> p;
        QColor color;
        int id = -1;     ///< what it is of (a face): picked as such
        /// Its corners' colours, blended across it (a field's values):
        /// where \a shaded, in place of \a color.
        std::array<QColor, 3> colors;
        bool shaded = false;
        /// 1 opaque; less, see-through: blended over what is behind it, drawn
        /// after the opaque triangles, the lines and the dots.
        float opacity = 1;
    };
    struct Line {
        qucs_s::fem::Vec3 a, b;
        QColor color;
        float width = 1;
        int id = -1;
    };
    struct Dot {
        qucs_s::fem::Vec3 p;
        QColor color;
        float radius = 2;
        int id = -1;
    };
    struct Scene {
        std::vector<Triangle> triangles;
        std::vector<Line> lines;
        std::vector<Dot> dots;
        qucs_s::fem::Box3 bounds;   ///< what Fit frames (empty: the triangles')
        /// Edges the ruler snaps to besides the geometry's (setSnaps()): a
        /// slice's outline and the borders of its domains.
        std::vector<std::array<qucs_s::fem::Vec3, 2>> outlines;
        /// Where a face (by its id) lies between two of the model's parts,
        /// not on its outside, 1: the Cut crossing it is no side of the
        /// Cut's face (a domain inside another one, cut through both).
        std::vector<char> between;
    };
    /// A colour bar at the right: its table from \a low (the bottom) to \a
    /// high, said as given, under its title.
    struct Legend {
        QString title, low, high;
        std::vector<QRgb> table;
        bool shown = false;
        /// Further colour bars, each under the one before: another plot's
        /// colours (a group's streamlines after its surface).
        std::vector<Legend> more;
    };

    explicit View3D(QWidget* parent = nullptr);
    ~View3D() override;

    /// What it draws; the camera kept, or (\a fit) framing it.
    void setScene(Scene scene, bool fit = false);
    void setLegend(Legend legend);
    const Legend& legend() const { return a_legend; }
    const Scene& scene() const { return a_scene; }
    /// A word in the middle where there is nothing to draw.
    void setEmptyText(const QString& text);

    enum class Preset { Top, Front, Side, Iso };
    void viewFrom(Preset preset);
    /// The whole scene framed, the direction kept.
    void fit();
    void zoomBy(double factor);
    /// Pixels in a unit of the geometry.
    double scale() const { return a_scale; }
    /// The direction it looks from: azimuth about z from +x and elevation
    /// above the plane, degrees.
    double azimuth() const { return a_azimuth; }
    double elevation() const { return a_elevation; }
    void setDirection(double azimuth, double elevation);
    /// A perspective camera (near parts larger), from a distance of 1.75
    /// times the scene's diagonal - zoomed by its angle of view, so it never
    /// enters the scene -, or an orthographic one (the default).
    void setPerspective(bool on);
    bool perspective() const { return a_perspective; }
    /// What lies beyond \a at along \a axis (0 x, 1 y, 2 z; -1: nothing) cut
    /// away - \a at a share of the scene's extent along it, 0 to 1.
    void setClip(int axis, double at);
    int clipAxis() const { return a_clipAxis; }
    /// Where the cut is along its axis (the geometry's unit).
    double clipValue() const;
    /// The view as it is drawn, at \a scale times its pixels.
    QImage picture(double scale = 1);
    /// The scene's id at a point of the widget - the frontmost opaque
    /// triangle's there, else the frontmost see-through one's - or -1.
    int idAt(QPoint p);
    /// Each triangle's corners' normals: its face's, or smoothed with those
    /// of its neighbours of the same id within 40° of it (a curved face's
    /// triangles), made once a scene.
    const std::vector<std::array<qucs_s::fem::Vec3, 3>>& normals() const;

    /// Drawn by the GPU (Settings… > Viewers, Multiphysics 3D > Settings…,
    /// its own menu): where nothing is in its way (QUCS_GPU=0, no backend
    /// here) and its shaders built; else the CPU. picture() and idAt() are
    /// the CPU's either way.
    bool gpu() const { return a_canvas != nullptr; }
    void setGpu(bool on);
    /// Whether the GPU can draw here at all.
    static bool gpuAvailable();
    /// The GPU's frames drawn (for the tests); 0 on the CPU.
    int gpuFrames() const;
    /// The scenes the GPU has made buffers of (for the tests).
    int gpuBuilds() const;
    /// The GPU's canvas over it (for the tests), or null.
    QWidget* gpuCanvas() const;

    /// The pen taken up: a left drag draws on the model with the pen in
    /// hand (or erases), instead of turning it; the right button still pans
    /// and the wheel zooms. Escape lets go of the stroke being drawn, then
    /// puts the pen down; Ctrl+Z undoes the drawing's last change.
    bool penActive() const { return a_pen; }
    void setPenActive(bool active);
    /// What the pen drew, on penPart(). Each stroke's points are where it
    /// was drawn on the screen (pixels over the scale then, y up - its
    /// gesture's measures); where it lies on the model is its ink().
    const qucs_s::markup::Drawing& drawing() const { return a_drawing; }
    static QString penPart() { return QStringLiteral("model"); }
    /// A stroke laid on the model: each of its points in the geometry's
    /// unit - on the face under it as it was drawn, else between its
    /// neighbours' depths (the centre's, with none) -, that face's id there
    /// (-1: none), and the faces it went round: of each, the share of what
    /// showed of it then that lay inside the stroke closed.
    struct Ink {
        std::vector<qucs_s::fem::Vec3> points;
        std::vector<int> faces;
        /// Each point's length on the model of one of the stroke's measures
        /// (1 orthographic; in perspective, less nearer the eye).
        std::vector<double> sizes;
        std::vector<std::pair<int, double>> inside;
        /// The faces that showed then, anywhere in the view, ascending.
        std::vector<int> visible;
        /// Points of what showed inside it closed: on a grid of 24 by 24
        /// over its box at most.
        std::vector<qucs_s::fem::Vec3> within;
    };
    /// Stroke \a id's ink, or null.
    const Ink* inkOf(int id) const;
    bool undoDrawing();
    bool clearDrawing();
    /// Strokes \a ids marked addressed, or not: how many changed.
    int setAddressed(const QList<int>& ids, bool addressed);
    /// A stroke drawn through \a pixels of the widget with \a pen, as a
    /// drag draws it (the eraser: as it erases); whether it changed the
    /// drawing.
    bool drawThrough(const QList<QPointF>& pixels, const qucs_s::markup::Pen& pen);
    /// \a q of the geometry where the widget shows it, pixels.
    QPointF pixelOf(const qucs_s::fem::Vec3& q) const;

    /// The ruler, as the 2D tab's: taken up, a left drag measures (the
    /// right and middle buttons still pan, the wheel zooms, a click alone
    /// leaves nothing). Looking straight along x, y or z without
    /// perspective (Top, Front, Side: planeAxis()) it measures in the
    /// screen's plane as the 2D tab's does - each end snapped to a corner
    /// within a few pixels, else to an edge, whatever is in front of it (a
    /// plot's slices' outlines and domain borders, Scene::outlines, edges
    /// too) -, on the Cut's face where the Cut is across that axis, its face
    /// shows and the ruler starts on it (its outline an edge too), else at
    /// the depth of the face its
    /// start is on, else of the corner or edge it is snapped to. Turned, it
    /// measures in space between points of the model that show: a corner
    /// within a few pixels, else an edge, else the face under the pointer
    /// (off the model, its start's depth). With Shift its end is straight
    /// along x, y or z from its start: in the screen's plane the one of
    /// its two it runs more along; turned, the one the drag runs most along
    /// on the screen - to a corner or an edge snapped to, else as far as
    /// the drag goes along it. Each ruler is drawn over the model with a
    /// tick across each end and its length, turning with it, the last said
    /// at the view's top left (rulerSaid()). Escape takes back the one
    /// being drawn, then clears them, then puts the ruler down. It and the
    /// pen are one at a time.
    bool rulerActive() const { return a_ruler; }
    void setRulerActive(bool active);
    struct Ruler {
        qucs_s::fem::Vec3 from, to;
        /// (Scaled by the longest run, not squared: infinite when a run is
        /// (or NaN), a subnormal for ends a few subnormals apart - alike
        /// with every library's maths, which three-argument std::hypot is
        /// not at those ends.)
        double length() const
        {
            const double run[3] = {std::abs(to.x - from.x), std::abs(to.y - from.y), std::abs(to.z - from.z)};
            for (double r : run)
                if (!std::isfinite(r)) return std::numeric_limits<double>::infinity();
            const double a = std::max({run[0], run[1], run[2]});
            if (a == 0) return 0;
            const double u = run[0] / a, v = run[1] / a, w = run[2] / a;
            return a * std::sqrt(u * u + v * v + w * w);
        }
        /// Whether its length can be said: finite, and at least the least
        /// normal number (a subnormal one has few digits to say).
        bool measurable() const
        {
            const double l = length();
            return std::isfinite(l) && l >= std::numeric_limits<double>::min();
        }
    };
    /// The rulers, the geometry's unit; the last one is being drawn while
    /// measuring().
    const QList<Ruler>& rulers() const { return a_rulers; }
    bool measuring() const { return a_measuring; }
    void addRuler(const Ruler& ruler);
    /// Every ruler taken away; whether there were any.
    bool clearRulers();
    /// What the ruler's ends snap to: the geometry's corners, and its
    /// edges as polylines.
    void setSnaps(std::vector<qucs_s::fem::Vec3> corners, std::vector<std::vector<qucs_s::fem::Vec3>> edges);
    /// The geometry's unit as the rulers say it ("µm").
    void setUnitName(const QString& unit);
    /// A ruler's length as its label says it ("2.5 µm").
    QString rulerText(const Ruler& ruler) const;
    /// The last ruler as the view's top left says it - its length, its run
    /// along x, y and z, its ends -, or nothing.
    QString rulerSaid() const;
    /// Where each ruler's label is drawn, in pixels, in the rulers' order:
    /// beside its middle, moved down past the labels before it it would
    /// cover. (One whose end is behind the eye: an empty rectangle.)
    QList<QRectF> rulerLabels() const;
    /// The axis (0 x, 1 y, 2 z) the view looks straight along without
    /// perspective - the ruler measures in the screen's plane -, else -1.
    int planeAxis() const;

    QSize sizeHint() const override { return QSize(640, 480); }
    QSize minimumSizeHint() const override { return QSize(120, 90); }

signals:
    void cameraChanged();
    /// The perspective set on or off (its own menu, setPerspective()).
    void perspectiveChanged(bool on);
    /// A click (not a drag) at \a p: the id there, -1 none.
    void clicked(int id, QPoint p, Qt::KeyboardModifiers modifiers);
    void penActiveChanged(bool active);
    /// A stroke drawn, erased, undone, cleared or marked.
    void drawingChanged();
    void rulerActiveChanged(bool active);
    /// A ruler drawn, drawn on, or taken away.
    void rulersChanged();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void changeEvent(QEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    friend class View3DCanvas;
    struct Camera {
        qucs_s::fem::Vec3 right, up, toward;   ///< the screen's axes in the model's
        qucs_s::fem::Vec3 key, halfway;        ///< the key light's direction, its highlight's
        double eye = 0;                        ///< the eye's distance from the centre; 0 orthographic
    };
    Camera camera() const;
    /// How a triangle is lit: of its colour, a share always (ambient), a
    /// share by how it faces the eye, one by how it faces the key light; and
    /// white added, the highlight's. A field's colours are lit less: its
    /// values are what they say.
    struct Shade {
        double ambient, head, key, highlight;
    };
    static constexpr Shade kPartShade{0.30, 0.48, 0.30, 0.30};
    static constexpr Shade kFieldShade{0.72, 0.18, 0.10, 0.06};
    /// The highlight's sharpness: (n·h) to this power.
    static constexpr int kShininess = 32;
    /// A point projected: x right and y down in pixels, z its depth (larger
    /// nearer: the distance toward the eye, orthographic; 1 / the distance
    /// from the eye, in perspective - each linear across the screen), w its
    /// weight for what is blended across a triangle (1 / the distance from
    /// the eye; 1 orthographic), e its distance from the eye (orthographic:
    /// the eye's distance, 1).
    struct Projected {
        double x, y, z, w, e;
    };
    /// \a q in pixels of an image \a w by \a h at \a dpr; \a bias units
    /// toward the eye (in perspective, at the centre's distance: more where
    /// farther, as a pixel is).
    Projected project(const qucs_s::fem::Vec3& q, const Camera& c, double w, double h, double dpr, double bias = 0) const;
    /// The nearest a point may be to the eye in perspective: nearer, left out.
    double nearest(const Camera& c) const { return 0.02 * c.eye; }
    /// The see-through triangles' order, farthest first, for the camera's
    /// direction.
    std::vector<int> backToFront(const Camera& c) const;
    /// \a rgb lit by the camera's lights, its normal \a n.
    static QRgb lit(double r, double g, double b, const qucs_s::fem::Vec3& n, const Camera& c, const Shade& s);
    /// Draws the scene into \a image, its ids into \a ids where given (and
    /// then the opaque triangles' depth into \a depth, as project() gives
    /// it: -infinity where there is none).
    void render(QImage& image, std::vector<int>* ids, std::vector<float>* depth = nullptr) const;
    /// The stroke being drawn, through a_live, laid on the model.
    void endStroke();
    /// The stroke being drawn or erased with let go - what an eraser took
    /// kept.
    void endInking();
    /// The strokes within the eraser's reach of \a pixel taken away.
    void eraseAt(QPointF pixel);
    /// The strokes over the overlay: each ink's points where they show now.
    void paintStrokes(QPainter& p) const;
    /// The rulers over the overlay, and the last one said at the top left.
    void paintRulers(QPainter& p) const;
    /// Where a ruler's end is for the pointer at \a pixel: its start where
    /// \a start is null, else its end from \a start - snapped as
    /// rulerActive() says, with \a modifiers' Shift along an axis.
    qucs_s::fem::Vec3 rulerPoint(QPointF pixel, const qucs_s::fem::Vec3* start, Qt::KeyboardModifiers modifiers);
    /// A ruler's drag ended: a ruler of no length taken away.
    void endMeasuring();
    /// What a ruler's drag reads, made once for the view as it is drawn:
    /// the faces' depth (as render() gives it) and, the Cut across the axis
    /// looked along, its outline.
    struct RulerLook {
        bool made = false;
        int w = 0, h = 0;
        double dpr = 1;
        std::vector<float> depth;
        std::vector<std::array<qucs_s::fem::Vec3, 2>> outline;
        /// The outline's part on the model's outside (its faces not
        /// Scene::between): what bounds the Cut's face.
        std::vector<std::array<qucs_s::fem::Vec3, 2>> sides;
        /// Where the geometry's edges cross the Cut: its face's corners.
        std::vector<qucs_s::fem::Vec3> corners;
    };
    void makeRulerLook();
    /// What is drawn over it: a word where it is empty, the axes, the cut,
    /// the legend.
    void paintOverlay(QPainter& p, const QSizeF& size) const;
    /// A frame on the GPU's canvas: its background, the scene by the GPU,
    /// the overlay.
    void paintFrame(QPainter& p, View3DCanvas* canvas);
    /// The GPU's shaders not built: the CPU's from now on.
    void canvasFailed();
    /// Where the Cut is - a hair beyond clipValue(), a face on it kept.
    double cutValue() const;
    void invalidate();
    /// Drawn again, by whichever draws it.
    void redraw();

    Scene a_scene;
    Legend a_legend;
    QString a_emptyText;
    double a_azimuth = -55, a_elevation = 30;
    bool a_perspective = false;
    mutable std::vector<std::array<qucs_s::fem::Vec3, 3>> a_normals;
    mutable quint64 a_normalsStamp = 0;
    qucs_s::fem::Vec3 a_center;
    double a_scale = 1;
    int a_clipAxis = -1;
    double a_clipAt = 0.5;
    QImage a_cache;
    bool a_dirty = true;
    quint64 a_sceneStamp = 1;             // a scene set: the GPU's buffers made again
    View3DCanvas* a_canvas = nullptr;     // the GPU's, over the view
    bool a_gpuBroken = false;
    // The pen: its strokes, each one's ink by its number; the stroke being
    // drawn (its pixels) or the eraser being dragged.
    bool a_pen = false, a_inking = false, a_erasing = false, a_erased = false;
    qucs_s::markup::Drawing a_drawing;
    QHash<int, Ink> a_ink;
    qucs_s::markup::Stroke a_stroke;
    QPolygonF a_live;
    QList<qucs_s::markup::Stroke> a_beforeErase;
    // The ruler: its rulers, the geometry's corners and edges its ends snap
    // to, and what a drag reads (made again once the view changes).
    bool a_ruler = false, a_measuring = false;
    QList<Ruler> a_rulers;
    std::vector<qucs_s::fem::Vec3> a_snapCorners;
    std::vector<std::vector<qucs_s::fem::Vec3>> a_snapEdges;
    QString a_unitName;
    RulerLook a_look;
    QPoint a_press, a_last;
    Qt::MouseButton a_button = Qt::NoButton;
    bool a_dragged = false;
};

#endif // QUCS_VIEW3D_H
