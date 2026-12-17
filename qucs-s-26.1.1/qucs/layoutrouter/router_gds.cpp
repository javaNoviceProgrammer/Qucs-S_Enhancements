/*
 * router_gds.cpp - routes committed to a layout as their own cell
 *                  (router_gds.h)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "router_gds.h"

#include <gdstk/gdstk.hpp>

#include <cstring>
#include <vector>
#include <QSet>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointF>
#include <QTemporaryFile>

namespace qucs_s::router {

QVector<DrawnShape> drawnShapes(const Problem& p, const NetResult& r, int net)
{
    QVector<DrawnShape> out;
    const auto box = [&](const LayerId& layer, const Box& b) {
        DrawnShape s;
        s.layer = layer;
        s.points = {QPointF(p.um(b.x0), p.um(b.y0)), QPointF(p.um(b.x1), p.um(b.y0)), QPointF(p.um(b.x1), p.um(b.y1)), QPointF(p.um(b.x0), p.um(b.y1))};
        out.append(s);
    };
    const int cls = p.nets.at(net).netClass;
    for (const Run& run : r.runs) {
        if (run.metal < 0 || run.metal >= p.tech.metals.size()) continue;
        if (run.chamfer <= 0) {
            box(p.tech.metals.at(run.metal).layer, run.box());
            continue;
        }
        // The octagon pen swept: every edge at 0°, 45° or 90°, every vertex
        // on the units' grid.
        DrawnShape s;
        s.layer = p.tech.metals.at(run.metal).layer;
        for (const Poly& poly : run.outlines()) {
            s.points.clear();
            for (const Pt& q : poly) s.points.append(QPointF(p.um(q.x), p.um(q.y)));
            out.append(s);
        }
    }
    for (const auto& [metal, poly] : r.fills) {
        if (metal < 0 || metal >= p.tech.metals.size()) continue;
        DrawnShape s;
        s.layer = p.tech.metals.at(metal).layer;
        for (const Pt& q : poly) s.points.append(QPointF(p.um(q.x), p.um(q.y)));
        out.append(s);
    }
    for (const ViaPlaced& v : r.vias) {
        if (v.via < 0 || v.via >= p.tech.vias.size()) continue;
        const Via& via = p.tech.vias.at(v.via);
        const Coord lo = p.units(p.tech.landing(v.via, via.lower, p.tech.lineOn(cls, via.lower)));
        const Coord up = p.units(p.tech.landing(v.via, via.lower + 1, p.tech.lineOn(cls, via.lower + 1))), c = p.units(via.size);
        box(p.tech.metals.at(via.lower).layer, Box{v.at.x - lo / 2, v.at.y - lo / 2, v.at.x - lo / 2 + lo, v.at.y - lo / 2 + lo});
        box(p.tech.metals.at(via.lower + 1).layer, Box{v.at.x - up / 2, v.at.y - up / 2, v.at.x - up / 2 + up, v.at.y - up / 2 + up});
        // Its cuts: one, or an array of them centred on the via.
        const Coord gap = p.units(via.cutSpacing);
        const Coord x0 = v.at.x - p.units(via.outlineWidth()) / 2, y0 = v.at.y - p.units(via.outlineHeight()) / 2;
        for (int i = 0; i < via.cols; ++i)
            for (int j = 0; j < via.rows; ++j) {
                const Coord x = x0 + i * (c + gap), y = y0 + j * (c + gap);
                box(via.layer, Box{x, y, x + c, y + c});
            }
    }
    return out;
}

namespace {

bool isOasis(const QString& path)
{
    const QString s = path.toLower();
    return s.endsWith(QLatin1String(".oas")) || s.endsWith(QLatin1String(".oasis"));
}

bool isGds(const QString& path)
{
    const QString s = path.toLower();
    return s.endsWith(QLatin1String(".gds")) || s.endsWith(QLatin1String(".gds2")) || s.endsWith(QLatin1String(".gdsii"));
}

bool fatal(gdstk::ErrorCode e)
{
    return int(e) >= int(gdstk::ErrorCode::ChecksumError);
}

} // namespace

bool isWritableLayout(const QString& path)
{
    return isGds(path) || isOasis(path);
}

bool isOasisFile(const QString& path)
{
    return isOasis(path);
}

bool isKLayoutContext(const gdstk::Cell* cell)
{
    return cell != nullptr && cell->name != nullptr && std::strcmp(cell->name, "$$$CONTEXT_INFO$$$") == 0;
}

std::vector<gdstk::Cell*> topCellsOf(const gdstk::Library& lib)
{
    QSet<const gdstk::Cell*> placed;
    for (uint64_t c = 0; c < lib.cell_array.count; ++c) {
        const gdstk::Cell* cell = lib.cell_array[c];
        if (isKLayoutContext(cell)) continue;
        for (uint64_t i = 0; i < cell->reference_array.count; ++i)
            if (cell->reference_array[i]->type == gdstk::ReferenceType::Cell) placed.insert(cell->reference_array[i]->cell);
    }
    std::vector<gdstk::Cell*> tops;
    for (uint64_t c = 0; c < lib.cell_array.count; ++c)
        if (!isKLayoutContext(lib.cell_array[c]) && !placed.contains(lib.cell_array[c])) tops.push_back(lib.cell_array[c]);
    return tops;
}

bool readLibrary(const QString& path, gdstk::Library* lib, QString* error)
{
    gdstk::ErrorCode e = gdstk::ErrorCode::NoError;
    const QByteArray src = QFile::encodeName(path);
    *lib = isOasis(path) ? gdstk::read_oas(src.constData(), 0, 0, &e) : gdstk::read_gds(src.constData(), 0, 0, nullptr, &e);
    if (fatal(e)) {
        lib->free_all();
        *error = QStringLiteral("%1 could not be read (gdstk's error %2)").arg(QFileInfo(path).fileName()).arg(int(e));
        return false;
    }
    if (lib->unit <= 0) lib->unit = 1e-6;
    if (lib->precision <= 0) lib->precision = 1e-9;
    return true;
}

bool writeLibrary(gdstk::Library& lib, const QString& path, QString* error)
{
    // Written beside the target, then renamed over it.
    const QFileInfo target(path);
    if (!QDir().mkpath(target.absolutePath())) {
        *error = QStringLiteral("The folder %1 cannot be made").arg(target.absolutePath());
        return false;
    }
    const QString temporary = target.absolutePath() + QStringLiteral("/.") + target.fileName() + QStringLiteral(".routing");
    QFile::remove(temporary);
    const QByteArray tmp = QFile::encodeName(temporary);
    // (A polygon past GDSII's 8190 corners a boundary cut into pieces under
    //  it: written whole, it went out as one boundary over several XY
    //  records, which the format has not and some readers refuse - and
    //  gdstk's UnofficialSpecification is below what fatal() stops at.)
    constexpr uint64_t kMostCorners = 8000;
    // (And a simple path past GDSII's 8190 points - one read from another
    //  tool's file keeps all of its - written as the polygons of its
    //  outline, cut as any polygon is: gdstk writes it as one path over
    //  several XY records, the same thing, and says nothing. Its paths only
    //  while it is written; the library keeps them as paths.)
    constexpr uint64_t kMostPathPoints = 8190;
    std::vector<bool*> outlined;
    if (!isOasis(path)) {
        gdstk::Array<gdstk::Vec2> centre = {};
        const auto tooLong = [&centre](auto* p) {
            for (uint64_t k = 0; k < p->num_elements; ++k) {
                centre.count = 0;
                p->element_center(p->elements + k, centre);
                if (centre.count > kMostPathPoints) return true;
            }
            return false;
        };
        for (uint64_t c = 0; c < lib.cell_array.count; ++c) {
            gdstk::Cell* cell = lib.cell_array[c];
            for (uint64_t k = 0; k < cell->flexpath_array.count; ++k)
                if (gdstk::FlexPath* p = cell->flexpath_array[k]; p->simple_path && tooLong(p)) outlined.push_back(&p->simple_path);
            for (uint64_t k = 0; k < cell->robustpath_array.count; ++k)
                if (gdstk::RobustPath* p = cell->robustpath_array[k]; p->simple_path && tooLong(p)) outlined.push_back(&p->simple_path);
        }
        centre.clear();
        for (bool* simple : outlined) *simple = false;
    }
    const gdstk::ErrorCode e = isOasis(path) ? lib.write_oas(tmp.constData(), 0.001, 6, 0) : lib.write_gds(tmp.constData(), kMostCorners, nullptr);
    for (bool* simple : outlined) *simple = true;
    if (fatal(e) || !QFileInfo::exists(temporary)) {
        QFile::remove(temporary);
        *error = QStringLiteral("%1 could not be written (gdstk's error %2)").arg(target.fileName()).arg(int(e));
        return false;
    }
    if (QFileInfo::exists(path) && !QFile::remove(path)) {
        QFile::remove(temporary);
        *error = QStringLiteral("%1 could not be replaced").arg(target.fileName());
        return false;
    }
    if (!QFile::rename(temporary, path)) {
        QFile::remove(temporary);
        *error = QStringLiteral("%1 could not be written").arg(target.fileName());
        return false;
    }
    return true;
}

namespace {

// Takes \a cell's contents away (its polygons, paths, texts, placements).
void empty(gdstk::Cell* cell)
{
    for (uint64_t i = 0; i < cell->polygon_array.count; ++i) {
        cell->polygon_array[i]->clear();
        gdstk::free_allocation(cell->polygon_array[i]);
    }
    cell->polygon_array.clear();
    for (uint64_t i = 0; i < cell->flexpath_array.count; ++i) {
        cell->flexpath_array[i]->clear();
        gdstk::free_allocation(cell->flexpath_array[i]);
    }
    cell->flexpath_array.clear();
    for (uint64_t i = 0; i < cell->robustpath_array.count; ++i) {
        cell->robustpath_array[i]->clear();
        gdstk::free_allocation(cell->robustpath_array[i]);
    }
    cell->robustpath_array.clear();
    for (uint64_t i = 0; i < cell->reference_array.count; ++i) {
        cell->reference_array[i]->clear();
        gdstk::free_allocation(cell->reference_array[i]);
    }
    cell->reference_array.clear();
    for (uint64_t i = 0; i < cell->label_array.count; ++i) {
        cell->label_array[i]->clear();
        gdstk::free_allocation(cell->label_array[i]);
    }
    cell->label_array.clear();
}

bool refersTo(const gdstk::Reference* r, const gdstk::Cell* cell, const QByteArray& name)
{
    if (r->type == gdstk::ReferenceType::Cell) return r->cell == cell;
    if (r->type == gdstk::ReferenceType::Name) return name == r->name;
    return false;
}

// The GDS property a commit gives each polygon it writes: "qucs-s route
// <net>". A cell all of whose polygons carry it is routes a commit wrote.
constexpr uint16_t RouteAttribute = 126;
const QByteArray RouteTag = QByteArrayLiteral("qucs-s route");

// The property's value for net \a net: at most 126 bytes, as GDSII has a
// PROPVALUE (gdstk writes a longer one off the standard, saying so on
// stderr), the net's name cut short to fit - whole characters - when it is
// long. The prefix alone tells a commit's polygons.
QByteArray routeTag(const QString& net)
{
    QString name = net;
    QByteArray tag = RouteTag + ' ' + name.toUtf8();
    while (tag.size() > 126 && !name.isEmpty()) {
        name.chop(name.size() >= 2 && name.at(name.size() - 1).isLowSurrogate() ? 2 : 1);
        tag = RouteTag + ' ' + name.toUtf8();
    }
    return tag;
}

bool writtenByACommit(const gdstk::Polygon* poly)
{
    const gdstk::PropertyValue* v = gdstk::get_gds_property(poly->properties, RouteAttribute);
    return v && v->type == gdstk::PropertyType::String && QByteArray(reinterpret_cast<const char*>(v->bytes), int(v->count)).startsWith(RouteTag);
}

bool hasContents(const gdstk::Cell* cell)
{
    return cell->polygon_array.count + cell->flexpath_array.count + cell->robustpath_array.count + cell->reference_array.count + cell->label_array.count > 0;
}

// What \a cell holds that a commit never writes: placements, labels and
// paths of its own, polygons off the technology's metal and cut layers or
// (unless it is the job's route cell) no commit's, placements of it in
// cells other than \a top. Empty: routes alone.
QStringList notRoutes(const gdstk::Library& lib, const gdstk::Cell* cell, const gdstk::Cell* top, const QByteArray& name, const Technology& t,
                      const QString& routeCell)
{
    QStringList what;
    if (cell->reference_array.count > 0) what << QStringLiteral("%1 placement(s) of other cells").arg(cell->reference_array.count);
    if (cell->label_array.count > 0) what << QStringLiteral("%1 label(s)").arg(cell->label_array.count);
    if (cell->flexpath_array.count + cell->robustpath_array.count > 0)
        what << QStringLiteral("%1 path(s)").arg(cell->flexpath_array.count + cell->robustpath_array.count);
    const auto routing = [&](gdstk::Tag tag) {
        const LayerId l{gdstk::get_layer(tag), gdstk::get_type(tag)};
        for (const Metal& m : t.metals)
            if (m.layer == l) return true;
        for (const Via& v : t.vias)
            if (v.layer == l) return true;
        return false;
    };
    uint64_t other = 0, untagged = 0;
    for (uint64_t i = 0; i < cell->polygon_array.count; ++i) {
        other += !routing(cell->polygon_array[i]->tag);
        untagged += !writtenByACommit(cell->polygon_array[i]);
    }
    if (other > 0) what << QStringLiteral("%1 shape(s) on layers the routes are not on").arg(other);
    // (Shapes no commit wrote: the job's route cell may hold them - its
    // shapes are left out of routing, as route_setup says - another cell not.)
    if (untagged > 0 && QString::fromUtf8(name) != routeCell)
        what << QStringLiteral("%1 shape(s) no commit wrote, which the routes were made around (the route cell is %2)").arg(untagged).arg(routeCell);
    for (uint64_t c = 0; c < lib.cell_array.count; ++c) {
        const gdstk::Cell* holder = lib.cell_array[c];
        if (holder == top || holder == cell) continue;
        for (uint64_t i = 0; i < holder->reference_array.count; ++i)
            if (refersTo(holder->reference_array[i], cell, name)) {
                what << QStringLiteral("a placement in %1").arg(QString::fromUtf8(holder->name));
                break;
            }
    }
    return what;
}

} // namespace

CommitReport commitRoutes(const Commit& commit, const Problem& problem, const Result& result)
{
    CommitReport report;
    const auto fail = [&](const QString& why) {
        report.error = why;
        return report;
    };
    if (!(isGds(commit.source) || isOasis(commit.source)))
        return fail(QStringLiteral("Routes are committed to a .gds or .oas file; %1 is neither (a .gds.gz can be saved as a .gds first)")
                        .arg(QFileInfo(commit.source).fileName()));
    if (!(isGds(commit.target) || isOasis(commit.target)))
        return fail(QStringLiteral("The file written is a .gds or an .oas; %1 is neither").arg(QFileInfo(commit.target).fileName()));
    if (!QFileInfo::exists(commit.source)) return fail(QStringLiteral("There is no file %1").arg(commit.source));
    const QByteArray cellName = commit.cell.toUtf8();
    if (cellName.isEmpty()) return fail(QStringLiteral("The route cell needs a name"));

    gdstk::Library lib = {};
    QString why;
    if (!readLibrary(commit.source, &lib, &why)) return fail(why);
    // The top cell: as named, else the largest cell no other places.
    gdstk::Cell* top = nullptr;
    if (!commit.topCell.isEmpty()) {
        top = lib.get_cell(commit.topCell.toUtf8().constData());
        if (!top) {
            lib.free_all();
            return fail(QStringLiteral("%1 has no cell %2").arg(QFileInfo(commit.source).fileName(), commit.topCell));
        }
    } else {
        // (KLayout's context cell not one: a reference to each PCell, often
        // more than the top cell has - the routes were placed in it)
        uint64_t most = 0;
        for (gdstk::Cell* t : topCellsOf(lib)) {
            if (QByteArray(t->name) == cellName) continue;
            const uint64_t size = t->polygon_array.count + t->reference_array.count;
            if (!top || size > most) {
                top = t;
                most = size;
            }
        }
        if (!top) {
            lib.free_all();
            return fail(QStringLiteral("%1 has no top cell to place the routes in").arg(QFileInfo(commit.source).fileName()));
        }
    }
    if (QByteArray(top->name) == cellName) {
        lib.free_all();
        return fail(QStringLiteral("The route cell cannot be the cell routed (%1)").arg(commit.cell));
    }

    gdstk::Cell* cell = lib.get_cell(cellName.constData());
    report.replaced = cell != nullptr;
    // A cell already there is the commit's only when it is the route cell
    // and holds routes alone: anything else would be the design's, lost.
    if (cell && hasContents(cell)) {
        if (const QStringList what = notRoutes(lib, cell, top, cellName, problem.tech, commit.routeCell); !what.isEmpty()) {
            lib.free_all();
            return fail(QStringLiteral("%1 holds more than routes (%2): it is left as it is - name another cell, or clear it by hand")
                            .arg(commit.cell, what.join(QStringLiteral(", "))));
        }
    }
    if (commit.remove) {
        if (cell) {
            // Its placements, in every cell, then the cell.
            for (uint64_t c = 0; c < lib.cell_array.count; ++c) {
                gdstk::Cell* other = lib.cell_array[c];
                for (uint64_t i = 0; i < other->reference_array.count;) {
                    if (refersTo(other->reference_array[i], cell, cellName)) {
                        other->reference_array[i]->clear();
                        gdstk::free_allocation(other->reference_array[i]);
                        other->reference_array.remove(i);
                    } else {
                        ++i;
                    }
                }
            }
            for (uint64_t c = 0; c < lib.cell_array.count; ++c)
                if (lib.cell_array[c] == cell) {
                    lib.cell_array.remove(c);
                    break;
                }
            cell->free_all();
            gdstk::free_allocation(cell);
            cell = nullptr;
        }
    } else {
        if (cell) {
            empty(cell);
        } else {
            cell = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            cell->init(cellName.constData());
            lib.cell_array.append(cell);
        }
        bool placed = false;
        for (uint64_t i = 0; i < top->reference_array.count; ++i) placed = placed || refersTo(top->reference_array[i], cell, cellName);
        if (!placed) {
            auto* ref = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
            ref->init(cell);
            top->reference_array.append(ref);
            report.placed = true;
        }
        // µm to the library's user unit.
        const double scale = 1e-6 / lib.unit;
        for (int n = 0; n < result.nets.size() && n < problem.nets.size(); ++n) {
            const NetResult& r = result.nets.at(n);
            if (r.status != NetResult::Status::Routed && r.status != NetResult::Status::Kept) continue;
            if (!commit.nets.isEmpty() && !commit.nets.contains(problem.nets.at(n).name)) continue;
            ++report.nets;
            for (const DrawnShape& s : drawnShapes(problem, r, n)) {
                auto* poly = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
                poly->tag = gdstk::make_tag(s.layer.layer, s.layer.datatype);
                const QByteArray tag = routeTag(problem.nets.at(n).name);
                gdstk::set_gds_property(poly->properties, RouteAttribute, tag.constData(), uint64_t(tag.size()));
                for (const QPointF& q : s.points) poly->point_array.append(gdstk::Vec2{q.x() * scale, q.y() * scale});
                cell->polygon_array.append(poly);
                ++report.polygons;
            }
        }
    }

    const bool written = writeLibrary(lib, commit.target, &why);
    lib.free_all();
    if (!written) return fail(why);
    report.ok = true;
    return report;
}

} // namespace qucs_s::router
