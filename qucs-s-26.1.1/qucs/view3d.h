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
 *            laid on the model's faces, turning with it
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

#include <array>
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
    QPoint a_press, a_last;
    Qt::MouseButton a_button = Qt::NoButton;
    bool a_dragged = false;
};

#endif // QUCS_VIEW3D_H
