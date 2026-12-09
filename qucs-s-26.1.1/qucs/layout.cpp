/*
 * layout.cpp - a GDSII or OASIS layout, read for its viewer (layoutdoc.h)
 *              and Claude's tools: cells of shapes, paths and texts on
 *              layers, and placements of other cells; read with gdstk,
 *              drawn with QPainter, searched by place
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "layout.h"

#include "fem_import.h"

#include <QBitArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QMutex>
#include <QPaintEngine>
#include <QPainter>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryFile>
#include <QXmlStreamReader>

#include <gdstk/gdstk.hpp>
#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qucs_s::layout {

namespace {

// How deep a drawing or a search goes down the hierarchy at most, whatever
// it was asked: deeper cells drawn as frames, not looked into. (A file's
// chain of 3000 cells, by recursion, overflowed even a main thread's
// stack.)
constexpr int MaxLevels = 256;

QString tr(const char* text)
{
    return QCoreApplication::translate("Layout", text);
}

// Rectangles as boxes: QRectF's intersects() and united() leave out one of
// no width or height - a text's point, a line of a path.
bool meets(const QRectF& a, const QRectF& b)
{
    return a.left() <= b.right() && b.left() <= a.right() && a.top() <= b.bottom() && b.top() <= a.bottom();
}

// A region of no width or height - a point, a line - given a breadth too
// small to matter: a repetition takes a box of none for everywhere, and
// gave every copy of an array for a line or a point.
QRectF solid(const QRectF& r)
{
    if (r.width() > 0 && r.height() > 0) return r;
    const double tiny = 1e-9 * std::max({1.0, std::abs(r.left()), std::abs(r.top()), std::abs(r.right()), std::abs(r.bottom())});
    const double dx = r.width() > 0 ? 0 : tiny, dy = r.height() > 0 ? 0 : tiny;
    return r.adjusted(-dx, -dy, dx, dy);
}

// Whether \a region holds half of \a bounds or more: then going through
// all of a cell is quicker than its index (a view fitted to it took the
// index's way, half as fast again).
bool mostOf(const QRectF& region, const QRectF& bounds)
{
    const double w = std::min(region.right(), bounds.right()) - std::max(region.left(), bounds.left());
    const double h = std::min(region.bottom(), bounds.bottom()) - std::max(region.top(), bounds.top());
    return w > 0 && h > 0 && w * h >= 0.5 * bounds.width() * bounds.height();
}

// The indices of a cell's shapes, texts or placements that may meet a
// region, in order: from its index, or all of them - when it has none, or
// the region holds most of the cell (\a all: mostOf()).
class Near
{
public:
    Near(const BoxTree* tree, qsizetype count, const QRectF& region, bool all) : a_count(count)
    {
        a_all = all || tree == nullptr || tree->size() != quint32(count);
        if (!a_all) tree->query(region, a_ids);
    }
    qsizetype size() const { return a_all ? a_count : qsizetype(a_ids.size()); }
    int operator[](qsizetype k) const { return a_all ? int(k) : int(a_ids[std::size_t(k)]); }

private:
    qsizetype a_count;
    bool a_all = true;
    std::vector<quint32> a_ids;
};

// A cell's parts with fewer than this many are gone through, not indexed.
constexpr qsizetype IndexedFrom = 64;

struct Box {
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    bool empty = true;
    void add(double x, double y)
    {
        if (empty) {
            x1 = x2 = x;
            y1 = y2 = y;
            empty = false;
            return;
        }
        x1 = std::min(x1, x);
        x2 = std::max(x2, x);
        y1 = std::min(y1, y);
        y2 = std::max(y2, y);
    }
    void add(const QRectF& r)
    {
        add(r.left(), r.top());
        add(r.right(), r.bottom());
    }
    QRectF rect() const { return empty ? QRectF() : QRectF(QPointF(x1, y1), QPointF(x2, y2)); }
};

// ----------------------------------------------------------------------
// The file: what it is, and a path gdstk opens.

enum class Kind { Gds, GzippedGds, Oasis, Unknown };

Kind kindOf(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return Kind::Unknown;
    const QByteArray head = f.read(16);
    if (head.startsWith("%SEMI-OASIS\r\n")) return Kind::Oasis;
    if (head.size() >= 2 && uchar(head[0]) == 0x1f && uchar(head[1]) == 0x8b) return Kind::GzippedGds;
    // A HEADER record: 6 bytes, record 0x00, two-byte integers.
    if (head.size() >= 4 && head[0] == 0 && head[1] == 6 && head[2] == 0 && head[3] == 2) return Kind::Gds;
    return Kind::Unknown;
}

// The bytes of a gzipped file inflated into \a into.
bool gunzip(const QString& path, QFile& into, QString* error)
{
    QFile in(path);
    if (!in.open(QIODevice::ReadOnly)) {
        *error = in.errorString();
        return false;
    }
    z_stream z{};
    if (inflateInit2(&z, 15 + 32) != Z_OK) {   // (+32: a gzip header)
        *error = tr("zlib could not be started.");
        return false;
    }
    QByteArray input;
    QByteArray output(1 << 18, Qt::Uninitialized);
    int status = Z_OK;
    while (status != Z_STREAM_END) {
        if (z.avail_in == 0) {
            input = in.read(1 << 18);
            if (input.isEmpty()) break;
            z.next_in = reinterpret_cast<Bytef*>(input.data());
            z.avail_in = uInt(input.size());
        }
        z.next_out = reinterpret_cast<Bytef*>(output.data());
        z.avail_out = uInt(output.size());
        status = inflate(&z, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END) break;
        into.write(output.constData(), output.size() - z.avail_out);
    }
    inflateEnd(&z);
    if (status != Z_STREAM_END) {
        *error = tr("It is not whole: its compressed data ends early or is damaged.");
        return false;
    }
    into.flush();
    return true;
}

// gdstk opens files by a char* name with fopen(): on Windows in the
// local code page, which a name of other letters is not.
bool openableByName(const QString& path)
{
#ifdef Q_OS_WIN
    for (QChar c : path)
        if (c.unicode() > 127) return false;
#else
    Q_UNUSED(path);
#endif
    return true;
}

FILE* openFile(const QString& path, const char* mode)
{
#ifdef Q_OS_WIN
    const QString wideMode = QString::fromLatin1(mode);
    return _wfopen(reinterpret_cast<const wchar_t*>(path.utf16()), reinterpret_cast<const wchar_t*>(wideMode.utf16()));
#else
    return fopen(QFile::encodeName(path).constData(), mode);
#endif
}

// gdstk tells what it reads to one FILE* of its own (error_logger): one
// read at a time, what it said kept - the multiphysics engine's reads too.
QMutex& readLock()
{
    return qucs_s::fem::gdstkLock();
}

// ----------------------------------------------------------------------
// gdstk's library taken into ours.

Properties propertiesOf(const gdstk::Property* p)
{
    Properties result;
    for (; p != nullptr; p = p->next) {
        QString name = p->name != nullptr ? QString::fromUtf8(p->name) : QString();
        QStringList values;
        for (const gdstk::PropertyValue* v = p->value; v != nullptr; v = v->next) {
            switch (v->type) {
            case gdstk::PropertyType::UnsignedInteger: values << QString::number(v->unsigned_integer); break;
            case gdstk::PropertyType::Integer: values << QString::number(v->integer); break;
            case gdstk::PropertyType::Real: values << QString::number(v->real, 'g', 15); break;
            case gdstk::PropertyType::String: {
                qsizetype n = qsizetype(v->count);
                while (n > 0 && v->bytes[n - 1] == 0) --n;
                values << QString::fromUtf8(reinterpret_cast<const char*>(v->bytes), n);
                break;
            }
            }
        }
        // A GDSII property: its attribute and its text.
        if (name == QLatin1String("S_GDS_PROPERTY") && values.size() >= 2) {
            name = values.takeFirst();
        }
        result.append({name, values.join(QStringLiteral(", "))});
    }
    return result;
}

qint32 repetitionOf(Cell& cell, const gdstk::Repetition& r)
{
    Repetition out;
    switch (r.type) {
    case gdstk::RepetitionType::None: return -1;
    case gdstk::RepetitionType::Rectangular:
        out.columns = std::max<quint64>(1, r.columns);
        out.rows = std::max<quint64>(1, r.rows);
        out.v1 = QPointF(r.spacing.x, 0);
        out.v2 = QPointF(0, r.spacing.y);
        break;
    case gdstk::RepetitionType::Regular:
        out.columns = std::max<quint64>(1, r.columns);
        out.rows = std::max<quint64>(1, r.rows);
        out.v1 = QPointF(r.v1.x, r.v1.y);
        out.v2 = QPointF(r.v2.x, r.v2.y);
        break;
    case gdstk::RepetitionType::Explicit:
        out.type = Repetition::Type::Explicit;
        out.offsets.reserve(qsizetype(r.offsets.count + 1));
        out.offsets.append(QPointF(0, 0));
        for (uint64_t i = 0; i < r.offsets.count; ++i) out.offsets.append(QPointF(r.offsets[i].x, r.offsets[i].y));
        break;
    case gdstk::RepetitionType::ExplicitX:
    case gdstk::RepetitionType::ExplicitY:
        out.type = Repetition::Type::Explicit;
        out.offsets.reserve(qsizetype(r.coords.count + 1));
        out.offsets.append(QPointF(0, 0));
        for (uint64_t i = 0; i < r.coords.count; ++i)
            out.offsets.append(r.type == gdstk::RepetitionType::ExplicitX ? QPointF(r.coords[i], 0) : QPointF(0, r.coords[i]));
        break;
    }
    cell.repetitions.append(out);
    return qint32(cell.repetitions.size() - 1);
}

qint32 propertiesIndex(Cell& cell, const gdstk::Property* p)
{
    if (p == nullptr) return -1;
    cell.properties.append(propertiesOf(p));
    return qint32(cell.properties.size() - 1);
}

QString endsOf(gdstk::EndType type)
{
    switch (type) {
    case gdstk::EndType::Flush: return QStringLiteral("flush");
    case gdstk::EndType::Round:
    case gdstk::EndType::Smooth: return QStringLiteral("round");
    case gdstk::EndType::HalfWidth: return QStringLiteral("extended by half its width");
    case gdstk::EndType::Extended: return QStringLiteral("extended");
    case gdstk::EndType::Function: return QStringLiteral("custom");
    }
    return QString();
}

// The layers by their tags, numbered once all are known.
struct Layers {
    QHash<gdstk::Tag, quint32> byTag;   // the order they were met; numbered later
    QVector<gdstk::Tag> tags;
    quint32 of(gdstk::Tag tag)
    {
        auto it = byTag.constFind(tag);
        if (it != byTag.constEnd()) return it.value();
        const quint32 i = quint32(tags.size());
        byTag.insert(tag, i);
        tags.append(tag);
        return i;
    }
};

void addOutline(Cell& cell, Shape& shape, const gdstk::Array<gdstk::Vec2>& points)
{
    shape.first = quint32(cell.points.size());
    Box box;
    // (A point the same as the one before it, or the last as the first, left
    //  out: gdstk's outline of a path has some twice: "(-32.5, -2.5) twice".)
    for (uint64_t i = 0; i < points.count; ++i) {
        const QPointF p(points[i].x, points[i].y);
        if (cell.points.size() > qsizetype(shape.first) && cell.points.last() == p) continue;
        if (i + 1 == points.count && i > 0 && cell.points.size() > qsizetype(shape.first) + 1 && cell.points.at(shape.first) == p) continue;
        cell.points.append(p);
        box.add(points[i].x, points[i].y);
    }
    shape.count = quint32(cell.points.size() - shape.first);
    shape.bounds = box.rect();
}

void takeCell(const gdstk::Cell& from, Cell& cell, const QHash<const gdstk::Cell*, int>& index, Layers& layers,
              QSet<QString>& missing, QStringList& warnings)
{
    cell.name = QString::fromUtf8(from.name);
    cell.own = propertiesOf(from.properties);
    for (uint64_t i = 0; i < from.polygon_array.count; ++i) {
        const gdstk::Polygon* p = from.polygon_array[i];
        if (p->point_array.count == 0) continue;
        Shape s;
        addOutline(cell, s, p->point_array);
        s.layer = layers.of(p->tag);
        s.repetition = repetitionOf(cell, p->repetition);
        s.properties = propertiesIndex(cell, p->properties);
        cell.shapes.append(s);
    }
    const auto addPath = [&](gdstk::Array<gdstk::Polygon*>& outlines, const gdstk::Array<gdstk::Vec2>& spine, double width,
                             const QString& ends, const gdstk::Repetition& repetition, const gdstk::Property* properties) {
        PathInfo info;
        info.width = width;
        info.ends = ends;
        info.first = quint32(cell.points.size());
        info.count = quint32(spine.count);
        for (uint64_t k = 0; k < spine.count; ++k) cell.points.append(QPointF(spine[k].x, spine[k].y));
        cell.paths.append(info);
        const qint32 pathIndex = qint32(cell.paths.size() - 1);
        const qint32 rep = repetitionOf(cell, repetition);
        const qint32 props = propertiesIndex(cell, properties);
        for (uint64_t k = 0; k < outlines.count; ++k) {
            gdstk::Polygon* p = outlines[k];
            if (p->point_array.count > 0) {
                Shape s;
                s.kind = ShapeKind::Path;
                addOutline(cell, s, p->point_array);
                s.layer = layers.of(p->tag);
                s.repetition = rep;
                s.properties = props;
                s.path = pathIndex;
                cell.shapes.append(s);
            }
            p->clear();
            gdstk::free_allocation(p);
        }
        outlines.clear();
    };
    for (uint64_t i = 0; i < from.flexpath_array.count; ++i) {
        gdstk::FlexPath* path = from.flexpath_array[i];
        gdstk::Array<gdstk::Polygon*> outlines = {};
        if (path->to_polygons(false, 0, outlines) != gdstk::ErrorCode::NoError && outlines.count == 0) {
            warnings << tr("A path of %1 could not be drawn: left out.").arg(cell.name);
            continue;
        }
        double width = 0;
        QString ends;
        if (path->num_elements > 0) {
            const gdstk::FlexPathElement& el = path->elements[0];
            if (el.half_width_and_offset.count > 0) width = 2 * el.half_width_and_offset[0].x;
            ends = endsOf(el.end_type);
        }
        addPath(outlines, path->spine.point_array, width, ends, path->repetition, path->properties);
    }
    for (uint64_t i = 0; i < from.robustpath_array.count; ++i) {
        gdstk::RobustPath* path = from.robustpath_array[i];
        gdstk::Array<gdstk::Polygon*> outlines = {};
        if (path->to_polygons(false, 0, outlines) != gdstk::ErrorCode::NoError && outlines.count == 0) {
            warnings << tr("A path of %1 could not be drawn: left out.").arg(cell.name);
            continue;
        }
        gdstk::Array<gdstk::Vec2> spine = {};
        path->spine(spine);
        double width = 0;
        if (path->num_elements > 0 && path->elements[0].width_array.count > 0)
            width = path->elements[0].width_array[0].initial_value * path->width_scale;
        addPath(outlines, spine, width, QString(), path->repetition, path->properties);
        spine.clear();
    }
    for (uint64_t i = 0; i < from.label_array.count; ++i) {
        const gdstk::Label* l = from.label_array[i];
        Label label;
        label.text = l->text != nullptr ? QString::fromUtf8(l->text) : QString();
        label.origin = QPointF(l->origin.x, l->origin.y);
        label.layer = layers.of(l->tag) | 0x80000000u;   // (a text's: told apart below)
        label.rotation = l->rotation * 180.0 / M_PI;
        label.magnification = l->magnification;
        label.mirrored = l->x_reflection;
        label.repetition = repetitionOf(cell, l->repetition);
        label.properties = propertiesIndex(cell, l->properties);
        cell.labels.append(label);
    }
    for (uint64_t i = 0; i < from.reference_array.count; ++i) {
        const gdstk::Reference* r = from.reference_array[i];
        Instance inst;
        if (r->type == gdstk::ReferenceType::Cell) {
            inst.cell = index.value(r->cell, -1);
        } else {
            const char* name = r->type == gdstk::ReferenceType::Name ? r->name : (r->rawcell != nullptr ? r->rawcell->name : nullptr);
            if (name != nullptr) missing.insert(QString::fromUtf8(name));
        }
        inst.origin = QPointF(r->origin.x, r->origin.y);
        inst.rotation = r->rotation * 180.0 / M_PI;
        inst.magnification = r->magnification == 0 ? 1 : r->magnification;
        inst.mirrored = r->x_reflection;
        inst.repetition = repetitionOf(cell, r->repetition);
        inst.properties = propertiesIndex(cell, r->properties);
        cell.instances.append(inst);
    }
}

// The bounds of every cell, bottom up; a placement that makes a cell its
// own ancestor is taken out (the file is wrong). (Down the hierarchy on a
// stack of its own: a file's chain of cells thousands deep, by recursion,
// could overflow a thread's.)
void finish(Layout& layout)
{
    const int n = int(layout.cells.size());
    QVector<char> state(n, 0);   // 0 not seen, 1 on the way down, 2 done
    struct Going {
        int cell;
        int next = 0;            // its instance looked at
        Box box;
        int depth = 0;
    };
    std::vector<Going> path;
    auto enter = [&layout, &state, &path](int c) {
        state[c] = 1;
        Cell& cell = layout.cells[c];
        Box box;
        for (const Shape& s : cell.shapes) {
            if (s.repetition >= 0) box.add(cell.repetitions[s.repetition].extent(s.bounds));
            else box.add(s.bounds);
        }
        for (const Label& l : cell.labels) {
            const QRectF at(l.origin, QSizeF(0, 0));   // (a point: Box keeps it)
            box.add(l.repetition >= 0 ? cell.repetitions[l.repetition].extent(at) : at);
        }
        cell.ownBounds = box.rect();
        path.push_back({c, 0, box, 0});
    };
    for (int root = 0; root < n; ++root) {
        if (state[root] != 0) continue;
        enter(root);
        while (!path.empty()) {
            Going& g = path.back();
            Cell& cell = layout.cells[g.cell];
            if (g.next < cell.instances.size()) {
                Instance& inst = cell.instances[g.next];
                if (inst.cell < 0) {
                    ++g.next;
                    continue;
                }
                if (state[inst.cell] == 1) {
                    layout.warnings << tr("%1 places %2, which places it: that placement is left out.")
                                           .arg(cell.name, layout.cells[inst.cell].name);
                    inst.cell = -1;
                    ++g.next;
                    continue;
                }
                if (state[inst.cell] == 0) {
                    // (Down to it; back at this instance once it is done.)
                    enter(inst.cell);
                    continue;
                }
                const Cell& child = layout.cells[inst.cell];
                g.depth = std::max(g.depth, child.depth + 1);
                ++g.next;
                if (child.bounds.isNull() && child.shapes.isEmpty() && child.labels.isEmpty() && child.instances.isEmpty()) continue;
                const QRectF one = inst.transform().mapRect(child.bounds);
                inst.bounds = inst.repetition >= 0 ? cell.repetitions[inst.repetition].extent(one) : one;
                g.box.add(inst.bounds);
                continue;
            }
            cell.bounds = g.box.rect();
            cell.depth = g.depth;
            state[g.cell] = 2;
            path.pop_back();
        }
    }

    // KLayout's context cell, if no cell places it: its references (one to
    // each PCell and library cell) neither placements nor parents - a PCell
    // only it refers to is a top cell.
    if (const int c = layout.cellIndex(QStringLiteral("$$$CONTEXT_INFO$$$")); c >= 0) {
        bool placed = false;
        for (const Cell& cell : std::as_const(layout.cells))
            for (const Instance& inst : cell.instances) placed = placed || inst.cell == c;
        if (!placed) layout.contextCell = c;
    }
    for (Cell& cell : layout.cells) {
        if (&cell - layout.cells.data() == layout.contextCell) continue;
        QSet<int> placed;
        for (const Instance& inst : cell.instances) {
            if (inst.cell < 0) continue;
            placed.insert(inst.cell);
            layout.instanceCount += inst.repetition >= 0 ? cell.repetitions[inst.repetition].count() : 1;
        }
        for (int child : placed) layout.cells[child].parents++;
    }
    for (int c = 0; c < n; ++c)
        if (layout.cells[c].parents == 0 && c != layout.contextCell) layout.topCells.append(c);
    std::sort(layout.topCells.begin(), layout.topCells.end(), [&](int a, int b) {
        const QRectF& ra = layout.cells[a].bounds;
        const QRectF& rb = layout.cells[b].bounds;
        const double aa = ra.width() * ra.height(), ab = rb.width() * rb.height();
        if (aa != ab) return aa > ab;
        if (layout.cells[a].depth != layout.cells[b].depth) return layout.cells[a].depth > layout.cells[b].depth;
        return layout.cells[a].name < layout.cells[b].name;
    });
    // A cell of many shapes, texts or placements indexed by where they are,
    // with all their copies - the boxes its drawing and its searches test.
    for (Cell& cell : layout.cells) {
        if (cell.shapes.size() < IndexedFrom && cell.labels.size() < IndexedFrom && cell.instances.size() < IndexedFrom) continue;
        auto index = std::make_shared<CellIndex>();
        std::vector<QRectF> boxes;
        if (cell.shapes.size() >= IndexedFrom) {
            boxes.reserve(std::size_t(cell.shapes.size()));
            for (const Shape& sh : std::as_const(cell.shapes))
                boxes.push_back(sh.repetition >= 0 ? cell.repetitions.at(sh.repetition).extent(sh.bounds) : sh.bounds);
            index->shapes = BoxTree(boxes);
        }
        if (cell.labels.size() >= IndexedFrom) {
            boxes.clear();
            for (const Label& l : std::as_const(cell.labels)) {
                const QRectF at(l.origin, QSizeF(0, 0));
                boxes.push_back(l.repetition >= 0 ? cell.repetitions.at(l.repetition).extent(at) : at);
            }
            index->labels = BoxTree(boxes);
        }
        if (cell.instances.size() >= IndexedFrom) {
            boxes.clear();
            for (const Instance& inst : std::as_const(cell.instances)) boxes.push_back(inst.bounds);
            index->instances = BoxTree(boxes);
        }
        cell.index = std::move(index);
    }
}

} // namespace

// ----------------------------------------------------------------------
// Repetitions

QPointF Repetition::offset(quint64 i) const
{
    if (type == Type::Explicit) return i < quint64(offsets.size()) ? offsets.at(qsizetype(i)) : QPointF();
    const quint64 column = i % columns, row = i / columns;
    return double(column) * v1 + double(row) * v2;
}

QRectF Repetition::extent(const QRectF& r) const
{
    Box box;
    if (type == Type::Explicit) {
        for (const QPointF& o : offsets) box.add(r.translated(o));
    } else {
        const QPointF last1 = double(columns - 1) * v1, last2 = double(rows - 1) * v2;
        for (const QPointF& o : {QPointF(0, 0), last1, last2, last1 + last2}) box.add(r.translated(o));
    }
    return box.rect();
}

bool Repetition::forEach(const QRectF& r, const QRectF& visible, const std::function<bool(QPointF)>& each) const
{
    return forEachCopy(r, visible, [&each](QPointF o, quint64) { return each(o); });
}

bool Repetition::forEachCopy(const QRectF& r, const QRectF& visible, const std::function<bool(QPointF, quint64)>& each) const
{
    if (type == Type::Explicit) {
        for (qsizetype k = 0; k < offsets.size(); ++k) {
            const QPointF& o = offsets.at(k);
            if (!visible.isValid() || meets(r.translated(o), visible))
                if (!each(o, quint64(k))) return false;
        }
        return true;
    }
    quint64 c0 = 0, c1 = columns - 1, r0 = 0, r1 = rows - 1;
    if (visible.isValid()) {
        // The offsets o that bring r into sight: a rectangle q; the
        // indices whose offsets can be in it, from the inverse of [v1 v2].
        const QRectF q(QPointF(visible.left() - r.right(), visible.top() - r.bottom()),
                       QPointF(visible.right() - r.left(), visible.bottom() - r.top()));
        const double det = v1.x() * v2.y() - v1.y() * v2.x();
        const auto range = [](double lo, double hi, quint64 count, quint64& from, quint64& to) {
            if (hi < 0 || lo > double(count - 1)) return false;
            from = quint64(std::max(0.0, std::floor(lo)));
            to = quint64(std::min(double(count - 1), std::ceil(hi)));
            return true;
        };
        // Along one vector (the other has one copy, or none to go by).
        const auto along = [&](QPointF v, double& lo, double& hi) {
            lo = -1e300;
            hi = 1e300;
            for (int axis = 0; axis < 2; ++axis) {
                const double d = axis == 0 ? v.x() : v.y();
                const double a = axis == 0 ? q.left() : q.top(), b = axis == 0 ? q.right() : q.bottom();
                if (d == 0) {
                    if (a > 0 || b < 0) return false;
                    continue;
                }
                double t0 = a / d, t1 = b / d;
                if (t0 > t1) std::swap(t0, t1);
                lo = std::max(lo, t0);
                hi = std::min(hi, t1);
            }
            return lo <= hi;
        };
        if (rows == 1 || columns == 1) {
            const QPointF v = rows == 1 ? v1 : v2;
            const quint64 count = rows == 1 ? columns : rows;
            double lo, hi;
            if (count > 1) {
                if (!along(v, lo, hi)) return true;
                quint64 from, to;
                if (!range(lo, hi, count, from, to)) return true;
                if (rows == 1) c0 = from, c1 = to;
                else r0 = from, r1 = to;
            }
        } else if (det != 0) {
            double i0 = 1e300, i1 = -1e300, j0 = 1e300, j1 = -1e300;
            for (const QPointF& o : {q.topLeft(), q.topRight(), q.bottomLeft(), q.bottomRight()}) {
                const double i = (o.x() * v2.y() - o.y() * v2.x()) / det;
                const double j = (v1.x() * o.y() - v1.y() * o.x()) / det;
                i0 = std::min(i0, i), i1 = std::max(i1, i), j0 = std::min(j0, j), j1 = std::max(j1, j);
            }
            if (!range(i0, i1, columns, c0, c1) || !range(j0, j1, rows, r0, r1)) return true;
        }
    }
    for (quint64 row = r0; row <= r1; ++row)
        for (quint64 column = c0; column <= c1; ++column) {
            const QPointF o = double(column) * v1 + double(row) * v2;
            if (!visible.isValid() || meets(r.translated(o), visible))
                if (!each(o, row * columns + column)) return false;
        }
    return true;
}

QTransform Instance::transform() const
{
    QTransform t;
    t.translate(origin.x(), origin.y());
    t.rotate(rotation);
    t.scale(magnification, magnification);
    if (mirrored) t.scale(1, -1);
    return t;
}

// ----------------------------------------------------------------------
// Where a cell's shapes, texts and placements are

namespace {

// A sort key of a box's middle, a NaN's 0 (std::sort needs an order).
double middle(double a, double b)
{
    const double m = a / 2 + b / 2;
    return std::isnan(m) ? 0.0 : m;
}

} // namespace

BoxTree::BoxTree(const std::vector<QRectF>& boxes)
{
    a_count = quint32(boxes.size());
    // A box of NaNs meets nothing: left out, as meets() leaves it.
    std::vector<quint32> items;
    items.reserve(boxes.size());
    for (quint32 i = 0; i < a_count; ++i) {
        const QRectF& b = boxes[i];
        if (std::isnan(b.left()) || std::isnan(b.right()) || std::isnan(b.top()) || std::isnan(b.bottom())) continue;
        items.push_back(i);
    }
    // Packed bottom up, Sort-Tile-Recursive: the boxes by their middles'
    // x in vertical slices, each by y, Fanout to a node; the nodes alike.
    struct Entry {
        double x1, y1, x2, y2;
        quint32 id;
    };
    std::vector<Entry> entries;
    entries.reserve(items.size());
    for (quint32 i : items) {
        const QRectF& b = boxes[i];
        entries.push_back({std::min(b.left(), b.right()), std::min(b.top(), b.bottom()), std::max(b.left(), b.right()), std::max(b.top(), b.bottom()), i});
    }
    bool leaves = true;
    while (leaves || entries.size() > 1) {
        const std::size_t n = entries.size();
        const std::size_t nodes = (n + Fanout - 1) / Fanout;
        const std::size_t slices = std::max<std::size_t>(1, std::size_t(std::ceil(std::sqrt(double(nodes)))));
        const std::size_t perSlice = slices * Fanout;
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return middle(a.x1, a.x2) < middle(b.x1, b.x2); });
        for (std::size_t s = 0; s < n; s += perSlice)
            std::sort(entries.begin() + std::ptrdiff_t(s), entries.begin() + std::ptrdiff_t(std::min(n, s + perSlice)),
                      [](const Entry& a, const Entry& b) { return middle(a.y1, a.y2) < middle(b.y1, b.y2); });
        std::vector<Node> level;
        level.reserve(nodes);
        std::vector<Entry> up;
        up.reserve(nodes);
        // (A node's children: the next level down's [first, first + count) -
        // the leaves' in a_order.)
        std::vector<quint32> below;
        below.reserve(n);
        for (const Entry& e : entries) below.push_back(e.id);
        for (std::size_t first = 0; first < n; first += Fanout) {
            const std::size_t last = std::min(n, first + Fanout);
            Node node{entries[first].x1, entries[first].y1, entries[first].x2, entries[first].y2, quint32(first), quint32(last - first)};
            for (std::size_t k = first + 1; k < last; ++k) {
                node.x1 = std::min(node.x1, entries[k].x1);
                node.y1 = std::min(node.y1, entries[k].y1);
                node.x2 = std::max(node.x2, entries[k].x2);
                node.y2 = std::max(node.y2, entries[k].y2);
            }
            up.push_back({node.x1, node.y1, node.x2, node.y2, quint32(level.size())});
            level.push_back(node);
        }
        if (leaves) {
            a_order = std::move(below);
        } else {
            // (The level below put in the order its parents take it.)
            std::vector<Node>& lower = a_levels.back();
            std::vector<Node> sorted;
            sorted.reserve(lower.size());
            for (quint32 id : below) sorted.push_back(lower[id]);
            lower = std::move(sorted);
        }
        a_levels.push_back(std::move(level));
        entries = std::move(up);
        leaves = false;
        if (n <= Fanout) break;
    }
}

void BoxTree::query(const QRectF& region, std::vector<quint32>& out) const
{
    if (a_levels.empty()) return;
    const double x1 = std::min(region.left(), region.right()), x2 = std::max(region.left(), region.right());
    const double y1 = std::min(region.top(), region.bottom()), y2 = std::max(region.top(), region.bottom());
    const auto meetsNode = [&](const Node& n) { return n.x1 <= x2 && x1 <= n.x2 && n.y1 <= y2 && y1 <= n.y2; };
    const std::size_t start = out.size();
    // (level, node) pairs still to look into, the top level's first.
    std::vector<std::pair<int, quint32>> going;
    const int top = int(a_levels.size()) - 1;
    for (quint32 k = 0; k < quint32(a_levels[std::size_t(top)].size()); ++k) going.push_back({top, k});
    while (!going.empty()) {
        const auto [level, k] = going.back();
        going.pop_back();
        const Node& node = a_levels[std::size_t(level)][k];
        if (!meetsNode(node)) continue;
        if (level == 0) {
            for (quint32 j = node.first; j < node.first + node.count; ++j) out.push_back(a_order[j]);
        } else {
            for (quint32 j = node.first; j < node.first + node.count; ++j) going.push_back({level - 1, j});
        }
    }
    std::sort(out.begin() + std::ptrdiff_t(start), out.end());
}

// ----------------------------------------------------------------------
// Reading

bool isLayoutFile(const QString& path)
{
    const QString name = QFileInfo(path).fileName().toLower();
    static const QStringList suffixes{QStringLiteral(".gds"), QStringLiteral(".gds2"), QStringLiteral(".gdsii"),
                                      QStringLiteral(".gds.gz"), QStringLiteral(".oas"), QStringLiteral(".oasis")};
    for (const QString& s : suffixes)
        if (name.endsWith(s) && name.size() > s.size()) return true;
    return false;
}

namespace {
std::atomic_int g_reads{0};
}

int readsGoing()
{
    return g_reads.load();
}

std::shared_ptr<Layout> read(const QString& path, QString* error, const std::atomic_bool* cancelled, Progress* progress)
{
    g_reads++;
    struct Done {
        ~Done() { g_reads--; }
    } done;
    QString dummy;
    if (error == nullptr) error = &dummy;
    const auto stopped = [cancelled] { return cancelled != nullptr && cancelled->load(); };
    if (progress != nullptr) progress->store(-1);
    if (!QFileInfo(path).isFile()) {
        *error = tr("There is no file %1.").arg(QDir::toNativeSeparators(path));
        return nullptr;
    }
    const Kind kind = kindOf(path);
    if (kind == Kind::Unknown) {
        *error = tr("%1 is not a GDSII or OASIS layout: it does not begin as one.").arg(QFileInfo(path).fileName());
        return nullptr;
    }

    // What gdstk opens: the file, or a copy it can open by name (inflated,
    // or of a name Windows' fopen() cannot take).
    QString source = path;
    QTemporaryFile copy(QDir::tempPath() + QStringLiteral("/qucs-layout-XXXXXX") + (kind == Kind::Oasis ? ".oas" : ".gds"));
    if (kind == Kind::GzippedGds || !openableByName(path)) {
        if (!copy.open()) {
            *error = tr("No room for a copy to read: %1").arg(copy.errorString());
            return nullptr;
        }
        if (kind == Kind::GzippedGds) {
            QString why;
            if (!gunzip(path, copy, &why)) {
                *error = tr("%1 could not be uncompressed. %2").arg(QFileInfo(path).fileName(), why);
                return nullptr;
            }
        } else {
            QFile in(path);
            if (!in.open(QIODevice::ReadOnly)) {
                *error = in.errorString();
                return nullptr;
            }
            while (!in.atEnd()) copy.write(in.read(1 << 20));
            copy.flush();
        }
        source = copy.fileName();
        if (!openableByName(source)) {
            *error = tr("%1 cannot be read here: the folder for temporary files has a name gdstk cannot open.")
                         .arg(QFileInfo(path).fileName());
            return nullptr;
        }
        if (kind == Kind::GzippedGds && kindOf(source) != Kind::Gds) {
            *error = tr("%1 is compressed, but what is in it is not a GDSII layout.").arg(QFileInfo(path).fileName());
            return nullptr;
        }
    }
    if (stopped()) return nullptr;

    // Read, in µm, with what gdstk says kept.
    gdstk::Library library = {};
    gdstk::ErrorCode code = gdstk::ErrorCode::NoError;
    QStringList said;
    {
        QMutexLocker locked(&readLock());
        QTemporaryFile log(QDir::tempPath() + QStringLiteral("/qucs-layout-log-XXXXXX.txt"));
        FILE* logFile = log.open() ? openFile(log.fileName(), "w+") : nullptr;
        FILE* before = gdstk::error_logger;
        // (never none: gdstk's debug build writes to it unasked)
        if (logFile != nullptr) gdstk::set_error_logger(logFile);
        const QByteArray name = QFile::encodeName(source);
        if (kind == Kind::Oasis) library = gdstk::read_oas(name.constData(), 1e-6, 0, &code);
        else library = gdstk::read_gds(name.constData(), 1e-6, 0, nullptr, &code);
        gdstk::set_error_logger(before);
        if (logFile != nullptr) {
            fflush(logFile);
            fseek(logFile, 0, SEEK_SET);
            QByteArray text;
            char buffer[4096];
            size_t n;
            while ((n = fread(buffer, 1, sizeof buffer, logFile)) > 0 && text.size() < 65536) text.append(buffer, qsizetype(n));
            fclose(logFile);
            for (const QString& line : QString::fromUtf8(text).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
                QString l = line.trimmed();
                l.remove(QStringLiteral("[GDSTK] "));
                if (!l.isEmpty() && !said.contains(l)) said << l;
            }
        }
    }
    const bool failed = code >= gdstk::ErrorCode::ChecksumError;
    if (failed && library.cell_array.count == 0) {
        library.free_all();
        QString why;
        switch (code) {
        case gdstk::ErrorCode::InputFileOpenError: why = tr("It could not be opened."); break;
        case gdstk::ErrorCode::InsufficientMemory: why = tr("There is not memory enough for it."); break;
        case gdstk::ErrorCode::ZlibError: why = tr("A compressed block of it is damaged."); break;
        case gdstk::ErrorCode::ChecksumError: why = tr("Its checksum is wrong: it was changed or damaged."); break;
        default: why = tr("It is damaged or not whole.");
        }
        *error = tr("%1 could not be read. %2").arg(QFileInfo(path).fileName(), why);
        if (!said.isEmpty()) *error += QLatin1Char(' ') + tr("gdstk: %1").arg(said.mid(0, 3).join(QStringLiteral("; ")));
        return nullptr;
    }
    if (stopped()) {
        library.free_all();
        return nullptr;
    }

    auto layout = std::make_shared<Layout>();
    layout->file = QFileInfo(path).absoluteFilePath();
    layout->format = kind == Kind::Oasis ? Layout::Format::Oasis : Layout::Format::Gds;
    layout->compressed = kind == Kind::GzippedGds;
    // (OASIS has no library name: gdstk's "LIB" is its own.)
    layout->library = library.name != nullptr && kind != Kind::Oasis ? QString::fromUtf8(library.name) : QString();
    if (library.precision > 0) layout->dbu = library.precision / 1e-6;
    layout->warnings = said;
    if (failed) layout->warnings.prepend(tr("It ends early or is damaged: what could be read is shown."));

    QHash<const gdstk::Cell*, int> index;
    const int n = int(library.cell_array.count);
    layout->cells.resize(n);
    for (int c = 0; c < n; ++c) index.insert(library.cell_array[uint64_t(c)], c);
    Layers layers;
    QSet<QString> missing;
    for (int c = 0; c < n; ++c) {
        if (stopped()) {
            library.free_all();
            return nullptr;
        }
        takeCell(*library.cell_array[uint64_t(c)], layout->cells[c], index, layers, missing, layout->warnings);
        if (progress != nullptr) progress->store(int(qint64(c + 1) * 1000 / std::max(1, n)));
    }

    // The layers in order of layer and datatype; a text's texttype is its
    // datatype, so a text and a shape of 1/0 share the layer.
    QVector<LayerKey> keys;
    for (gdstk::Tag t : layers.tags) keys.append({gdstk::get_layer(t), gdstk::get_type(t)});
    QVector<int> order(keys.size());
    for (int i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return keys[a] < keys[b]; });
    QVector<quint32> newIndex(keys.size());
    for (int i = 0; i < order.size(); ++i) {
        newIndex[order[i]] = quint32(i);
        LayerInfo info;
        info.key = keys[order[i]];
        layout->layers.append(info);
        layout->byLayer.insert(info.key, i);
    }
    for (Cell& cell : layout->cells) {
        for (Shape& s : cell.shapes) {
            s.layer = newIndex[s.layer];
            const quint64 copies = s.repetition >= 0 ? cell.repetitions[s.repetition].count() : 1;
            layout->layers[s.layer].shapes += copies;
            layout->shapeCount += copies;
        }
        for (Label& l : cell.labels) {
            l.layer = newIndex[l.layer & 0x7fffffffu];
            const quint64 copies = l.repetition >= 0 ? cell.repetitions[l.repetition].count() : 1;
            layout->layers[l.layer].labels += copies;
            layout->labelCount += copies;
        }
        layout->byName.insert(cell.name, int(&cell - layout->cells.data()));
    }
    // The names an OASIS file gives its layers (LAYERNAME).
    for (uint64_t i = 0; i < library.layer_names.count; ++i) {
        const gdstk::LayerName& ln = library.layer_names[i];
        if (ln.name == nullptr) continue;
        const auto within = [](const gdstk::LayerNameInterval& iv, quint32 v) {
            switch (iv.type) {
            case gdstk::OasisInterval::AllValues: return true;
            case gdstk::OasisInterval::UpperBound: return v <= iv.bound_a;
            case gdstk::OasisInterval::LowerBound: return v >= iv.bound_a;
            case gdstk::OasisInterval::SingleValue: return v == iv.bound_a;
            case gdstk::OasisInterval::Bounded: return v >= iv.bound_a && v <= iv.bound_b;
            }
            return false;
        };
        for (LayerInfo& info : layout->layers)
            if (info.name.isEmpty() && within(ln.layer_interval, info.key.layer) && within(ln.type_interval, info.key.datatype))
                info.name = QString::fromUtf8(ln.name);
    }
    library.free_all();

    layout->missing = QStringList(missing.begin(), missing.end());
    layout->missing.sort();
    if (!layout->missing.isEmpty())
        layout->warnings << tr("Placed but not in the file: %1.").arg(layout->missing.mid(0, 10).join(QStringLiteral(", ")))
                                + (layout->missing.size() > 10 ? tr(" and %1 more").arg(layout->missing.size() - 10) : QString());
    finish(*layout);
    if (progress != nullptr) progress->store(1000);
    return layout;
}

// ----------------------------------------------------------------------
// How layers look

LayerStyle paletteStyle(int index)
{
    static const QRgb colours[] = {0xff80a8, 0xc080ff, 0x9580ff, 0x8086ff, 0x80a8ff, 0xff0000, 0xff0080, 0xff00ff,
                                   0x8000ff, 0x0000ff, 0x008080, 0x00c000, 0x80c000, 0xc0a000, 0xff8000, 0x804000};
    static const Qt::BrushStyle patterns[] = {Qt::BDiagPattern, Qt::FDiagPattern, Qt::DiagCrossPattern, Qt::Dense5Pattern,
                                              Qt::HorPattern,   Qt::VerPattern,   Qt::CrossPattern,     Qt::Dense6Pattern};
    LayerStyle s;
    const int i = std::max(0, index);
    s.frame = QColor::fromRgb(colours[i % 16]);
    s.fill = s.frame;
    s.pattern = patterns[(i + i / 16) % 8];
    return s;
}

namespace {

// A colour's relative luminance (WCAG): its channels made linear, weighed
// as the eye weighs them.
double luminance(const QColor& colour)
{
    const auto linear = [](double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    const QColor c = colour.toRgb();
    return 0.2126 * linear(c.redF()) + 0.7152 * linear(c.greenF()) + 0.0722 * linear(c.blueF());
}

} // namespace

double contrastRatio(const QColor& a, const QColor& b)
{
    const double la = luminance(a), lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

QColor standingOut(const QColor& colour, const QColor& background, double ratio)
{
    if (!colour.isValid() || !background.isValid() || contrastRatio(colour, background) >= ratio) return colour;
    // Towards black or white, whichever is further from the background;
    // the lightness that is just enough found by halving.
    const bool darker = contrastRatio(QColor(Qt::black), background) >= contrastRatio(QColor(Qt::white), background);
    float h = 0, s = 0, l = 0, a = 1;
    colour.toHsl().getHslF(&h, &s, &l, &a);
    float lo = darker ? 0.0f : l, hi = darker ? l : 1.0f;
    for (int i = 0; i < 24; ++i) {
        const float mid = (lo + hi) / 2;
        const bool enough = contrastRatio(QColor::fromHslF(h, s, mid, a), background) >= ratio;
        (enough == darker ? lo : hi) = mid;
    }
    // In the 8 bits a channel is drawn in, still enough.
    float found = darker ? lo : hi;
    QColor shown = QColor::fromRgba(QColor::fromHslF(h, s, found, a).rgba());
    while (contrastRatio(shown, background) < ratio && found > 0 && found < 1) {
        found = std::clamp(found + (darker ? -0.002f : 0.002f), 0.0f, 1.0f);
        shown = QColor::fromRgba(QColor::fromHslF(h, s, found, a).rgba());
    }
    return shown;
}

LayerStyle standingOut(LayerStyle style, const QColor& background)
{
    if (style.klayout) return style;   // (KLayout's look: its colours as the file has them)
    style.frame = standingOut(style.frame, background, LayerContrast);
    style.fill = standingOut(style.fill, background, LayerContrast);
    return style;
}

QString layerPropertiesBeside(const QString& layoutFile)
{
    const QFileInfo info(layoutFile);
    QString base = info.fileName();
    for (const QString& suffix : {QStringLiteral(".gz"), QStringLiteral(".gds"), QStringLiteral(".gds2"), QStringLiteral(".gdsii"),
                                  QStringLiteral(".oas"), QStringLiteral(".oasis")})
        if (base.endsWith(suffix, Qt::CaseInsensitive)) base.chop(suffix.size());
    const QDir dir = info.absoluteDir();
    const QString own = dir.filePath(base + QStringLiteral(".lyp"));
    if (QFileInfo::exists(own)) return own;
    const QStringList all = dir.entryList({QStringLiteral("*.lyp")}, QDir::Files);
    return all.size() == 1 ? dir.filePath(all.first()) : QString();
}

QVector<LayerStyle> stylesFor(const Layout& layout, const QHash<LayerKey, LayerStyle>& lyp)
{
    QVector<LayerStyle> styles;
    styles.reserve(layout.layers.size());
    for (int i = 0; i < layout.layers.size(); ++i) {
        const LayerInfo& info = layout.layers.at(i);
        LayerStyle s = lyp.contains(info.key) ? lyp.value(info.key) : paletteStyle(i);
        if (s.name.isEmpty()) s.name = info.name;
        styles.append(s);
    }
    return styles;
}

// ----------------------------------------------------------------------
// Drawing

QTransform viewTransform(QPointF center, double scale, const QRectF& device)
{
    QTransform t;
    t.translate(device.center().x(), device.center().y());
    t.scale(scale, -scale);
    t.translate(-center.x(), -center.y());
    return t;
}

namespace {

class Renderer
{
public:
    Renderer(const Layout& layout, const RenderOptions& o) : L(layout), O(o)
    {
        const int n = int(layout.layers.size());
        polygons.resize(n);
        spines.resize(n);
        spineOf.resize(n);
        dots.resize(n);
        seen.resize(n);
        device = o.device.toAlignedRect();
    }

    bool visible(quint32 layer) const
    {
        return O.styles == nullptr || int(layer) >= O.styles->size() || O.styles->at(int(layer)).painted();
    }
    // (KLayout draws a path's spine as it draws its outline.)
    bool spined(quint32 layer) const
    {
        return O.styles != nullptr && int(layer) < O.styles->size() && O.styles->at(int(layer)).klayout;
    }
    bool full()
    {
        if (used < O.budget) return false;
        stats.incomplete = true;
        return true;
    }
    // A pixel of a layer, once.
    void dot(quint32 layer, QPointF at)
    {
        const QPoint p = at.toPoint();
        if (!device.contains(p)) return;
        QBitArray& bits = seen[int(layer)];
        if (bits.isEmpty()) bits.resize(device.width() * device.height());
        const qsizetype i = qsizetype(p.y() - device.top()) * device.width() + (p.x() - device.left());
        if (bits.testBit(i)) return;
        bits.setBit(i);
        if (!counting) dots[int(layer)].append(at);
        stats.dots++;
    }

    void cell(int c, const QTransform& T, int level)
    {
        const Cell& cell = L.cells.at(c);
        bool invertible = false;
        const QTransform inverse = T.inverted(&invertible);
        if (!invertible) return;
        const QRectF vis = inverse.mapRect(O.device);
        const double s = std::sqrt(std::abs(T.determinant()));
        // (What is in sight: from the cell's index, unless all of it is.)
        const bool whole = mostOf(vis, cell.bounds);
        const CellIndex* index = cell.index.get();
        const Near nearShapes(index != nullptr ? &index->shapes : nullptr, cell.shapes.size(), vis, whole);
        for (qsizetype k = 0; k < nearShapes.size(); ++k) {
            const Shape& sh = cell.shapes.at(nearShapes[k]);
            if (!visible(sh.layer)) continue;
            const auto put = [&](QPointF off) -> bool {
                const QRectF b = sh.bounds.translated(off);
                if (full()) return false;
                ++used;
                if (std::max(b.width(), b.height()) * s < 1.5) {
                    dot(sh.layer, T.map(b.center()));
                    return true;
                }
                stats.polygons++;
                if (counting) return true;
                QPolygonF poly(sh.count);
                const QPointF* p = cell.points.constData() + sh.first;
                for (quint32 k = 0; k < sh.count; ++k) poly[k] = T.map(p[k] + off);
                polygons[int(sh.layer)].append(poly);
                int spine = -1;
                if (sh.path >= 0 && sh.path < cell.paths.size() && spined(sh.layer)) {
                    const PathInfo& path = cell.paths.at(sh.path);
                    QPolygonF line(path.count);
                    const QPointF* q = cell.points.constData() + path.first;
                    for (quint32 k = 0; k < path.count; ++k) line[k] = T.map(q[k] + off);
                    if (line.size() > 1) {
                        spine = int(spines[int(sh.layer)].size());
                        spines[int(sh.layer)].append(line);
                    }
                }
                if (spined(sh.layer)) spineOf[int(sh.layer)].append(spine);
                return true;
            };
            if (sh.repetition < 0) {
                if (meets(sh.bounds, vis) && !put(QPointF())) return;
                continue;
            }
            const Repetition& r = cell.repetitions.at(sh.repetition);
            // Copies too small to see one by one: where they are, filled.
            if (std::max(sh.bounds.width(), sh.bounds.height()) * s < 1.5 && r.count() > 16) {
                const QRectF e = r.extent(sh.bounds);
                if (!meets(e, vis)) continue;
                if (full()) return;
                ++used;
                if (!counting) {
                    polygons[int(sh.layer)].append(T.map(QPolygonF(e)));
                    if (spined(sh.layer)) spineOf[int(sh.layer)].append(-1);
                }
                stats.polygons++;
                continue;
            }
            if (!r.forEach(sh.bounds, vis, put)) return;
        }
        if (O.labels) {
            const Near nearLabels(index != nullptr ? &index->labels : nullptr, cell.labels.size(), vis, whole);
            for (qsizetype k = 0; k < nearLabels.size(); ++k) {
                const Label& l = cell.labels.at(nearLabels[k]);
                if (!visible(l.layer)) continue;
                // (Texts beyond the 5000th in sight left out: said - the
                // drawing in part, as with the shapes' budget.)
                const auto put = [&](QPointF off) -> bool {
                    if (texts.size() >= 5000) {
                        stats.incomplete = true;
                        return false;
                    }
                    texts.append({T.map(l.origin + off), l.text});
                    stats.labels++;
                    return true;
                };
                const QRectF at(l.origin, QSizeF(0, 0));
                if (l.repetition < 0) {
                    if (meets(at, vis)) put(QPointF());
                } else {
                    cell.repetitions.at(l.repetition).forEach(at, vis, put);
                }
            }
        }
        const Near nearInstances(index != nullptr ? &index->instances : nullptr, cell.instances.size(), vis, whole);
        for (qsizetype k = 0; k < nearInstances.size(); ++k) {
            const Instance& inst = cell.instances.at(nearInstances[k]);
            if (inst.cell < 0 || !meets(inst.bounds, vis)) continue;
            const Cell& child = L.cells.at(inst.cell);
            if (child.bounds.isNull() && child.shapes.isEmpty() && child.labels.isEmpty() && child.instances.isEmpty()) continue;
            const QTransform it = inst.transform();
            const QRectF one = it.mapRect(child.bounds);
            const double px = std::max(one.width(), one.height()) * s;
            const auto put = [&](QPointF off) -> bool {
                if (full()) return false;
                const QTransform ct = it * QTransform::fromTranslate(off.x(), off.y()) * T;
                if (px < 2) {
                    ++used;
                    if (!counting) frameDots.append(T.map(one.center() + off));
                    return true;
                }
                if (level + 1 > std::min(O.depth, MaxLevels)) {
                    ++used;
                    stats.frames++;
                    if (counting) return true;
                    const QPolygonF frame = ct.map(QPolygonF(child.bounds));
                    frames.append(frame);
                    if (px > 48) names.append({frame.boundingRect(), child.name});
                    return true;
                }
                this->cell(inst.cell, ct, level + 1);
                return !full();
            };
            if (inst.repetition < 0) {
                if (!put(QPointF())) return;
                continue;
            }
            const Repetition& r = cell.repetitions.at(inst.repetition);
            if (px < 2 && r.count() > 16) {
                if (full()) return;
                ++used;
                if (!counting) arrays.append(T.map(QPolygonF(inst.bounds)));
                continue;
            }
            if (!r.forEach(one, vis, put)) return;
        }
    }

    void paint(QPainter& p)
    {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, false);
        static const QVector<LayerStyle> none;
        const QVector<LayerStyle>& styles = O.styles != nullptr ? *O.styles : none;
        for (const DrawPass& pass : drawingPasses(styles, int(polygons.size()))) {
            const int i = pass.layer;
            if (polygons[i].isEmpty() && dots[i].isEmpty()) continue;
            const LayerStyle given = pass.style != nullptr ? *pass.style : paletteStyle(i);
            if (given.klayout) {
                if (shownAtTick(given, O.tick)) paintAsKLayout(p, i, given);
                continue;
            }
            const LayerStyle style = standingOut(given, O.background);
            QPen pen(style.frame, 0);
            pen.setCosmetic(true);
            p.setPen(pen);
            p.setBrush(style.pattern == Qt::NoBrush ? QBrush(Qt::NoBrush) : QBrush(style.fill, style.pattern));
            for (const QPolygonF& poly : polygons[i]) p.drawPolygon(poly);
            if (!dots[i].isEmpty()) p.drawPoints(dots[i].constData(), int(dots[i].size()));
        }
        QPen framePen(O.frames.isValid() ? O.frames : QColor(Qt::gray), 0);
        framePen.setCosmetic(true);
        p.setPen(framePen);
        p.setBrush(Qt::NoBrush);
        for (const QPolygonF& f : frames) p.drawPolygon(f);
        if (!frameDots.isEmpty()) p.drawPoints(frameDots.constData(), int(frameDots.size()));
        if (!arrays.isEmpty()) {
            QColor tint = framePen.color();
            tint.setAlpha(70);
            p.setBrush(tint);
            for (const QPolygonF& a : arrays) p.drawPolygon(a);
            p.setBrush(Qt::NoBrush);
        }
        if (!names.isEmpty()) {
            QFont font = p.font();
            font.setPixelSize(11);
            p.setFont(font);
            const QFontMetricsF fm(font);
            for (const auto& [box, name] : names) {
                const QString shown = fm.elidedText(name, Qt::ElideRight, box.width() - 6);
                if (shown.size() < 2 || box.height() < fm.height() + 4) continue;
                p.drawText(box, Qt::AlignCenter, shown);
            }
        }
        if (!texts.isEmpty()) {
            QFont font = p.font();
            font.setPixelSize(10);
            p.setFont(font);
            p.setPen(O.text.isValid() ? O.text : QColor(Qt::black));
            for (const auto& [at, text] : texts) {
                p.drawLine(at + QPointF(-3, 0), at + QPointF(3, 0));
                p.drawLine(at + QPointF(0, -3), at + QPointF(0, 3));
                p.drawText(at + QPointF(4, -3), text);
            }
        }
        p.restore();
    }

    // A layer as KLayout draws it: its fill's bitmap at the device's
    // pixels from its lower left corner (a pixel of it stipplePixels() of
    // the device's), its frame as wide and dashed as the file says, a box
    // crossed, the corners marked; a transparent one mixed with what is
    // under it (on a raster device: elsewhere drawn over it).
    void paintAsKLayout(QPainter& p, int i, const LayerStyle& s)
    {
        const qreal ratio = p.device() != nullptr ? p.device()->devicePixelRatioF() : 1.0;
        const bool raster = p.paintEngine() != nullptr && p.paintEngine()->type() == QPaintEngine::Raster;
        if (!s.transparent || !raster) {
            paintLayerAsKLayout(p, i, s, ratio);
            return;
        }
        const bool byAnd = mixesByAnd(O.canvas);
        // Its fills, then its frames and marks, each mixed with what is
        // there (KLayout mixes a transparent layer's frame with its own
        // fill too).
        for (const int part : {FillPart, LinePart}) {
            QImage mixed((O.device.size() * ratio).toSize(), QImage::Format_ARGB32_Premultiplied);
            mixed.setDevicePixelRatio(ratio);
            mixed.fill(Qt::transparent);
            {
                QPainter q(&mixed);
                q.setRenderHint(QPainter::Antialiasing, false);
                q.translate(-O.device.topLeft());
                paintLayerAsKLayout(q, i, s, ratio, part);
            }
            // On a picture (the view's, an export's): each of its pixels ANDed
            // or ORed with what is there - itself where nothing is (a
            // transparent picture's empty places stay empty elsewhere). (Qt's
            // raster operations make every pixel they touch opaque.)
            auto* target = p.device() != nullptr && p.device()->devType() == QInternal::Image ? static_cast<QImage*>(p.device()) : nullptr;
            const QTransform dt = p.deviceTransform();
            if (target != nullptr
                && (target->format() == QImage::Format_ARGB32_Premultiplied || target->format() == QImage::Format_ARGB32 || target->format() == QImage::Format_RGB32)
                && dt.type() <= QTransform::TxScale && std::abs(dt.m11() - ratio) < 1e-9 && std::abs(dt.m22() - ratio) < 1e-9) {
                const QPoint at = dt.map(O.device.topLeft()).toPoint();
                const QRect clip = p.hasClipping() ? dt.mapRect(p.clipBoundingRect()).toAlignedRect() & target->rect() : target->rect();
                for (int y = 0; y < mixed.height(); ++y) {
                    const int ty = at.y() + y;
                    if (ty < clip.top() || ty > clip.bottom()) continue;
                    const auto* from = reinterpret_cast<const QRgb*>(mixed.constScanLine(y));
                    // (The buffer the painter draws in - which begin() made the
                    // picture's own -, not detached from it again.)
                    auto* to = reinterpret_cast<QRgb*>(const_cast<uchar*>(target->constScanLine(ty)));
                    for (int x = 0; x < mixed.width(); ++x) {
                        const int tx = at.x() + x;
                        if (qAlpha(from[x]) == 0 || tx < clip.left() || tx > clip.right()) continue;
                        const QRgb under = to[tx];
                        to[tx] = qAlpha(under) == 0 ? from[x] : 0xff000000u | ((byAnd ? (from[x] & under) : (from[x] | under)) & 0xffffffu);
                    }
                }
                continue;
            }
            // Elsewhere (a widget, a pixmap: opaque): Qt's raster operations,
            // white (ANDed) or black (ORed) where it has nothing - nothing
            // changed there.
            QImage over(mixed.size(), QImage::Format_ARGB32_Premultiplied);
            over.setDevicePixelRatio(ratio);
            over.fill(byAnd ? Qt::white : Qt::black);
            {
                QPainter q(&over);
                q.drawImage(0, 0, mixed);
            }
            p.save();
            p.setCompositionMode(byAnd ? QPainter::RasterOp_SourceAndDestination : QPainter::RasterOp_SourceOrDestination);
            p.drawImage(O.device.topLeft(), over);
            p.restore();
        }
    }

    enum { FillPart = 1, LinePart = 2 };   // what of a layer paintLayerAsKLayout() draws

    void paintLayerAsKLayout(QPainter& p, int i, const LayerStyle& s, qreal ratio, int parts = FillPart | LinePart)
    {
        const int k = stipplePixels(ratio);
        const double px = double(k) / ratio;   // a pattern's pixel, in the painter's pixels
        // KLayout puts a point on a device pixel first - round(x), the row
        // above round(y) from the top - and draws from there: a point here
        // that pixel's top left corner (snapped) or its middle (centred).
        const auto snapped = [ratio](QPointF q) {
            return QPointF(std::floor(q.x() * ratio + 0.5) / ratio, (std::ceil(q.y() * ratio - 0.5) - 1) / ratio);
        };
        // (a hair right and up of the middle: Qt's lines' ends off its
        // pixels' edges, as KLayout's are)
        const QPointF half((0.5 + 1.0 / 256) / ratio, (0.5 - 1.0 / 256) / ratio);
        const auto centred = [&](QPointF q) { return snapped(q) + half; };
        const auto snap = [&](const QPolygonF& poly, QPointF by) {
            QPolygonF out(poly.size());
            for (int v = 0; v < poly.size(); ++v) out[v] = snapped(poly.at(v)) + by;
            return out;
        };
        p.save();
        if (parts & FillPart) {
            QBrush brush(Qt::NoBrush);
            if (s.stipple && s.stipple->isSolid()) {
                brush = QBrush(s.fill);
            } else if (s.stipple && !s.stipple->isEmpty()) {
                const Stipple& st = *s.stipple;
                QImage texture(st.width * k, st.height * k, QImage::Format_ARGB32_Premultiplied);
                texture.fill(Qt::transparent);
                const QRgb ink = s.fill.rgba();
                for (int y = 0; y < texture.height(); ++y) {
                    auto* line = reinterpret_cast<QRgb*>(texture.scanLine(y));
                    for (int x = 0; x < texture.width(); ++x)
                        if (st.at(x / k, y / k)) line[x] = ink;
                }
                brush = QBrush(texture);
                // A texture's pixel a device pixel; its last row on the
                // device's last (KLayout's anchor: the lower left), a row
                // lower for each place in KLayout's list; scrolling, a
                // pattern's pixel to the right each step.
                QTransform t;
                t.translate(O.device.left() + (s.animation == 1 ? O.tick * px : 0.0), O.device.top() + O.device.height() + stippleOffset(s) * px);
                t.scale(1.0 / ratio, 1.0 / ratio);
                brush.setTransform(t);
            }
            // KLayout fills a row from its left edge's column to its right
            // edge's, from its top edge's row to the one above its
            // bottom's: the polygon on its pixels' corners (Qt fills the
            // pixels whose top left corners are in) twice, a device pixel
            // apart.
            if (brush.style() != Qt::NoBrush) {
                p.setPen(Qt::NoPen);
                p.setBrush(brush);
                QVector<QPolygonF> fills;
                fills.reserve(polygons[i].size());
                for (const QPolygonF& poly : polygons[i]) fills.append(snap(poly, QPointF()));
                for (const QPolygonF& poly : std::as_const(fills)) p.drawPolygon(poly);
                QBrush moved = brush;   // (its pattern where it is on the screen)
                moved.setTransform(brush.transform() * QTransform::fromTranslate(-1.0 / ratio, 0));
                p.setBrush(moved);
                p.translate(1.0 / ratio, 0);
                for (const QPolygonF& poly : std::as_const(fills)) p.drawPolygon(poly);
                p.translate(-1.0 / ratio, 0);
            }
        }
        if (!(parts & LinePart)) {
            p.restore();
            return;
        }
        p.setBrush(Qt::NoBrush);
        const bool dashed = !s.line.isSolid();
        const int W = std::max(1, s.width) * k;
        const int lo = (W - 1) / 2, hi = W / 2;
        const double bottom = (O.device.top() + O.device.height()) * ratio;
        const QRectF area(O.device.topLeft() * ratio, O.device.size() * ratio);
        QPen one(s.frame, 1.0 / ratio);   // (a device pixel wide)
        one.setCapStyle(Qt::SquareCap);
        // A pixel wide line between two centred points at each place of a W
        // by W square (the extra place of an even W right and below), as
        // KLayout widens one; dashed, each of its dashes' pixels W long.
        const auto wide = [&](QPointF a, QPointF b, bool dashes) {
            for (int dy = -lo; dy <= hi; ++dy)
                for (int dx = -lo; dx <= hi; ++dx) {
                    const QPointF d(dx / ratio, dy / ratio);
                    if (!dashes) p.drawLine(a + d, b + d);
                    else dashedLine(p, a + d, b + d, s.line, ratio, W, bottom, area.left(), lo, hi);
                }
        };
        if (s.width > 0) {
            if (!dashed && W == 1) {
                // (the frame through its pixels' middles)
                p.setPen(one);
                for (const QPolygonF& poly : polygons[i]) p.drawPolygon(snap(poly, half));
                for (const QPolygonF& spine : spines[i]) p.drawPolyline(snap(spine, half));
            } else {
                // Dashed or wider than a pixel: its edges along x or y
                // KLayout's pixels exactly (klayoutEdge), the others widened.
                QPen flat = one;
                flat.setCapStyle(Qt::FlatCap);
                p.setPen(dashed ? flat : one);
                const auto edge = [&](QPointF a, QPointF b) {
                    if (!klayoutEdge(p, a, b, s.line, s.frame, W, ratio, bottom, area)) wide(centred(a), centred(b), dashed);
                };
                for (const QPolygonF& poly : polygons[i])
                    for (int e = 0; e < poly.size(); ++e) edge(poly.at(e), poly.at((e + 1) % poly.size()));
                for (const QPolygonF& spine : spines[i])
                    for (int e = 0; e + 1 < spine.size(); ++e) edge(spine.at(e), spine.at(e + 1));
            }
        }
        // A box crossed corner to corner, as wide as its frame (its ends at
        // the corners).
        p.setPen(one);
        if (s.xfill)
            for (const QPolygonF& poly : polygons[i])
                if (isBox(poly)) {
                    wide(centred(poly.at(0)), centred(poly.at(2)), false);
                    wide(centred(poly.at(1)), centred(poly.at(3)), false);
                }
        // Its corners marked: a small cross, 4 pixels each way, at each of
        // a polygon's - a box's two that make it, its lower left and upper
        // right, as KLayout marks a box; a path's spine's points.
        QPen thin(s.frame, px);
        thin.setCapStyle(Qt::SquareCap);
        p.setPen(thin);
        if (s.marked) {
            const double arm = 4 * px;
            const auto mark = [&](QPointF at) {
                const QPointF v = centred(at);
                p.drawLine(v - QPointF(arm, 0), v + QPointF(arm, 0));
                p.drawLine(v - QPointF(0, arm), v + QPointF(0, arm));
            };
            for (int e = 0; e < polygons[i].size(); ++e) {
                const QPolygonF& poly = polygons[i].at(e);
                if (const int spine = e < spineOf[i].size() ? spineOf[i].at(e) : -1; spine >= 0) {
                    for (const QPointF& v : spines[i].at(spine)) mark(v);
                    continue;
                }
                if (isBox(poly)) {
                    const QRectF box = poly.boundingRect();
                    mark(box.bottomLeft());
                    mark(box.topRight());
                    continue;
                }
                for (const QPointF& v : poly) mark(v);
            }
        }
        if (!dots[i].isEmpty()) p.drawPoints(dots[i].constData(), int(dots[i].size()));
        p.restore();
    }

    // An edge along x or y as KLayout draws it, \a W device pixels wide and
    // dashed as \a line says (each of its pixels W long), its pixels where
    // KLayout's are: its ends KLayout's pixels for them (round(x), the
    // last row less round(y)), out by lo = (W - 1) / 2 along it (a solid
    // one by hi = W / 2 after: its corners square), and across it from lo
    // before to hi after (the extra pixel of an even width right of it, or
    // below); its dashes
    // counted from the device's left, floor((x + lo) / W), or bottom,
    // floor((b + hi) / W) - as KLayout's pictures of frames 1 to 4 wide
    // have them. False for a slanted edge (not drawn). \a bottom: the
    // device's last row's end, \a area what is in sight, device pixels.
    static bool klayoutEdge(QPainter& p, QPointF a, QPointF b, const LineStyle& line, const QColor& colour, int W, qreal ratio, double bottom,
                            const QRectF& area)
    {
        const double ax = a.x() * ratio, ay = a.y() * ratio, bx = b.x() * ratio, by = b.y() * ratio;
        const bool flat = std::abs(ay - by) < 1e-6, upright = std::abs(ax - bx) < 1e-6;
        if (!flat && !upright) return false;
        const int lo = (W - 1) / 2, hi = W / 2;
        const int after = line.isSolid() ? hi : lo;   // (a solid one's square corners)
        const auto column = [](double x) { return int(std::floor(x + 0.5)); };
        const auto row = [](double y) { return int(std::ceil(y - 0.5)) - 1; };
        const auto floorDiv = [](int v, int d) { return v >= 0 ? v / d : -((-v + d - 1) / d); };
        const auto put = [&](int x, int y, int w, int h) { p.fillRect(QRectF(x / ratio, y / ratio, w / ratio, h / ratio), colour); };
        // (the runs of an edge's pixels from..to that are drawn: on(t))
        const auto runs = [&](int from, int to, const std::function<bool(int)>& on, const std::function<void(int, int)>& draw) {
            for (int t = from; t <= to;) {
                if (!on(t)) {
                    ++t;
                    continue;
                }
                int end = t;
                while (end < to && on(end + 1)) ++end;
                draw(t, end);
                t = end + 1;
            }
        };
        if (flat) {
            const int y = row(ay);
            if (y + hi < area.top() - 1 || y - lo > area.bottom() + 1) return true;
            const int from = std::max(column(std::min(ax, bx)) - lo, int(std::floor(area.left())) - 1);
            const int to = std::min(column(std::max(ax, bx)) + after, int(std::ceil(area.right())) + 1);
            const int left = int(std::lround(area.left()));   // (the column x counts from)
            runs(from, to, [&](int x) { return line.on(floorDiv(x - left + lo, W)); }, [&](int x0, int x1) { put(x0, y - lo, x1 - x0 + 1, W); });
            return true;
        }
        const int x = column(ax);
        if (x + hi < area.left() - 1 || x - lo > area.right() + 1) return true;
        const int last = int(std::lround(bottom)) - 1;   // (the row b counts from)
        const int from = std::max(row(std::min(ay, by)) - lo, int(std::floor(area.top())) - 1);
        const int to = std::min(row(std::max(ay, by)) + after, int(std::ceil(area.bottom())) + 1);
        runs(from, to, [&](int r) { return line.on(floorDiv(last - r + hi, W)); }, [&](int r0, int r1) { put(x - lo, r0, W, r1 - r0 + 1); });
        return true;
    }

    // An edge's dashes between two centred points, as KLayout counts them:
    // its pixels' x from the device's left (\a left; an edge more across
    // than up), floor((x + lo) / W), or b from its bottom (\a bottom),
    // floor((b + hi) / W) - a pixel wide (the painter's pen), both its
    // ends' pixels in.
    static void dashedLine(QPainter& p, QPointF a, QPointF b, const LineStyle& line, qreal ratio, int W, double bottom, double left, int lo, int hi)
    {
        const bool across = std::abs(b.x() - a.x()) >= std::abs(b.y() - a.y());
        const double tiny = 1.0 / 512;
        // (a pixel's middle at t + 0.5 - tiny: its index floor(t))
        const auto along = [&](QPointF q) {
            return across ? (q.x() * ratio - left + lo - 0.5 + tiny) / W : (bottom - q.y() * ratio - 0.5 + hi + tiny) / W;
        };
        double ta = along(a), tb = along(b);
        if (ta > tb) {
            std::swap(a, b);
            std::swap(ta, tb);
        }
        const double span = tb - ta;
        if (span < 1e-9) {
            if (line.on(int(std::floor(ta)))) p.drawPoint(a);
            return;
        }
        // Both ends' pixels in: half a pixel out each way.
        const double out = 0.5 / W;
        const auto at = [&](double t) { return a + (b - a) * ((t - ta) / span); };
        const double from = ta - out, to = tb + out;
        double runFrom = -1;
        for (int t = int(std::floor(from)); t <= int(std::ceil(to)); ++t) {
            const bool on = t < to && line.on(t);
            if (on && runFrom < 0) runFrom = std::max(from, double(t));
            if (!on && runFrom >= 0) {
                p.drawLine(at(runFrom), at(std::min(to, double(t))));
                runFrom = -1;
            }
        }
        if (runFrom >= 0) p.drawLine(at(runFrom), at(to));
    }

    static bool isBox(const QPolygonF& q)
    {
        int n = int(q.size());
        if (n == 5 && q.first() == q.last()) n = 4;
        if (n != 4) return false;
        for (int e = 0; e < 4; ++e) {
            const QPointF d = q.at((e + 1) % 4) - q.at(e);
            const bool flat = std::abs(d.y()) < 1e-6, upright = std::abs(d.x()) < 1e-6;
            if (flat == upright) return false;
            const QPointF next = q.at((e + 2) % 4) - q.at((e + 1) % 4);
            if (flat == (std::abs(next.y()) < 1e-6)) return false;
        }
        return true;
    }

    const Layout& L;
    const RenderOptions& O;
    bool counting = false;   // what would be drawn counted, nothing kept (countDrawn)
    QRect device;
    RenderStats stats;
    quint64 used = 0;
    QVector<QVector<QPolygonF>> polygons;
    QVector<QVector<QPolygonF>> spines;   // (KLayout's look) paths' spines, as open lines
    QVector<QVector<int>> spineOf;        // (KLayout's look) each polygon's spine in spines, -1 none
    QVector<QVector<QPointF>> dots;
    QVector<QBitArray> seen;
    QVector<QPolygonF> frames;
    QVector<QPointF> frameDots;
    QVector<QPolygonF> arrays;
    QVector<QPair<QRectF, QString>> names;
    QVector<QPair<QPointF, QString>> texts;
};

} // namespace

RenderStats render(QPainter& painter, const Layout& layout, const RenderOptions& options)
{
    if (options.cell < 0 || options.cell >= layout.cells.size() || options.device.isEmpty()) return {};
    Renderer r(layout, options);
    r.cell(options.cell, options.toDevice, 0);
    r.paint(painter);
    return r.stats;
}

RenderStats countDrawn(const Layout& layout, const RenderOptions& options)
{
    if (options.cell < 0 || options.cell >= layout.cells.size() || options.device.isEmpty()) return {};
    Renderer r(layout, options);
    r.counting = true;
    r.cell(options.cell, options.toDevice, 0);
    return r.stats;
}

// ----------------------------------------------------------------------
// Searching

void search(const Layout& layout, const Query& query, const std::function<bool(const Found&)>& each)
{
    if (query.cell < 0 || query.cell >= layout.cells.size()) return;
    // (Everywhere: no region at all - a point is a region.)
    const bool everywhere = query.region.isNull() && query.region.topLeft().isNull();
    const auto wanted = [&](quint32 layer) { return query.layers.isEmpty() || (int(layer) < query.layers.size() && query.layers.at(int(layer))); };
    bool going = true;
    QVector<int> via;
    std::function<void(int, const QTransform&, int)> visit = [&](int c, const QTransform& T, int level) {
        const Cell& cell = layout.cells.at(c);
        via.append(c);
        QRectF vis;   // the region in this cell's coordinates; invalid: everywhere
        if (!everywhere) {
            bool ok = false;
            const QTransform inverse = T.inverted(&ok);
            if (!ok) {
                via.removeLast();
                return;
            }
            vis = solid(inverse.mapRect(query.region));
        }
        const auto inSight = [&](const QRectF& r) { return everywhere || meets(r, vis); };
        // (What is in the region: from the cell's index, unless all of it is.)
        const bool whole = everywhere || mostOf(vis, cell.bounds);
        const CellIndex* index = cell.index.get();
        const Near nearShapes(index != nullptr ? &index->shapes : nullptr, cell.shapes.size(), vis, whole);
        for (qsizetype k = 0; going && k < nearShapes.size(); ++k) {
            const int i = nearShapes[k];
            const Shape& sh = cell.shapes.at(i);
            if (!wanted(sh.layer)) continue;
            if (sh.repetition < 0) {
                if (inSight(sh.bounds)) going = each(Found{c, i, -1, 0, T, via});
                continue;
            }
            const Repetition& r = cell.repetitions.at(sh.repetition);
            r.forEachCopy(sh.bounds, everywhere ? QRectF() : vis, [&](QPointF off, quint64 copy) {
                going = each(Found{c, i, -1, copy, QTransform::fromTranslate(off.x(), off.y()) * T, via});
                return going;
            });
        }
        if (query.labels) {
            const Near nearLabels(index != nullptr ? &index->labels : nullptr, cell.labels.size(), vis, whole);
            for (qsizetype k = 0; going && k < nearLabels.size(); ++k) {
                const int i = nearLabels[k];
                const Label& l = cell.labels.at(i);
                if (!wanted(l.layer)) continue;
                const QRectF at(l.origin, QSizeF(0, 0));
                if (l.repetition < 0) {
                    if (inSight(at)) going = each(Found{c, -1, i, 0, T, via});
                    continue;
                }
                // (Its copy by its place, as a shape's: counted, the copies in
                // the region were numbered from the first there.)
                cell.repetitions.at(l.repetition).forEachCopy(at, everywhere ? QRectF() : vis, [&](QPointF off, quint64 copy) {
                    going = each(Found{c, -1, i, copy, QTransform::fromTranslate(off.x(), off.y()) * T, via});
                    return going;
                });
            }
        }
        if (level < std::min(query.depth, MaxLevels)) {
            const Near nearInstances(index != nullptr ? &index->instances : nullptr, cell.instances.size(), vis, whole);
            for (qsizetype k = 0; k < nearInstances.size(); ++k) {
                const Instance& inst = cell.instances.at(nearInstances[k]);
                if (!going) break;
                if (inst.cell < 0 || !inSight(inst.bounds)) continue;
                const QTransform it = inst.transform();
                const QRectF one = it.mapRect(layout.cells.at(inst.cell).bounds);
                const auto down = [&](QPointF off) {
                    visit(inst.cell, it * QTransform::fromTranslate(off.x(), off.y()) * T, level + 1);
                    return going;
                };
                if (inst.repetition < 0) down(QPointF());
                else cell.repetitions.at(inst.repetition).forEach(one, everywhere ? QRectF() : vis, down);
            }
        }
        via.removeLast();
    };
    visit(query.cell, QTransform(), 0);
}

void instancesMeeting(const Cell& cell, const QRectF& region, const std::function<bool(int)>& each)
{
    const Near near(cell.index ? &cell.index->instances : nullptr, cell.instances.size(), region, mostOf(region, cell.bounds));
    for (qsizetype k = 0; k < near.size(); ++k)
        if (const int i = near[k]; meets(cell.instances.at(i).bounds, region) && !each(i)) return;
}

quint64 copyAt(const Repetition& r, QPointF off)
{
    // (its offset's place in the repetition)
    if (r.type == Repetition::Type::Explicit) return quint64(std::max<qsizetype>(0, r.offsets.indexOf(off)));
    const double det = r.v1.x() * r.v2.y() - r.v1.y() * r.v2.x();
    if (det != 0) {
        const quint64 col = quint64(std::llround((off.x() * r.v2.y() - off.y() * r.v2.x()) / det));
        const quint64 row = quint64(std::llround((r.v1.x() * off.y() - r.v1.y() * off.x()) / det));
        return row * r.columns + col;
    }
    const QPointF v = r.rows == 1 ? r.v1 : r.v2;
    const double len = std::hypot(v.x(), v.y());
    const quint64 copy = len > 0 ? quint64(std::llround(std::hypot(off.x(), off.y()) / len)) : 0;
    return r.rows != 1 ? copy * r.columns : copy;
}

void placements(const Layout& layout, const Query& query, int placed, const std::function<bool(const Placement&)>& each)
{
    const int n = int(layout.cells.size());
    if (query.cell < 0 || query.cell >= n || placed < 0 || placed >= n) return;
    // The cells that place it somewhere below them, found up from it: the
    // others are not looked into, so an array of a million cells that place
    // it nowhere costs nothing - and a cycle cannot hide one.
    QVector<QVector<int>> parents(n);
    for (int c = 0; c < n; ++c)
        for (const Instance& inst : layout.cells.at(c).instances)
            if (inst.cell >= 0 && inst.cell < n) parents[inst.cell].append(c);
    QVector<bool> holds(n, false);
    QVector<int> queue{placed};
    while (!queue.isEmpty()) {
        const int d = queue.takeLast();
        for (const int p : std::as_const(parents.at(d)))
            if (!holds.at(p)) {
                holds[p] = true;
                queue.append(p);
            }
    }
    if (!holds.at(query.cell)) return;
    // (Everywhere: no region at all - a point is a region.)
    const bool everywhere = query.region.isNull() && query.region.topLeft().isNull();
    bool going = true;
    QVector<int> via;
    // (Its captures named: GCC 12 and 13 fall over a long lambda that takes
    // everything by reference.)
    std::function<void(int, const QTransform&, int)> visit;
    visit = [&layout, &query, &holds, &each, &going, &via, &visit, n, placed, everywhere](int c, const QTransform& T, int level) {
        const Cell& cell = layout.cells.at(c);
        via.append(c);
        QRectF vis;   // the region in this cell's coordinates; invalid: everywhere
        if (!everywhere) {
            bool ok = false;
            const QTransform inverse = T.inverted(&ok);
            if (!ok) {
                via.removeLast();
                return;
            }
            vis = solid(inverse.mapRect(query.region));
        }
        const Near nearInstances(cell.index ? &cell.index->instances : nullptr, cell.instances.size(), vis,
                                 everywhere || mostOf(vis, cell.bounds));
        for (qsizetype k = 0; going && k < nearInstances.size(); ++k) {
            const int i = nearInstances[k];
            const Instance& inst = cell.instances.at(i);
            if (inst.cell < 0 || inst.cell >= n) continue;
            const bool here = inst.cell == placed;
            const bool below = level < std::min(query.depth, MaxLevels) && holds.at(inst.cell);
            if ((!here && !below) || (!everywhere && !meets(inst.bounds, vis))) continue;
            const QTransform it = inst.transform();
            const QRectF one = it.mapRect(layout.cells.at(inst.cell).bounds);
            const auto at = [&](QPointF off, quint64 copy) {
                const QTransform M = it * QTransform::fromTranslate(off.x(), off.y()) * T;
                if (here) going = each(Placement{c, i, copy, M, via});
                if (going && below) visit(inst.cell, M, level + 1);
                return going;
            };
            if (inst.repetition < 0) {
                at(QPointF(), 0);
                continue;
            }
            const Repetition& r = cell.repetitions.at(inst.repetition);
            r.forEachCopy(one, everywhere ? QRectF() : vis, at);
        }
        via.removeLast();
    };
    visit(query.cell, QTransform(), 0);
}

QPolygonF outlineOf(const Layout& layout, const Found& found)
{
    if (found.cell < 0 || found.cell >= layout.cells.size()) return {};
    const Cell& cell = layout.cells.at(found.cell);
    if (found.label >= 0) return QPolygonF{found.transform.map(cell.labels.at(found.label).origin)};
    if (found.shape < 0) return {};
    const Shape& sh = cell.shapes.at(found.shape);
    QPolygonF poly(sh.count);
    for (quint32 k = 0; k < sh.count; ++k) poly[k] = found.transform.map(cell.points.at(sh.first + k));
    return poly;
}

QPolygonF spineOf(const Layout& layout, const Found& found)
{
    if (found.cell < 0 || found.shape < 0) return {};
    const Cell& cell = layout.cells.at(found.cell);
    const Shape& sh = cell.shapes.at(found.shape);
    if (sh.path < 0) return {};
    const PathInfo& path = cell.paths.at(sh.path);
    QPolygonF spine(path.count);
    for (quint32 k = 0; k < path.count; ++k) spine[k] = found.transform.map(cell.points.at(path.first + k));
    return spine;
}

namespace {

double distanceToSegment(QPointF p, QPointF a, QPointF b, QPointF* nearest)
{
    const QPointF d = b - a;
    const double len2 = d.x() * d.x() + d.y() * d.y();
    double t = len2 > 0 ? ((p.x() - a.x()) * d.x() + (p.y() - a.y()) * d.y()) / len2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    const QPointF n = a + t * d;
    if (nearest != nullptr) *nearest = n;
    return std::hypot(p.x() - n.x(), p.y() - n.y());
}

} // namespace

bool hits(const Layout& layout, const Found& found, QPointF point, double tolerance)
{
    const QPolygonF poly = outlineOf(layout, found);
    if (poly.isEmpty()) return false;
    if (found.isText()) return std::hypot(point.x() - poly.first().x(), point.y() - poly.first().y()) <= tolerance;
    if (poly.containsPoint(point, Qt::OddEvenFill)) return true;
    for (int i = 0; i < poly.size(); ++i)
        if (distanceToSegment(point, poly.at(i), poly.at((i + 1) % poly.size()), nullptr) <= tolerance) return true;
    return false;
}

QPointF snap(const Layout& layout, const Query& query, QPointF point, double tolerance, const QList<QPolygonF>& shapes)
{
    Query q = query;
    q.region = QRectF(point - QPointF(tolerance, tolerance), QSizeF(2 * tolerance, 2 * tolerance));
    q.labels = false;
    double bestVertex = tolerance, bestEdge = tolerance;
    QPointF vertex, edge;
    bool haveVertex = false, haveEdge = false;
    const auto consider = [&](const QPolygonF& poly) {
        for (int i = 0; i < poly.size(); ++i) {
            const QPointF v = poly.at(i);
            const double d = std::hypot(point.x() - v.x(), point.y() - v.y());
            if (d <= bestVertex) {
                bestVertex = d;
                vertex = v;
                haveVertex = true;
            }
            QPointF n;
            const double e = distanceToSegment(point, v, poly.at((i + 1) % poly.size()), &n);
            if (e <= bestEdge) {
                bestEdge = e;
                edge = n;
                haveEdge = true;
            }
        }
    };
    int looked = 0;
    search(layout, q, [&](const Found& f) {
        consider(outlineOf(layout, f));
        return ++looked < 2000;
    });
    // (A tab's own shapes over the layout, those whose box comes within
    //  reach: an RF 2.5D model of its own shapes has an empty cell, and its
    //  ruler and its drawing snapped to nothing but the database grid.)
    for (const QPolygonF& poly : shapes)
        if (poly.boundingRect().adjusted(-tolerance, -tolerance, tolerance, tolerance).contains(point)) consider(poly);
    if (haveVertex) return vertex;
    if (haveEdge) return edge;
    const double g = layout.dbu > 0 ? layout.dbu : 0.001;
    return QPointF(std::round(point.x() / g) * g, std::round(point.y() / g) * g);
}

QString kindName(const Found& found)
{
    if (found.isText()) return QStringLiteral("text");
    return QStringLiteral("polygon");
}

QString micrometres(const Layout& layout, double value)
{
    const int decimals = layout.dbu > 0 ? std::clamp(int(std::ceil(-std::log10(layout.dbu) - 1e-9)), 0, 9) : 3;
    QString s = QString::number(value, 'f', decimals);
    if (s.contains(QLatin1Char('.'))) {
        while (s.endsWith(QLatin1Char('0'))) s.chop(1);
        if (s.endsWith(QLatin1Char('.'))) s.chop(1);
    }
    if (s == QLatin1String("-0")) s = QStringLiteral("0");
    return s;
}

} // namespace qucs_s::layout
