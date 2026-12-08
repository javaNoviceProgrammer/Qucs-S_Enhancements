/*
 * qucscontrol_layout.cpp - Claude's tools for GDSII and OASIS layouts:
 *                          get_layout reads one, find_shapes finds its
 *                          shapes by place and layer, show_layout shows a
 *                          cell, a region or layers of it in its tab
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "qucscontrol.h"
#include "qucscontrol_p.h"

#include "graphicsexport.h"
#include "layoutdoc.h"
#include "layoutedit.h"
#include "layoutnet.h"
#include "misc.h"
#include "qucs.h"
#include "rf25doc.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QImageWriter>
#include <QJsonArray>
#include <QMap>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QPointer>
#include <QRegularExpression>
#include <QSvgGenerator>
#include <QThread>

#include <cmath>
#include <memory>

using namespace qucs_s::control;
using namespace qucs_s::layout;

namespace {

// The layouts the tools read without a tab, kept while their files are
// as they were: find_shapes after get_layout reads the file once.
struct Kept {
    QString file;
    QDateTime modified;
    qint64 size = 0;
    std::shared_ptr<const Layout> layout;
};
QList<Kept>& keptLayouts()
{
    static QList<Kept> kept;
    return kept;
}

std::shared_ptr<const Layout> keptLayout(const QString& file)
{
    const QFileInfo info(file);
    for (const Kept& k : keptLayouts())
        if (k.file == info.absoluteFilePath() && k.modified == info.lastModified() && k.size == info.size()) return k.layout;
    return nullptr;
}

void keepLayout(const QString& file, const std::shared_ptr<const Layout>& layout)
{
    const QFileInfo info(file);
    QList<Kept>& kept = keptLayouts();
    kept.removeIf([&](const Kept& k) { return k.file == info.absoluteFilePath(); });
    kept.prepend({info.absoluteFilePath(), info.lastModified(), info.size(), layout});
    while (kept.size() > 2) kept.removeLast();
}

// A number of µm on the database grid, as JSON.
double onGrid(const Layout& layout, double v)
{
    const double g = layout.dbu > 0 ? layout.dbu : 0.001;
    const double r = std::round(v / g) * g;
    // (to the grid's decimals: 0.1 + 0.2 is 0.3, not 0.30000000000000004)
    return micrometres(layout, r).toDouble();
}

QJsonArray pointJson(const Layout& layout, QPointF p)
{
    return {onGrid(layout, p.x()), onGrid(layout, p.y())};
}

QJsonArray boxJson(const Layout& layout, const QRectF& r)
{
    return {onGrid(layout, r.left()), onGrid(layout, r.top()), onGrid(layout, r.right()), onGrid(layout, r.bottom())};
}

QString layerName(const Layout& layout, const QVector<LayerStyle>& styles, int layer)
{
    const QString name = layer < styles.size() ? styles.at(layer).name : QString();
    return name.isEmpty() ? layout.layers.at(layer).name : name;
}

// Which layers \a spec names: "1/0", "1" (any datatype), a name, "*"; or
// a list of them. Empty, and why in \a error, when one names none.
QVector<bool> layersOf(const Layout& layout, const QVector<LayerStyle>& styles, const QJsonValue& spec, QString* error)
{
    QVector<bool> on(layout.layers.size(), false);
    QStringList asked;
    if (spec.isArray())
        for (const QJsonValue& v : spec.toArray()) asked << (v.isDouble() ? QString::number(v.toInt()) : v.toString().trimmed());
    else asked << (spec.isDouble() ? QString::number(spec.toInt()) : spec.toString().trimmed());
    for (const QString& a : std::as_const(asked)) {
        if (a.isEmpty()) continue;
        bool any = false;
        const QString layerPart = a.section(QLatin1Char('/'), 0, 0).trimmed();
        const QString typePart = a.contains(QLatin1Char('/')) ? a.section(QLatin1Char('/'), 1).trimmed() : QStringLiteral("*");
        bool numL = false, numT = false;
        const uint l = layerPart.toUInt(&numL);
        const uint t = typePart.toUInt(&numT);
        for (int i = 0; i < layout.layers.size(); ++i) {
            const LayerKey& k = layout.layers.at(i).key;
            bool match = a == QLatin1String("*");
            if (numL && (numT || typePart == QLatin1String("*"))) match = match || (k.layer == l && (!numT || k.datatype == t));
            const QString name = layerName(layout, styles, i);
            if (!name.isEmpty() && name.compare(a, Qt::CaseInsensitive) == 0) match = true;
            if (match) on[i] = any = true;
        }
        if (!any) {
            QStringList have;
            for (int i = 0; i < layout.layers.size() && i < 30; ++i) {
                const QString name = layerName(layout, styles, i);
                have << (name.isEmpty() ? layout.layers.at(i).key.text() : QStringLiteral("%1 %2").arg(layout.layers.at(i).key.text(), name));
            }
            *error = tr("No layer is %1. The layers: %2%3.").arg(a, have.join(QStringLiteral(", ")),
                                                                  layout.layers.size() > 30 ? tr(" and %1 more").arg(layout.layers.size() - 30) : QString());
            return {};
        }
    }
    return on;
}

QString formatName(const Layout& layout)
{
    if (layout.format == Layout::Format::Oasis) return QStringLiteral("OASIS");
    return layout.compressed ? QStringLiteral("GDSII (gzipped)") : QStringLiteral("GDSII");
}

// The cell named \a name, else the one the tab shows, else the main one.
int cellOf(const Layout& layout, const QString& name, int shown, QString* error)
{
    if (name.isEmpty()) return shown >= 0 ? shown : layout.mainCell();
    const int c = layout.cellIndex(name);
    if (c >= 0) return c;
    // Any case, when that is one cell.
    int match = -1;
    for (int i = 0; i < layout.cells.size(); ++i)
        if (layout.cells.at(i).name.compare(name, Qt::CaseInsensitive) == 0) {
            if (match >= 0) {
                match = -2;
                break;
            }
            match = i;
        }
    if (match >= 0) return match;
    QStringList top;
    for (int t : layout.topCells.mid(0, 10)) top << layout.cells.at(t).name;
    *error = tr("There is no cell %1 in %2 (its top cells: %3).").arg(name, QFileInfo(layout.file).fileName(), top.join(QStringLiteral(", ")));
    return -1;
}

// A shape or a text as find_shapes gives it - and the selection, alike: its
// kind, layer, the cell it is in and the cells it is placed through, its
// points (a path's width, spine and ends; a text's text and place), which
// copy of a repetition, its properties.
QJsonObject foundJson(const Layout& layout, const QVector<LayerStyle>& styles, const Found& f)
{
    const Cell& c = layout.cells.at(f.cell);
    QJsonObject s{{QStringLiteral("kind"), kindName(f)}};
    const quint32 layer = f.isText() ? c.labels.at(f.label).layer : c.shapes.at(f.shape).layer;
    s.insert(QStringLiteral("layer"), layout.layers.at(int(layer)).key.text());
    const QString name = layerName(layout, styles, int(layer));
    if (!name.isEmpty()) s.insert(QStringLiteral("layer name"), name);
    s.insert(QStringLiteral("in"), c.name);
    if (f.via.size() > 1) {
        QStringList via;
        for (int v : f.via) via << layout.cells.at(v).name;
        s.insert(QStringLiteral("via"), via.join(QStringLiteral(" > ")));
    }
    qint32 props = -1;
    qint32 rep = -1;
    if (f.isText()) {
        const Label& l = c.labels.at(f.label);
        s.insert(QStringLiteral("kind"), QStringLiteral("text"));
        s.insert(QStringLiteral("text"), l.text);
        s.insert(QStringLiteral("at"), pointJson(layout, f.transform.map(l.origin)));
        props = l.properties;
        rep = l.repetition;
    } else {
        const qucs_s::layout::Shape& sh = c.shapes.at(f.shape);
        const QPolygonF outline = outlineOf(layout, f);
        s.insert(QStringLiteral("kind"), sh.kind == ShapeKind::Path ? QStringLiteral("path") : QStringLiteral("polygon"));
        s.insert(QStringLiteral("bounds"), boxJson(layout, outline.boundingRect()));
        QJsonArray points;
        for (int k = 0; k < outline.size() && k < 200; ++k) points.append(pointJson(layout, outline.at(k)));
        s.insert(QStringLiteral("points"), points);
        if (outline.size() > 200) s.insert(QStringLiteral("points not listed"), int(outline.size() - 200));
        if (sh.kind == ShapeKind::Path && sh.path >= 0) {
            const PathInfo& p = c.paths.at(sh.path);
            s.insert(QStringLiteral("width"), onGrid(layout, p.width * std::sqrt(std::abs(f.transform.determinant()))));
            QJsonArray spine;
            for (const QPointF& pt : spineOf(layout, f)) spine.append(pointJson(layout, pt));
            s.insert(QStringLiteral("spine"), spine);
            if (!p.ends.isEmpty()) s.insert(QStringLiteral("ends"), p.ends);
        }
        props = sh.properties;
        rep = sh.repetition;
    }
    if (rep >= 0) s.insert(QStringLiteral("copy"), QStringLiteral("%1 of %2").arg(f.copy + 1).arg(c.repetitions.at(rep).count()));
    if (props >= 0) {
        QJsonObject p;
        for (const auto& [n, v] : c.properties.at(props)) p.insert(n, v);
        s.insert(QStringLiteral("properties"), p);
    }
    return s;
}

// A ruler: its ends, its length and its run across and up, its angle from
// the x axis (counterclockwise, degrees) - µm, the cell shown's.
QJsonObject rulerJson(const Layout& layout, const QLineF& r)
{
    const QPointF d = r.p2() - r.p1();
    double angle = std::atan2(d.y(), d.x()) * 180 / M_PI;
    if (angle < 0) angle += 360;
    return {{QStringLiteral("from"), pointJson(layout, r.p1())},
            {QStringLiteral("to"), pointJson(layout, r.p2())},
            {QStringLiteral("length"), onGrid(layout, std::hypot(d.x(), d.y()))},
            {QStringLiteral("across"), onGrid(layout, d.x())},
            {QStringLiteral("up"), onGrid(layout, d.y())},
            {QStringLiteral("angle"), std::round(angle * 1000) / 1000}};
}

// What a layout's tab has selected and measured - the user's or Claude's -
// into \a o: 'selected' as find_shapes gives a shape, 'rulers'.
void insertSelectionAndRulers(QJsonObject& o, const Layout& layout, const LayoutView* view)
{
    if (view->selection()) o.insert(QStringLiteral("selected"), foundJson(layout, view->styles(), *view->selection()));
    if (!view->rulers().isEmpty()) {
        QJsonArray rulers;
        for (const QLineF& r : view->rulers())
            if (r.length() > 0) rulers.append(rulerJson(layout, r));
        if (!rulers.isEmpty()) o.insert(QStringLiteral("rulers"), rulers);
    }
}

QString themeName(LayoutView::Theme theme)
{
    switch (theme) {
    case LayoutView::Theme::Light: return QStringLiteral("light");
    case LayoutView::Theme::Dark: return QStringLiteral("dark");
    case LayoutView::Theme::Application: break;
    }
    return QStringLiteral("application");
}

QString gridStyleName(LayoutView::GridStyle style)
{
    switch (style) {
    case LayoutView::GridStyle::Lines: return QStringLiteral("lines");
    case LayoutView::GridStyle::Crosses: return QStringLiteral("crosses");
    case LayoutView::GridStyle::Dots: break;
    }
    return QStringLiteral("dots");
}

/// The grid as \a view draws it: points, lines or crosses - it said "a
/// point every" of lines too - and the stronger
/// ones where it has them.
QString gridSaid(const Layout& layout, const LayoutView* view)
{
    const double step = view->gridStep(), major = view->gridMajorStep();
    const QString each = micrometres(layout, step);
    QString what;
    switch (view->gridStyle()) {
    case LayoutView::GridStyle::Lines: what = QObject::tr("a line every %1 µm across and up").arg(each); break;
    case LayoutView::GridStyle::Crosses: what = QObject::tr("a cross every %1 µm").arg(each); break;
    case LayoutView::GridStyle::Dots: what = QObject::tr("a point every %1 µm").arg(each); break;
    }
    // (None stronger when the step is the database unit and that is not 1, 2
    // or 5 of a power of ten: LayoutView::paintGrid.)
    const double ratio = major / step;
    if (std::abs(ratio - std::round(ratio)) < 1e-6 && std::llround(ratio) > 1)
        what += QObject::tr(", stronger every %1 µm").arg(micrometres(layout, major));
    return what + QObject::tr("; a scale in the lower left");
}

/// Points [[x, y], ...] in µm, \a least to \a most of them; none, and why,
/// when they are not.
bool pointsOf(const QJsonValue& v, int least, int most, QPolygonF* out, QString* why)
{
    const QJsonArray a = v.toArray();
    if (!v.isArray() || a.size() < least || a.size() > most) {
        *why = least == most ? QObject::tr("%1 points").arg(least) : QObject::tr("%1 to %2 points").arg(least).arg(most);
        return false;
    }
    for (const QJsonValue& p : a) {
        const QJsonArray xy = p.toArray();
        if (xy.size() != 2 || !xy.at(0).isDouble() || !xy.at(1).isDouble() || !std::isfinite(xy.at(0).toDouble())
            || !std::isfinite(xy.at(1).toDouble()) || std::abs(xy.at(0).toDouble()) > 1e9 || std::abs(xy.at(1).toDouble()) > 1e9) {
            *why = QObject::tr("points [x, y] in µm");
            return false;
        }
        *out << QPointF(xy.at(0).toDouble(), xy.at(1).toDouble());
    }
    return true;
}

/// One thing Claude draws over a layout (show_layout's 'overlay'):
/// {"polygon": [[x, y], ...]}, {"path": [[x, y], ...], "width": µm},
/// {"text": "...", "at": [x, y]} or {"arrow": [[x, y], [x, y]]} with a
/// "text" at its tail if wanted, each in a "colour" if wanted.
bool sketchItemOf(const QJsonObject& o, LayoutView::Sketch* out, QString* error)
{
    static const QStringList known{QStringLiteral("polygon"), QStringLiteral("path"), QStringLiteral("width"), QStringLiteral("text"),
                                   QStringLiteral("at"), QStringLiteral("arrow"), QStringLiteral("colour")};
    for (auto it = o.begin(); it != o.end(); ++it)
        if (!known.contains(it.key())) {
            *error = QObject::tr("'overlay': %1 is none of polygon, path, width, text, at, arrow, colour.").arg(it.key());
            return false;
        }
    const int kinds = int(o.contains(QLatin1String("polygon"))) + int(o.contains(QLatin1String("path"))) + int(o.contains(QLatin1String("arrow")))
                      + int(o.contains(QLatin1String("at")));
    if (kinds != 1) {
        *error = QObject::tr("'overlay': each item is one of {\"polygon\": [[x, y], ...]}, {\"path\": [[x, y], ...], \"width\": µm}, "
                             "{\"text\": \"...\", \"at\": [x, y]} or {\"arrow\": [[x, y], [x, y]], \"text\": \"...\"}.");
        return false;
    }
    QString why;
    const auto bad = [&](const char* what) {
        *error = QObject::tr("'overlay': a %1 has %2.").arg(QLatin1String(what), why);
        return false;
    };
    if (o.contains(QLatin1String("polygon"))) {
        out->kind = LayoutView::Sketch::Kind::Polygon;
        if (!pointsOf(o.value(QLatin1String("polygon")), 3, 10000, &out->points, &why)) return bad("polygon");
    } else if (o.contains(QLatin1String("path"))) {
        out->kind = LayoutView::Sketch::Kind::Path;
        if (!pointsOf(o.value(QLatin1String("path")), 2, 10000, &out->points, &why)) return bad("path");
        const double width = o.value(QLatin1String("width")).toDouble(-1);
        if (!(width > 0) || width > 1e6) {
            *error = QObject::tr("'overlay': a path has a 'width' in µm, more than 0.");
            return false;
        }
        out->width = width;
    } else if (o.contains(QLatin1String("arrow"))) {
        out->kind = LayoutView::Sketch::Kind::Arrow;
        if (!pointsOf(o.value(QLatin1String("arrow")), 2, 2, &out->points, &why)) return bad("arrow");
    } else {
        out->kind = LayoutView::Sketch::Kind::Text;
        if (!pointsOf(QJsonArray{o.value(QLatin1String("at"))}, 1, 1, &out->points, &why)) return bad("text");
        if (o.value(QLatin1String("text")).toString().trimmed().isEmpty()) {
            *error = QObject::tr("'overlay': a text at a point has its 'text'.");
            return false;
        }
    }
    if (o.contains(QLatin1String("width")) && out->kind != LayoutView::Sketch::Kind::Path) {
        *error = QObject::tr("'overlay': 'width' is a path's.");
        return false;
    }
    if (o.contains(QLatin1String("text")) && !o.value(QLatin1String("text")).isString()) {
        *error = QObject::tr("'overlay': 'text' is words.");
        return false;
    }
    if (o.contains(QLatin1String("text")) && (out->kind == LayoutView::Sketch::Kind::Polygon || out->kind == LayoutView::Sketch::Kind::Path)) {
        *error = QObject::tr("'overlay': 'text' is a text's or an arrow's (a text {\"text\", \"at\"} names a shape beside it).");
        return false;
    }
    out->text = o.value(QLatin1String("text")).toString().left(200);
    if (o.contains(QLatin1String("colour"))) {
        out->color = QColor::fromString(o.value(QLatin1String("colour")).toString().trimmed());
        if (!out->color.isValid()) {
            *error = QObject::tr("'overlay': %1 is no colour - a name (\"orange\") or #rrggbb.").arg(o.value(QLatin1String("colour")).toString());
            return false;
        }
    }
    return true;
}

// ----------------------------------------------------------------------
// Nets: traced from a shape (layoutnet.h), for find_shapes' 'connected'
// and show_layout's 'highlight_net'

// The one layer \a spec names, or -1 with why.
int oneLayer(const Layout& layout, const QVector<LayerStyle>& styles, const QJsonValue& spec, QString* error)
{
    const QVector<bool> on = layersOf(layout, styles, spec, error);
    int found = -1;
    for (int i = 0; i < on.size(); ++i)
        if (on.at(i)) {
            if (found >= 0) {
                *error = tr("%1 names more than one layer: a net is traced from one (\"1/0\").").arg(spec.toVariant().toString());
                return -1;
            }
            found = i;
        }
    if (found < 0 && error->isEmpty()) *error = tr("No layer is %1.").arg(spec.toVariant().toString());
    return found;
}

// 'connectivity' as given - [[lower, cut, upper], ...], each a layer -,
// else the router's technology beside the layout, else none (each shape's
// own layer). False, with why, when what is given names no layer.
bool netConnectivityOf(const Layout& layout, const QVector<LayerStyle>& styles, const QJsonObject& args, NetConnectivity* out, QString* error)
{
    const QJsonValue given = args.value(QLatin1String("connectivity"));
    if (given.isUndefined()) {
        QString why;
        if (!connectivityBeside(layout, out, &why)) {
            *out = {};
            out->source = tr("none: each shape's own layer only (%1; 'connectivity' gives the layers and their cuts)").arg(why);
        }
        return true;
    }
    if (!given.isArray() || given.toArray().isEmpty() || given.toArray().size() > 32) {
        *error = tr("'connectivity' is [[lower metal, cut, upper metal], ...] (1 to 32 of them), each a layer: [[\"1/0\", \"3/0\", \"2/0\"]].");
        return false;
    }
    out->steps.clear();
    for (const QJsonValue& v : given.toArray()) {
        const QJsonArray step = v.toArray();
        if (step.size() != 3) {
            *error = tr("'connectivity': each step is [lower metal, cut, upper metal]: [\"1/0\", \"3/0\", \"2/0\"].");
            return false;
        }
        NetStep s;
        int* parts[3] = {&s.lower, &s.cut, &s.upper};
        for (int k = 0; k < 3; ++k)
            if ((*parts[k] = oneLayer(layout, styles, step.at(k), error)) < 0) {
                *error = tr("'connectivity': %1").arg(*error);
                return false;
            }
        out->steps.append(s);
    }
    out->source = tr("as given");
    return true;
}

QString stepsSaid(const Layout& layout, const NetConnectivity& c)
{
    QStringList said;
    const auto name = [&](int l) { return l >= 0 && l < layout.layers.size() ? layout.layers.at(l).key.text() : QStringLiteral("-"); };
    for (const NetStep& s : c.steps) said << (s.cut < 0 ? name(s.lower) : QStringLiteral("%1 - %2 - %3").arg(name(s.lower), name(s.cut), name(s.upper)));
    return said.join(QStringLiteral(", "));
}

// Where a net starts: \a spec's 'at' (with 'layer', or the lowest metal of
// the connectivity there), its 'text' (the shape under that text, on its
// layer or the lowest metal there) or 'from': "selection" (the shape
// selected in \a doc's tab). The shapes, and what was taken, in \a said;
// none, with why in \a error.
QVector<Found> netSeeds(const Layout& layout, const QVector<LayerStyle>& styles, int cell, const QJsonObject& spec, const LayoutDoc* doc,
                        const NetConnectivity& connectivity, QString* said, QString* error)
{
    const QJsonArray at = spec.value(QLatin1String("at")).toArray();
    const QString text = spec.value(QLatin1String("text")).toString().trimmed();
    const QString from = spec.value(QLatin1String("from")).toString().trimmed().toLower();
    const int ways = int(spec.contains(QLatin1String("at"))) + int(spec.contains(QLatin1String("text"))) + int(spec.contains(QLatin1String("from")));
    if (ways != 1) {
        *error = tr("A net is traced from one of 'at' [x, y] (with 'layer'), 'text' (the shape a text is on) or 'from': \"selection\".");
        return {};
    }
    if (spec.contains(QLatin1String("from"))) {
        if (from != QLatin1String("selection")) {
            *error = tr("'from' is selection: the shape selected in the layout's tab.");
            return {};
        }
        if (doc == nullptr || !doc->view()->selection() || doc->view()->selection()->isText()) {
            *error = tr("Nothing is selected in the layout's tab to trace from (a shape, not a text): 'at' or 'text' instead.");
            return {};
        }
        if (doc->shownCell() != cell) {
            *error = tr("The selection is in %1, the cell its tab shows, not %2.").arg(layout.cells.at(doc->shownCell()).name, layout.cells.at(cell).name);
            return {};
        }
        *said = tr("the shape selected in the tab");
        return {*doc->view()->selection()};
    }
    if (spec.contains(QLatin1String("at"))) {
        if (at.size() != 2 || !at.at(0).isDouble() || !at.at(1).isDouble()) {
            *error = tr("'at' is [x, y] in µm.");
            return {};
        }
        int layer = -1;
        if (spec.contains(QLatin1String("layer")) && (layer = oneLayer(layout, styles, spec.value(QLatin1String("layer")), error)) < 0) return {};
        if (layer < 0 && connectivity.isEmpty()) {
            *error = tr("'layer' is needed with 'at': there is no connectivity to take the lowest metal from.");
            return {};
        }
        const QPointF p(at.at(0).toDouble(), at.at(1).toDouble());
        const QVector<Found> seeds = seedsAt(layout, cell, p, layer, connectivity);
        if (seeds.isEmpty())
            *error = tr("No shape at %1, %2 µm on %3.").arg(micrometres(layout, p.x()), micrometres(layout, p.y()),
                                                             layer >= 0 ? layout.layers.at(layer).key.text() : tr("a metal of the connectivity"));
        else *said = tr("the shape(s) at %1, %2 µm on %3").arg(micrometres(layout, p.x()), micrometres(layout, p.y()),
                                                                layout.layers.at(int(layout.cells.at(seeds.first().cell).shapes.at(seeds.first().shape).layer)).key.text());
        return seeds;
    }
    // A text: the one that says it, else the first that matches it with
    // * and ? (any case).
    if (text.isEmpty()) {
        *error = tr("'text' is what a text says: \"VDD\", or a pattern with * and ?.");
        return {};
    }
    const QRegularExpression pattern(QRegularExpression::wildcardToRegularExpression(text), QRegularExpression::CaseInsensitiveOption);
    Query q;
    q.cell = cell;
    std::optional<Found> exact, like;
    int matching = 0;
    search(layout, q, [&](const Found& f) {
        if (!f.isText()) return true;
        const QString& t = layout.cells.at(f.cell).labels.at(f.label).text;
        if (t == text) {
            if (!exact) exact = f;
            ++matching;
        } else if (pattern.match(t).hasMatch()) {
            if (!like) like = f;
            ++matching;
        }
        return matching < 10000;
    });
    const std::optional<Found> label = exact ? exact : like;
    if (!label) {
        *error = tr("No text in %1 says %2.").arg(layout.cells.at(cell).name, text);
        return {};
    }
    const Label& l = layout.cells.at(label->cell).labels.at(label->label);
    const QPointF p = label->transform.map(l.origin);
    QVector<Found> seeds = seedsAt(layout, cell, p, int(l.layer), connectivity);
    if (seeds.isEmpty() && !connectivity.isEmpty()) seeds = seedsAt(layout, cell, p, -1, connectivity);
    if (seeds.isEmpty()) {
        *error = tr("The text %1 at %2, %3 µm is on no shape of its layer %4%5.")
                     .arg(l.text, micrometres(layout, p.x()), micrometres(layout, p.y()), layout.layers.at(int(l.layer)).key.text(),
                          connectivity.isEmpty() ? QString() : tr(" nor of a metal of the connectivity"));
        return {};
    }
    *said = tr("the shape under the text %1 at %2, %3 µm").arg(l.text, micrometres(layout, p.x()), micrometres(layout, p.y()));
    if (matching > 1) *said += tr(" (%1 texts match; the first that says it exactly, else the first)").arg(matching);
    return seeds;
}

// A net as the tools give it: its shapes (to 'limit'), and by layer; its
// box, length, texts, cells and vias; what joined its layers; and what to
// note - two texts on it, one alone, followed no further.
QJsonObject netJson(const Layout& layout, const QVector<LayerStyle>& styles, const TracedNet& net, const NetConnectivity& connectivity, int limit)
{
    QJsonObject o;
    QMap<int, int> byLayer;
    for (const NetShape& s : net.shapes) ++byLayer[s.layer];
    QJsonArray layers;
    for (auto it = byLayer.cbegin(); it != byLayer.cend(); ++it) {
        QJsonObject l{{QStringLiteral("layer"), layout.layers.at(it.key()).key.text()}, {QStringLiteral("shapes"), it.value()},
                      {QStringLiteral("pieces"), net.pieces.value(it.key())}};
        const QString name = layerName(layout, styles, it.key());
        if (!name.isEmpty()) l.insert(QStringLiteral("name"), name);
        layers.append(l);
    }
    o.insert(QStringLiteral("shape count"), int(net.shapes.size()));
    o.insert(QStringLiteral("layers"), layers);
    if (!net.shapes.isEmpty()) o.insert(QStringLiteral("bounds"), boxJson(layout, net.bounds));
    o.insert(QStringLiteral("length µm"), onGrid(layout, net.length));
    o.insert(QStringLiteral("length"), tr("the centre lines of its runs: each path's spine, each rectangle's long side less its short; other polygons not counted"));
    QJsonArray texts;
    QStringList distinct;
    for (const NetLabel& l : net.labels) {
        if (texts.size() < 200)
            texts.append(QJsonObject{{QStringLiteral("text"), l.text}, {QStringLiteral("layer"), layout.layers.at(l.layer).key.text()},
                                     {QStringLiteral("at"), pointJson(layout, l.at)}, {QStringLiteral("in"), layout.cells.at(l.cell).name}});
        if (!distinct.contains(l.text)) distinct << l.text;
    }
    o.insert(QStringLiteral("texts"), texts);
    QJsonArray cells;
    for (int c : net.cells()) cells.append(layout.cells.at(c).name);
    o.insert(QStringLiteral("cells"), cells);
    int cuts = 0;
    QJsonArray vias;
    for (const NetVia& v : net.vias) {
        cuts += v.cuts;
        if (vias.size() < 200)
            vias.append(QJsonObject{{QStringLiteral("layer"), layout.layers.at(v.layer).key.text()}, {QStringLiteral("at"), pointJson(layout, v.at)},
                                    {QStringLiteral("cuts"), v.cuts}});
    }
    o.insert(QStringLiteral("via count"), int(net.vias.size()));
    o.insert(QStringLiteral("cut count"), cuts);
    o.insert(QStringLiteral("vias"), vias);
    QJsonArray shapes;
    for (const NetShape& s : net.shapes) {
        if (shapes.size() >= limit) break;
        shapes.append(foundJson(layout, styles, s.found));
    }
    o.insert(QStringLiteral("shapes"), shapes);
    if (net.shapes.size() > shapes.size())
        o.insert(QStringLiteral("shapes not listed"), tr("%1 of %2 listed: 'limit' (up to 1000) for more").arg(shapes.size()).arg(net.shapes.size()));
    o.insert(QStringLiteral("connectivity"), connectivity.isEmpty() ? connectivity.source
                                                                     : QStringLiteral("%1: %2").arg(connectivity.source, stepsSaid(layout, connectivity)));
    QJsonArray notes;
    if (distinct.size() > 1)
        notes.append(tr("%1 texts on one net (%2): joined on purpose, or a short").arg(distinct.size()).arg(distinct.mid(0, 12).join(QStringLiteral(", "))));
    if (distinct.size() == 1 && net.labels.size() == 1)
        notes.append(tr("its one text, %1, reaches no other text: a route that ends nowhere named, or a pad not joined").arg(distinct.first()));
    if (distinct.isEmpty() && !net.shapes.isEmpty())
        notes.append(tr("no text on it: no pad or pin named on its layers"));
    if (net.stopped)
        notes.append(tr("followed no further than %1 shapes ('max_shapes'): more of it is not listed").arg(net.shapes.size()));
    if (net.cancelled) notes.append(tr("stopped before it was traced whole"));
    if (!notes.isEmpty()) o.insert(QStringLiteral("notes"), notes);
    return o;
}



// A depth asked: a whole number, 0 or more (past what an int holds: every
// level); -1 when it is none of these. (QJsonValue::toInt() gave 0 for 2.5
// or 1e10 - the cell's own shapes alone, with nothing said.)
int depthAsked(const QJsonValue& v)
{
    if (!v.isDouble()) return -1;
    const double d = v.toDouble();
    if (d < 0 || d != std::floor(d)) return -1;
    return d >= double(1 << 20) ? (1 << 20) : int(d);
}

// A region asked, a point at the origin too: a box of no size there is a
// query's "everywhere", and gave every shape of the layout.
QRectF pointRegion(const QRectF& r)
{
    return r.isNull() && r.topLeft().isNull() ? QRectF(-1e-9, -1e-9, 2e-9, 2e-9) : r;
}
} // namespace

// ----------------------------------------------------------------------
// The layout of a call: its tab's, a kept one, or read now.

void QucsControl::withLayout(const QJsonObject& args, bool open,
                             std::function<void(std::shared_ptr<const Layout>, LayoutDoc*)> then, const Done& done)
{
    QString file = args.value(QLatin1String("path")).toString().trimmed();
    if (file.isEmpty()) {
        if (auto* doc = qobject_cast<LayoutDoc*>(a_app->DocumentTab->count() > 0 ? a_app->DocumentTab->currentWidget() : nullptr))
            file = doc->getDocName();
        if (file.isEmpty()) {
            done(errorResult(tr("Which layout? 'path' (the document in front is none).")));
            return;
        }
    }
    // (An open layout by its file's name or its tab's title, as every tool
    //  names an open document: "demo.gds" was looked for in the project's
    //  folder, not as the tab open.)
    if (const QString given = file; !QFileInfo(absolute(given)).isFile()) {
        QString unused;
        if (QucsDoc* named = document(QJsonObject{{QStringLiteral("path"), given}}, &unused);
            named != nullptr && dynamic_cast<LayoutDoc*>(named) != nullptr && !named->getDocName().isEmpty())
            file = named->getDocName();
    }
    file = absolute(file);
    if (!QFileInfo(file).isFile()) {
        done(errorResult(tr("There is no file %1.").arg(QDir::toNativeSeparators(file))));
        return;
    }
    LayoutDoc* doc = nullptr;
    for (QucsDoc* d : a_app->allDocuments())
        if (auto* l = dynamic_cast<LayoutDoc*>(d); l != nullptr && sameFile(l->getDocName(), file)) doc = l;
    if (doc == nullptr && open) {
        QStringList said;
        bool opened = false;
        {
            misc::ErrorCapture capture;
            opened = a_app->gotoPage(file, false, false);
            said = capture.errors();
        }
        doc = opened ? qobject_cast<LayoutDoc*>(a_app->DocumentTab->currentWidget()) : nullptr;
        if (doc == nullptr) {
            done(errorResult(tr("%1 could not be opened as a layout%2").arg(QDir::toNativeSeparators(file),
                                                                              said.isEmpty() ? QStringLiteral(".") : QStringLiteral(": ") + said.join(QStringLiteral("; ")))));
            return;
        }
    }
    if (doc != nullptr) {
        if (open) a_app->showDocument(doc);
        if (!doc->isLoading()) {
            if (!doc->layout()) {
                done(errorResult(doc->problem().isEmpty() ? tr("%1 could not be read.").arg(QFileInfo(file).fileName()) : doc->problem()));
                return;
            }
            then(doc->layout(), doc);
            return;
        }
        // Still being read: when it is.
        QPointer<LayoutDoc> waiting = doc;
        auto connection = std::make_shared<QMetaObject::Connection>();
        *connection = connect(doc, &LayoutDoc::loaded, this, [waiting, connection, then, done, file](bool ok) {
            QObject::disconnect(*connection);
            if (!waiting) return;
            if (!ok || !waiting->layout()) {
                done(errorResult(waiting->problem().isEmpty() ? tr("%1 could not be read.").arg(QFileInfo(file).fileName()) : waiting->problem()));
                return;
            }
            then(waiting->layout(), waiting);
        });
        return;
    }
    if (auto kept = keptLayout(file)) {
        then(kept, nullptr);
        return;
    }
    // Read in the background: a large file holds nothing up.
    struct Reading {
        std::shared_ptr<Layout> layout;
        QString error;
    };
    auto reading = std::make_shared<Reading>();
    QThread* thread = QThread::create([reading, file] { reading->layout = read(file, &reading->error); });
    thread->setStackSize(8u << 20);   // (a main thread's: a thread's 512 kB on macOS)
    connect(thread, &QThread::finished, this, [reading, file, then, done] {
        if (!reading->layout) {
            done(errorResult(reading->error));
            return;
        }
        keepLayout(file, reading->layout);
        then(reading->layout, nullptr);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

// ----------------------------------------------------------------------
// get_layout

void QucsControl::getLayout(const QJsonObject& args, const Done& done)
{
    const QString root = args.value(QLatin1String("cell")).toString().trimmed();
    const int levels = std::clamp(args.value(QLatin1String("depth")).toInt(3), 0, 50);
    withLayout(args, false, [root, levels, done](std::shared_ptr<const Layout> layout, LayoutDoc* doc) {
        const QVector<LayerStyle> styles = doc != nullptr ? doc->view()->styles()
                                                          : stylesFor(*layout, readLayerPropertiesFile(layerPropertiesBeside(layout->file), nullptr), LayoutDoc::klayoutLook());
        QString error;
        const int start = root.isEmpty() ? -1 : cellOf(*layout, root, -1, &error);
        if (!root.isEmpty() && start < 0) {
            done(errorResult(error));
            return;
        }
        QJsonObject result{{QStringLiteral("file"), QDir::toNativeSeparators(layout->file)},
                           {QStringLiteral("format"), formatName(*layout)},
                           {QStringLiteral("database unit"), micrometres(*layout, layout->dbu) + QStringLiteral(" µm")},
                           {QStringLiteral("cells"), layout->shownCellCount()},
                           {QStringLiteral("shapes"), double(layout->shapeCount)},
                           {QStringLiteral("texts"), double(layout->labelCount)},
                           {QStringLiteral("placements"), double(layout->instanceCount)},
                           {QStringLiteral("counted"), tr("in the cells' definitions: a cell placed twice counts once; each copy of a "
                                                          "repetition or array counts")}};
        if (!layout->library.isEmpty()) result.insert(QStringLiteral("library"), layout->library);
        QJsonArray tops;
        for (int t : layout->topCells) {
            const Cell& c = layout->cells.at(t);
            tops.append(QJsonObject{{QStringLiteral("cell"), c.name},
                                    {QStringLiteral("bounds"), boxJson(*layout, c.bounds)},
                                    {QStringLiteral("size"), QStringLiteral("%1 × %2 µm").arg(micrometres(*layout, c.bounds.width()),
                                                                                             micrometres(*layout, c.bounds.height()))},
                                    {QStringLiteral("levels"), c.depth}});
            if (tops.size() >= 50) break;
        }
        result.insert(QStringLiteral("top cells"), tops);
        if (layout->topCells.size() > 50) result.insert(QStringLiteral("top cells not listed"), layout->topCells.size() - 50);
        // The tree: each cell's cells, with how often each is placed.
        int nodes = 0;
        bool cut = false;
        std::function<QJsonObject(int, int)> tree = [&](int c, int level) {
            const Cell& cell = layout->cells.at(c);
            QJsonObject node{{QStringLiteral("cell"), cell.name}};
            QMap<QString, QPair<int, quint64>> placed;
            for (const Instance& inst : cell.instances) {
                if (inst.cell < 0) continue;
                auto& e = placed[layout->cells.at(inst.cell).name];
                e.first = inst.cell;
                e.second += inst.repetition >= 0 ? cell.repetitions.at(inst.repetition).count() : 1;
            }
            if (placed.isEmpty()) return node;
            if (level >= levels || nodes >= 300) {
                node.insert(QStringLiteral("places"), tr("%n cell(s), not listed", "", int(placed.size())));
                cut = true;
                return node;
            }
            QJsonArray children;
            for (auto it = placed.cbegin(); it != placed.cend(); ++it) {
                ++nodes;
                QJsonObject child = tree(it.value().first, level + 1);
                child.insert(QStringLiteral("placed"), double(it.value().second));
                children.append(child);
            }
            node.insert(QStringLiteral("cells"), children);
            return node;
        };
        QJsonArray trees;
        if (start >= 0) trees.append(tree(start, 0));
        else
            for (int t : layout->topCells.mid(0, 10)) trees.append(tree(t, 0));
        result.insert(QStringLiteral("tree"), trees);
        if (cut) result.insert(QStringLiteral("tree note"), tr("cut at %1 level(s) (or 300 cells): 'depth' and 'cell' list more").arg(levels));
        QJsonArray layers;
        for (int i = 0; i < layout->layers.size(); ++i) {
            const LayerInfo& info = layout->layers.at(i);
            QJsonObject l{{QStringLiteral("layer"), info.key.text()}, {QStringLiteral("shapes"), double(info.shapes)}};
            if (info.labels > 0) l.insert(QStringLiteral("texts"), double(info.labels));
            const QString name = layerName(*layout, styles, i);
            if (!name.isEmpty()) l.insert(QStringLiteral("name"), name);
            // (What it is drawn in, to name it by: "the red layer".)
            if (i < styles.size() && styles.at(i).frame.isValid()) l.insert(QStringLiteral("colour"), styles.at(i).frame.name());
            if (i < styles.size() && !styles.at(i).visible) l.insert(QStringLiteral("hidden"), true);
            layers.append(l);
        }
        result.insert(QStringLiteral("layers"), layers);
        if (!layout->missing.isEmpty()) result.insert(QStringLiteral("missing cells"), QJsonArray::fromStringList(layout->missing.mid(0, 50)));
        if (!layout->warnings.isEmpty()) result.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(layout->warnings.mid(0, 20)));
        if (doc != nullptr) {
            const LayoutView* v = doc->view();
            QJsonObject shown{{QStringLiteral("cell"), v->cell() >= 0 ? layout->cells.at(v->cell()).name : QString()},
                              {QStringLiteral("region"), boxJson(*layout, v->visibleRegion())},
                              {QStringLiteral("levels"), doc->depth() < 0 ? QJsonValue(QStringLiteral("all")) : QJsonValue(doc->depth())}};
            QStringList hidden;
            for (int i = 0; i < v->styles().size(); ++i)
                if (!v->styles().at(i).visible) hidden << layout->layers.at(i).key.text();
            if (!hidden.isEmpty()) shown.insert(QStringLiteral("hidden layers"), QJsonArray::fromStringList(hidden));
            if (!doc->layerPropertiesFile().isEmpty()) shown.insert(QStringLiteral("layer properties"), QDir::toNativeSeparators(doc->layerPropertiesFile()));
            if (v->gridShown()) shown.insert(QStringLiteral("grid"), micrometres(*layout, v->gridStep()) + QStringLiteral(" µm"));
            if (v->theme() != LayoutView::Theme::Application) shown.insert(QStringLiteral("theme"), themeName(v->theme()));
            // What the user (or Claude) selected and measured there.
            insertSelectionAndRulers(shown, *layout, v);
            result.insert(QStringLiteral("tab"), shown);
        }
        done(jsonResult(result));
    }, done);
}

// ----------------------------------------------------------------------
// find_shapes

void QucsControl::findShapes(const QJsonObject& args, const Done& done)
{
    const QJsonArray region = args.value(QLatin1String("region")).toArray();
    const QJsonArray at = args.value(QLatin1String("at")).toArray();
    if (args.contains(QLatin1String("region")) && region.size() != 4) {
        done(errorResult(tr("'region' is [x1, y1, x2, y2] in µm.")));
        return;
    }
    if (args.contains(QLatin1String("at")) && at.size() != 2) {
        done(errorResult(tr("'at' is [x, y] in µm.")));
        return;
    }
    const QString cellName = args.value(QLatin1String("cell")).toString().trimmed();
    const bool byLayer = args.contains(QLatin1String("layer"));
    const QJsonValue layerSpec = args.value(QLatin1String("layer"));
    const QJsonValue depthGiven = args.value(QLatin1String("depth"));
    if (args.contains(QLatin1String("depth")) && depthAsked(depthGiven) < 0)
        return done(errorResult(tr("'depth' is how many levels below the cell are looked into, a whole number from 0 (all when not given).")));
    const bool texts = args.value(QLatin1String("texts")).toBool(true);
    // The texts by what they say: one that has it, or matches it with * and
    // ? - as the cell panel's find matches cells' names, in any case.
    const bool byText = args.contains(QLatin1String("text"));
    const QString textWanted = args.value(QLatin1String("text")).toString().trimmed();
    if (byText && textWanted.isEmpty())
        return done(errorResult(tr("'text' is what a text says, or a pattern of it with * and ?: \"VDD\", \"net_*\".")));
    if (byText && !texts) return done(errorResult(tr("'text' finds texts, and 'texts' false finds none: leave one out.")));
    const bool wild = textWanted.contains(QLatin1Char('*')) || textWanted.contains(QLatin1Char('?'));
    const QRegularExpression pattern(wild ? QRegularExpression::wildcardToRegularExpression(textWanted, QRegularExpression::UnanchoredWildcardConversion)
                                          : QRegularExpression::escape(textWanted),
                                     QRegularExpression::CaseInsensitiveOption);
    // Clamped in silence before: 'limit': 0 listed one shape of the four
    // there were, and said "1 listed of 4" as though that was asked.
    if (args.contains(QLatin1String("limit")) && !(args.value(QLatin1String("limit")).toInt(0) >= 1
                                                   && args.value(QLatin1String("limit")).toInt(0) <= 1000))
        return done(errorResult(tr("'limit' is how many shapes to list at most, 1 to 1000 (50 when not given): %1 is none of "
                                   "them.").arg(args.value(QLatin1String("limit")).toInt(0))));
    const int limit = std::clamp(args.value(QLatin1String("limit")).toInt(50), 1, 1000);
    // A net: what is joined to the shape at 'at' (on 'layer'), under a
    // 'text', or selected ('from'), through the cuts of 'connectivity'.
    const bool connected = args.value(QLatin1String("connected")).toBool();
    for (const char* key : {"connectivity", "stop_at", "max_shapes", "from"})
        if (args.contains(QLatin1String(key)) && !connected)
            return done(errorResult(tr("'%1' is of a net: with 'connected': true.").arg(QLatin1String(key))));
    if (connected) {
        for (const char* key : {"region", "depth", "texts"})
            if (args.contains(QLatin1String(key)))
                return done(errorResult(tr("'%1' finds shapes, not a net: 'connected' follows the net from 'at', 'text' or 'from' "
                                           "through every level.").arg(QLatin1String(key))));
        if (args.contains(QLatin1String("max_shapes")) && !(args.value(QLatin1String("max_shapes")).toInt(0) >= 1
                                                            && args.value(QLatin1String("max_shapes")).toInt(0) <= 200000))
            return done(errorResult(tr("'max_shapes' is how many shapes a net is followed to, 1 to 200000 (20000 when not given).")));
    }
    const int maxShapes = args.value(QLatin1String("max_shapes")).toInt(20000);
    // (What a net reads of the call, taken before the layout is: where it
    //  starts, its connectivity, the layers it stops at.)
    const QJsonObject netSpec = args;
    const bool stopGiven = args.contains(QLatin1String("stop_at"));
    const QJsonValue stopSpec = args.value(QLatin1String("stop_at"));
    withLayout(args, false, [=, this](std::shared_ptr<const Layout> layout, LayoutDoc* doc) {
        const QVector<LayerStyle> styles = doc != nullptr ? doc->view()->styles()
                                                          : stylesFor(*layout, readLayerPropertiesFile(layerPropertiesBeside(layout->file), nullptr), LayoutDoc::klayoutLook());
        QString error;
        const int cell = cellOf(*layout, cellName, doc != nullptr ? doc->shownCell() : -1, &error);
        if (cell < 0) {
            done(errorResult(error.isEmpty() ? tr("%1 has no cells.").arg(QFileInfo(layout->file).fileName()) : error));
            return;
        }
        if (connected) {
            NetConnectivity connectivity;
            if (!netConnectivityOf(*layout, styles, netSpec, &connectivity, &error)) return done(errorResult(error));
            QVector<bool> stopAt;
            if (stopGiven) {
                stopAt = layersOf(*layout, styles, stopSpec, &error);
                if (stopAt.isEmpty()) return done(errorResult(tr("'stop_at': %1").arg(error)));
            }
            QString said;
            const QVector<Found> seeds = netSeeds(*layout, styles, cell, netSpec, doc, connectivity, &said, &error);
            if (seeds.isEmpty()) return done(errorResult(error));
            NetTrace trace;
            trace.cell = cell;
            trace.seeds = seeds;
            trace.connectivity = connectivity;
            trace.stopAt = stopAt;
            trace.maxShapes = maxShapes;
            // (In a thread of its own: a power net of tens of thousands of
            //  shapes holds no window while it is traced.)
            traceNetLater(layout, trace, this, [=, this](const TracedNet& net) {
                QJsonObject result = netJson(*layout, styles, net, connectivity, limit);
                result.insert(QStringLiteral("cell"), layout->cells.at(cell).name);
                result.insert(QStringLiteral("from"), said);
                result.insert(QStringLiteral("units"), tr("µm, in %1's coordinates").arg(layout->cells.at(cell).name));
                done(jsonResult(result));
            });
            return;
        }
        Query q;
        q.cell = cell;
        if (byLayer) {
            q.layers = layersOf(*layout, styles, layerSpec, &error);
            if (q.layers.isEmpty()) {
                done(errorResult(error));
                return;
            }
        }
        if (depthGiven.isDouble()) q.depth = depthAsked(depthGiven);
        q.labels = texts || byText;
        QPointF point;
        const bool atPoint = at.size() == 2;
        const double tolerance = layout->dbu;
        if (atPoint) {
            point = QPointF(at.at(0).toDouble(), at.at(1).toDouble());
            q.region = QRectF(point - QPointF(tolerance, tolerance), QSizeF(2 * tolerance, 2 * tolerance));
        } else if (region.size() == 4) {
            q.region = pointRegion(QRectF(QPointF(region.at(0).toDouble(), region.at(1).toDouble()),
                                          QPointF(region.at(2).toDouble(), region.at(3).toDouble())).normalized());
        }
        constexpr quint64 kCountUpTo = 100000;
        quint64 count = 0;
        QJsonArray shapes;
        search(*layout, q, [&](const Found& f) {
            if (atPoint && !hits(*layout, f, point, tolerance)) return true;
            // (By their text: a text that has it, or matches it with * and ?.)
            if (byText && (!f.isText() || !pattern.match(layout->cells.at(f.cell).labels.at(f.label).text).hasMatch())) return true;
            ++count;
            if (shapes.size() < limit) shapes.append(foundJson(*layout, styles, f));
            return count < kCountUpTo;
        });
        QJsonObject result{{QStringLiteral("cell"), layout->cells.at(cell).name},
                           {QStringLiteral("found"), count >= kCountUpTo ? QJsonValue(tr("%1 or more").arg(kCountUpTo)) : QJsonValue(double(count))},
                           {QStringLiteral("units"), tr("µm, in %1's coordinates").arg(layout->cells.at(cell).name)},
                           {QStringLiteral("shapes"), shapes}};
        if (count > quint64(shapes.size()))
            result.insert(QStringLiteral("note"), tr("%1 listed of %2: 'limit' (up to 1000), a smaller 'region' or a 'layer' for the rest.")
                                                      .arg(shapes.size()).arg(count >= kCountUpTo ? tr("%1 or more").arg(kCountUpTo) : QString::number(count)));
        done(jsonResult(result));
    }, done);
}

// ----------------------------------------------------------------------
// show_layout

void QucsControl::showLayout(const QJsonObject& args, const Done& done)
{
    const QJsonArray region = args.value(QLatin1String("region")).toArray();
    if (args.contains(QLatin1String("region")) && region.size() != 4) {
        done(errorResult(tr("'region' is [x1, y1, x2, y2] in µm.")));
        return;
    }
    const QString cellName = args.value(QLatin1String("cell")).toString().trimmed();
    const bool byLayers = args.contains(QLatin1String("layers"));
    const QJsonValue layersSpec = args.value(QLatin1String("layers"));
    const QJsonValue depth = args.value(QLatin1String("depth"));
    const bool textsGiven = args.contains(QLatin1String("texts"));
    const bool texts = args.value(QLatin1String("texts")).toBool();
    const QJsonValue grid = args.value(QLatin1String("grid"));
    const QJsonValue pen = args.value(QLatin1String("pen"));
    const QString drawings = args.value(QLatin1String("drawings")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("drawings")) && drawings != QLatin1String("clear")) {
        done(errorResult(tr("'drawings' is clear: what the pen drew on the layout taken away (the pen's Undo gives it back).")));
        return;
    }
    // What Claude draws over the cell shown - its own, apart from the pen's
    // strokes -, or clear; and the strokes it marks addressed, or none.
    const QJsonValue overlay = args.value(QLatin1String("overlay"));
    const bool clearOverlay = overlay.isString() && overlay.toString().trimmed().compare(QLatin1String("clear"), Qt::CaseInsensitive) == 0;
    QList<LayoutView::Sketch> sketch;
    if (args.contains(QLatin1String("overlay")) && !clearOverlay) {
        if (!overlay.isArray() || overlay.toArray().isEmpty() || overlay.toArray().size() > 500)
            return done(errorResult(tr("'overlay' is a list of what is drawn over the cell shown (1 to 500 items: polygons, paths, texts, "
                                       "arrows in µm), or clear.")));
        for (const QJsonValue& v : overlay.toArray()) {
            LayoutView::Sketch item;
            QString why;
            if (!v.isObject() || !sketchItemOf(v.toObject(), &item, &why))
                return done(errorResult(why.isEmpty() ? tr("'overlay': each item is an object.") : why));
            sketch << item;
        }
    }
    const QJsonValue addressed = args.value(QLatin1String("addressed"));
    const bool addressedNone = addressed.isString() && addressed.toString().trimmed().compare(QLatin1String("none"), Qt::CaseInsensitive) == 0;
    QList<int> addressedIds;
    if (args.contains(QLatin1String("addressed")) && !addressedNone) {
        bool good = addressed.isArray() && !addressed.toArray().isEmpty();
        for (const QJsonValue& v : addressed.toArray()) {
            good = good && v.isDouble() && v.toDouble() == std::floor(v.toDouble()) && v.toDouble() >= 1 && v.toDouble() <= 1e9;
            if (good) addressedIds << v.toInt();
        }
        if (!good)
            return done(errorResult(tr("'addressed' is a list of the pen's stroke numbers on the cell shown, as read_drawings numbers them "
                                       "(marked dealt with: faded, and left out of what a prompt tells), or none.")));
    }
    // What is selected: what a click at a point selects - the smallest
    // shape or text there, of the layers shown, to the depth drawn; at the
    // same point again, the next one under it -, or none.
    const QJsonValue select = args.value(QLatin1String("select"));
    const bool selectNone = select.isString() && select.toString().trimmed().compare(QLatin1String("none"), Qt::CaseInsensitive) == 0;
    const QJsonArray selectAt = select.toArray();
    if (args.contains(QLatin1String("select")) && !selectNone
        && !(selectAt.size() == 2 && selectAt.at(0).isDouble() && selectAt.at(1).isDouble()))
        return done(errorResult(tr("'select' is [x, y] in µm - what a click there selects (at the same point again: the next "
                                   "one under it) - or none.")));
    // Nets lit over the layout (its Highlight Net): each from 'at' (with
    // 'layer'), a 'text' or the selection - or the nets lit taken away.
    const QJsonValue highlight = args.value(QLatin1String("highlight_net"));
    const bool clearNets = highlight.isString() && highlight.toString().trimmed().compare(QLatin1String("clear"), Qt::CaseInsensitive) == 0;
    QList<QJsonObject> netsAsked;
    if (args.contains(QLatin1String("highlight_net")) && !clearNets) {
        const QJsonArray many = highlight.isArray() ? highlight.toArray() : QJsonArray{highlight};
        bool bad = false;
        for (const QJsonValue& v : many) {
            if (v.isString() && v.toString().trimmed().compare(QLatin1String("selection"), Qt::CaseInsensitive) == 0)
                netsAsked << QJsonObject{{QStringLiteral("from"), QStringLiteral("selection")}};
            else if (v.isObject()) netsAsked << v.toObject();
            else bad = true;
        }
        if (bad || netsAsked.isEmpty() || netsAsked.size() > 16)
            return done(errorResult(tr("'highlight_net' is a net to light - {\"at\": [x, y], \"layer\": \"1/0\"}, {\"text\": \"VDD\"} or "
                                       "\"selection\" - a list of up to 16, or clear.")));
    }
    // Rulers added - each end snapped as a ruler's drag snaps it, to a
    // shape's corner or edge within a few pixels - or taken away.
    const QJsonValue rulers = args.value(QLatin1String("rulers"));
    const bool clearRulers = rulers.isString() && rulers.toString().trimmed().compare(QLatin1String("clear"), Qt::CaseInsensitive) == 0;
    QList<QLineF> newRulers;
    if (args.contains(QLatin1String("rulers")) && !clearRulers) {
        bool good = rulers.isArray() && !rulers.toArray().isEmpty();
        for (const QJsonValue& r : rulers.toArray()) {
            const QJsonArray a = r.toArray();
            good = good && a.size() == 4 && a.at(0).isDouble() && a.at(1).isDouble() && a.at(2).isDouble() && a.at(3).isDouble();
            if (good) newRulers << QLineF(a.at(0).toDouble(), a.at(1).toDouble(), a.at(2).toDouble(), a.at(3).toDouble());
        }
        if (!good)
            return done(errorResult(tr("'rulers' is a list of [x1, y1, x2, y2] in µm - a ruler from each first point to its "
                                       "second - or clear.")));
    }
    // How the layers look: a colour for a layer, a KLayout .lyp or the
    // palette; the canvas light or dark, the layers' colours in contrast to
    // it or not, the grid's points, lines or crosses (in every layout tab,
    // as its menu does); the file read again first.
    const QJsonObject colours = args.value(QLatin1String("colours")).toObject();
    for (auto it = colours.constBegin(); it != colours.constEnd(); ++it)
        if (!it.value().isString() || !QColor::fromString(it.value().toString().trimmed()).isValid())
            return done(errorResult(tr("'colours': %1 is no colour - a name (\"orange\") or #rrggbb.").arg(it.value().toVariant().toString())));
    const QString lyp = args.value(QLatin1String("layer_properties")).toString().trimmed();
    if (args.contains(QLatin1String("layer_properties")) && lyp.isEmpty())
        return done(errorResult(tr("'layer_properties' is a KLayout .lyp file - beside the layout, or a path - or palette.")));
    const QString lypGiven = lyp.compare(QLatin1String("palette"), Qt::CaseInsensitive) == 0 || QFileInfo(lyp).isAbsolute() ? lyp : absolute(lyp);
    const QString theme = args.value(QLatin1String("theme")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("theme")) && theme != QLatin1String("application") && theme != QLatin1String("light")
        && theme != QLatin1String("dark"))
        return done(errorResult(tr("'theme' is application (the canvas as Qucs-S's theme), light or dark.")));
    const QJsonValue contrast = args.value(QLatin1String("contrast"));
    const QString look = args.value(QLatin1String("layer_look")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("layer_look")) && look != QLatin1String("klayout") && look != QLatin1String("viewer"))
        return done(errorResult(tr("'layer_look' is klayout (a .lyp drawn as KLayout draws it: its patterns, frames, transparency and "
                                   "order) or viewer (its colours on the viewer's patterns, in contrast to the canvas).")));
    const QString gridStyle = args.value(QLatin1String("grid_style")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("grid_style")) && gridStyle != QLatin1String("dots") && gridStyle != QLatin1String("lines")
        && gridStyle != QLatin1String("crosses"))
        return done(errorResult(tr("'grid_style' is dots, lines or crosses.")));
    const bool reload = args.value(QLatin1String("reload")).toBool();

    // An RF 2.5D model's own layout, framed in its own tab: it was refused
    // as "could not be opened as a layout", so the model's view could only
    // be zoomed in steps about its middle. The model is named by its file, or is the one in front.
    {
        const QString path = args.value(QLatin1String("path")).toString().trimmed();
        RF25Doc* model = nullptr;
        if (path.endsWith(QLatin1String(".qrf25"), Qt::CaseInsensitive)) {
            const QJsonObject opened = openDocument(QJsonObject{{QStringLiteral("path"), path}});
            if (opened.value(QStringLiteral("isError")).toBool()) {
                done(opened);
                return;
            }
            model = dynamic_cast<RF25Doc*>(a_app->getDoc());
        } else if (path.isEmpty()) {
            model = dynamic_cast<RF25Doc*>(a_app->getDoc());
        }
        if (model != nullptr) {
            // Which cell, and which layers, are the model's to say - its
            // Layout node and its layer map - and are not set from here.
            // (Its rulers are its own, as a layout's tab's - once refused here,
            //  so that a measurement asked could not be checked.)
            for (const char* key : {"cell", "layers", "depth", "overlay", "select", "highlight_net", "colours",
                                    "layer_properties", "layer_look", "theme", "contrast", "grid_style", "reload"})
                if (args.contains(QLatin1String(key))) {
                    done(errorResult(tr("'%1' is of a layout's own tab: an RF 2.5D model's cell is its Layout node's and "
                                        "its layers are its layer map's. 'region', 'texts', 'grid', 'processed' and "
                                        "'mesh' frame what it shows; 'rulers' measure on it; 'pen', 'drawings' and 'addressed' are its pen's.").arg(QLatin1String(key))));
                    return;
                }
            // (Held while it waits: closed meanwhile, it is not deleted under
            //  this call.)
            const RF25Doc::Held held(model);
            if (!model->waitForLayout(60000) || model->closedWhenFree()) {
                done(errorResult(model->closedWhenFree() ? tr("%1 was closed while this call waited on it.").arg(titleOf(model))
                                                         : tr("%1's layout is still being read.").arg(titleOf(model))));
                return;
            }
            // And its shapes and cells, which it draws over and under the
            // layout - the processed shapes beneath it, the cells, the ports
            // and their returns over it: the first call on a model just
            // opened came back before they were made, with no overlays.
            const bool prepared = model->waitForPrepared(60000);
            if (model->closedWhenFree()) {
                done(errorResult(tr("%1 was closed while this call waited on it.").arg(titleOf(model))));
                return;
            }
            if (!prepared) noteForCall(tr("%1's shapes and mesh are still being made: what is drawn over the layout comes when they are.").arg(titleOf(model)));
            const std::shared_ptr<const Layout> layout = model->layout();
            if (!layout) {
                done(errorResult(model->layoutProblem().isEmpty() ? tr("%1 names no layout: its Layout node's file says which.").arg(titleOf(model))
                                                                  : model->layoutProblem()));
                return;
            }
            a_app->showDocument(QucsApp::documentWidget(model));
            if (args.contains(QLatin1String("processed"))) model->setProcessedShown(args.value(QLatin1String("processed")).toBool());
            if (args.contains(QLatin1String("mesh"))) model->setMeshShown(args.value(QLatin1String("mesh")).toBool());
            LayoutView* view = model->view();
            // Its pen, as a layout's tab's: taken up or put down, what it
            // drew taken away, its strokes marked addressed.
            if (pen.isBool()) model->penButton()->setChecked(pen.toBool());
            const bool cleared = drawings == QLatin1String("clear") && view->clearDrawing(true);
            int marked = 0;
            if (!addressedIds.isEmpty()) {
                QStringList missing, there;
                for (const int id : std::as_const(addressedIds))
                    if (view->drawing().find(view->drawingPart(), id) == nullptr) missing << QString::number(id);
                if (!missing.isEmpty()) {
                    for (const qucs_s::markup::Stroke& s : view->drawing().on(view->drawingPart())) there << QString::number(s.id);
                    done(errorResult(tr("The cell shown has no stroke %1 (its strokes: %2).")
                                         .arg(missing.join(QStringLiteral(", ")), there.isEmpty() ? tr("none") : there.join(QStringLiteral(", ")))));
                    return;
                }
                marked = view->setAddressed(addressedIds, true);
            } else if (addressedNone) {
                QList<int> all;
                for (const qucs_s::markup::Stroke& s : view->drawing().on(view->drawingPart())) all << s.id;
                marked = -view->setAddressed(all, false);
            }
            if (textsGiven) view->setLabelsShown(texts);
            if (grid.isBool()) view->setGridShown(grid.toBool());
            if (region.size() == 4)
                view->showRegion(QRectF(QPointF(region.at(0).toDouble(), region.at(1).toDouble()),
                                        QPointF(region.at(2).toDouble(), region.at(3).toDouble())).normalized());
            // Its rulers, as a layout's tab's: each end snapped as the ruler's
            // drag snaps it, at the zoom shown; or cleared.
            if (clearRulers) view->clearRulers();
            for (const QLineF& r : newRulers) view->addRuler(QLineF(view->snapped(r.p1()), view->snapped(r.p2())));
            view->repaint();
            const int shown = view->cell();
            QJsonObject result{{QStringLiteral("model"), titleOf(model)},
                               {QStringLiteral("file"), QDir::toNativeSeparators(layout->file)},
                               {QStringLiteral("cell"), shown >= 0 && shown < layout->cells.size() ? layout->cells.at(shown).name : QString()},
                               {QStringLiteral("region"), boxJson(*layout, view->visibleRegion())},
                               {QStringLiteral("processed shapes drawn"), model->processedShown()},
                               {QStringLiteral("mesh drawn"), model->meshShown()},
                               {QStringLiteral("drawn"), QJsonObject{{QStringLiteral("shapes"), double(view->lastStats().polygons)},
                                                                     {QStringLiteral("too small to see, as dots"), double(view->lastStats().dots)},
                                                                     {QStringLiteral("texts"), double(view->lastStats().labels)}}},
                               {QStringLiteral("note"), tr("screenshot shows the tab as the user sees it.")}};
            if (view->gridShown()) result.insert(QStringLiteral("grid"), gridSaid(*layout, view));
            if (view->lastStats().incomplete)
                result.insert(QStringLiteral("incomplete"), tr("too much in sight: drawn in part - a smaller region draws all of it"));
            // What is drawn with the layout, each by its name - the processed
            // shapes and the model's own (beneath its picture), the cells,
            // the currents, the ports and their returns -, with how many
            // shapes and the names it labels: the ports', the terminals' (a
            // port's lines to its returns among them) - and how many
            // pictures, where it is one.
            QJsonArray over;
            QStringList order;
            QHash<QString, QPair<int, QStringList>> drawn;
            QHash<QString, int> pictures;
            for (const LayoutView::Overlay& o : view->underlays() + view->overlays()) {
                if (!drawn.contains(o.name)) order << o.name;
                QPair<int, QStringList>& d = drawn[o.name];
                d.first += int(o.shapes.size());
                for (const LayoutView::Overlay::Label& l : o.labels) d.second << l.text;
                // (A picture - the current density sampled within the cells -
                //  has no shapes: counted, or it read as nothing drawn.)
                if (!o.image.isNull()) ++pictures[o.name];
            }
            for (const QString& name : std::as_const(order)) {
                QJsonObject o{{QStringLiteral("name"), name}, {QStringLiteral("shapes"), drawn.value(name).first}};
                if (pictures.value(name) > 0) o.insert(QStringLiteral("pictures"), pictures.value(name));
                if (!drawn.value(name).second.isEmpty()) o.insert(QStringLiteral("labels"), QJsonArray::fromStringList(drawn.value(name).second));
                over.append(o);
            }
            if (!over.isEmpty()) result.insert(QStringLiteral("overlays"), over);
            // Its rulers, the user's or Claude's, and what is selected.
            insertSelectionAndRulers(result, *layout, view);
            if (!model->rereadSaid().isEmpty()) result.insert(QStringLiteral("read again"), model->rereadSaid());
            // What the user drew with the pen, read as on a layout's tab.
            if (!view->drawing().isEmpty()) insertDrawings(result, view->readDrawing(false));
            if (view->mode() == LayoutView::Mode::Draw) result.insert(QStringLiteral("pen"), tr("taken up: a drag draws on the cell shown"));
            if (cleared) result.insert(QStringLiteral("done"), tr("What the pen drew taken away (the pen's Undo gives it back)."));
            if (marked > 0) result.insert(QStringLiteral("addressed"), tr("%1 stroke(s) marked addressed: drawn faded, and left out of what a prompt tells").arg(marked));
            if (marked < 0) result.insert(QStringLiteral("addressed"), tr("%1 stroke(s) no longer marked addressed").arg(-marked));
            done(jsonResult(result));
            return;
        }
    }

    // A layout's depth (an RF 2.5D model's refused above, as its own).
    if (args.contains(QLatin1String("depth")) && depthAsked(depth) < 0 && depth.toString() != QLatin1String("all"))
        return done(errorResult(tr("'depth' is how many levels are drawn: all, or a whole number from 0 (0: the cell's own shapes, the cells it "
                                   "places as frames).")));
    // Read again first, where it is open: its read goes on in the
    // background, and what is asked is done once it has ended.
    std::shared_ptr<const Layout> beforeReload;   // (to say what changed)
    if (reload) {
        const QString named = args.value(QLatin1String("path")).toString().trimmed();
        LayoutDoc* open = named.isEmpty() ? qobject_cast<LayoutDoc*>(a_app->DocumentTab->count() > 0 ? a_app->DocumentTab->currentWidget() : nullptr)
                                          : nullptr;
        for (QucsDoc* d : a_app->allDocuments())
            if (auto* l = dynamic_cast<LayoutDoc*>(d); !named.isEmpty() && l != nullptr && sameFile(l->getDocName(), absolute(named))) open = l;
        // (By its file's name or its tab's, as withLayout() finds it.)
        if (open == nullptr && !named.isEmpty()) {
            QString unused;
            open = dynamic_cast<LayoutDoc*>(document(QJsonObject{{QStringLiteral("path"), named}}, &unused));
        }
        if (open != nullptr && !open->isLoading()) {
            beforeReload = open->layout();
            open->reload();
        }
    }

    withLayout(args, true, [=, this](std::shared_ptr<const Layout> layout, LayoutDoc* doc) {
        if (doc == nullptr) {
            done(errorResult(tr("%1 is not open as a layout.").arg(QFileInfo(layout->file).fileName())));
            return;
        }
        LayoutView* view = doc->view();
        QString error;
        // Its layers' colours from a .lyp - beside the layout when that is
        // where it is -, or the palette's.
        if (!lyp.isEmpty()) {
            if (lyp.compare(QLatin1String("palette"), Qt::CaseInsensitive) == 0) {
                doc->usePalette();
            } else {
                const QString beside = QDir(QFileInfo(layout->file).absolutePath()).filePath(lyp);
                const QString file = QFileInfo(lyp).isRelative() && QFileInfo::exists(beside) ? beside : lypGiven;
                if (!doc->loadLayerProperties(file, &error)) {
                    done(errorResult(tr("%1: %2").arg(QDir::toNativeSeparators(file), error)));
                    return;
                }
            }
        }
        // A .lyp drawn as KLayout does or the viewer's way (every layout
        // tab, as the menu sets it) - before a colour is given a layer.
        if (!look.isEmpty() && (look == QLatin1String("klayout")) != LayoutDoc::klayoutLook()) doc->setKLayoutLook(look == QLatin1String("klayout"));
        // A colour for each layer named: all of them found before any is set.
        QList<QPair<int, QColor>> recoloured;
        for (auto it = colours.constBegin(); it != colours.constEnd(); ++it) {
            const QColor colour = QColor::fromString(it.value().toString().trimmed());
            const QVector<bool> on = layersOf(*layout, view->styles(), QJsonValue(it.key()), &error);
            if (on.isEmpty()) {
                done(errorResult(error));
                return;
            }
            for (int i = 0; i < on.size(); ++i)
                if (on.at(i)) recoloured.append({i, colour});
        }
        for (const auto& [layer, colour] : std::as_const(recoloured)) doc->setLayerColour(layer, colour);
        // The canvas, in every layout tab as its menu sets it.
        if (!theme.isEmpty())
            doc->setCanvasTheme(theme == QLatin1String("light")  ? LayoutView::Theme::Light
                                : theme == QLatin1String("dark") ? LayoutView::Theme::Dark
                                                                 : LayoutView::Theme::Application);
        if (contrast.isBool()) doc->setColorsAdapted(contrast.toBool());
        if (!gridStyle.isEmpty())
            doc->setGridStyle(gridStyle == QLatin1String("lines")     ? LayoutView::GridStyle::Lines
                              : gridStyle == QLatin1String("crosses") ? LayoutView::GridStyle::Crosses
                                                                      : LayoutView::GridStyle::Dots);
        if (!cellName.isEmpty()) {
            const int cell = cellOf(*layout, cellName, -1, &error);
            if (cell < 0) {
                done(errorResult(error));
                return;
            }
            doc->showCell(cell);
        }
        if (byLayers) {
            const QVector<bool> on = layersSpec.toString() == QLatin1String("all") ? QVector<bool>(layout->layers.size(), true)
                                                                                  : layersOf(*layout, view->styles(), layersSpec, &error);
            if (on.isEmpty() && !layout->layers.isEmpty()) {
                done(errorResult(error));
                return;
            }
            QList<int> shown, hidden;
            for (int i = 0; i < on.size(); ++i) (on.at(i) ? shown : hidden) << i;
            doc->setLayersVisible(hidden, false);
            doc->setLayersVisible(shown, true);
        }
        if (depth.isDouble()) doc->setDepth(depthAsked(depth));
        else if (depth.toString() == QLatin1String("all")) doc->setDepth(-1);
        if (textsGiven) doc->setLabelsShown(texts);
        if (grid.isBool()) doc->setGridShown(grid.toBool());
        // The pen taken up or put down, and what it drew taken away.
        if (pen.isBool()) doc->penButton()->setChecked(pen.toBool());
        const bool cleared = drawings == QLatin1String("clear") && view->clearDrawing(true);
        // The strokes marked addressed, those numbered all found first.
        int marked = 0;
        if (!addressedIds.isEmpty()) {
            QStringList missing, there;
            for (const int id : std::as_const(addressedIds))
                if (view->drawing().find(view->drawingPart(), id) == nullptr) missing << QString::number(id);
            if (!missing.isEmpty()) {
                for (const qucs_s::markup::Stroke& s : view->drawing().on(view->drawingPart())) there << QString::number(s.id);
                done(errorResult(tr("The cell shown has no stroke %1 (its strokes: %2).")
                                     .arg(missing.join(QStringLiteral(", ")), there.isEmpty() ? tr("none") : there.join(QStringLiteral(", ")))));
                return;
            }
            marked = view->setAddressed(addressedIds, true);
        } else if (addressedNone) {
            QList<int> all;
            for (const qucs_s::markup::Stroke& s : view->drawing().on(view->drawingPart())) all << s.id;
            marked = -view->setAddressed(all, false);
        }
        // What Claude draws over the cell shown, or none.
        if (clearOverlay) view->clearSketches();
        else if (!sketch.isEmpty()) view->setSketch(view->drawingPart(), sketch);
        if (region.size() == 4) {
            const QRectF r = QRectF(QPointF(region.at(0).toDouble(), region.at(1).toDouble()), QPointF(region.at(2).toDouble(), region.at(3).toDouble()))
                                 .normalized();
            view->showRegion(r);
        } else if (!cellName.isEmpty()) {
            view->fit();
        }
        // What is selected: as a click there selects at the zoom shown; out of
        // sight, brought into view at that zoom (unless a region was asked).
        bool nothingThere = false;
        if (selectNone) {
            view->select(std::nullopt);
        } else if (selectAt.size() == 2) {
            const QPointF at(selectAt.at(0).toDouble(), selectAt.at(1).toDouble());
            nothingThere = !view->selectAt(view->toPixel(at));
            if (!nothingThere && region.size() != 4) {
                const double pad = layout->dbu;
                const QRectF b = outlineOf(*layout, *view->selection()).boundingRect().adjusted(-pad, -pad, pad, pad);
                if (!view->visibleRegion().intersects(b)) view->setView(b.center(), view->scale());
            }
        }
        if (clearNets) doc->clearHighlightedNets();
        // The rest of the answer once the nets asked are traced - each in a
        // thread of its own, one after the other, the window not held.
        const QPointer<LayoutDoc> held = doc;
        const auto finish = [=](const QJsonArray& netsLit, const QStringList& netsNot) {
            if (!held) {
                done(errorResult(tr("%1 was closed while its nets were traced.").arg(QFileInfo(layout->file).fileName())));
                return;
            }
            LayoutDoc* const doc = held.data();
            LayoutView* const view = doc->view();
            // The rulers: each end snapped as the ruler's drag snaps it, at the
            // zoom shown.
            if (clearRulers) view->clearRulers();
            for (const QLineF& r : newRulers) view->addRuler(QLineF(view->snapped(r.p1()), view->snapped(r.p2())));
            view->repaint();
            const int shown = view->cell();
            QStringList visible, hidden;
            for (int i = 0; i < view->styles().size(); ++i) (view->styles().at(i).visible ? visible : hidden) << layout->layers.at(i).key.text();
            QJsonObject result{{QStringLiteral("file"), QDir::toNativeSeparators(layout->file)},
                               {QStringLiteral("cell"), shown >= 0 ? layout->cells.at(shown).name : QString()},
                               {QStringLiteral("region"), boxJson(*layout, view->visibleRegion())},
                               {QStringLiteral("levels"), doc->depth() < 0 ? QJsonValue(QStringLiteral("all")) : QJsonValue(doc->depth())},
                               {QStringLiteral("layers shown"), hidden.isEmpty() ? QJsonValue(QStringLiteral("all")) : QJsonValue(QJsonArray::fromStringList(visible))},
                               {QStringLiteral("drawn"), QJsonObject{{QStringLiteral("shapes"), double(view->lastStats().polygons)},
                                                                     {QStringLiteral("too small to see, as dots"), double(view->lastStats().dots)},
                                                                     {QStringLiteral("cells as frames"), double(view->lastStats().frames)},
                                                                     {QStringLiteral("texts"), double(view->lastStats().labels)}}},
                               {QStringLiteral("note"), tr("screenshot shows the tab as the user sees it.")}};
            if (view->gridShown()) result.insert(QStringLiteral("grid"), gridSaid(*layout, view));
            // (Texts in the file, none drawn: the tab's Texts button, which is
            // kept from one session to the next, is off - it read "texts: 0" of a file with texts.)
            if (!view->labelsShown() && layout->labelCount > 0)
                result.insert(QStringLiteral("texts hidden"), tr("the file's cells hold %1 texts; the tab's Texts button is off (the user's choice, "
                                                                 "kept for the next tab) - 'texts': true shows them")
                                                                  .arg(layout->labelCount));
            if (view->lastStats().incomplete) result.insert(QStringLiteral("incomplete"), tr("too much in sight: drawn in part - a smaller region draws all of it"));
            // What the user drew with the pen, read stroke by stroke - what each
            // is and what it marks, its box in µm - the latest 40; and whether
            // the pen is taken up.
            if (!view->drawing().isEmpty()) insertDrawings(result, view->readDrawing(false));
            if (view->mode() == LayoutView::Mode::Draw) result.insert(QStringLiteral("pen"), tr("taken up: a drag draws on the cell shown"));
            if (cleared) result.insert(QStringLiteral("done"), tr("What the pen drew taken away (the pen's Undo gives it back)."));
            if (marked > 0) result.insert(QStringLiteral("addressed"), tr("%1 stroke(s) marked addressed: drawn faded, and left out of what a prompt tells").arg(marked));
            if (marked < 0) result.insert(QStringLiteral("addressed"), tr("%1 stroke(s) no longer marked addressed").arg(-marked));
            if (const QList<LayoutView::Sketch> drawn = view->sketch(view->drawingPart()); !drawn.isEmpty()) {
                QJsonObject kinds;
                for (const LayoutView::Sketch& item : drawn) {
                    const QString kind = item.kind == LayoutView::Sketch::Kind::Polygon ? QStringLiteral("polygons")
                                         : item.kind == LayoutView::Sketch::Kind::Path  ? QStringLiteral("paths")
                                         : item.kind == LayoutView::Sketch::Kind::Text  ? QStringLiteral("texts")
                                                                                        : QStringLiteral("arrows");
                    kinds.insert(kind, kinds.value(kind).toInt() + 1);
                }
                kinds.insert(QStringLiteral("note"), tr("Claude's own, over the cell shown, apart from the pen's strokes - overlay: clear takes it away"));
                result.insert(QStringLiteral("overlay"), kinds);
            } else if (clearOverlay) {
                result.insert(QStringLiteral("overlay"), tr("taken away"));
            }
            if (!netsLit.isEmpty()) result.insert(QStringLiteral("nets lit"), netsLit);
            if (!netsNot.isEmpty()) result.insert(QStringLiteral("nets not lit"), QJsonArray::fromStringList(netsNot));
            if (clearNets) result.insert(QStringLiteral("highlight_net"), tr("the nets lit taken away"));
            else if (!doc->highlightedNets().isEmpty() && netsAsked.isEmpty())
                result.insert(QStringLiteral("nets lit"), tr("%n net(s) lit in the tab (highlight_net: clear takes them away)", "", int(doc->highlightedNets().size())));
            // What is selected and measured there now - the user's or Claude's.
            insertSelectionAndRulers(result, *layout, view);
            if (nothingThere)
                result.insert(QStringLiteral("not selected"), tr("nothing at %1, %2 µm of the layers shown, to the depth drawn")
                                                                  .arg(micrometres(*layout, selectAt.at(0).toDouble()),
                                                                       micrometres(*layout, selectAt.at(1).toDouble())));
            // How it looks, where not as it comes.
            if (!doc->layerPropertiesFile().isEmpty())
                result.insert(QStringLiteral("layer properties"), QDir::toNativeSeparators(doc->layerPropertiesFile()));
            else if (!lyp.isEmpty())
                result.insert(QStringLiteral("layer properties"), tr("the palette"));
            if (view->theme() != LayoutView::Theme::Application) result.insert(QStringLiteral("theme"), themeName(view->theme()));
            if (!view->colorsAdapted()) result.insert(QStringLiteral("colours in contrast"), false);
            if (!doc->layerPropertiesFile().isEmpty())
                result.insert(QStringLiteral("layer look"), doc->drawsKLayoutLook() ? QStringLiteral("klayout") : QStringLiteral("viewer"));
            if (view->gridShown()) result.insert(QStringLiteral("grid style"), gridStyleName(view->gridStyle()));
            if (reload) result.insert(QStringLiteral("read again"), true);
            // What reading it again changed: by cell and layer, the shapes added
            // and taken away ("Claude can then confirm
            // an edit without a screenshot").
            if (reload && beforeReload && beforeReload != layout) {
                const QJsonObject changed = differences(*beforeReload, *layout);
                result.insert(QStringLiteral("changed"), changed.isEmpty() ? QJsonValue(tr("nothing")) : QJsonValue(changed));
            }
            done(jsonResult(result));
        };
        if (netsAsked.isEmpty()) {
            finish({}, {});
            return;
        }
        auto lit = std::make_shared<QJsonArray>();
        auto notLit = std::make_shared<QStringList>();
        auto at = std::make_shared<int>(0);          // the net being traced
        auto answered = std::make_shared<bool>(false);
        auto closedHook = std::make_shared<QMetaObject::Connection>();
        const auto finishOnce = [=](const QJsonArray& netsLit, const QStringList& netsNot) {
            if (*answered) return;
            *answered = true;
            // (Its hook on the tab let go: it holds this call's layout, which
            //  a layout read again since would leave in memory till the tab
            //  closed - the review of 9ec0218f.)
            QObject::disconnect(*closedHook);
            finish(netsLit, netsNot);
        };
        // The tab closed while a net is traced: its trace's answer is
        // dropped with the tab, so the call is answered here - the nets lit
        // so far, and the rest not lit (the review of 92543b5e).
        *closedHook = connect(doc, &QObject::destroyed, this, [=] {
            if (*answered) return;
            *answered = true;
            QStringList left = *notLit;
            if (*at < netsAsked.size())
                left << tr("%n net(s) not traced: the layout's tab was closed while they were", "", int(netsAsked.size() - *at));
            QJsonObject result{{QStringLiteral("file"), QDir::toNativeSeparators(layout->file)},
                               {QStringLiteral("closed"), tr("the layout's tab was closed while its nets were traced")},
                               {QStringLiteral("nets not lit"), QJsonArray::fromStringList(left)}};
            if (!lit->isEmpty()) result.insert(QStringLiteral("nets lit"), *lit);
            done(jsonResult(result));
        });
        const NetConnectivity connectivity = doc->netConnectivity();
        auto step = std::make_shared<std::function<void(int)>>();
        const std::weak_ptr<std::function<void(int)>> self = step;
        *step = [=](int i) {
            *at = i;
            if (!held || i >= netsAsked.size()) {
                finishOnce(*lit, *notLit);
                return;
            }
            QString said, error;
            const QVector<Found> seeds = netSeeds(*layout, held->view()->styles(), held->view()->cell(), netsAsked.at(i), held, connectivity, &said, &error);
            const std::shared_ptr<std::function<void(int)>> next = self.lock();
            if (seeds.isEmpty()) {
                *notLit << error;
                (*next)(i + 1);
                return;
            }
            held->highlightNetLater(seeds, &connectivity, {}, 20000, [=](const TracedNet& net, int index) {
                if (net.cancelled) {
                    *notLit << tr("%1: stopped before it was traced whole (Escape, another cell shown, or the file read again)").arg(said);
                } else if (held) {
                    QJsonObject one = netJson(*layout, held->view()->styles(), net, connectivity, 0);
                    one.remove(QStringLiteral("shapes"));
                    one.remove(QStringLiteral("shapes not listed"));
                    one.remove(QStringLiteral("length"));
                    one.insert(QStringLiteral("from"), said);
                    if (index >= 0) {
                        one.insert(QStringLiteral("name"), held->highlightedNetName(index));
                        one.insert(QStringLiteral("colour"), held->highlightedNetColor(index).name());
                    }
                    lit->append(one);
                }
                (*next)(i + 1);
            });
        };
        (*step)(0);
    }, done);
}

// ----------------------------------------------------------------------
// find_placements

void QucsControl::findPlacements(const QJsonObject& args, const Done& done)
{
    const QString placedName = args.value(QLatin1String("cell")).toString().trimmed();
    if (placedName.isEmpty()) return done(errorResult(tr("'cell' names the cell whose placements are found.")));
    const QString inName = args.value(QLatin1String("in")).toString().trimmed();
    const QJsonArray region = args.value(QLatin1String("region")).toArray();
    if (args.contains(QLatin1String("region")) && region.size() != 4) return done(errorResult(tr("'region' is [x1, y1, x2, y2] in µm.")));
    const QJsonValue depthGiven = args.value(QLatin1String("depth"));
    if (args.contains(QLatin1String("depth")) && depthAsked(depthGiven) < 0)
        return done(errorResult(tr("'depth' is how many levels below 'in' are looked into, a whole number from 0 (all when not given).")));
    if (args.contains(QLatin1String("limit")) && !(args.value(QLatin1String("limit")).toInt(0) >= 1
                                                   && args.value(QLatin1String("limit")).toInt(0) <= 1000))
        return done(errorResult(tr("'limit' is how many placements to list at most, 1 to 1000 (50 when not given): %1 is none of "
                                   "them.").arg(args.value(QLatin1String("limit")).toInt(0))));
    const int limit = std::clamp(args.value(QLatin1String("limit")).toInt(50), 1, 1000);
    withLayout(args, false, [=](std::shared_ptr<const Layout> layout, LayoutDoc* doc) {
        QString error;
        const int placed = cellOf(*layout, placedName, -1, &error);
        if (placed < 0) {
            done(errorResult(error));
            return;
        }
        const int in = cellOf(*layout, inName, doc != nullptr ? doc->shownCell() : -1, &error);
        if (in < 0) {
            done(errorResult(error.isEmpty() ? tr("%1 has no cells.").arg(QFileInfo(layout->file).fileName()) : error));
            return;
        }
        Query q;
        q.cell = in;
        if (depthGiven.isDouble()) q.depth = depthAsked(depthGiven);
        if (region.size() == 4)
            q.region = pointRegion(QRectF(QPointF(region.at(0).toDouble(), region.at(1).toDouble()),
                                          QPointF(region.at(2).toDouble(), region.at(3).toDouble())).normalized());
        constexpr quint64 kCountUpTo = 100000;
        quint64 count = 0;
        QJsonArray list;
        const QRectF bounds = layout->cells.at(placed).bounds;
        // (Its captures named, as a long lambda's must be for GCC 12 and 13.)
        placements(*layout, q, placed, [&count, &list, &layout, &bounds, limit](const Placement& p) {
            ++count;
            if (list.size() < limit) {
                const Cell& parent = layout->cells.at(p.parent);
                QJsonObject o{{QStringLiteral("in"), parent.name}};
                if (p.via.size() > 1) {
                    QStringList via;
                    for (int v : p.via) via << layout->cells.at(v).name;
                    o.insert(QStringLiteral("via"), via.join(QStringLiteral(" > ")));
                }
                // Its origin, turn, mirror and magnification as placed in the
                // cell searched - every level's together.
                const QTransform& t = p.transform;
                o.insert(QStringLiteral("origin"), pointJson(*layout, t.map(QPointF(0, 0))));
                double turn = std::atan2(t.m12(), t.m11()) * 180 / M_PI;
                if (turn < 0) turn += 360;
                o.insert(QStringLiteral("rotation"), std::round(turn * 1e6) / 1e6 >= 360 ? 0.0 : std::round(turn * 1e6) / 1e6);
                const double det = t.m11() * t.m22() - t.m12() * t.m21();
                if (det < 0) o.insert(QStringLiteral("mirrored"), true);
                const double magnification = std::sqrt(std::abs(det));
                if (std::abs(magnification - 1) > 1e-9) o.insert(QStringLiteral("magnification"), std::round(magnification * 1e9) / 1e9);
                o.insert(QStringLiteral("bounds"), boxJson(*layout, t.mapRect(bounds)));
                const Instance& inst = parent.instances.at(p.instance);
                if (inst.repetition >= 0)
                    o.insert(QStringLiteral("copy"), QStringLiteral("%1 of %2").arg(p.copy + 1).arg(parent.repetitions.at(inst.repetition).count()));
                list.append(o);
            }
            return count < kCountUpTo;
        });
        QJsonObject result{{QStringLiteral("cell"), layout->cells.at(placed).name},
                           {QStringLiteral("in"), layout->cells.at(in).name},
                           {QStringLiteral("found"), count >= kCountUpTo ? QJsonValue(tr("%1 or more").arg(kCountUpTo)) : QJsonValue(double(count))},
                           {QStringLiteral("units"), tr("µm, in %1's coordinates; rotation in degrees, counterclockwise, after the mirror "
                                                        "about x").arg(layout->cells.at(in).name)},
                           {QStringLiteral("placements"), list}};
        if (count > quint64(list.size()))
            result.insert(QStringLiteral("note"), tr("%1 listed of %2: 'limit' (up to 1000), a 'region' or a smaller 'depth' for the rest.")
                                                      .arg(list.size()).arg(count >= kCountUpTo ? tr("%1 or more").arg(kCountUpTo) : QString::number(count)));
        else if (count == 0)
            result.insert(QStringLiteral("note"), tr("%1 is not placed in %2%3.").arg(layout->cells.at(placed).name, layout->cells.at(in).name,
                                                                                    region.size() == 4 ? tr(" within the region") : QString()));
        done(jsonResult(result));
    }, done);
}

// ----------------------------------------------------------------------
// export_image of a layout: its tab's view, as the tab shows it

bool QucsControl::isLayoutExport(const QJsonObject& args) const
{
    const QString path = args.value(QLatin1String("path")).toString().trimmed();
    if (path.isEmpty()) return qobject_cast<LayoutDoc*>(a_app->DocumentTab->count() > 0 ? a_app->DocumentTab->currentWidget() : nullptr) != nullptr;
    if (isLayoutFile(path)) return true;
    QString error;
    QucsDoc* doc = document(args, &error);   // (its tab's title)
    return doc != nullptr && qobject_cast<LayoutDoc*>(QucsApp::documentWidget(doc)) != nullptr;
}

QJsonObject QucsControl::exportLayout(const QJsonObject& args)
{
    namespace gx = qucs_s::graphicsexport;
    // What is a schematic's or a presentation's alone.
    if (args.contains(QLatin1String("diagram")) || args.contains(QLatin1String("selection")) || args.contains(QLatin1String("slides")))
        return errorResult(tr("'diagram', 'selection' and 'slides' are a schematic's and a presentation's: a layout is written "
                              "as its tab shows it (show_layout sets what that is)."));
    const QString colours = args.value(QLatin1String("colours")).toString(QStringLiteral("colour")).trimmed().toLower();
    if (colours != QLatin1String("colour") && colours != QLatin1String("color"))
        return errorResult(tr("A layout is written in its layers' colours: 'colours' grayscale and monochrome are a schematic's."));
    QString file = args.value(QLatin1String("save_as")).toString().trimmed();
    if (file.isEmpty()) return errorResult(tr("'save_as' names the file to write."));
    if (const QString bad = badFileName(QFileInfo(file).fileName()); !bad.isEmpty()) return errorResult(tr("'save_as': %1.").arg(bad));
    file = absolute(file);
    // Its format: as given, else the file's suffix - a picture, an SVG or a PDF.
    static const QList<QPair<QString, gx::Format>> names{
        {QStringLiteral("png"), gx::Format::Png},   {QStringLiteral("jpeg"), gx::Format::Jpeg}, {QStringLiteral("jpg"), gx::Format::Jpeg},
        {QStringLiteral("bmp"), gx::Format::Bmp},   {QStringLiteral("tiff"), gx::Format::Tiff}, {QStringLiteral("webp"), gx::Format::Webp},
        {QStringLiteral("svg"), gx::Format::Svg},   {QStringLiteral("pdf"), gx::Format::Pdf}};
    const QString wanted = tr("A layout is written as png, jpeg, bmp, tiff, webp, svg or pdf.");
    std::optional<gx::Format> format;
    const QString formatName = args.value(QLatin1String("format")).toString().trimmed().toLower();
    if (!formatName.isEmpty()) {
        for (const auto& [name, f] : names)
            if (name == formatName) format = f;
        if (!format) return errorResult(wanted);
    } else {
        format = gx::formatOf(file);
        if (!format) return errorResult(tr("%1 has no suffix of a picture's format: give 'format', or a name ending in .png, .svg, .pdf, ...")
                                            .arg(QFileInfo(file).fileName()));
        if (*format == gx::Format::Eps || *format == gx::Format::PdfTex) return errorResult(wanted);
    }
    if (!gx::formats().contains(*format)) return errorResult(tr("This build of Qucs-S does not write %1.").arg(gx::description(*format)));
    file = gx::withSuffix(file, *format);
    if (!QFileInfo(QFileInfo(file).absolutePath()).isDir()) return errorResult(tr("There is no folder %1.").arg(QFileInfo(file).absolutePath()));
    const QJsonValue scale = args.value(QLatin1String("scale"));
    if (!scale.isUndefined() && (!scale.isDouble() || scale.toDouble() < 0.1 || scale.toDouble() > 20))
        return errorResult(tr("'scale' is a layout's picture's pixels per pixel of its view, 0.1 to 20 (2 by default)."));
    double factor = scale.isDouble() ? scale.toDouble() : 2.0;
    bool transparent = args.value(QLatin1String("transparent")).toBool();
    QStringList notes;
    if (transparent && !gx::hasTransparency(*format)) {
        transparent = false;
        notes << tr("%1 cannot be transparent: it has its canvas.").arg(gx::description(*format));
    }

    // The layout's tab: open, else opened, and read.
    const QString path = args.value(QLatin1String("path")).toString().trimmed();
    LayoutDoc* doc = nullptr;
    if (path.isEmpty()) {
        doc = qobject_cast<LayoutDoc*>(a_app->DocumentTab->count() > 0 ? a_app->DocumentTab->currentWidget() : nullptr);
    } else {
        QString none;
        if (QucsDoc* d = document(args, &none)) doc = qobject_cast<LayoutDoc*>(QucsApp::documentWidget(d));
        for (QucsDoc* d : a_app->allDocuments())
            if (auto* l = dynamic_cast<LayoutDoc*>(d); doc == nullptr && l != nullptr && sameFile(l->getDocName(), absolute(path))) doc = l;
        if (doc == nullptr && QFileInfo(absolute(path)).isFile() && a_app->gotoPage(absolute(path), false, false))
            doc = qobject_cast<LayoutDoc*>(a_app->DocumentTab->currentWidget());
    }
    if (doc == nullptr) return errorResult(tr("Which layout? 'path' names none that is open, or a file of one."));
    if (doc->isLoading() && !doc->waitForLoaded(60000)) return errorResult(tr("%1 is still being read.").arg(titleOf(doc)));
    const std::shared_ptr<const Layout> layout = doc->layout();
    if (!layout) return errorResult(doc->problem().isEmpty() ? tr("%1 could not be read.").arg(titleOf(doc)) : doc->problem());
    LayoutView* view = doc->view();
    const QSize size = view->size();
    if (size.isEmpty()) return errorResult(tr("%1's view has no size to draw.").arg(titleOf(doc)));
    if (const QString no = aboutToWrite(file); !no.isEmpty()) return errorResult(no);
    const QString cell = view->cell() >= 0 ? layout->cells.at(view->cell()).name : QString();
    const QString title = cell.isEmpty() ? QFileInfo(layout->file).fileName() : tr("%1, %2").arg(QFileInfo(layout->file).fileName(), cell);
    const QString creator = tr("Qucs-S %1").arg(misc::buildName());

    QJsonObject result;
    if (*format == gx::Format::Svg) {
        QSvgGenerator generator;
        generator.setFileName(file);
        generator.setSize(size);
        generator.setViewBox(QRect(QPoint(0, 0), size));
        generator.setResolution(96);
        generator.setTitle(title);
        generator.setDescription(creator);
        QPainter painter;
        if (!painter.begin(&generator)) return errorResult(tr("%1 could not be written.").arg(QDir::toNativeSeparators(file)));
        // (A font of this system's alone is named as the reader's own
        //  sans-serif, as the schematics' SVG names it.)
        if (QFont own = painter.font(); own.family().startsWith(QLatin1Char('.'))) {
            own.setFamilies({QStringLiteral("sans-serif")});
            painter.setFont(own);
        }
        view->paintOnto(painter, !transparent);
        painter.end();
        result.insert(QStringLiteral("size"), QJsonArray{size.width(), size.height()});
    } else if (*format == gx::Format::Pdf) {
        // A page of the view's size, its pixels at 96 dpi; as vectors.
        QPdfWriter writer(file);
        writer.setResolution(96);
        writer.setPageLayout(QPageLayout(QPageSize(QSizeF(size) * 0.75, QPageSize::Point, QString(), QPageSize::ExactMatch),
                                         QPageLayout::Portrait, QMarginsF()));
        writer.setTitle(title);
        writer.setCreator(creator);
        QPainter painter;
        if (!painter.begin(&writer)) return errorResult(tr("%1 could not be written.").arg(QDir::toNativeSeparators(file)));
        view->paintOnto(painter, true);
        painter.end();
        result.insert(QStringLiteral("size in points"), QJsonArray{std::round(size.width() * 0.75 * 100) / 100, std::round(size.height() * 0.75 * 100) / 100});
    } else {
        // At most the schematics' largest picture: scaled down to fit.
        const double w = size.width(), h = size.height();
        const double most = std::min(std::sqrt(gx::MaxImagePixels / (w * h)), gx::MaxImageSide / std::max(w, h));
        if (factor > most) {
            notes << tr("scaled to %1 to stay within %2 megapixels and %3 pixels a side").arg(most, 0, 'g', 3).arg(gx::MaxImagePixels / 1e6).arg(gx::MaxImageSide);
            factor = most;
        }
        QImage image((QSizeF(size) * factor).toSize(), QImage::Format_ARGB32_Premultiplied);
        if (image.isNull()) return errorResult(tr("A picture of %1 by %2 pixels could not be made.").arg(image.width()).arg(image.height()));
        image.setDevicePixelRatio(factor);
        image.fill(Qt::transparent);
        {
            QPainter painter(&image);
            view->paintOnto(painter, !transparent);
        }
        const int dpm = qRound(factor * 96 / 0.0254);
        image.setDotsPerMeterX(dpm);
        image.setDotsPerMeterY(dpm);
        QImageWriter writer(file, gx::suffix(*format).toLatin1());
        if (gx::hasQuality(*format)) writer.setQuality(90);
        if (!writer.write(image)) return errorResult(tr("%1 was not written: %2").arg(QDir::toNativeSeparators(file), writer.errorString()));
        result.insert(QStringLiteral("pixels"), QJsonArray{image.width(), image.height()});
    }
    result.insert(QStringLiteral("written"), QDir::toNativeSeparators(file));
    result.insert(QStringLiteral("format"), gx::description(*format));
    result.insert(QStringLiteral("bytes"), qint64(QFileInfo(file).size()));
    result.insert(QStringLiteral("cell"), cell);
    result.insert(QStringLiteral("region"), boxJson(*layout, view->visibleRegion()));
    if (!notes.isEmpty()) result.insert(QStringLiteral("note"), notes.join(QStringLiteral("; ")));
    return jsonResult(result);
}
