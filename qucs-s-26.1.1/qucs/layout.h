/*
 * layout.h - a GDSII or OASIS layout, read for its viewer (layoutdoc.h)
 *            and Claude's tools: cells of shapes, paths and texts on
 *            layers, and placements of other cells; read with gdstk,
 *            drawn with QPainter, searched by place
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_LAYOUT_H
#define QUCS_LAYOUT_H

#include <QColor>
#include <QHash>
#include <QList>
#include <QPair>
#include <QPointF>
#include <QPolygonF>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QTransform>
#include <QVector>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

class QPainter;

namespace qucs_s::layout {

/// A layer and its datatype (a text's texttype), as GDSII and OASIS
/// number them: 1/0.
struct LayerKey {
    quint32 layer = 0;
    quint32 datatype = 0;
    bool operator==(const LayerKey& o) const { return layer == o.layer && datatype == o.datatype; }
    bool operator!=(const LayerKey& o) const { return !(*this == o); }
    bool operator<(const LayerKey& o) const { return layer != o.layer ? layer < o.layer : datatype < o.datatype; }
    QString text() const { return QStringLiteral("%1/%2").arg(layer).arg(datatype); }
};
inline size_t qHash(const LayerKey& key, size_t seed = 0) { return ::qHash((quint64(key.layer) << 32) | key.datatype, seed); }

/// An element's copies (an OASIS repetition, a GDSII array): \a columns
/// along v1 by \a rows along v2, or at \a offsets. The element itself is
/// the first copy, at (0, 0).
struct Repetition {
    enum class Type : quint8 { Grid, Explicit };
    Type type = Type::Grid;
    quint64 columns = 1;
    quint64 rows = 1;
    QPointF v1, v2;
    QVector<QPointF> offsets;   ///< Explicit: every copy's, (0, 0) first

    quint64 count() const { return type == Type::Grid ? columns * rows : quint64(offsets.size()); }
    QPointF offset(quint64 i) const;
    /// What \a r covers with all its copies.
    QRectF extent(const QRectF& r) const;
    /// Calls \a each with the offset of every copy of \a r that may meet
    /// \a visible - a grid's found without going through all of them -
    /// until it returns false (then false).
    bool forEach(const QRectF& r, const QRectF& visible, const std::function<bool(QPointF)>& each) const;
    /// The same with each copy's number (copyAt()'s): found by its place,
    /// not looked for - an explicit list's was, through the list.
    bool forEachCopy(const QRectF& r, const QRectF& visible, const std::function<bool(QPointF, quint64)>& each) const;
};

/// Properties of an element or a cell: names and values, as text. A
/// GDSII property is named by its attribute number.
using Properties = QList<QPair<QString, QString>>;

enum class ShapeKind : quint8 { Polygon, Path };

/// A polygon, or a path drawn as its outline: its points are its cell's
/// (Cell::points), in µm.
struct Shape {
    QRectF bounds;              ///< of its outline, without its copies
    quint32 first = 0;          ///< its outline: Cell::points[first, first + count)
    quint32 count = 0;
    quint32 layer = 0;          ///< Layout::layers' index
    ShapeKind kind = ShapeKind::Polygon;
    qint32 repetition = -1;     ///< Cell::repetitions' index
    qint32 properties = -1;     ///< Cell::properties' index
    qint32 path = -1;           ///< a path's: Cell::paths' index
};

/// What a path is besides its outline: its width and its spine.
struct PathInfo {
    double width = 0;           ///< µm
    quint32 first = 0;          ///< its spine: Cell::points[first, first + count)
    quint32 count = 0;
    QString ends;               ///< flush, round, extended or custom
};

/// A text (a GDSII TEXT, an OASIS TEXT): its origin, layer and look.
struct Label {
    QString text;
    QPointF origin;             ///< µm
    quint32 layer = 0;          ///< Layout::layers' index (its texttype as datatype)
    double rotation = 0;        ///< degrees, counterclockwise
    double magnification = 1;
    bool mirrored = false;
    qint32 repetition = -1;
    qint32 properties = -1;
};

/// A placement of another cell (an SREF, an AREF, an OASIS PLACEMENT).
struct Instance {
    qint32 cell = -1;           ///< Layout::cells' index; -1: one the file has not (Layout::missing)
    QPointF origin;             ///< µm
    double rotation = 0;        ///< degrees, counterclockwise
    double magnification = 1;
    bool mirrored = false;      ///< about the x axis, before the rotation
    qint32 repetition = -1;
    qint32 properties = -1;
    QRectF bounds;              ///< in its parent's coordinates, all its copies

    /// The placed cell's coordinates to its parent's (one copy: without
    /// the repetition's offset).
    QTransform transform() const;
};

/*!
 * Where boxes are: a packed R-tree (Sort-Tile-Recursive) of them, looked
 * up by a region. A cell of many shapes, texts or placements has one of
 * each (CellIndex): a drawing, a search, a snap, a net traced look up what
 * meets their region instead of going through them all - a net of 5000
 * shapes in a cell of a million took 10 s, a search through every shape
 * for each.
 */
class BoxTree
{
public:
    BoxTree() = default;
    explicit BoxTree(const std::vector<QRectF>& boxes);
    /// How many boxes it was made of.
    quint32 size() const { return a_count; }
    /// Appends to \a out, ascending, the indices of the boxes that may
    /// meet \a region (edges touching too): all those that do, and some of
    /// their neighbours - a box itself is not kept.
    void query(const QRectF& region, std::vector<quint32>& out) const;

private:
    static constexpr std::size_t Fanout = 16;
    struct Node {
        double x1, y1, x2, y2;
        quint32 first, count;   ///< the level below's (the leaves': a_order's) [first, first + count)
    };
    std::vector<std::vector<Node>> a_levels;   ///< the leaves first, the root last
    std::vector<quint32> a_order;              ///< the boxes' indices, as the leaves hold them
    quint32 a_count = 0;
};

/// A cell's shapes, texts and placements by where they are, with all
/// their copies - for a cell of many; read() makes it.
struct CellIndex {
    BoxTree shapes, labels, instances;
};

struct Cell {
    QString name;
    QVector<QPointF> points;    ///< every outline's and spine's, in µm
    QVector<Shape> shapes;
    QVector<PathInfo> paths;
    QVector<Label> labels;
    QVector<Instance> instances;
    QVector<Repetition> repetitions;
    QVector<Properties> properties;
    Properties own;             ///< the cell's own
    QRectF ownBounds;           ///< of its shapes and texts
    QRectF bounds;              ///< and of what it places, to the bottom
    int parents = 0;            ///< how many cells place it
    int depth = 0;              ///< the levels below it, to its deepest cell
    /// Its shapes, texts and placements by place; none for a cell of few
    /// (or one made other than by read()).
    std::shared_ptr<const CellIndex> index;
};

/// A layer as the file has it: its shapes and texts in the cells'
/// definitions (a cell placed twice counts once; a repetition's copies each).
struct LayerInfo {
    LayerKey key;
    QString name;               ///< the file's (OASIS LAYERNAME), or empty
    quint64 shapes = 0;
    quint64 labels = 0;
};

struct Layout {
    enum class Format { Gds, Oasis };
    QString file;
    Format format = Format::Gds;
    bool compressed = false;    ///< a .gds.gz
    QString library;            ///< its name (GDSII LIBNAME), or empty
    double dbu = 0.001;         ///< the database unit, in µm
    QVector<Cell> cells;
    QVector<int> topCells;      ///< cells no other places, the largest first (not contextCell)
    /// KLayout's $$$CONTEXT_INFO$$$, -1 if none: the cell its writer adds
    /// (and gdsfactory's files have) to keep libraries' and PCells' context
    /// and cells' meta info in properties - read by KLayout and not shown;
    /// here kept (a layout written again keeps it) but not listed, counted
    /// or shown.
    int contextCell = -1;
    /// The cells there are to show: all but contextCell.
    int shownCellCount() const { return int(cells.size()) - (contextCell >= 0 ? 1 : 0); }
    QVector<LayerInfo> layers;  ///< by layer and datatype
    QStringList missing;        ///< cells placed that the file has not
    QStringList warnings;       ///< what gdstk said as it read
    quint64 shapeCount = 0;     ///< in the definitions, as LayerInfo counts
    quint64 labelCount = 0;
    quint64 instanceCount = 0;  ///< placements, each copy of an array one

    int cellIndex(const QString& name) const { return byName.value(name, -1); }
    int layerIndex(LayerKey key) const { return byLayer.value(key, -1); }
    /// The cell a view shows first: the largest top cell.
    int mainCell() const
    {
        if (!topCells.isEmpty()) return topCells.first();
        for (int c = 0; c < cells.size(); ++c)
            if (c != contextCell) return c;
        return -1;
    }

    QHash<QString, int> byName;     ///< the cells by name
    QHash<LayerKey, int> byLayer;   ///< the layers by layer and datatype
};

/// Whether \a path names a layout this reads, by its suffix: .gds, .gds2,
/// .gdsii, .gds.gz, .oas, .oasis.
bool isLayoutFile(const QString& path);

/// How far a read has come, for a progress bar: -1 while gdstk reads the
/// file (it tells nothing), then 0 to 1000 as its cells are taken.
using Progress = std::atomic<int>;

/// Reads \a path: GDSII, gzipped GDSII or OASIS, told by its first bytes.
/// Null, and why in \a error, when it cannot be read - or when
/// \a cancelled was set (checked between its steps).
std::shared_ptr<Layout> read(const QString& path, QString* error, const std::atomic_bool* cancelled = nullptr,
                             Progress* progress = nullptr);
/// How many reads are going on, in any thread: one cancelled ends at its
/// next step, and the tests wait for it.
int readsGoing();

// ----------------------------------------------------------------------
// How layers look

/*!
 * A fill's bitmap as KLayout has one (a dither pattern): up to 32 by 32
 * pixels, bit x of a row set where pixel x takes the fill's colour, the
 * first row the top one. Drawn at the screen's pixels whatever the zoom,
 * from the view's lower left corner, as KLayout draws it.
 */
struct Stipple {
    int width = 1;
    int height = 1;
    std::array<quint32, 32> rows{};
    QString name;

    /// The pixel at (x, y) - the bitmap repeated.
    bool at(int x, int y) const;
    bool isSolid() const;
    bool isEmpty() const;
    bool operator==(const Stipple& o) const { return width == o.width && height == o.height && rows == o.rows; }
};

/// KLayout's own dither patterns (I0 solid, I1 hollow, I2 dotted ... I46),
/// as KLayout's pictures show them, tiled from the screen's lower left.
int standardStippleCount();
/// The \a index'th of them; solid out of their range.
Stipple standardStipple(int index);

/*!
 * A frame's dashes as KLayout has them (a line style): bit t set where the
 * t'th pixel along the line is drawn, \a length pixels repeated, counted
 * from the screen's left (a line more across than up) or bottom - as
 * KLayout counts them; no length: solid.
 */
struct LineStyle {
    quint32 bits = 0;
    int length = 0;
    QString name;

    bool isSolid() const { return length <= 0; }
    bool on(int t) const { return isSolid() || ((bits >> (((t % length) + length) % length)) & 1u) != 0; }
    bool operator==(const LineStyle& o) const { return bits == o.bits && length == o.length; }
};

/// KLayout's own line styles (I0 solid, I1 dotted, I2 dashed ... I7).
int standardLineStyleCount();
LineStyle standardLineStyle(int index);

/// How a layer is drawn: its frame and fill colours, the fill's pattern
/// (Qt::NoBrush: hollow), shown or hidden, and a name (a .lyp's).
struct LayerStyle {
    QColor frame;
    QColor fill;
    Qt::BrushStyle pattern = Qt::SolidPattern;
    bool visible = true;
    /// Shown but not drawn: read as a shown layer is - picked, snapped to,
    /// named under a stroke - while something else is drawn in its place
    /// (RF 2.5D's processed shapes in place of their conductors).
    bool drawn = true;
    QString name;
    /// Whether its shapes are painted.
    bool painted() const { return visible && drawn; }

    /// Drawn as KLayout draws it (a .lyp's own look): the stipple for the
    /// pattern, the frame's width and dashes, transparent, crossed and
    /// marked as the file says - and its colours as they are, never made
    /// to stand out from the background.
    bool klayout = false;
    std::shared_ptr<const Stipple> stipple;   ///< (klayout) the fill's bitmap
    LineStyle line;            ///< (klayout) the frame's dashes
    int width = 1;             ///< (klayout) the frame's width, pixels (0: none)
    bool transparent = false;  ///< (klayout) its colours mixed with what is under it
    bool xfill = false;        ///< (klayout) a box crossed corner to corner
    bool marked = false;       ///< (klayout) a small cross at each corner
    bool valid = true;         ///< as the file says; drawn either way, as KLayout draws it
    int animation = 0;         ///< (klayout) 0 none, 1 scrolling, 2 blinking, 3 blinking the other way
    int order = -1;            ///< drawn in this order, the higher over the lower; -1: by its index (KLayout's look: its row in KLayout's list, groups' rows counted)
    /// (klayout) A layer the .lyp names more than once: each entry's
    /// style in the list's order, each drawn in its order (where it is
    /// shown, and the layer is); this style the last's. Null otherwise.
    std::shared_ptr<const std::vector<LayerStyle>> passes;
};

/// A layer drawn in a style - a layer once for each of its passes.
struct DrawPass {
    int layer;
    const LayerStyle* style;
};

/// The style of the \a index'th layer when nothing says otherwise: one of
/// sixteen colours, and of eight patterns as the colours come round again.
LayerStyle paletteStyle(int index);

/// How far apart two colours are in lightness, as WCAG measures it: from
/// 1 (alike) to 21 (black on white).
double contrastRatio(const QColor& a, const QColor& b);
/// \a colour standing out from \a background by \a ratio at least:
/// darkened on a light background, lightened on a dark one - its hue and
/// saturation kept, and no more than it takes; as it is when it stands out
/// already.
QColor standingOut(const QColor& colour, const QColor& background, double ratio);
/// The contrast a layer is given on the canvas: between WCAG's 3 (for
/// graphics) and 4.5 (for text) - the palette's pastels, made for
/// KLayout's black, stand out on white, and a gold is still gold.
constexpr double LayerContrast = 3.5;
/// \a style with its frame and fill standing out from \a background by
/// LayerContrast; as it is when \a background is none.
LayerStyle standingOut(LayerStyle style, const QColor& background);

/// One entry of a KLayout layer properties file, as it is written: a layer
/// - or a group of them, its members - with what it gives (nothing given:
/// an invalid colour, an empty pattern, no value).
struct LayerEntry {
    QString name;
    QString source;            ///< "1/0@1", "M1 1/0", "*/*@*", ...
    QColor frame, fill;
    int frameBrightness = 0, fillBrightness = 0;
    QString dither;            ///< "I5", "C0" (the file's own first), or empty
    QString line;              ///< likewise
    std::optional<bool> visible, transparent, xfill, marked, valid;
    std::optional<int> width, animation;
    bool group = false;        ///< it has <group-members>
    QVector<LayerEntry> members;
};

/// A KLayout layer properties file (.lyp) as it is written: its entries in
/// order, and its own patterns and line styles (C0, C1, ... by their
/// order).
struct LayerProperties {
    QString file;
    QVector<LayerEntry> entries;
    QVector<Stipple> stipples;
    QVector<LineStyle> lines;
    bool isEmpty() const { return entries.isEmpty(); }
    /// The layers it lists (a group's members, not the group), in order.
    int leafCount() const;
};

/// Reads a .lyp - its first tab, when it has tabs. Empty, and why in
/// \a error, when it cannot be read or has no layers.
LayerProperties readLayerPropertiesFile(const QString& path, QString* error);
/// The same from its text (for the tests).
LayerProperties parseLayerProperties(const QByteArray& text, QString* error);

/// What a .lyp's source names: a layer and datatype (each a number, a
/// range "1-5" or any "*"), or a layer's name, of a layout (@1: the
/// first, the only one here; @*: any).
struct LayerSource {
    QString name;               ///< a layer's name, or empty
    bool numbered = false;      ///< a layer/datatype given
    int layerFrom = -1, layerTo = -1;        ///< -1: any
    int datatypeFrom = -1, datatypeTo = -1;  ///< -1: any
    int layout = 0;             ///< 0: any (@* or none), else @n
    bool isEmpty() const { return name.isEmpty() && !numbered; }
};
LayerSource parseLayerSource(const QString& text);
/// \a member's source within its group's (\a group): what it does not
/// say taken from the group's.
LayerSource withinGroup(const LayerSource& member, const LayerSource& group);
/// Whether \a source names \a info, a layer of the first layout.
bool sourceMatches(const LayerSource& source, const LayerInfo& info);

/// A colour made brighter (\a brightness > 0) or darker, as KLayout's
/// brightness makes it: each channel halved towards white or black at
/// ±128, by 2^(b/128).
QColor brightened(const QColor& colour, int brightness);

/*!
 * What a .lyp makes of a layout's layers. KLayout's look: each layer
 * drawn as the last entry naming it says - its group's settings where it
 * has none of its own, hidden with its group - in the file's order, the
 * later over the earlier; the layers it names none of after them, in the
 * palette's styles. The viewer's look: the file's colours, names and
 * visibility on the palette's patterns, in the layout's order. \a rows
 * the layer list as it shows them: the file's groups with their layers.
 */
struct LayerPlan {
    QVector<LayerStyle> styles;   ///< by Layout::layers' index
    struct Row {
        QString name;             ///< a group's (or its source)
        int layer = -1;           ///< a layer's index; -1: a group
        QVector<Row> children;
    };
    QVector<Row> rows;            ///< (KLayout's look) groups and layers in the file's order
};
LayerPlan planLayers(const Layout& layout, const LayerProperties& lyp, bool klayoutLook);

/// A KLayout layer properties file (.lyp): each layer's style, by its
/// layer and datatype (a source "1/0@1", "1/0" or "Metal1 1/0"). Empty, and
/// why in \a error, when it cannot be read.
QHash<LayerKey, LayerStyle> readLayerProperties(const QString& path, QString* error);

/// The .lyp that goes with \a layoutFile: its own (chip.lyp beside
/// chip.gds), else the only one in its folder; empty when there is none.
QString layerPropertiesBeside(const QString& layoutFile);

/// The styles of \a layout's layers in order: from \a lyp where it has
/// one, the palette's otherwise; a layer named by the file keeps its name
/// unless the .lyp gives one.
QVector<LayerStyle> stylesFor(const Layout& layout, const QHash<LayerKey, LayerStyle>& lyp);
/// The same from a .lyp read whole, in KLayout's look or the viewer's.
QVector<LayerStyle> stylesFor(const Layout& layout, const LayerProperties& lyp, bool klayoutLook);

// ----------------------------------------------------------------------
// Drawing

struct RenderOptions {
    int cell = -1;              ///< the cell shown
    int depth = 1 << 20;        ///< levels drawn below it; deeper cells as frames
    QTransform toDevice;        ///< µm to the device's pixels
    QRectF device;              ///< what is drawn, in the device's pixels
    const QVector<LayerStyle>* styles = nullptr;   ///< by Layout::layers' index
    bool labels = true;
    QColor frames;              ///< cells not drawn, and their names
    QColor text;                ///< the texts
    QColor background;          ///< when given, each layer's colours made to stand out from it (standingOut())
    QColor canvas;              ///< what is under the layers: a transparent one (KLayout's) mixed with it - AND on a light one, OR on a dark
    int tick = 0;               ///< (KLayout's animations) the step: a blinking layer shown on the even, a scrolling pattern a pixel on at each
    quint64 budget = 4000000;   ///< shapes at most; beyond them the drawing is incomplete
};

/// Device pixels a KLayout pattern's pixel takes on a device of \a ratio
/// (a Retina screen's 2: 2 by 2 - the pattern as large as on any other
/// screen, and as sharp).
int stipplePixels(qreal ratio);
/// The rows a KLayout layer's pattern is drawn lower than its first
/// layer's: one a place in KLayout's list (LayerStyle::order), 32 places
/// round. (KLayout's own: two layers of a pattern overlapping, their
/// patterns not on each other.)
int stippleOffset(const LayerStyle& style);
/// Whether a transparent layer is ANDed with \a canvas (a light one) -
/// else ORed.
bool mixesByAnd(const QColor& canvas);
/// The layers' indices in their drawing order (LayerStyle::order).
QVector<int> drawingOrder(const QVector<LayerStyle>& styles, int layers);
/// What is drawn of the layers, in order: each layer in its style, or in
/// each of its passes; a pass hidden left out (a layer hidden is the
/// caller's to leave out). \a styles must outlive the result.
std::vector<DrawPass> drawingPasses(const QVector<LayerStyle>& styles, int layers);
/// Whether a layer in \a style is drawn at animation step \a tick.
bool shownAtTick(const LayerStyle& style, int tick);

struct RenderStats {
    quint64 polygons = 0;       ///< drawn as outlines
    quint64 dots = 0;           ///< too small: a pixel each
    quint64 frames = 0;         ///< cells deeper than the depth
    quint64 labels = 0;
    bool incomplete = false;    ///< the budget ran out
};

/// Draws \a options.cell of \a layout as \a options say.
RenderStats render(QPainter& painter, const Layout& layout, const RenderOptions& options);
/// What render() would draw, counted - nothing drawn, no outline kept (the
/// counts of a view the GPU draws: its own drawing draws every shape).
RenderStats countDrawn(const Layout& layout, const RenderOptions& options);

/// toDevice for a view of \a scale pixels per µm with \a center (µm) in
/// the middle of \a device - y upwards, as layouts have it.
QTransform viewTransform(QPointF center, double scale, const QRectF& device);

// ----------------------------------------------------------------------
// Searching

/// A shape or a text found in a cell, or in a cell it places: where it is
/// defined and how it is placed in the cell searched.
struct Found {
    int cell = -1;              ///< the cell it is defined in
    int shape = -1;             ///< Cell::shapes' index, or -1
    int label = -1;             ///< Cell::labels' index, or -1
    quint64 copy = 0;           ///< which copy of its repetition
    QTransform transform;       ///< its cell's coordinates to the searched cell's
    QVector<int> via;           ///< the cells from the searched one down to its own

    bool isText() const { return label >= 0; }
};

struct Query {
    int cell = -1;
    QRectF region;              ///< µm, the cell's coordinates (a point, a line too); none (QRectF()): everywhere
    int depth = 1 << 20;        ///< levels below the cell looked into
    QVector<bool> layers;       ///< by Layout::layers' index; empty: all
    bool labels = true;
};

/// Calls \a each with every shape and text of \a query.cell (and of the
/// cells it places, to the depth) whose bounds meet the region, until it
/// returns false.
void search(const Layout& layout, const Query& query, const std::function<bool(const Found&)>& each);

/// A placement of a cell found in a cell, or in a cell it places: whose
/// placement it is, and how it is placed in the cell searched.
struct Placement {
    int parent = -1;            ///< the cell it is a placement in
    int instance = -1;          ///< its Cell::instances' index in the parent
    quint64 copy = 0;           ///< which copy of its repetition (0: the first, or the only one)
    QTransform transform;       ///< the placed cell's coordinates to the searched cell's
    QVector<int> via;           ///< the cells from the searched one down to the parent
};

/// Calls \a each with every placement of the cell \a placed in
/// \a query.cell, and in the cells it places to the query's depth, whose
/// copy meets the query's region, until it returns false. Only cells that
/// place it somewhere below them are looked into. (The query's layers and
/// texts are not read.)
void placements(const Layout& layout, const Query& query, int placed, const std::function<bool(const Placement&)>& each);

/// Calls \a each with the index of every placement of \a cell whose
/// bounds (with all its copies) meet \a region, in order, until it
/// returns false - looked up in the cell's index when it has one.
void instancesMeeting(const Cell& cell, const QRectF& region, const std::function<bool(int)>& each);

/// Which copy of \a repetition the one at \a offset is (its index).
quint64 copyAt(const Repetition& repetition, QPointF offset);

/// \a found's outline (a text: its origin), in the searched cell's µm.
QPolygonF outlineOf(const Layout& layout, const Found& found);
/// Its spine, for a path; empty otherwise.
QPolygonF spineOf(const Layout& layout, const Found& found);
/// Whether \a point (µm, the searched cell's) is in it, or within
/// \a tolerance of its outline.
bool hits(const Layout& layout, const Found& found, QPointF point, double tolerance);

/// The nearest vertex, else the nearest point of an edge, of a shape of
/// \a query within \a tolerance (µm) of \a point; \a point itself, on
/// the database grid, when there is none. For a ruler. \a shapes (µm, the
/// searched cell's, each a closed loop) are looked at alike: what a tab
/// draws over the layout and is no shape of it - an RF 2.5D model's own.
QPointF snap(const Layout& layout, const Query& query, QPointF point, double tolerance, const QList<QPolygonF>& shapes = {});

/// "text", else "polygon" - a path's too: a Found alone does not tell.
QString kindName(const Found& found);
/// A number of µm with as many decimals as the database unit has.
QString micrometres(const Layout& layout, double value);

} // namespace qucs_s::layout

#endif // QUCS_LAYOUT_H
