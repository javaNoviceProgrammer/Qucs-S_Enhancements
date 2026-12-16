/*
 * multiphysicsview.h - a multiphysics model's Graphics view:
 *                      its geometry (domains, boundaries, points - picked
 *                      with a click, those of the node chosen shown), its
 *                      mesh, its results (a color map with its legend,
 *                      contours, arrows); panned, zoomed, the value under
 *                      the pointer; drawn on with the pen, measured
 *                      with the ruler
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_MULTIPHYSICSVIEW_H
#define QUCS_MULTIPHYSICSVIEW_H

#include "fem_results.h"
#include "markup.h"

#include <QImage>
#include <QLineF>
#include <QPainterPath>
#include <QWidget>

#include <memory>
#include <utility>
#include <vector>

namespace qucs_s::fem {

class GpuCanvas;

/// A color table: 256 colors, from the least value to the greatest.
const std::vector<QRgb>& colorTable(const QString& name);

/*!
 * What a 2D Plot Group shows, worked out from a solution: a surface's
 * values in color, contours, arrows, the mesh.
 */
struct PlotScene {
    QString title;
    bool surface = false;
    SurfaceData values;
    QString colors = QStringLiteral("rainbow");
    QString surfaceLabel;            ///< "V (V)", for the legend
    double min = 0, max = 1;         ///< the color range
    /// 1 opaque; less, the geometry drawn under its colours, seen through.
    double opacity = 1;
    struct Contours {
        ContourData data;
        QString colors;              ///< "single" or a color table
        QColor color;
        double min = 0, max = 1;
    };
    std::vector<Contours> contours;
    struct Arrows {
        ArrowData data;
        QColor color;
        bool normalized = false;
        double spacing = 1;          ///< the grid's step (the geometry's unit)
    };
    std::vector<Arrows> arrows;
    bool mesh = false;
    bool quality = false;
    /// Rays' paths (the geometry's unit), colored by their wavelength, their
    /// power (at each point), their release, or in one color.
    struct Rays {
        std::vector<std::vector<QPointF>> paths;
        std::vector<std::vector<double>> power;   // W, by point
        std::vector<double> lambda;               // m
        std::vector<int> release;
        QString by = QStringLiteral("wavelength");
        QString colors = QStringLiteral("rainbow");
        QColor single = Qt::red;
        double min = 0, max = 1;                  // power's or release's range
    };
    std::vector<Rays> rays;
    QStringList problems;
};

class GraphicsView : public QWidget
{
    Q_OBJECT

public:
    explicit GraphicsView(QWidget* parent = nullptr);
    ~GraphicsView() override;

    /// Ray \a ray's colour at its point \a point, as \a rays are coloured
    /// (a 3D view's ray plot too).
    static QColor rayColor(const PlotScene::Rays& rays, std::size_t ray, std::size_t point);

    enum class Show { Geometry, Mesh, Results };
    Show show() const { return a_show; }
    void setShow(Show show);

    void setTopology(std::shared_ptr<const Topology> topology);
    std::shared_ptr<const Topology> topology() const { return a_topology; }
    void setMesh(std::shared_ptr<const Mesh> mesh);
    std::shared_ptr<const Mesh> mesh() const { return a_mesh; }
    void setPlot(std::shared_ptr<const PlotScene> plot);
    /// About the y axis: the axis drawn (dash-dot at x = 0), the unit r, z.
    void setAxisymmetric(bool on);
    bool axisymmetric() const { return a_axisymmetric; }
    std::shared_ptr<const PlotScene> plot() const { return a_plot; }

    /// Each domain's own colour, by domain (an invalid colour, or none past
    /// the end: the view's colour by domain) - a geometry object's or a
    /// material's (fem::domainColors()).
    void setDomainColors(const std::vector<QColor>& colors);
    const std::vector<QColor>& domainColors() const { return a_domainColors; }

    /// What is drawn besides the domains and the results: the geometry's
    /// vertices and edges (the boundaries), the mesh's nodes, and its
    /// elements' edges where the mesh is shown. An entity chosen or under
    /// the pointer is drawn whatever this says.
    struct Drawn {
        bool vertices = true, edges = true, meshNodes = false, meshEdges = true;
        bool operator==(const Drawn&) const = default;
    };
    const Drawn& drawn() const { return a_drawn; }
    void setDrawn(const Drawn& drawn);

    /// The entities of \a level shown as chosen (the node's selection).
    void setHighlight(Level level, const QVector<int>& entities);
    Level highlightLevel() const { return a_highlightLevel; }
    const QVector<int>& highlighted() const { return a_highlight; }
    /// Places marked (the geometry's unit): a chosen point source's.
    void setMarks(const QVector<QPointF>& at);
    const QVector<QPointF>& marks() const { return a_marks; }
    /// What a click picks (Level::None: nothing; the view is panned).
    void setPickLevel(Level level);
    Level pickLevel() const { return a_pickLevel; }
    /// The entity under the pointer, of the pick level (-1: none).
    int hovered() const { return a_hovered; }
    /// The entity of \a level at \a pixel, or -1.
    int entityAt(Level level, QPointF pixel) const;

    /// Pixels per unit of the geometry; the point in the middle.
    double scale() const { return a_scale; }
    QPointF center() const { return a_center; }
    void setView(QPointF center, double scale);
    void fit();
    void zoomBy(double factor, QPointF anchor = QPointF(-1, -1));
    QPointF toModel(QPointF pixel) const;
    QPointF toPixel(QPointF point) const;
    /// What is drawn now, as an image (drawn by the CPU, whatever draws
    /// the view).
    QImage picture();
    /// The surface's rasterizations so far (for the tests: the cache works).
    int rasters() const { return a_rasters; }

    /// Drawn by the GPU (Qt's RHI: Metal, Direct3D, OpenGL): its domains,
    /// mesh, surface, lines from buffers made once, the text over them;
    /// where the RHI has a backend (not on the offscreen platform), the
    /// setting Viewers/multiphysicsGpu chooses it and QUCS_GPU=0 does not
    /// say no.
    bool gpu() const { return a_canvas != nullptr; }
    void setGpu(bool on);
    static bool gpuAvailable();
    /// The frames the GPU has drawn (for the tests).
    int gpuFrames() const;

    /// The pen taken up: a left drag draws on the model with the pen in
    /// hand (markup.h), or erases, rather than panning or picking (the
    /// middle button still pans, the wheel zooms).
    bool penActive() const { return a_pen; }
    void setPenActive(bool active);
    /// What is drawn: strokes in the geometry's unit (y up) on one part,
    /// penPart(), so that they stay where they were drawn as the view pans
    /// and zooms, and through the geometry, the mesh and the results.
    const qucs_s::markup::Drawing& drawing() const { return a_drawing; }
    static QString penPart() { return QStringLiteral("model"); }
    /// A stroke added as though it was drawn (send_input, the tests).
    void addStroke(const qucs_s::markup::Stroke& stroke);
    /// The last change to the drawing undone; whether there was one.
    bool undoDrawing();
    /// Every stroke taken away; whether there were any.
    bool clearDrawing();
    /// The strokes numbered \a ids marked addressed (drawn faded, left out
    /// of what a prompt tells), or not; how many changed.
    int setAddressed(const QList<int>& ids, bool addressed = true);

    /// The ruler, as a layout's tab has it: taken up, a left drag measures
    /// (the middle button still pans, the wheel zooms), each end snapped
    /// to a corner of the geometry or a point on its edges within a few
    /// pixels (snapped()), with Shift across or up only; each ruler is
    /// labelled with its length. Escape takes back the one being drawn,
    /// then clears them, then puts the ruler down. It and the pen are one
    /// at a time.
    bool rulerActive() const { return a_ruler; }
    void setRulerActive(bool active);
    /// The rulers, the geometry's unit (y up); the last one is being drawn
    /// while a drag lasts. They stay as the geometry is built again, and
    /// through the mesh and the results.
    const QList<QLineF>& rulers() const { return a_rulers; }
    /// Whether a ruler's drag is under way.
    bool measuring() const { return a_measuring; }
    void addRuler(const QLineF& ruler);
    /// Every ruler taken away; whether there were any.
    bool clearRulers();
    /// \a point (the geometry's unit) snapped as a ruler's end is: to the
    /// nearest of the geometry's points within six pixels, else to the
    /// nearest point of its boundaries within them, else as it is.
    QPointF snapped(QPointF point) const;
    /// A ruler's length as its label says it ("2.5 µm").
    QString rulerText(const QLineF& ruler) const;
    /// Where each ruler's label is drawn, in pixels, in the rulers' order:
    /// beside its middle, moved down past the labels before it it would
    /// cover (two rulers from one start).
    QList<QRectF> rulerLabels() const;
    /// The geometry's unit as it is said ("µm"); empty with none built.
    QString unitName() const;

signals:
    /// A click on an entity of the pick level (\a entity -1: on none).
    void picked(qucs_s::fem::Level level, int entity);
    void pointerMoved(QPointF point, bool inside);
    void viewChanged();
    void penActiveChanged(bool active);
    /// A stroke drawn, erased, undone or cleared, or marked addressed.
    void drawingChanged();
    void rulerActiveChanged(bool active);
    /// A ruler drawn, drawn on, or taken away.
    void rulersChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void leaveEvent(QEvent* event) override;
    bool event(QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    friend class GpuCanvas;
    struct Colors {
        QColor background, ink, faint, boundary, highlight, hover;
    };
    Colors colors() const;
    QRectF contentBounds() const;
    void rebuildPaths();
    void paintGrid(QPainter& p, const Colors& c) const;
    void paintGeometry(QPainter& p, const Colors& c, bool faded);
    /// The boundaries as the geometry and the mesh show them; \a chosen:
    /// those chosen or under the pointer alone.
    void paintBoundaries(QPainter& p, const Colors& c, bool chosen);
    /// Boundary \a b's colour (transparent: not drawn) and width there.
    std::pair<QColor, double> boundaryStroke(int b, const Colors& c) const;
    /// Boundary \a b chosen, the outline of a chosen domain, or under the
    /// pointer.
    bool boundaryStandsOut(int b) const;
    /// The geometry's points, and the places marked.
    void paintPoints(QPainter& p, const Colors& c);
    /// What is chosen, marked or under the pointer once more, over the mesh.
    void paintChosen(QPainter& p, const Colors& c);
    void paintMesh(QPainter& p, const Colors& c, bool quality);
    void paintNodes(QPainter& p, const QColor& color, double across) const;
    void paintResults(QPainter& p, const Colors& c);
    void paintLegend(QPainter& p, const Colors& c, const QString& label, const QString& colors, double lo, double hi);
    void paintArrows(QPainter& p, const PlotScene::Arrows& arrows);
    void paintRays(QPainter& p, const PlotScene::Rays& rays);
    void rasterize();
    QTransform modelToPixel() const;
    void redraw();
    /// The view's picture, by \a gl's GPU (its heavy layers) or the CPU.
    void paintFrame(QPainter& p, GpuCanvas* gl);
    void canvasFailed();
    void buildMeshPath();
    QColor domainFill(int d, const Colors& c, bool faded) const;
    /// Domain \a d's own colour (invalid: none).
    QColor ownColor(int d) const;
    static QColor qualityColor(double quality);
    void paintStrokes(QPainter& p);
    void eraseAt(QPointF pixel);
    /// A stroke being drawn let go, what an eraser took kept.
    void endInking();
    void paintRulers(QPainter& p, const Colors& c);
    /// A ruler's drag ended: a ruler of no length taken away.
    void endMeasuring();
    /// The pointer when nothing is dragged: a cross with the pen or the
    /// ruler up, a hand where a click picks.
    Qt::CursorShape restingCursor() const;

    Show a_show = Show::Geometry;
    bool a_axisymmetric = false;
    std::shared_ptr<const Topology> a_topology;
    std::shared_ptr<const Mesh> a_mesh;
    std::shared_ptr<const PlotScene> a_plot;
    std::vector<QPainterPath> a_domainPaths;     // their outlines, the geometry's unit
    std::vector<QPainterPath> a_boundaryPaths;
    std::vector<std::pair<int, int>> a_meshEdges;   // nodes, each edge once
    QPainterPath a_meshPath;                     // made when the CPU draws it
    bool a_meshPathBuilt = false;
    std::vector<QPainterPath> a_contourPaths;    // by contour plot and level, flattened
    std::vector<QColor> a_contourColors;

    Drawn a_drawn;
    std::vector<QColor> a_domainColors;          // each domain's own, invalid: the view's

    Level a_highlightLevel = Level::None;
    QVector<int> a_highlight;
    QVector<QPointF> a_marks;
    Level a_pickLevel = Level::None;
    int a_hovered = -1;

    QPointF a_center;
    double a_scale = 1;
    bool a_fitted = false;

    QImage a_raster;                 // the surface, at the view's pixels
    bool a_rasterDirty = true;
    int a_rasters = 0;
    QImage a_qualityRaster;
    bool a_exporting = false;        // picture(): the CPU at its best

    GpuCanvas* a_canvas = nullptr;    // the GPU's, over the view
    GpuCanvas* a_gl = nullptr;        // the GPU painting now, through it
    bool a_gpuBroken = false;        // its shaders failed: not again
    quint64 a_topologyStamp = 1, a_meshStamp = 1, a_plotStamp = 1;   // changed data, for its buffers

    QPoint a_pressPos, a_lastPos;
    bool a_dragging = false;
    bool a_pressed = false;

    bool a_pen = false;
    qucs_s::markup::Drawing a_drawing;
    qucs_s::markup::Stroke a_stroke;               // the one being drawn
    bool a_inking = false;
    bool a_erasing = false;
    bool a_erased = false;
    QList<qucs_s::markup::Stroke> a_beforeErase;  // the strokes as an eraser's drag found them

    bool a_ruler = false;
    QList<QLineF> a_rulers;                        // the geometry's unit
    bool a_measuring = false;                      // the last one being drawn
};

} // namespace qucs_s::fem

#endif // QUCS_MULTIPHYSICSVIEW_H
